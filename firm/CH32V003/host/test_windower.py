"""windower.py のテスト。CH32V003の報告を作り、ホストの1秒ごとの出力を確かめる。

    python -m unittest test_windower
"""

import math
import random
import unittest

from freqlink import Report
from windower import SecondWindower

TICK = 1_500_000


def make_reports(freq=60.0, t0=100.3, dur=30.0, every=6, ts0=123456, gaps=(), lat=0.004, jitter=0.002, seed=1,
                 seg_on_gap=True, chirp=0.0):
    """真の時刻tで来るエッジから、6周期ごとの報告(到着時刻, Report)を作る。gaps中はエッジ無し。
    chirp(Hz/秒)を与えると、周波数が freq から一定の速さで変わっていく"""
    rnd = random.Random(seed)
    out = []
    seg, n = 1, 0
    t = t0
    k = 0
    prev_t = None
    while t < t0 + dur:
        in_gap = any(a <= t < b for a, b in gaps)
        if not in_gap:
            if prev_t is not None and t - prev_t > 0.030:
                seg += 1 if seg_on_gap else 0
                n = 0
            elif prev_t is not None:
                n += 1
            prev_t = t
            if n % every == 0:
                ts = (ts0 + round((t - t0) * TICK)) & 0xFFFFFFFF
                out.append((t + lat + rnd.uniform(0, jitter), Report(seg, n, ts), t))
        k += 1
        if chirp:
            t += 1.0 / (freq + chirp * (t - t0))
        else:
            t = t0 + k / freq
    return out


def run(w, reps, end, stall=None):
    """到着順に add() し、実時刻の秒が変わるたびに emit() する(ホストの時計=真の時刻)"""
    out = []
    i = 0
    sec = math.floor(reps[0][0]) + 1
    while sec <= end:
        now = sec + 0.02
        if stall and stall[0] <= now < stall[1]:
            sec += 1
            continue  # 処理が止まっている
        while i < len(reps) and reps[i][0] <= now and not (stall and stall[0] <= reps[i][0] < stall[1] and now < stall[1]):
            w.add(reps[i][1], max(reps[i][0], stall[1]) if stall and stall[0] <= reps[i][0] < stall[1] else reps[i][0])
            i += 1
        out += w.emit(0.0, now)
        sec += 1
    return out


