"""CH32V003 → ホスト間のUART行を解釈する(ハードウェア・MQTTに依存しない部分)。

行の形式は ../PROTOCOL.md を参照。判定規則はESP8266側の実装
(../../ESP8266/src/FreqLinkParser.cpp と FreqLink.cpp の dispatchLine()/handleLine())に合わせてある。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Optional, Tuple, Union

U32_MAX = 0xFFFFFFFF


@dataclass(frozen=True)
class Frame:
    freq_x10000: int
    sample_count: int
    rejected_count: int

    def freq_str(self) -> str:
        """周波数を「整数部.小数部4桁」の文字列にする。floatを通さないので表現誤差が入らない"""
        return "%d.%04d" % (self.freq_x10000 // 10000, self.freq_x10000 % 10000)


@dataclass(frozen=True)
class Report:
    """累計報告行 "R <seg> <n> <ts> <checksum>"(PROTOCOL.md「累計報告行」)"""
    seg: int
    n: int
    ts: int


@dataclass(frozen=True)
class Status:
    """状態行 "S <key>=<値> ... <checksum>"。読めたキーだけ入る(未知のキーは無視)"""
    rej: Optional[int] = None
    pvd: Optional[int] = None
    nosig: int = 0
    # nosig=1 のときの判定値(sc/th/oc/lco/hp)。全部読めたときだけ入る
    diag: Optional[dict] = None
    # 入力がLowだった幅(前回のS行からの分、TIM2のティック): (lwn, lws, lwmin, lwmax)。
    # 4つとも読めてlwn>0のときだけ入る。PC817のCTRの劣化を見るためのもの(PROTOCOL.md)
    lw: Optional[Tuple[int, int, int, int]] = None
    lwx: int = 0  # CH32V003起動後に幅を測れなかった周期の累計(S行に無ければ0)
    # エッジのずれの判定: (ej, emax, eth)。ethが読めて>0(ばらつきを学習済み)のときだけ入る。
    # ej=CH32V003起動後にずれと判定した周期の累計、emax=前回のS行からの最大の差、eth=しきい値(ティック)
    ej: Optional[Tuple[int, int, int]] = None
    # (ejl, elw): ずれと判定した周期のうちLowの幅も縮んでいた数の累計と、その周期の幅と平均の差の最大(ティック)。
    # ejと一緒に送られる(無ければNone)
    ejl: Optional[Tuple[int, int]] = None


@dataclass(frozen=True)
class TcxoError:
    clock_hz: int


@dataclass(frozen=True)
class NoSignalError:
    # sc/th/oc/lco/hpが全部読めたときだけdiagに入る(旧形式の行ならNone)
    diag: Optional[dict] = None


@dataclass(frozen=True)
class Boot:
    clock_hz: int
    icf: int
    target: int
    rst: str = ""
    tick: Optional[int] = None  # TIM2のティック周波数(新しいファームだけが送る)
    rep: Optional[int] = None   # REPORT_EVERY(新しいファームだけが送る)


@dataclass(frozen=True)
class PvdLow:
    count: int
    now: int = 0


Line = Union[Frame, Report, Status, TcxoError, NoSignalError, Boot, PvdLow]


def _parse_uint(s: str, max_value: int = U32_MAX) -> Optional[int]:
    if not s or len(s) > 10 or not all("0" <= c <= "9" for c in s):
        return None
    v = int(s)
    return v if v <= max_value else None


def _parse_hex_byte(s: str) -> Optional[int]:
    if len(s) != 2 or not all(c in "0123456789abcdefABCDEF" for c in s):
        return None
    return int(s, 16)


def checksum(text: str) -> int:
    x = 0
    for b in text.encode("ascii"):
        x ^= b
    return x


def parse_frame(line: str) -> Optional[Frame]:
    """"<freq_x10000> <sample_count> <rejected_count> <checksum>"。不正ならNone"""
    parts = line.split(" ")
    if len(parts) != 4 or len(parts[3]) != 2 or any(p == "" for p in parts[:3]):
        return None
    chk = _parse_hex_byte(parts[3])
    if chk is None:
        return None
    try:
        if chk != checksum(line[: len(line) - 2]):
            return None
    except UnicodeEncodeError:
        return None
    freq = _parse_uint(parts[0])
    samples = _parse_uint(parts[1], 65535)
    rejected = _parse_uint(parts[2], 65535)
    if freq is None or samples is None or rejected is None:
        return None
    return Frame(freq, samples, rejected)


def _checksum_ok(line: str, chk_token: str) -> bool:
    """chk_tokenが行末のチェックサム欄で、その直前の空白までのXORと一致するか"""
    chk = _parse_hex_byte(chk_token)
    if chk is None:
        return False
    try:
        return chk == checksum(line[: len(line) - 2])
    except UnicodeEncodeError:
        return False


def parse_report(line: str) -> Optional[Report]:
    """"R <seg> <n> <ts> <checksum>"。不正ならNone"""
    parts = line.split(" ")
    if len(parts) != 5 or parts[0] != "R" or not _checksum_ok(line, parts[4]):
        return None
    seg, n, ts = (_parse_uint(x) for x in parts[1:4])
    if seg is None or n is None or ts is None:
        return None
    return Report(seg, n, ts)


def parse_status(line: str) -> Optional[Status]:
    """"S <key>=<値> ... <checksum>"。チェックサムが合わなければNone。値が数字でないキーは無かったことにする"""
    parts = line.split(" ")
    if len(parts) < 2 or parts[0] != "S" or not _checksum_ok(line, parts[-1]):
        return None
    kv = {}
    for tok in parts[1:-1]:
        if "=" in tok:
            k, v = tok.split("=", 1)
            u = _parse_uint(v)
            if u is not None:
                kv[k] = u
    diag = None
    if kv.get("nosig") == 1 and all(k in kv for k in ("sc", "th", "oc", "lco", "hp")):
        diag = {k: kv[k] for k in ("sc", "th", "oc", "lco", "hp")}
    lw = None
    if all(k in kv for k in ("lwn", "lws", "lwmin", "lwmax")) and kv["lwn"] > 0:
        lw = (kv["lwn"], kv["lws"], kv["lwmin"], kv["lwmax"])
    ej = None
    if all(k in kv for k in ("ej", "emax", "eth")) and kv["eth"] > 0:
        ej = (kv["ej"], kv["emax"], kv["eth"])
    ejl = (kv["ejl"], kv["elw"]) if ej is not None and "ejl" in kv and "elw" in kv else None
    return Status(kv.get("rej"), kv.get("pvd"), 1 if kv.get("nosig") == 1 else 0, diag, lw, kv.get("lwx", 0), ej,
                  ejl)


def _key_values(rest: str) -> dict:
    """" k=v k2=v2"の並びをdictにする。"key=値"の形でないトークンは無視する"""
    out = {}
    for tok in rest.split(" "):
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def parse_tcxo_error(line: str) -> Optional[TcxoError]:
    prefix = "ERR tcxo_lock_failed clk="
    if not line.startswith(prefix):
        return None
    clk = _parse_uint(line[len(prefix):])
    return TcxoError(clk) if clk is not None else None


def parse_no_signal_error(line: str) -> Optional[NoSignalError]:
    word = "ERR no_zerocross_signal"
    if not line.startswith(word) or (len(line) > len(word) and line[len(word)] != " "):
        return None
    kv = _key_values(line[len(word):])
    diag = {}
    for k in ("sc", "th", "oc", "lco", "hp"):
        v = _parse_uint(kv.get(k, ""))
        if v is None:
            return NoSignalError(None)
        diag[k] = v
    return NoSignalError(diag)


def parse_pvd_low(line: str) -> Optional[PvdLow]:
    word = "PVD low"
    if not line.startswith(word) or (len(line) > len(word) and line[len(word)] != " "):
        return None
    kv = _key_values(line[len(word):])
    if "cnt" not in kv:
        return None
    cnt = _parse_uint(kv["cnt"])
    now = _parse_uint(kv["now"], 1) if "now" in kv else 0
    if cnt is None or now is None:
        return None
    return PvdLow(cnt, now)


def parse_boot(line: str) -> Optional[Boot]:
    """"BOOT clk=<n> icf=<n> target=<n>[ key=値...]"。clk/icf/targetはこの順で必須"""
    if not line.startswith("BOOT clk="):
        return None
    parts = line.split(" ")
    if len(parts) < 4 or not parts[2].startswith("icf=") or not parts[3].startswith("target="):
        return None
    clk = _parse_uint(parts[1][len("clk="):])
    icf = _parse_uint(parts[2][len("icf="):])
    target = _parse_uint(parts[3][len("target="):])
    if clk is None or icf is None or target is None:
        return None
    kv = _key_values(" ".join(parts[4:]))
    return Boot(clk, icf, target, kv.get("rst", ""), _parse_uint(kv.get("tick", "")), _parse_uint(kv.get("rep", "")))


def dispatch(line: str) -> Optional[Line]:
    for parser in (parse_report, parse_status, parse_tcxo_error, parse_no_signal_error, parse_boot, parse_pvd_low,
                   parse_frame):
        r = parser(line)
        if r is not None:
            return r
    return None


# 改行が欠けて2行が連結された場合や、CH32V003の電源断時のゴミの直後にBOOT行が続いた場合に、
# 行の途中から読み直すための既知プレフィックス(フレームは数字・空白・大文字16進だけなので、
# これらが偶然フレームの中に現れることはない。"R "/"S "は大文字のR/Sがフレームに無いことによる)
_RESYNC_PREFIXES = ("ERR ", "BOOT ", "PVD ", "R ", "S ")
_FRAME_CHARS = set("0123456789ABCDEF ")


def _resync_offset(line: str) -> int:
    best = -1
    for p in _RESYNC_PREFIXES:
        i = line.find(p, 1)
        if i > 0 and (best < 0 or i < best):
            best = i
    if best > 0:
        return best
    # 無ければ、最後の「フレームに現れない文字」の直後から(フレームはチェックサム付きなので誤受理はしない)
    i = len(line)
    while i > 0 and line[i - 1] in _FRAME_CHARS:
        i -= 1
    return i if 0 < i < len(line) else -1


@dataclass
class LineResult:
    parsed: Optional[Line]
    rejected: bool  # 先頭から読めなかった(=lerrに数える)
    resynced_at: int = -1


def decode_line(raw: bytes) -> LineResult:
    """1行(改行を除いたバイト列)を解釈する。末尾の'\\r'は取り除く"""
    if raw.endswith(b"\r"):
        raw = raw[:-1]
    line = raw.decode("ascii", errors="replace")
    r = dispatch(line)
    if r is not None:
        return LineResult(r, False)
    off = _resync_offset(line)
    if off > 0:
        r = dispatch(line[off:])
        if r is not None:
            return LineResult(r, True, off)
    return LineResult(None, True)


@dataclass
class LinkStats:
    """ESP8266のstatusトピックと同じ意味のカウンタ(プロセス起動以降の累計)"""
    frames: int = 0
    line_errors: int = 0
    rejected_total: int = 0
    tcxo_errors: int = 0
    no_signal_errors: int = 0
    boots: int = 0
    boot_clk: int = 0
    boot_icf: int = 0
    boot_target: int = 0
    boot_rst: str = ""
    pvd_total: int = 0
    reports: int = 0  # 受け付けたR行(statusトピックのframesにはこれを入れる)
    # S行のrej/pvdはCH32V003の起動後の累計。前回値との差を足していく(Noneは基準がまだ無い)
    _rej_last: Optional[int] = field(default=None, repr=False)
    _pvd_s_last: Optional[int] = field(default=None, repr=False)
    # 最初のPVD行のcntには、このプロセスの起動前の分も含まれる。二重に数えないよう、最初の1行は
    # 「1回増えた」とだけ数える(ESP8266と同じ)
    _pvd_last_cnt: Optional[int] = field(default=None, repr=False)
    # Lowの幅: take_low_width()で取り出すまで積算する。lwxはrejと同じく増分を足す
    lw_excluded_total: int = 0
    _lw_n: int = field(default=0, repr=False)
    _lw_sum: int = field(default=0, repr=False)
    _lw_min: int = field(default=0, repr=False)
    _lw_max: int = field(default=0, repr=False)
    _lwx_last: Optional[int] = field(default=None, repr=False)
    # エッジのずれ: ejはrejと同じく増分を足す。emaxはtake_edge_judge()で取り出すまでの最大、ethは直近の値
    edge_jump_total: int = 0
    _ej_last: Optional[int] = field(default=None, repr=False)
    _ej_max: int = field(default=0, repr=False)
    _ej_th: int = field(default=0, repr=False)
    edge_jump_lw_total: int = 0  # ejl(ずれのうちLowの幅も縮んでいたもの)の増分の積算
    _ejl_last: Optional[int] = field(default=None, repr=False)
    _elw_max: int = field(default=0, repr=False)
    # emaxがehi_ticks以上だったS行(=秒)の数。take_edge_hi()で取り出すまで数える。1秒のemaxが大きいほど
    # その秒の周波数の誤差が大きい(BRINGUP_LOG.md 7.15節)。statusのemaxは1分の最大で張り付くので、別に数える
    ehi_ticks: int = 20  # 13.3µs(1.5MHzのティック)。送信側がtick_hzに合わせて設定し直す
    _ehi: int = field(default=0, repr=False)

    def take_edge_judge(self) -> Tuple[int, int]:
        """前回呼んでからの最大の差と、直近のしきい値(ティック、0=まだ届いていない)を返す。最大は0に戻す"""
        r = (self._ej_max, self._ej_th)
        self._ej_max = 0
        return r

    def take_edge_hi(self) -> int:
        """前回呼んでからの、emaxがehi_ticks以上だったS行の数を返して0に戻す"""
        r = self._ehi
        self._ehi = 0
        return r

    def take_edge_low_width(self) -> int:
        """前回呼んでからの、ずれと判定した周期のLowの幅と平均の差の最大(ティック)を返して0に戻す"""
        r = self._elw_max
        self._elw_max = 0
        return r

    def take_low_width(self) -> Tuple[int, int, int, int]:
        """前回呼んでからの (n, sum, min, max)(ティック)を返して0に戻す。statusを送るたびに1回呼ぶ"""
        r = (self._lw_n, self._lw_sum, self._lw_min, self._lw_max)
        self._lw_n = self._lw_sum = self._lw_min = self._lw_max = 0
        return r

    def put_back_low_width(self, n: int, sm: int, mn: int, mx: int) -> None:
        """送れなかった集計を戻す(次のstatusでまとめて送る)"""
        if n <= 0:
            return
        if self._lw_n == 0 or mn < self._lw_min:
            self._lw_min = mn
        self._lw_max = max(self._lw_max, mx)
        self._lw_n += n
        self._lw_sum += sm

    def account(self, res: LineResult) -> None:
        if res.rejected:
            self.line_errors += 1
        p = res.parsed
        if isinstance(p, Frame):
            self.frames += 1
            self.rejected_total += p.rejected_count
        elif isinstance(p, Report):
            self.reports += 1
        elif isinstance(p, Status):
            # 最初のS行は基準にするだけ(このプロセスの起動前の分を数えない)。値が減ったら
            # BOOT行を取りこぼしたままCH32V003が再起動したとみなし、その値を丸ごと足す
            if p.rej is not None:
                if self._rej_last is not None:
                    self.rejected_total += p.rej - self._rej_last if p.rej >= self._rej_last else p.rej
                self._rej_last = p.rej
            if p.pvd is not None:
                if self._pvd_s_last is not None:
                    self.pvd_total += p.pvd - self._pvd_s_last if p.pvd >= self._pvd_s_last else p.pvd
                self._pvd_s_last = p.pvd
            if p.lw is not None:
                n, sm, mn, mx = p.lw
                if self._lw_n == 0 or mn < self._lw_min:
                    self._lw_min = mn
                self._lw_max = max(self._lw_max, mx)
                self._lw_n += n
                self._lw_sum += sm
            if self._lwx_last is not None:
                self.lw_excluded_total += p.lwx - self._lwx_last if p.lwx >= self._lwx_last else p.lwx
            self._lwx_last = p.lwx
            if p.ej is not None:
                ej, emax, eth = p.ej
                if self._ej_last is not None:
                    self.edge_jump_total += ej - self._ej_last if ej >= self._ej_last else ej
                self._ej_last = ej
                self._ej_max = max(self._ej_max, emax)
                if emax >= self.ehi_ticks:
                    self._ehi += 1
                self._ej_th = eth
            if p.ejl is not None:
                ejl, elw = p.ejl
                if self._ejl_last is not None:
                    self.edge_jump_lw_total += ejl - self._ejl_last if ejl >= self._ejl_last else ejl
                self._ejl_last = ejl
                self._elw_max = max(self._elw_max, elw)
            if p.nosig:
                self.no_signal_errors += 1
        elif isinstance(p, TcxoError):
            self.tcxo_errors += 1
        elif isinstance(p, NoSignalError):
            self.no_signal_errors += 1
        elif isinstance(p, Boot):
            self.boots += 1
            self.boot_clk, self.boot_icf, self.boot_target, self.boot_rst = p.clock_hz, p.icf, p.target, p.rst
            self._pvd_last_cnt = 0  # CH32V003が再起動したので、cntも0から数え直される
            self._rej_last = 0
            self._pvd_s_last = 0
            self._lwx_last = 0
            self._ej_last = 0
            self._ej_th = 0
            self._ejl_last = 0
        elif isinstance(p, PvdLow):
            if self._pvd_last_cnt is None:
                self.pvd_total += 1
            elif p.count >= self._pvd_last_cnt:
                self.pvd_total += p.count - self._pvd_last_cnt
            else:
                self.pvd_total += p.count  # BOOT行を取りこぼしたままCH32V003が再起動した
            self._pvd_last_cnt = p.count
