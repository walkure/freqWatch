"""slotter.py のテスト。到着パターンはESP8266の pushNewFrames() を修正したときのシミュレーション
(../../ESP8266/DEVLOG.md §2)と同じもの。

各フレームには「届いた秒」を値として持たせ、割り当てたtとの差(遅れ)を見る。
"""

import unittest

from slotter import PENDING_STUCK_SEC, FrameSlotter


def run(per_tick, start=1000):
    """per_tick[i] = 秒 start+i の間に届いたフレーム数。(t, 届いた秒)のリストとslotterを返す"""
    s = FrameSlotter()
    out = []
    for i, n in enumerate(per_tick):
        now = start + i
        out += s.push(now, [now] * n)
    return out, s


class SlotterTest(unittest.TestCase):
    def check_common(self, out):
        ts = [t for t, _ in out]
        self.assertEqual(len(ts), len(set(ts)), "tが重複した")
        self.assertEqual(ts, sorted(ts), "tが逆行した")

    def test_steady_one_per_second(self):
        out, s = run([1] * 300)
        self.check_common(out)
        self.assertTrue(all(t == arr for t, arr in out))
        self.assertEqual(s.stats.pending_used, 0)

    def test_zero_then_two_is_backfilled(self):
        p = [1] * 300
        p[100], p[101] = 0, 2
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(len(out), 300)
        self.assertEqual(s.stats.backfilled, 1)
        self.assertEqual(s.stats.stuck_dropped, 0)

    def test_two_then_zero_uses_pending_and_recovers(self):
        p = [1] * 300
        p[100], p[103] = 2, 0
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(len(out), 300)
        self.assertEqual(out[-1][0] - out[-1][1], 0, "最後は遅れ0に戻る")
        self.assertEqual(s.stats.stuck_dropped, 0)

    def test_two_then_zero_after_50s_is_not_dropped(self):
        p = [1] * 300
        p[100], p[150] = 2, 0
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(len(out), 300)
        self.assertEqual(s.stats.stuck_dropped, 0)

    def test_stuck_lag_is_fixed_by_dropping(self):
        # 今朝の現象: 0件の秒の後、2件の秒がずれて来て保留が1件残り、以後は位相が安定して1秒遅れ続ける
        p = [1] * 300
        p[10:14] = [0, 1, 1, 2]
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(s.stats.stuck_dropped, 1)
        self.assertEqual(s.pending_count, 0)
        self.assertEqual(out[-1][0] - out[-1][1], 0)
        lagged = [t for t, arr in out if t != arr]
        self.assertLessEqual(len(lagged), PENDING_STUCK_SEC + 2)

    def test_lag_of_two_is_fixed_in_two_steps(self):
        p = [1] * 400
        p[100:106] = [0, 1, 0, 1, 2, 2]
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(s.stats.stuck_dropped, 2)
        self.assertEqual(out[-1][0] - out[-1][1], 0)

    def test_stall_burst_backfills_previous_seconds(self):
        # ホストが3秒止まり、その間の3件が次の秒にまとめて届いた
        p = [1] * 100
        p[50:54] = [0, 0, 0, 4]
        out, s = run(p)
        self.check_common(out)
        self.assertEqual(len(out), 100)
        self.assertEqual([t for t, _ in out][49:54], [1049, 1050, 1051, 1052, 1053])

    def test_clock_step_back_holds_frames(self):
        s = FrameSlotter()
        s.push(1000, ["a"])
        out = s.push(999, ["b"])  # 時刻が戻った: この秒は使用済み
        self.assertEqual(out, [])
        self.assertEqual(s.pending_count, 1)
        out = s.push(1001, ["c"])
        self.assertEqual(out, [(1001, "b")])


if __name__ == "__main__":
    unittest.main()
