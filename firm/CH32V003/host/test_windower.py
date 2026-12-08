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
        # 区切りの報告が最後に届いた報告なら、次の報告が来るまで(または待ち時間切れまで)その秒は決めない
        reps = make_reports(dur=10)
        w = SecondWindower()
        upto = max(i for i, (_, _, t) in enumerate(reps) if t < 105.01)
        for arr, r, _ in reps[:upto + 1]:
            w.add(r, arr)
        got = dict(w.emit(0.0, 105.05))
        self.assertNotIn(105, got)
        arr, r, _ = reps[upto + 1]
        w.add(r, arr)
        got = dict(w.emit(0.0, 105.15))
        self.assertEqual(got.get(105), 600000)


if __name__ == "__main__":
    unittest.main()
