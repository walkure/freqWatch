"""累計報告(R行)から、ホストの実時刻の1秒ごとの周波数を作る(../PROTOCOL.md「累計報告行」)。

- 報告の ts(CH32V003のTIM2タイムスタンプ)をホストの単調時計に対応づける。報告が届くたびに
  「届いた時刻 − ts/tick」を求め、直近 OFFSET_WINDOW 件の最小値(受信の遅れが一番小さかった報告)に合わせる。
  報告の推定時刻 = ts/tick + その最小値。推定時刻は届いた時点で決め、後から計算し直さない。
- 実時刻の各秒 N について、推定時刻が N に一番近い報告(±0.5秒以内)を区切りの報告にする。
  前の秒の区切りから今回の区切りまでを t=N の値にする。同じ区間(seg)でなければ値は出さない。
- 区切りは、区切りの報告の前後の報告に当てはめた直線(下)の上で、ちょうど実時刻 N の位置にとる(区切りの補間)。
  周期数は 1/CYC_SCALE 周期の整数で持つ。報告は約0.1秒ごとなので、補間しないと窓は [N−1, N] から最大±0.05秒
  (50Hzで±0.06秒)ずれ、周波数が60Hzのすぐ近くに留まるとそのずれが同じ向きに続く(2026-12-19、
  ../../ESP8266/DEVLOG.md §13)。interpolate=False なら区切りの報告の位置で区切る(以前の方式)。
- 区切りの時刻は、区切りの報告の ts そのものではなく、その前後 BOUNDARY_FIT_K 件(同じ区間)の報告の (n, ts) に
  最小二乗で直線を当てはめ、区切りの n での値を使う(区切りの当てはめ)。区切りの報告1件のエッジが波形の乱れで
  ずれても、その分が 1/(2k+1) 前後に薄まる。2026-12-10の60Hzの1日分で、2枚の基板の差の標準偏差が k=0 の0.00025Hzから
  k=2 で0.00018Hz、0.001Hz以上外れた秒が420から16になった。1秒の窓の両端が ±k×約0.1秒なだらかになるだけで、
  10秒平均は変わらない(../BRINGUP_LOG.md 7.16節)。boundary_fit_k=0 なら区切りの報告の ts をそのまま使う(以前の方式)。
- 区切りにする報告のあとに同じ区間の報告がもう k+1 件届くまで、その秒は決めない。来ないまま区間が終わった
  (信号断)なら、その秒は出さない。ACを抜く瞬間は波形が崩れて最後のパルスの時刻がずれ、その報告を区切りにした
  秒が+0.008Hz外れたため(2026-11-25、PC側の実機で抜き差しして確認)。
- 区間の最初の報告(当てはめを使うときは最初の k+1 件)は区切りに使わない。区間の最初と最後の報告は当てはめにも使わない。ACを抜き差しすると、信号が戻った最初のパルスの時刻が2.8〜11.6msずれ、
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
- 周波数は整数だけで計算する: f×10000 = round(Δn × tick × 10000 ÷ Δts)。当てはめた区切りの時刻は
  ts×FIT_SCALE の整数に丸めて持ち、Δts もその単位で割る(ESP8266と同じ整数計算にするため)。補間するときは
  Δn も 1/CYC_SCALE 周期の整数。推定時刻もESP8266と同じくµsの整数で持つ。
- NTP同期前は add() だけを呼んで溜めておき、同期してから emit() を呼べば、溜めた分も同じ規則で区切られる。
"""

from __future__ import annotations

