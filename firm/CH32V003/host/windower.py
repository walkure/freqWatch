"""累計報告(R行)から、ホストの実時刻の1秒ごとの周波数を作る(../PROTOCOL.md「累計報告行」)。

- 報告の ts(CH32V003のTIM2タイムスタンプ)をホストの単調時計に対応づける。報告が届くたびに
  「届いた時刻 − ts/tick」を求め、直近 OFFSET_WINDOW 件の最小値(受信の遅れが一番小さかった報告)に合わせる。
  報告の推定時刻 = ts/tick + その最小値。推定時刻は届いた時点で決め、後から計算し直さない。
- 実時刻の各秒 N について、推定時刻が N に一番近い報告(±0.5秒以内)を区切りにする。
  前の秒の区切りから今回の区切りまでを t=N の値にする。同じ区間(seg)でなければ値は出さない。
- 区切りにする報告のあとに同じ区間の報告がもう1件届くまで、その秒は決めない。来ないまま区間が終わった
  (信号断)なら、その秒は出さない。ACを抜く瞬間は波形が崩れて最後のパルスの時刻がずれ、その報告を区切りにした
  秒が+0.008Hz外れたため(2026-11-25、PC側の実機で抜き差しして確認)。
- 区間の最初の報告は区切りに使わない。ACを抜き差しすると、信号が戻った最初のパルスの時刻が2.8〜11.6msずれ、
  対策前は断の直後の秒が-0.163Hz外れた(2026-11-25)。前の報告が無いので、ずれているかを確かめられない。
- 前の秒の区切り a から今回の区切り b までの実際の長さ(ts_b − ts_a)を、その前後の報告の間隔から求めた
  1周期の長さ(中央値)× 周期数(n_b − n_a)と比べ、差が EDGE_JUMP_MAX_TICKS を超えたらその秒は出さない
  (区切りのずれ判定、wEdge)。a か b のパルスの時刻がずれている、または a〜b の間でパルスを数え損ねた(余計な
  パルスを数えた・本物を棄却した)ときに外れる。上の2つで防げない区間の途中のずれへの保険。以前は b の前後の
  報告だけと比べていたが、ずれた報告が3つ以上続く・a〜b の間で1周期多く数えると見逃し、50Hz地域で0.5〜1Hz
  外れた秒が送られた(2026-11、../PROTOCOL.md)。
- 区切りの報告 b の時刻を、前後の報告(b の1つ前と1つ後、どちらも約0.1秒離れている)を直線でつないだ時刻と
  比べ、差が BOUNDARY_DEV_MAX_TICKS を超えたら区切りがずれたとみなす(区切りの前後比較、wBnd)。1秒の値を
  狂わせるのは両端の区切りのずれだけで、区間の途中のずれは打ち消し合うので、区切りだけを見ればよい。0.1秒の間では
  周波数がほとんど変わらないので、上の wEdge(1秒全体を見るので周波数の自然な変化が数百tick入る)より細かいずれを
  見分けられる。drop_shifted_boundary=False(既定)なら数えるだけで値は出す。True なら、ずれた区切りを端に持つ
  秒(その秒と次の秒)は出さない。
- 周波数は整数だけで計算する: f×10000 = round(Δn × tick × 10000 ÷ Δts)
- NTP同期前は add() だけを呼んで溜めておき、同期してから emit() を呼べば、溜めた分も同じ規則で区切られる。
"""

from __future__ import annotations

import collections
import math
from dataclasses import dataclass
from typing import Deque, List, Optional, Tuple

from freqlink import Report