class WindowerTest(unittest.TestCase):
    def test_every_second_once(self):
        reps = make_reps = make_reports(freq=59.987, dur=40)
        out = run(SecondWindower(), reps, 140)
        ts = [t for t, _ in out]
        self.assertEqual(ts, list(range(ts[0], ts[-1] + 1)))  # 欠け・重複なし
        self.assertLessEqual(ts[0], 102)
        self.assertGreaterEqual(ts[-1], 138)
        for _, f in out:
            self.assertAlmostEqual(f, 599870, delta=2)

    def test_integer_rounding(self):
        w = SecondWindower()
        w.add(Report(1, 0, 0), 0.0)
        w.add(Report(1, 60, 1_500_000), 1.0)
        a, b = list(w._reps)
        self.assertEqual(w.freq_x10000(a, b), 600000)
        w2 = SecondWindower()
        w2.add(Report(1, 0, 0), 0.0)
        w2.add(Report(1, 59, 1_500_001), 1.0)  # 59*1.5e6*1e4/1500001 = 589999.6... -> 590000
        a, b = list(w2._reps)
        self.assertEqual(w2.freq_x10000(a, b), 590000)

    def test_ts_wrap(self):
        reps = make_reports(ts0=0xFFFFFFFF - 5 * TICK, dur=20)
        out = run(SecondWindower(), reps, 120)
        ts = [t for t, _ in out]
        self.assertEqual(ts, list(range(ts[0], ts[-1] + 1)))
        for _, f in out:
            self.assertAlmostEqual(f, 600000, delta=2)

    def test_signal_gap_skips_seconds_without_bad_values(self):
        reps = make_reports(dur=30, gaps=[(110.5, 113.2)])
        out = run(SecondWindower(), reps, 130)
        for _, f in out:
            self.assertAlmostEqual(f, 600000, delta=2)
        ts = set(t for t, _ in out)
        self.assertNotIn(112, ts)
        self.assertNotIn(113, ts)
        self.assertIn(110, ts)
        self.assertIn(116, ts)

    def test_short_gap_changes_seg_and_no_value_across(self):
        # 2パルス欠け(33ms超)で区間が変わる。またいだ秒は出さず、値は正しいまま
        reps = make_reports(dur=20, gaps=[(110.40, 110.43)])
        w = SecondWindower()
        out = run(w, reps, 120)
        for _, f in out:
            self.assertAlmostEqual(f, 600000, delta=2)
        self.assertEqual(w.stats.seg_break, 1)

    def test_host_stall_keeps_boundaries(self):
        # ホストの処理が2.5秒止まって報告がまとめて届いても、区切りは推定時刻で決まるので欠けない
        reps = make_reports(dur=30)
        out = run(SecondWindower(), reps, 130, stall=(110.5, 113.0))
        ts = [t for t, _ in out]
        self.assertEqual(ts, list(range(ts[0], ts[-1] + 1)))
        for _, f in out:
            self.assertAlmostEqual(f, 600000, delta=2)

    def test_presync_then_emit(self):
        # 同期前は add() だけ。後から emit() すると溜めた分も1秒ずつ出る
        reps = make_reports(dur=20)
        w = SecondWindower()
        for arr, r, _ in reps:
            w.add(r, arr)
        out = w.emit(0.0, 125.0)
        ts = [t for t, _ in out]
        self.assertEqual(ts, list(range(ts[0], ts[-1] + 1)))
        self.assertLessEqual(ts[0], 102)
        self.assertGreaterEqual(ts[-1], 119)

    def test_reboot_without_boot_line(self):
        a = make_reports(dur=10, t0=100.3)
        b = make_reports(dur=10, t0=111.0, ts0=777)  # 再起動でseg=1、tsも別の値から
        w = SecondWindower()
        out = run(w, a + b, 125)
        for _, f in out:
            self.assertAlmostEqual(f, 600000, delta=2)
        ts = [t for t, _ in out]
        self.assertEqual(len(ts), len(set(ts)))
        self.assertIn(120, ts)  # 再起動後の報告(111〜121秒)からも値が出る

    def test_window_aligned_to_second(self):
        # 区切りの報告のエッジ(真の時刻)が秒の変わり目から0.06秒以内(報告間隔0.1秒の半分+遅れ)
        reps = make_reports(dur=20)
        truth = {(r.seg, r.n): t for _, r, t in reps}
        w = SecondWindower()
        for arr, r, _ in reps:
            w.add(r, arr)
        off = 0.0
        for sec in range(102, 118):
            b = w._reps[w._nearest(sec, off)]
            self.assertLess(abs(truth[(b.seg, b.n)] - sec), 0.06)

    def _chirp_errors(self, interpolate, freq=60.0, chirp=0.05, every=6):
        """周波数が一定の速さで変わるとき、出した値と真の窓 [N−1, N](推定時刻で。遅れ lat の分だけ真の時刻より後)の
        平均周波数との差(×10000)を秒ごとに返す"""
        lat = 0.004
        t0 = 100.3
        reps = make_reports(freq=freq, t0=t0, dur=40, every=every, lat=lat, jitter=0.0, chirp=chirp)
        w = SecondWindower(interpolate=interpolate)
        out = run(w, reps, 140)
        self.assertGreater(len(out), 30)
        errs = {}
        for sec, fx in out:
            mid = sec - 0.5 - lat  # 真の時刻での窓の中央
            # make_reports は各周期の長さをその周期の始まりの周波数で決めるので、周波数は半周期遅れた時刻の値になる
            errs[sec] = fx - (freq + chirp * (mid - 0.5 / freq - t0)) * 10000
        return errs

    def test_interpolated_window_is_exactly_one_second(self):
        # 区切りを実時刻 N へ補間すれば、周波数が変わっていても窓は [N−1, N] の平均になる。
        # 補間しないと、区切りの報告(約0.1秒ごと)の位置で窓が最大±0.05秒ずれ、0.05Hz/秒なら最大約25(0.0025Hz)外れる
        errs = self._chirp_errors(True)
        for sec, e in errs.items():
            self.assertLessEqual(abs(e), 1.5, sec)  # 四捨五入の0.5と、真値の近似の分
        old = self._chirp_errors(False)
        self.assertGreater(max(abs(e) for e in old.values()), 10)

    def test_interpolated_window_50hz(self):
        # 50Hzでは報告が約0.12秒ごと。補間しないと窓は最大±0.06秒ずれる
        errs = self._chirp_errors(True, freq=50.0)
        for sec, e in errs.items():
            self.assertLessEqual(abs(e), 1.5, sec)  # 四捨五入の0.5と、真値の近似の分
        old = self._chirp_errors(False, freq=50.0)
        self.assertGreater(max(abs(e) for e in old.values()), 10)

    def test_interpolated_window_near_60hz_has_no_lasting_offset(self):
        # 60.000Hzちょうどでは、報告が秒に対していつも同じ位置に来るので、補間しないと窓のずれが同じ向きに続く。
        # 補間すれば、どの秒も真の窓の平均と合う
        errs = self._chirp_errors(True, freq=60.0, chirp=0.002)
        self.assertLess(max(abs(e) for e in errs.values()), 1.0)

    def test_interpolation_with_fit_fallback(self):
        # 区切りの報告の前後に大きくずれた報告が1件あって当てはめをやめても、中央値の傾きで補間して値は正しい
        reps = make_reports(dur=20, jitter=0.0)
        k = next(i for i, (arr, r, t) in enumerate(reps) if abs(t - 110.0) < 0.06)
        arr, r, t = reps[k + 1]
        reps[k + 1] = (arr, Report(r.seg, r.n, (r.ts + 1500) & 0xFFFFFFFF), t)  # 1ms遅い
        w = SecondWindower()
        out = dict(run(w, reps, 125))
        self.assertGreater(w.stats.fit_fallback, 0)
        for sec in (109, 112, 113):
            self.assertAlmostEqual(out[sec], 600000, delta=1)

    def test_mapping_jump_falls_back_to_report_boundaries(self):
        # 実時刻との対応(mono_to_real)が途中で0.3秒飛んだ秒は、補間した窓が1秒から外れるので、
        # 以前の方式(区切りの報告の位置)の値を出す。おかしな値は出さず、秒も欠けない
        reps = make_reports(dur=30, jitter=0.0)
        w = SecondWindower()
        out = []
        i = 0
        for sec in range(101, 131):
            now = sec + 0.02
            while i < len(reps) and reps[i][0] <= now:
                w.add(reps[i][1], reps[i][0])
                i += 1
            off = 0.3 if sec >= 115 else 0.0
            out += w.emit(off, now + off)
        self.assertEqual(w.stats.interp_fallback, 1)
        ts = [t for t, _ in out]
        self.assertEqual(ts, list(range(ts[0], ts[-1] + 1)))
        for _, fx in out:
            self.assertAlmostEqual(fx, 600000, delta=1)

    def test_last_report_before_gap_is_not_used(self):
        # ACを抜く瞬間の最後のパルスは時刻がずれる。その報告を区切りにした秒は出さない
        reps = make_reports(dur=20, gaps=[(110.01, 114.0)])
        last = max(i for i, (_, _, t) in enumerate(reps) if t < 110.01)
        arr, r, t = reps[last]
        self.assertLess(abs(t - 110.0), 0.05)  # 秒110の区切りになる報告
        reps[last] = (arr, Report(r.seg, r.n, (r.ts + 200) & 0xFFFFFFFF), t)  # 約130µs遅れたエッジ
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertNotIn(110, out)
        self.assertEqual(w.stats.tail_drop, 1)
        for sec, fx in out.items():
            self.assertEqual(fx, 600000, sec)
        self.assertIn(109, out)
        self.assertIn(116, out)

    def test_shifted_edge_is_not_used_as_boundary(self):
        # 区間の途中で1つの報告のパルスが4ms遅れた(抜き差しで実測した形)。それを区切りにする秒と次の秒は出さず、
        # 出した秒の値はずれない
        reps = make_reports(dur=20)
        k = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
        arr, r, t = reps[k]
        reps[k] = (arr, Report(r.seg, r.n, (r.ts + 6000) & 0xFFFFFFFF), t)
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertNotIn(110, out)
        self.assertNotIn(111, out)
        self.assertEqual(w.stats.bad_edge, 2)
        for sec, fx in out.items():
            self.assertEqual(fx, 600000, sec)
        self.assertIn(109, out)
        self.assertIn(112, out)

    def test_run_of_shifted_reports_is_not_used(self):
        # ずれた報告が3つ続いた(50Hz地域で実測した形: 余計なパルスを有効エッジにして約9.4ms早い)。
        # 区切りの前後もずれているので、前後と比べるだけでは見逃す。区切りから区切りまでの長さで捨てる
        reps = make_reports(dur=20)
        k = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
        for j in (k - 1, k, k + 1):
            arr, r, t = reps[j]
            reps[j] = (arr, Report(r.seg, r.n, (r.ts - 14100) & 0xFFFFFFFF), t)
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertNotIn(110, out)
        self.assertNotIn(111, out)
        for sec, fx in out.items():
            self.assertEqual(fx, 600000, sec)
        self.assertIn(109, out)
        self.assertIn(112, out)

    def test_extra_cycle_between_boundaries_is_not_used(self):
        # 区切りと区切りの間で余計なパルスを1周期として数えた(50Hz地域で実測、+1Hz相当)。
        # 区切りの報告自体はずれていないので、前後と比べるだけでは見逃す
        reps = [(a, Report(r.seg, r.n + 1 if t > 109.5 else r.n, r.ts), t) for a, r, t in make_reports(dur=20)]
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertNotIn(110, out)
        self.assertEqual(w.stats.bad_edge, 1)
        for sec, fx in out.items():
            self.assertEqual(fx, 600000, sec)
        self.assertIn(109, out)
        self.assertIn(111, out)

    def test_small_jitter_is_accepted(self):
        # ふだんの揺らぎ(数十tick)では区切りを捨てない
        rnd = random.Random(3)
        reps = [(a, Report(r.seg, r.n, (r.ts + rnd.randint(-30, 30)) & 0xFFFFFFFF), t)
                for a, r, t in make_reports(dur=20)]
        w = SecondWindower()
        out = run(w, reps, end=121)
        self.assertEqual(w.stats.bad_edge, 0)
        for sec, fx in out:
            self.assertLess(abs(fx - 600000), 30, sec)  # 両端±30tick = 最大約0.0024Hz

    def test_50hz_site_level_jitter_is_accepted(self):
        # 50Hz地域の明け方に実測した大きさの揺れ(1つの報告が±400tick、前後差で約800tick)でも区切りを捨てない
        reps = make_reports(dur=20)
        k = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
        arr, r, t = reps[k]
        reps[k] = (arr, Report(r.seg, r.n, (r.ts + 400) & 0xFFFFFFFF), t)
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertEqual(w.stats.bad_edge, 0)
        self.assertIn(110, out)
        self.assertIn(111, out)

    def _shift_report_near(self, reps, sec, ticks):
        k = min(range(len(reps)), key=lambda i: abs(reps[i][2] - sec))
        arr, r, t = reps[k]
        reps[k] = (arr, Report(r.seg, r.n, (r.ts + ticks) & 0xFFFFFFFF), t)

    def test_shifted_boundary_is_counted_but_emitted_by_default(self):
        # 区切りの報告が60tick(40µs)ずれた。wEdge(1000tick)では捨てないが、前後比較(wBnd)で数える。
        # 既定(数えるだけ)では値は出す
        reps = make_reports(dur=20)
        self._shift_report_near(reps, 110.0, 60)
        w = SecondWindower()
        out = dict(run(w, reps, end=121))
        self.assertEqual(w.stats.bad_edge, 0)
        self.assertEqual(w.stats.bound_shift, 1)
        self.assertEqual(w.stats.bound_shift_sec, 2)  # その報告を端に持つ110秒と111秒
        self.assertIn(110, out)
        self.assertIn(111, out)
        self.assertNotEqual(out[110], 600000)  # 60tick分ずれた値になっている

    def test_shifted_boundary_is_dropped_when_enabled(self):
        for freq, every in ((60.0, 6), (50.0, 5)):
            reps = make_reports(freq=freq, every=every, dur=20)
            self._shift_report_near(reps, 110.0, 60)
            w = SecondWindower(drop_shifted_boundary=True)
            out = dict(run(w, reps, end=121))
            self.assertNotIn(110, out, freq)
            self.assertNotIn(111, out, freq)
            self.assertIn(109, out, freq)
            self.assertIn(112, out, freq)
            self.assertEqual(w.stats.bound_shift_sec, 2, freq)
            for sec, fx in out.items():
                self.assertEqual(fx, round(freq * 10000), (freq, sec))

    def test_shift_off_boundary_is_not_counted(self):
        # 区切りでない報告(秒の変わり目から約0.5秒)のずれは、1秒の値に効かないので数えない
        reps = make_reports(dur=20)
        self._shift_report_near(reps, 110.5, 60)
        w = SecondWindower(drop_shifted_boundary=True)
        out = run(w, reps, end=121)
        self.assertEqual(w.stats.bound_shift, 0)
        for sec, fx in out:
            self.assertEqual(fx, 600000, sec)

    def test_quantized_capture_jitter_is_not_counted(self):
        # キャプチャの時刻は4tick刻み。さらに±8tickの揺れがあっても(実測の99.99%は30tick以下)数えない
        rnd = random.Random(5)
        reps = [(a, Report(r.seg, r.n, ((r.ts // 4) * 4 + rnd.randint(-2, 2) * 4) & 0xFFFFFFFF), t)
                for a, r, t in make_reports(dur=60)]
        w = SecondWindower(drop_shifted_boundary=True)
        out = run(w, reps, end=161)
        self.assertEqual(w.stats.bound_shift, 0)
        self.assertGreaterEqual(len(out), 57)

    def test_frequency_change_is_not_counted(self):
        # 周波数が変わっていても、0.1秒の間の変化は小さいので数えない。0.1Hz/秒(系統ではまず無い速さ。
        # 1秒全体を見るwEdgeは捨て始める)でも数えず、0.02Hz/秒なら欠けずに出る
        for chirp in (0.1, -0.1, 0.02, -0.02):
            reps = make_reports(dur=30, chirp=chirp)
            w = SecondWindower(drop_shifted_boundary=True)
            out = run(w, reps, end=131)
            self.assertEqual(w.stats.bound_shift, 0, chirp)
            if abs(chirp) < 0.05:
                self.assertEqual(w.stats.bad_edge, 0, chirp)
                self.assertGreaterEqual(len(out), 27, chirp)

    def test_waits_for_next_report_before_deciding(self):
        # 区切りの報告の後ろに同じ区間の報告が BOUNDARY_FIT_K+1 件(当てはめに使う分と、それが区間の最後で
        # ないことを確かめる1件)届くまで、(または待ち時間切れまで)その秒は決めない
        reps = make_reports(dur=10)
        w = SecondWindower()
        k = w.boundary_fit_k + 1
        bnd = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 105.0))
        for arr, r, _ in reps[:bnd + 1]:
            w.add(r, arr)
        for j in range(1, k + 1):
            got = dict(w.emit(0.0, reps[bnd + j - 1][0] + 0.001))
            self.assertNotIn(105, got, j)
            arr, r, _ = reps[bnd + j]
            w.add(r, arr)
        got = dict(w.emit(0.0, reps[bnd + k][0] + 0.001))
        self.assertEqual(got.get(105), 600000)

    def test_k0_waits_for_one_report(self):
        # boundary_fit_k=0(以前の方式)でも、区切りの報告の次の1件は待つ
        reps = make_reports(dur=10)
        w = SecondWindower(boundary_fit_k=0)
        bnd = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 105.0))
        for arr, r, _ in reps[:bnd + 1]:
            w.add(r, arr)
        self.assertNotIn(105, dict(w.emit(0.0, reps[bnd][0] + 0.001)))
        arr, r, _ = reps[bnd + 1]
        w.add(r, arr)
        self.assertEqual(dict(w.emit(0.0, arr + 0.001)).get(105), 600000)

    def test_reports_resuming_after_wait_timeout_give_no_bad_value(self):
        # 区切りの報告の後ろの報告が待ち時間(2秒)を過ぎても渡されず、区間の最後として扱った後に、同じ区間の
        # 報告がまとめて渡される。次の秒はその報告から数えるが、外れた値を出さない
        # (以前は当てはめた時刻が0のまま残り、5.6Hzが出た)
        for k in (0, 2):
            reps = make_reports(freq=60.0, dur=30)
            w = SecondWindower(boundary_fit_k=k)
            out = []
            i = 0
            for sec in range(101, 135):
                now = sec + 0.02
                if not (110.1 <= now < 112.5):  # この間は報告が渡されず、emit()だけ呼ばれる
                    while i < len(reps) and reps[i][0] <= now:
                        w.add(reps[i][1], reps[i][0])
                        i += 1
                out += w.emit(0.0, now)
            self.assertGreater(w.stats.tail_drop, 0, k)
            self.assertGreater(len(out), 20, k)
            for t, f in out:
                self.assertAlmostEqual(f, 600000, delta=3, msg=(k, t))

    def test_fit_thins_out_shifted_boundary(self):
        # 区切りの報告が30tick(20µs、wBndでは数えない大きさ)ずれたとき、当てはめると誤差が約1/5になる
        reps = make_reports(dur=20)
        self._shift_report_near(reps, 110.0, 30)
        e0 = dict(run(SecondWindower(boundary_fit_k=0), reps, end=121))
        e2 = dict(run(SecondWindower(boundary_fit_k=2), reps, end=121))
        d0 = e0[110] - 600000
        d2 = e2[110] - 600000
        self.assertEqual(d0, -12)  # 区切りが遅れて1秒が長くなる。60Hz×30tick÷1.5MHz = 0.0012Hz
        self.assertLessEqual(abs(d2), 3)
        self.assertEqual(e0[111] - 600000, 12)  # 次の秒は逆向き
        self.assertLessEqual(abs(e2[111] - 600000), 3)

    def test_fit_random_edge_jitter_is_reduced(self):
        # どの報告にも独立なずれ(±20tick)があるとき、当てはめで1秒の値の誤差が小さくなる
        rnd = random.Random(7)
        reps = [(a, Report(r.seg, r.n, (r.ts + rnd.randint(-20, 20)) & 0xFFFFFFFF), t)
                for a, r, t in make_reports(dur=120)]
        def rms(k):
            out = run(SecondWindower(boundary_fit_k=k), reps, end=221)
            return math.sqrt(sum((fx - 600000) ** 2 for _, fx in out) / len(out))
        self.assertLess(rms(2), rms(0) * 0.6)

    def test_fit_follows_frequency_change(self):
        # 周波数が一定の速さで変わるとき、当てはめても1秒の値は以前の方式とほぼ同じ(遅れも偏りも出ない)
        for chirp in (0.02, -0.02):
            reps = make_reports(dur=30, chirp=chirp)
            e0 = dict(run(SecondWindower(boundary_fit_k=0), reps, end=131))
            e2 = dict(run(SecondWindower(boundary_fit_k=2), reps, end=131))
            common = set(e0) & set(e2)
            self.assertGreaterEqual(len(common), 25, chirp)
            for sec in common:
                self.assertLessEqual(abs(e2[sec] - e0[sec]), 1, (chirp, sec))

    def test_fit_with_skipped_report(self):
        # 報告が1件抜けて(rovr)n の間隔がそろっていなくても、当てはめた値はずれない
        reps = make_reports(dur=20)
        k = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
        del reps[k + 1]
        out = run(SecondWindower(), reps, end=121)
        self.assertGreaterEqual(len(out), 17)
        for sec, fx in out:
            self.assertEqual(fx, 600000, sec)

    def test_far_shifted_neighbor_is_not_fitted(self):
        # 区切りの隣の報告が、ノイズのパルスで約9.5ms早くなった(2026-11の50Hzの記録で実際にあった)。
        # 当てはめに入れると1秒の値が大きく外れるので、その区切りは当てはめをやめて区切りの報告の ts を使う
        for freq, every in ((50.0, 5), (60.0, 6)):
            for side in (-1, 1, 2):
                reps = make_reports(freq=freq, every=every, dur=20)
                bnd = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
                arr, r, t = reps[bnd + side]
                reps[bnd + side] = (arr, Report(r.seg, r.n, (r.ts - 14250) & 0xFFFFFFFF), t)
                w = SecondWindower()
                out = dict(run(w, reps, end=121))
                self.assertGreaterEqual(w.stats.fit_fallback, 1, (freq, side))
                self.assertIn(110, out, (freq, side))
                self.assertIn(111, out, (freq, side))
                for sec, fx in out.items():
                    self.assertEqual(fx, round(freq * 10000), (freq, side, sec))

    def test_run_of_far_shifted_reports_gives_no_bad_value(self):
        # ずれた報告が区切りを含めて3つ続いても、外れた値は出さない(当てはめをやめ、区切りのずれは wEdge で落とす)
        for start in (-2, -1, 0):
            reps = make_reports(freq=50.0, every=5, dur=20)
            bnd = min(range(len(reps)), key=lambda i: abs(reps[i][2] - 110.0))
            for j in range(bnd + start, bnd + start + 3):
                arr, r, t = reps[j]
                reps[j] = (arr, Report(r.seg, r.n, (r.ts - 14250) & 0xFFFFFFFF), t)
            w = SecondWindower()
            out = dict(run(w, reps, end=121))
            self.assertGreaterEqual(len(out), 16, start)
            for sec, fx in out.items():
                self.assertEqual(fx, 500000, (start, sec))

    def test_shifted_first_and_last_reports_are_not_fitted(self):
        # ACの抜き差しで、区間の最初の報告が数ms、最後の報告が百µs程度ずれる。どちらも当てはめに入れない
        for gap in ((109.79, 111.0), (110.0 + 0.25, 112.0)):
            reps = make_reports(dur=20, gaps=[gap])
            for i in range(1, len(reps)):
                a0, r0, t0 = reps[i - 1]
                a, r, t = reps[i]
                if r.seg != r0.seg:  # i が区間の最初、i-1 が区間の最後
                    reps[i] = (a, Report(r.seg, r.n, (r.ts + 4000) & 0xFFFFFFFF), t)
                    reps[i - 1] = (a0, Report(r0.seg, r0.n, (r0.ts + 200) & 0xFFFFFFFF), t0)
            w = SecondWindower()
            out = dict(run(w, reps, end=121))
            self.assertGreaterEqual(len(out), 14, gap)
            for sec, fx in out.items():
                self.assertEqual(fx, 600000, (gap, sec))

    def test_boundary_near_segment_edges_is_not_used(self):
        # 区切りの報告の前後 k 件が同じ区間に揃わなければ、その報告は区切りに使わない。
        # 以前の方式(k=0)より、区間の端で出さない秒が1つ増える
        def outs(gap):
            reps = make_reports(dur=20, gaps=[gap])
            res = {}
            for k in (0, 2):
                w = SecondWindower(boundary_fit_k=k)
                res[k] = (dict(run(w, reps, end=121)), w.stats)
                for sec, fx in res[k][0].items():
                    self.assertEqual(fx, 600000, (gap, k, sec))
            return res
        # 区間の終わり: 秒110の区切りの報告の後ろに1件しか無い
        r = outs((110.15, 112.0))
        self.assertIn(110, r[0][0])
        self.assertNotIn(110, r[2][0])
        self.assertEqual(r[2][1].tail_drop, 1)
        # 区間の始まり: 秒110の区切りの報告の前に1件しか無い
        r = outs((108.0, 109.85))
        self.assertIn(111, r[0][0])
        self.assertNotIn(111, r[2][0])
        self.assertIn(112, r[2][0])
        self.assertGreater(r[2][1].seg_head, r[0][1].seg_head)

if __name__ == "__main__":
    unittest.main()