import collections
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
# 区切りの当てはめに使う、区切りの報告の前後それぞれの報告数(60Hzで約0.1秒ごと)。2なら前後0.2秒の5件。
# 1(±0.1秒)では0.001Hz以上外れた秒が49、3では8、5では4で、2から先は減り方が小さい(../BRINGUP_LOG.md 7.16節)
BOUNDARY_FIT_K = 2
# 当てはめた区切りの時刻を持つ単位(1tick÷FIT_SCALE)
FIT_SCALE = 64
# 当てはめた直線からの残差の上限。どれか1件でも超えたら、その区切りは当てはめをやめて区切りの報告の ts をそのまま使う
# (k=0 と同じ。区切りの報告そのものがずれていれば wEdge で落ちる)。ふだんの残差は60Hzで p99.99 が170〜205tick、
# 50Hz(2026-11、コンデンサ降圧)で p99 が97tick。ノイズのパルスでずれた報告(9.4〜10ms早い)は3000tickを超える。
# この判定が無いと、2026-11の50Hzの4.9日の記録で0.015Hz以上外れた秒が30→954、最大0.50Hzになった(../BRINGUP_LOG.md 7.16節)
FIT_RESID_MAX_TICKS = 300
# 区切りを補間するときの周期数の単位(1周期÷CYC_SCALE)。FIT_SCALE の倍数にする(周波数の割り算で約分するため)。
# 2^20 なら丸めの誤差は1秒の値で約1e-6Hz。ESP8266の64bit整数で、Δ周期数×tick×10000 が約20秒分まで収まる
CYC_SCALE = 1 << 20
# 補間した窓の長さが1秒からこれ以上外れたら、その秒は以前の方式(区切りの報告の位置で区切る)の値を出す(wItpX)。
# ふだんの外れは、対応づけの最小値の入れ替わり(数ms以下)と、時刻の合わせ直し(数ms)の分だけ
WINDOW_LEN_DEV_MAX_US = 20000
US = 1_000_000
BOUNDARY_MAX_US = round(BOUNDARY_MAX_SEC * US)
FINALIZE_WAIT_US = round(FINALIZE_WAIT_SEC * US)
OFFSET_RESET_BELOW_US = round(OFFSET_RESET_BELOW_SEC * US)
OFFSET_RESET_ABOVE_US = round(OFFSET_RESET_ABOVE_SEC * US)


def _rdiv(a: int, b: int) -> int:
    """a/b を四捨五入した整数(b > 0)。ESP8266の floorDiv(2a + b, 2b) と同じ"""
    return (2 * a + b) // (2 * b)


@dataclass(frozen=True)
class _Rep:
    boot: int
    seg: int
    n: int
    ts64: int
    est_us: int  # 推定時刻(ホストの単調時計、µs)

    @property
    def est(self) -> float:
        return self.est_us / US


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
    fit_fallback: int = 0  # 当てはめの残差が大きく、区切りの報告の ts をそのまま使った区切りの数(wFitX)
    interp_fallback: int = 0  # 補間した窓の長さが1秒から外れ、以前の方式の値を出した秒(wItpX)
    trimmed: int = 0       # 上限を超えて捨てた報告