TICK_HZ_DEFAULT = 1_500_000   # TCXO 12MHz / (PSC 7 + 1)。BOOT行に tick= があればそちらを使う
# 区切りのずれ判定(wEdge)のしきい値。区切りから区切りまでの実際の長さと、1周期の長さの中央値×周期数の差の上限。
# 1000tick(667µs)なら、見逃すずれは1秒の値で約0.033Hz(50Hz)/0.04Hz(60Hz)まで。ふだんの揺れは区切り2つ分で
# 50Hz地域の明け方でも数百tick。捨てたい「ずれ」は抜き差し直後で2.8ms以上、ノイズのパルスで約9.4ms以上、
# 1周期の数え違いで1周期分(20ms/16.7ms)あるので、残さず捨てられる(PROTOCOL.md)
EDGE_JUMP_MAX_TICKS = 1000
# 1周期の長さの中央値をとる範囲: a より前に (n_b − n_a) 周期分さかのぼった報告から、b の次の報告まで(約2秒、
# 約20間隔)。ずれた報告がいくつか混じっても中央値が崩れないよう、a〜b だけより広くしてある。多くてもこの数の
# 間隔(b の次の報告に近い側)までしか使わない(ESP8266の実装でスタックに置く配列の大きさ)
SPAN_MAX_INTERVALS = 64
# 中央値は1周期の長さ×PERIOD_SCALE の整数で持つ(ESP8266と同じ整数計算にするため)
PERIOD_SCALE = 64
OFFSET_WINDOW = 50            # 対応づけに使う直近の報告数(約5秒)
# 「届いた時刻 − ts/tick」が最小値からこれ以上外れたら、tsが連続していない(長い信号断でtsが一周した、
# BOOT行を取りこぼしたままCH32V003が再起動した)とみなして対応づけをやり直す。下側は少しでも小さければ
# 外れとみなす。上側はホストの処理が止まって報告が遅れて届いた場合と区別するため大きめにする
OFFSET_RESET_BELOW_SEC = 1.0
OFFSET_RESET_ABOVE_SEC = 30.0
BOUNDARY_MAX_SEC = 0.5        # 区切りに使える報告は、秒の変わり目からこの範囲まで
FINALIZE_WAIT_SEC = 2.0       # 後の報告が来なくても、この秒数たったら区切りを決める(信号断のとき)
MAX_CATCHUP_SEC = 3600        # これ以上遅れていたら古い秒は飛ばす
MAX_REPORTS = 40000           # 溜めておく報告の上限(1秒10件で約1時間)
# 区切りの前後比較(wBnd)のしきい値。区切りの報告の時刻と、前後の報告を直線でつないだ時刻の差の上限。
# 32tick(21µs)のずれは1秒の値で約0.0013Hz(60Hz)/0.0011Hz(50Hz)。キャプチャの時刻は4tick刻みなので、
# ふだんの差は0・2・4・6tick。2026-12-06〜07の60Hzでの約17時間(2枚、各約63万報告)では、99.99%が30tick以下、
# 32tick超はPC817基板34回・ESP8266基板16回だった(../BRINGUP_LOG.md 7.9節)
BOUNDARY_DEV_MAX_TICKS = 32


@dataclass(frozen=True)
class _Rep:
    boot: int
    seg: int
    n: int
    ts64: int
    est: float  # 推定時刻(ホストの単調時計)


@dataclass
class WindowStats:
    emitted: int = 0       # 出した秒
    no_boundary: int = 0   # 区切りにできる報告が無かった秒(信号断など)
    seg_break: int = 0     # 区切りはあったが、前の区切りと区間(seg)が違ったので出さなかった秒
    tail_drop: int = 0     # 区切りの報告が区間の最後(信号断の直前)だったので出さなかった秒
    bad_edge: int = 0      # 区切りから区切りまでの長さが周期数と合わなかった(パルスがずれた・数え損ねた)ので出さなかった秒
    seg_head: int = 0      # 区切りの報告が区間の最初で、ずれていないか確かめられなかったので出さなかった秒
    bound_shift: int = 0   # 前後の報告と比べてずれていた区切りの報告の数(wBnd)
    bound_shift_sec: int = 0  # 端の区切りがずれていた秒(drop_shifted_boundary=Trueなら出さなかった秒、Falseなら出した秒)
    offset_reset: int = 0  # 対応づけをやり直した回数
    trimmed: int = 0       # 上限を超えて捨てた報告


