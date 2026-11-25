"""CH32V003 → ホスト間のUART行を解釈する(ハードウェア・MQTTに依存しない部分)。

行の形式は ../PROTOCOL.md を参照。判定規則はESP8266側の実装
(../../ESP8266/src/FreqLinkParser.cpp と FreqLink.cpp の dispatchLine()/handleLine())に合わせてある。
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Optional, Union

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
    return Status(kv.get("rej"), kv.get("pvd"), 1 if kv.get("nosig") == 1 else 0, diag)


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
        elif isinstance(p, PvdLow):
            if self._pvd_last_cnt is None:
                self.pvd_total += 1
            elif p.count >= self._pvd_last_cnt:
                self.pvd_total += p.count - self._pvd_last_cnt
            else:
                self.pvd_total += p.count  # BOOT行を取りこぼしたままCH32V003が再起動した
            self._pvd_last_cnt = p.count