class SecondWindower:
    def __init__(self, tick_hz: int = TICK_HZ_DEFAULT, drop_shifted_boundary: bool = False,
                 boundary_dev_max_ticks: int = BOUNDARY_DEV_MAX_TICKS,
                 boundary_fit_k: int = BOUNDARY_FIT_K, interpolate: bool = True) -> None:
        self.tick_hz = tick_hz
        self.boundary_fit_k = boundary_fit_k
        self.interpolate = interpolate
        self.drop_shifted_boundary = drop_shifted_boundary
        self.boundary_dev_max_ticks = boundary_dev_max_ticks
        self.boot = 0
        self._last_ts32: Optional[int] = None
        self._ts64 = 0
        self._offs: Deque[int] = collections.deque()  # 届いた時刻 − ts/tick(µs)
        self._reps: Deque[_Rep] = collections.deque()
        self.next_sec: Optional[int] = None
        self._prev_bound: Optional[_Rep] = None
        self._prev_bound_fit = 0  # _prev_bound の当てはめた時刻(ts×FIT_SCALE)
        self._prev_bound_pos = 0  # 補間するとき: 区切りの周期数(×CYC_SCALE)
        self._prev_bound_its = 0  # 補間するとき: 区切りの ts×FIT_SCALE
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

        ts_us = self._ts_to_us(self._ts64)
        x = round(arrival_mono * US) - ts_us
        if self._offs:
            m = min(self._offs)
            if x < m - OFFSET_RESET_BELOW_US or x > m + OFFSET_RESET_ABOVE_US:
                self._offs.clear()
                self.stats.offset_reset += 1
        self._offs.append(x)
        if len(self._offs) > OFFSET_WINDOW:
            self._offs.popleft()
        self._reps.append(_Rep(self.boot, rep.seg, rep.n, self._ts64, ts_us + min(self._offs)))
        while len(self._reps) > MAX_REPORTS:
            self._reps.popleft()
            self.stats.trimmed += 1

    def _ts_to_us(self, ts64: int) -> int:
        """ESP8266の FreqWindower::tsToUs() と同じ丸め"""
        return (ts64 // self.tick_hz) * US + (ts64 % self.tick_hz) * US // self.tick_hz

    # ------------------------------------------------------------ 出力

    def freq_x10000(self, a: _Rep, b: _Rep) -> Optional[int]:
        """aからbまでの周波数。同じ起動・同じ区間で、周期が進んでいなければNone"""
        if a.boot != b.boot or a.seg != b.seg or b.n <= a.n or b.ts64 <= a.ts64:
            return None
        dn = b.n - a.n
        dts = b.ts64 - a.ts64
        return (dn * self.tick_hz * 10000 + dts // 2) // dts

    def _line(self, bi: int, fit: Optional[Tuple[int, int, int]]) -> Tuple[int, int]:
        """区切りの報告 self._reps[bi] のまわりの (n, ts) の直線を、b からの相対で返す:
        (b.n での ts − b.ts、1周期あたりの ts の増え方。どちらも ×FIT_SCALE の整数)。fit は _fit_sums() の結果。
        当てはめを使えないとき(残差が大きい・k=0)は、b を通り、前後 k 件(k=0 なら前後1件)の報告の間隔から
        求めた1周期の長さの中央値を傾きにする(ずれた報告が1件なら中央値は崩れない)"""
        if fit is not None:
            den, num_c, num_s = fit
            return _rdiv(num_c * FIT_SCALE, den), _rdiv(num_s * FIT_SCALE, den)
        kk = max(self.boundary_fit_k, 1)
        seq = [self._reps[i] for i in range(bi - kk, bi + kk + 1)]
        pers = sorted((y.ts64 - x.ts64) * FIT_SCALE // (y.n - x.n) for x, y in zip(seq, seq[1:]))
        return 0, pers[len(pers) // 2]

    def _fit_sums(self, bi: int) -> Optional[Tuple[int, int, int]]:
        """前後 k 件の最小二乗の (den, num_c, num_s)。残差が FIT_RESID_MAX_TICKS を超えたら None"""
        b = self._reps[bi]
        k = self.boundary_fit_k
        cnt = 2 * k + 1
        xs = []
        ys = []
        for i in range(bi - k, bi + k + 1):
            r = self._reps[i]
            xs.append(r.n - b.n)
            ys.append(r.ts64 - b.ts64)
        sx = sum(xs)
        sy = sum(ys)
        sxx = sum(x * x for x in xs)
        sxy = sum(x * y for x, y in zip(xs, ys))
        den = cnt * sxx - sx * sx
        num_c = sy * sxx - sx * sxy
        num_s = cnt * sxy - sx * sy
        lim = FIT_RESID_MAX_TICKS * den
        for x, y in zip(xs, ys):
            if abs(y * den - num_c - num_s * x) > lim:
                self.stats.fit_fallback += 1
                return None
        return den, num_c, num_s

    def boundary_at(self, bi: int, fit: Optional[Tuple[int, int, int]], sec: int, off_us: int) -> Tuple[int, int]:
        """区切りの報告 self._reps[bi] のまわりの直線の上で、実時刻 sec の位置:
        (周期数×CYC_SCALE、ts×FIT_SCALE)。前後の報告が同じ区間にある前提で呼ぶ"""
        b = self._reps[bi]
        c_f, s_f = self._line(bi, fit)
        y = _rdiv((sec * US - (b.est_us + off_us)) * self.tick_hz * FIT_SCALE, US)  # b.ts からの ts×FIT_SCALE
        x = _rdiv((y - c_f) * CYC_SCALE, s_f)
        return b.n * CYC_SCALE + x, b.ts64 * FIT_SCALE + y

    def freq_x10000_interp(self, a: _Rep, a_pos: int, a_ts: int, b: _Rep, b_pos: int, b_ts: int) -> Optional[int]:
        """補間した区切り(周期数×CYC_SCALE、ts×FIT_SCALE)から求めた、aからbまでの周波数"""
        if a.boot != b.boot or a.seg != b.seg or b.n <= a.n or b_pos <= a_pos or b_ts <= a_ts:
            return None
        dts_f = b_ts - a_ts
        # 窓の長さが1秒から外れていたら使わない(呼び出し側が以前の方式に戻す)。前の区切りから今の区切りまでに
        # 時刻の対応づけが飛ぶと(CH32V003の再起動、時刻の出どころの切り替え)、2つの区切りが別々の対応づけで
        # 決まり、窓がごく短く・長くなる。短い窓では2本の直線のわずかな食い違いが大きく効く(UartTapの記録で、
        # 時計の飛んだ秒が2.17Hz外れた。2026-12-19)
        if abs(dts_f * US - self.tick_hz * FIT_SCALE * US) > WINDOW_LEN_DEV_MAX_US * self.tick_hz * FIT_SCALE:
            return None
        dpos = b_pos - a_pos
        dts = dts_f * (CYC_SCALE // FIT_SCALE)
        return (dpos * self.tick_hz * 10000 + dts // 2) // dts

    def freq_x10000_fit(self, a: _Rep, a_fit: int, b: _Rep, b_fit: int) -> Optional[int]:
        """当てはめた区切りの時刻(ts×FIT_SCALE)から求めた、aからbまでの周波数"""
        if self.boundary_fit_k == 0:
            return self.freq_x10000(a, b)
        if a.boot != b.boot or a.seg != b.seg or b.n <= a.n or b_fit <= a_fit:
            return None
        dn = b.n - a.n
        dts = b_fit - a_fit
        return (dn * self.tick_hz * 10000 * FIT_SCALE + dts // 2) // dts

    def _seg_around(self, bi: int) -> Tuple[bool, bool, bool]:
        """(前に同じ区間の報告が k+1 件あるか、後ろの k+1 件がもう届いたか、後ろの k+1 件が同じ区間か)。
        区間の最初と最後の報告は抜き差しで時刻がずれやすいので、区切りにも当てはめにも使わない。当てはめに使う
        前後 k 件の外側にもう1件ずつ同じ区間の報告を求めるのはそのため(k=0 なら区切りの報告の前後1件ずつ)。
        2026-11の60Hzの抜き差しの記録で、区間の最初の報告(2.5msずれていた)を当てはめに入れた秒が0.03Hz外れた"""
        k = self.boundary_fit_k + 1
        before = bi - k >= 0 and all(self._same_seg(self._reps[i], self._reps[i + 1]) for i in range(bi - k, bi))
        arrived = bi + k < len(self._reps)
        after = all(self._same_seg(self._reps[i], self._reps[i + 1])
                    for i in range(bi, min(bi + k, len(self._reps) - 1)))
        return before, arrived, after

    @staticmethod
    def _same_seg(x: _Rep, y: _Rep) -> bool:
        """y が x と同じ起動・同じ区間で、x より後の報告か"""
        return x.boot == y.boot and x.seg == y.seg and x.n < y.n

    def _nearest(self, real_sec: int, off: float) -> Optional[int]:
        """推定時刻が real_sec に一番近い報告の、self._reps の中の位置。off は秒(µsに丸めて使う)"""
        off_us = round(off * US)
        best = None
        best_d = BOUNDARY_MAX_US
        for i, r in enumerate(self._reps):
            d = r.est_us + off_us - real_sec * US
            if d > BOUNDARY_MAX_US:
                break
            if abs(d) <= best_d:
                best, best_d = i, abs(d)
        return best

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
        # 時刻はESP8266と同じくµsの整数で比べる
        off = mono_to_real
        off_us = round(off * US)
        now_us = round(real_now * US)
        if self.next_sec is None:
            self.next_sec = -((-(self._reps[0].est_us + off_us - BOUNDARY_MAX_US)) // US)
        if now_us - self.next_sec * US > MAX_CATCHUP_SEC * US:
            self.next_sec = now_us // US - MAX_CATCHUP_SEC
            self._prev_bound = None
        while self._reps:
            n = self.next_sec
            latest = self._reps[-1].est_us + off_us
            timed_out = now_us > n * US + FINALIZE_WAIT_US
            # 秒Nより後の報告が来ていれば、Nに一番近い報告はもう変わらない(報告は時刻順に来る)
            if not (latest > n * US or timed_out):
                break
            bi = self._nearest(n, off)
            b = self._reps[bi] if bi is not None else None
            last_of_seg = False
            head_of_seg = False
            if b is not None:
                before, arrived, after = self._seg_around(bi)
                if after and not arrived:
                    if not timed_out:
                        break  # 区切りの報告の後ろの報告がまだ揃っていない
                    last_of_seg = True
                else:
                    last_of_seg = not after
                head_of_seg = not before
            shifted = False
            # 当てはめない区切り(区間の最後として出さなかった秒)も次の秒の起点に残るので、ts そのものを持たせておく。
            # 後ろの報告が待ちきれずに届かなかっただけで同じ区間が続いていれば、次の秒はこの報告から数える。
            # 0のままにすると、その次の秒が「時刻0から」の長さで計算され、5.6Hzのような値が出た(テストで確認)
            b_fit = b.ts64 * FIT_SCALE if b is not None else 0
            b_pos = b.n * CYC_SCALE if b is not None else 0
            b_its = b_fit  # 補間した区切りの ts×FIT_SCALE(補間しない区切りでは報告の ts)
            if b is None:
                self.stats.no_boundary += 1
            elif last_of_seg:
                self.stats.tail_drop += 1
            elif head_of_seg:
                self.stats.seg_head += 1
                b = None  # 次の秒もこの報告からは数えない
            else:
                # 前後の報告が同じ区間にあることは上の2つで確かめてある
                shifted = self._boundary_shifted(bi)
                if shifted:
                    self.stats.bound_shift += 1
                fit = self._fit_sums(bi) if self.boundary_fit_k > 0 else None
                b_fit = b.ts64 * FIT_SCALE
                if fit is not None:
                    b_fit += _rdiv(fit[1] * FIT_SCALE, fit[0])
                if self.interpolate:
                    b_pos, b_its = self.boundary_at(bi, fit, n, off_us)
                if self._prev_bound is not None:
                    f = None
                    if self.interpolate:
                        f = self.freq_x10000_interp(self._prev_bound, self._prev_bound_pos, self._prev_bound_its,
                                                    b, b_pos, b_its)
                        if f is None:
                            f = self.freq_x10000_fit(self._prev_bound, self._prev_bound_fit, b, b_fit)
                            if f is not None:
                                self.stats.interp_fallback += 1
                    else:
                        f = self.freq_x10000_fit(self._prev_bound, self._prev_bound_fit, b, b_fit)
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
            self._prev_bound_fit = b_fit
            self._prev_bound_pos = b_pos
            self._prev_bound_its = b_its
            self._prev_bound_shifted = shifted
            self.next_sec = n + 1
            # もう区切りに使わない古い報告を捨てる
            while self._reps and self._reps[0].est_us + off_us < (n - 1) * US:
                self._reps.popleft()
        return out

    def pending_reports(self) -> int:
        return len(self._reps)