class SecondWindower:
    def __init__(self, tick_hz: int = TICK_HZ_DEFAULT, drop_shifted_boundary: bool = False,
                 boundary_dev_max_ticks: int = BOUNDARY_DEV_MAX_TICKS) -> None:
        self.tick_hz = tick_hz
        self.drop_shifted_boundary = drop_shifted_boundary
        self.boundary_dev_max_ticks = boundary_dev_max_ticks
        self.boot = 0
        self._last_ts32: Optional[int] = None
        self._ts64 = 0
        self._offs: Deque[float] = collections.deque()
        self._reps: Deque[_Rep] = collections.deque()
        self.next_sec: Optional[int] = None
        self._prev_bound: Optional[_Rep] = None
        self._prev_bound_shifted = False
        self.stats = WindowStats()

    # ------------------------------------------------------------ 入力

    def on_boot(self, tick_hz: Optional[int] = None) -> None:
        """CH32V003が再起動した。tsの連続性と対応づけを捨てる(前の起動の報告と組み合わせて値は作らない)"""
        self.boot += 1
        self._last_ts32 = None
        self._offs.clear()
        if tick_hz:
            self.tick_hz = tick_hz

    def add(self, rep: Report, arrival_mono: float) -> None:
        last = self._reps[-1] if self._reps else None
        if last is not None and last.boot == self.boot and (rep.seg < last.seg or (rep.seg == last.seg and rep.n < last.n)):
            self.on_boot()  # BOOT行を取りこぼしたまま再起動した
        if self._last_ts32 is None:
            self._ts64 = rep.ts
        else:
            self._ts64 += (rep.ts - self._last_ts32) & 0xFFFFFFFF
        self._last_ts32 = rep.ts

        x = arrival_mono - self._ts64 / self.tick_hz
        if self._offs:
            m = min(self._offs)
            if x < m - OFFSET_RESET_BELOW_SEC or x > m + OFFSET_RESET_ABOVE_SEC:
                self._offs.clear()
                self.stats.offset_reset += 1
        self._offs.append(x)
        if len(self._offs) > OFFSET_WINDOW:
            self._offs.popleft()
        est = self._ts64 / self.tick_hz + min(self._offs)
        self._reps.append(_Rep(self.boot, rep.seg, rep.n, self._ts64, est))
        while len(self._reps) > MAX_REPORTS:
            self._reps.popleft()
            self.stats.trimmed += 1

    # ------------------------------------------------------------ 出力

    def freq_x10000(self, a: _Rep, b: _Rep) -> Optional[int]:
        """aからbまでの周波数。同じ起動・同じ区間で、周期が進んでいなければNone"""
        if a.boot != b.boot or a.seg != b.seg or b.n <= a.n or b.ts64 <= a.ts64:
            return None
        dn = b.n - a.n
        dts = b.ts64 - a.ts64
        return (dn * self.tick_hz * 10000 + dts // 2) // dts

    def _nearest(self, real_sec: int, off: float) -> Optional[int]:
        """推定時刻が real_sec に一番近い報告の、self._reps の中の位置"""
        best = None
        best_d = BOUNDARY_MAX_SEC
        for i, r in enumerate(self._reps):
            d = r.est + off - real_sec
            if d > BOUNDARY_MAX_SEC:
                break
            if abs(d) <= best_d:
                best, best_d = i, abs(d)
        return best

    def _prev_in_seg(self, bi: int) -> bool:
        """self._reps[bi] の前に同じ区間の報告があるか(無ければ区間の最初の報告)"""
        if bi == 0:
            return False
        a, b = self._reps[bi - 1], self._reps[bi]
        return a.boot == b.boot and a.seg == b.seg and a.n < b.n

    def _span_ok(self, a: _Rep, bi: int) -> bool:
        """前の区切り a から区切り self._reps[bi] までの長さが、周期数と合っているか(区切りのずれ判定)。
        a と b は同じ起動・同じ区間で、b の次の報告も同じ区間にある前提で呼ぶ"""
        b = self._reps[bi]
        c = self._reps[bi + 1]
        lo_n = a.n - (b.n - a.n)
        seq = [r for r in self._reps if r.boot == b.boot and r.seg == b.seg and lo_n <= r.n <= c.n]
        pers = [(y.ts64 - x.ts64) * PERIOD_SCALE // (y.n - x.n) for x, y in zip(seq, seq[1:]) if y.n > x.n]
        pers = pers[-SPAN_MAX_INTERVALS:]
        if not pers:
            return False
        pers.sort()
        p = pers[len(pers) // 2]
        dev = (b.ts64 - a.ts64) * PERIOD_SCALE - (b.n - a.n) * p
        return abs(dev) <= EDGE_JUMP_MAX_TICKS * PERIOD_SCALE

    def boundary_dev_ticks(self, bi: int) -> float:
        """区切りの報告 self._reps[bi] の時刻と、前後の報告を直線でつないだ時刻の差(tick)。
        前後の報告が同じ区間にある前提で呼ぶ"""
        a, b, c = self._reps[bi - 1], self._reps[bi], self._reps[bi + 1]
        return ((b.ts64 - a.ts64) * (c.n - a.n) - (c.ts64 - a.ts64) * (b.n - a.n)) / (c.n - a.n)

    def _boundary_shifted(self, bi: int) -> bool:
        """区切りの前後比較(wBnd)。整数だけで比べる(ESP8266に移すとき同じ計算にするため)"""
        a, b, c = self._reps[bi - 1], self._reps[bi], self._reps[bi + 1]
        dn = c.n - a.n
        dev_x_dn = (b.ts64 - a.ts64) * dn - (c.ts64 - a.ts64) * (b.n - a.n)
        return abs(dev_x_dn) > self.boundary_dev_max_ticks * dn

    def emit(self, mono_to_real: float, real_now: float) -> List[Tuple[int, int]]:
        """決められる秒まで進め、(t, freq_x10000) のリストを返す。

        mono_to_real: 実時刻 − ホストの単調時計(呼んだ時点の値)。real_now: 今の実時刻。
        """
        out: List[Tuple[int, int]] = []
        if not self._reps:
            return out
        off = mono_to_real
        if self.next_sec is None:
            self.next_sec = math.ceil(self._reps[0].est + off - BOUNDARY_MAX_SEC)
        if real_now - self.next_sec > MAX_CATCHUP_SEC:
            self.next_sec = math.floor(real_now) - MAX_CATCHUP_SEC
            self._prev_bound = None
        while self._reps:
            n = self.next_sec
            latest = self._reps[-1].est + off
            # 秒Nより後の報告が来ていれば、Nに一番近い報告はもう変わらない(報告は時刻順に来る)
            if not (latest > n or real_now > n + FINALIZE_WAIT_SEC):
                break
            timed_out = real_now > n + FINALIZE_WAIT_SEC
            bi = self._nearest(n, off)
            b = self._reps[bi] if bi is not None else None
            last_of_seg = False
            if b is not None:
                nxt = self._reps[bi + 1] if bi + 1 < len(self._reps) else None
                if nxt is None:
                    if not timed_out:
                        break  # 区切りの報告の次がまだ来ていない
                    last_of_seg = True
                else:
                    last_of_seg = nxt.boot != b.boot or nxt.seg != b.seg
            shifted = False
            if b is None:
                self.stats.no_boundary += 1
            elif last_of_seg:
                self.stats.tail_drop += 1
            elif not self._prev_in_seg(bi):
                self.stats.seg_head += 1
                b = None  # 次の秒もこの報告からは数えない
            else:
                # 前後の報告が同じ区間にあることは上の2つで確かめてある
                shifted = self._boundary_shifted(bi)
                if shifted:
                    self.stats.bound_shift += 1
                if self._prev_bound is not None:
                    f = self.freq_x10000(self._prev_bound, b)
                    if f is None:
                        self.stats.seg_break += 1
                    elif not self._span_ok(self._prev_bound, bi):
                        # b がずれていれば次の秒も同じ判定で落ちる。ずれていなければ次の秒は出せる
                        self.stats.bad_edge += 1
                    elif shifted or self._prev_bound_shifted:
                        self.stats.bound_shift_sec += 1
                        if not self.drop_shifted_boundary:  # 数えるだけのときは出す
                            out.append((n, f))
                            self.stats.emitted += 1
                    else:
                        out.append((n, f))
                        self.stats.emitted += 1
            self._prev_bound = b
            self._prev_bound_shifted = shifted
            self.next_sec = n + 1
            # もう区切りに使わない古い報告を捨てる
            while self._reps and self._reps[0].est + off < n - 1:
                self._reps.popleft()
        return out

    def pending_reports(self) -> int:
        return len(self._reps)
