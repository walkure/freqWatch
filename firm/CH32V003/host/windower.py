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
- 区切りの報告の前後の報告と比べて、その報告のパルスの時刻がずれていたら(前後の間隔の差が EDGE_JUMP_MAX_TICKS を
  超えたら)、その報告は区切りに使わない。上の2つで防げない区間の途中のずれへの保険。ふだんの前後の間隔の差は
  99%が約100tick以下、区間の途中では最大188tick。
- 区切りに使わなかった報告を始点とする次の秒も出さない。詳細は ../PROTOCOL.md「抜き差し・瞬断への対策」。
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
# 区切りの報告の前後で、1周期あたりの間隔×報告の周期数がこれ以上違えば、その報告のパルスはずれているとみなす。
# 300tick(200µs)なら、見逃すずれは約150tick(100µs)まで=1秒の値で約0.006Hzまで
EDGE_JUMP_MAX_TICKS = 300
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
    bad_edge: int = 0      # 区切りの報告のパルスの時刻がずれていたので出さなかった秒
    seg_head: int = 0      # 区切りの報告が区間の最初で、ずれていないか確かめられなかったので出さなかった秒
    offset_reset: int = 0  # 対応づけをやり直した回数
    trimmed: int = 0       # 上限を超えて捨てた報告


class SecondWindower:
    def __init__(self, tick_hz: int = TICK_HZ_DEFAULT) -> None:
        self.tick_hz = tick_hz
        self.boot = 0
        self._last_ts32: Optional[int] = None
        self._ts64 = 0
        self._offs: Deque[float] = collections.deque()
        self._reps: Deque[_Rep] = collections.deque()
        self.next_sec: Optional[int] = None
        self._prev_bound: Optional[_Rep] = None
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

    def _edge_ok(self, bi: int) -> Optional[bool]:
        """self._reps[bi] のパルスの時刻が、前後の報告から見てずれていないか(次の報告は同じ区間にある前提で呼ぶ)。
        前の報告が同じ区間に無ければ確かめられないので None"""
        if bi == 0:
            return None
        a, b, c = self._reps[bi - 1], self._reps[bi], self._reps[bi + 1]
        if a.boot != b.boot or a.seg != b.seg or b.n <= a.n or c.n <= b.n:
            return None
        per_before = (b.ts64 - a.ts64) / (b.n - a.n)
        per_after = (c.ts64 - b.ts64) / (c.n - b.n)
        return abs(per_after - per_before) * (c.n - b.n) <= EDGE_JUMP_MAX_TICKS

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
            if b is None:
                self.stats.no_boundary += 1
            elif last_of_seg:
                self.stats.tail_drop += 1
            elif (ok := self._edge_ok(bi)) is not True:
                if ok is None:
                    self.stats.seg_head += 1
                else:
                    self.stats.bad_edge += 1
                b = None  # 次の秒もこの報告からは数えない
            elif self._prev_bound is not None:
                f = self.freq_x10000(self._prev_bound, b)
                if f is not None:
                    out.append((n, f))
                    self.stats.emitted += 1
                else:
                    self.stats.seg_break += 1
            self._prev_bound = b
            self.next_sec = n + 1
            # もう区切りに使わない古い報告を捨てる
            while self._reps and self._reps[0].est + off < n - 1:
                self._reps.popleft()
        return out

    def pending_reports(self) -> int:
        return len(self._reps)
