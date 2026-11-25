"""freqlink.py のテスト。値はCH32V003(test/test_freqlinkframe)とESP8266(test/test_freqlink_parser)の
テストと同じものを使い、送信側・ESP8266側と解釈が一致することを確かめる。

実行: python -m unittest -v  (このディレクトリで)
"""

import unittest

from freqlink import (Boot, Frame, LinkStats, NoSignalError, PvdLow, TcxoError, decode_line, dispatch,
                      parse_frame)


class ParseFrameTest(unittest.TestCase):
    def test_valid_frames_from_firmware_tests(self):
        cases = [
            ("499876 50 0 18", (499876, 50, 0)),
            ("0 0 0 10", (0, 0, 0)),
            ("600000 100 3 24", (600000, 100, 3)),
            ("123456 65535 7 20", (123456, 65535, 7)),
            ("50000 1 1 15", (50000, 1, 1)),
            ("4294967295 65535 65535 2D", (4294967295, 65535, 65535)),
            ("600120 60 0 13", (600120, 60, 0)),  # README.mdの例
        ]
        for line, expect in cases:
            with self.subTest(line=line):
                self.assertEqual(parse_frame(line), Frame(*expect))

    def test_lowercase_checksum_is_accepted(self):
        self.assertEqual(parse_frame("4294967295 65535 65535 2d"), Frame(4294967295, 65535, 65535))

    def test_invalid_frames(self):
        for line in ["499876 50 0 19", "499876 50 0 00", "499876 50 0", "499876 50 0 ", "4998765008",
                     " 50 0 08", "499876  0 08", "499876 50  08", "0 0 0 0", "0 0 0 000", "0 0 0 GG",
                     "99999999999 50 0 2C", "0 65536 0 13", "0 0 65536 13", "", "499876 50 08"]:
            with self.subTest(line=line):
                self.assertIsNone(parse_frame(line))

    def test_freq_str_has_exactly_four_decimals(self):
        self.assertEqual(Frame(600120, 60, 0).freq_str(), "60.0120")
        self.assertEqual(Frame(499876, 50, 0).freq_str(), "49.9876")
        self.assertEqual(Frame(500000, 50, 0).freq_str(), "50.0000")
        self.assertEqual(Frame(5, 0, 0).freq_str(), "0.0005")


class DiagnosticLineTest(unittest.TestCase):
    def test_tcxo_error(self):
        self.assertEqual(dispatch("ERR tcxo_lock_failed clk=48000000"), TcxoError(48000000))
        self.assertIsNone(dispatch("ERR tcxo_lock_failed clk="))

    def test_no_signal_with_and_without_diag(self):
        d = dispatch("ERR no_zerocross_signal sc=120 th=114 oc=5000 lco=4880 hp=1")
        self.assertEqual(d, NoSignalError({"sc": 120, "th": 114, "oc": 5000, "lco": 4880, "hp": 1}))
        self.assertEqual(dispatch("ERR no_zerocross_signal"), NoSignalError(None))
        # 未知のキーは読み飛ばす
        d = dispatch("ERR no_zerocross_signal sc=1 th=2 oc=3 lco=4 hp=0 xyz=9")
        self.assertEqual(d.diag["lco"], 4)
        self.assertIsNone(dispatch("ERR no_zerocross_signalXYZ"))

    def test_boot(self):
        self.assertEqual(dispatch("BOOT clk=12000000 icf=15 target=0 gate=1000 rst=por"),
                         Boot(12000000, 15, 0, "por"))
        self.assertEqual(dispatch("BOOT clk=12000000 icf=15 target=50"), Boot(12000000, 15, 50, ""))
        self.assertEqual(dispatch("BOOT clk=12000000 icf=15 target=0 rst=por+pin"), Boot(12000000, 15, 0, "por+pin"))

    def test_pvd(self):
        self.assertEqual(dispatch("PVD low cnt=777 now=0"), PvdLow(777, 0))
        self.assertEqual(dispatch("PVD low cnt=3"), PvdLow(3, 0))
        self.assertIsNone(dispatch("PVD low now=1"))
        self.assertIsNone(dispatch("PVD low cnt=1 now=2"))


class DecodeLineTest(unittest.TestCase):
    def test_crlf_is_stripped(self):
        r = decode_line(b"600120 60 0 13\r")
        self.assertEqual(r.parsed, Frame(600120, 60, 0))
        self.assertFalse(r.rejected)

    def test_garbage_before_boot_is_resynced(self):
        # CH32V003の電源が落ちて立ち上がる間のゴミの直後にBOOT行が続いた場合(ESP8266で実測した形)
        r = decode_line(b"\x00\xff\x00BOOT clk=12000000 icf=15 target=0 gate=1000 rst=por\r")
        self.assertTrue(r.rejected)
        self.assertEqual(r.parsed, Boot(12000000, 15, 0, "por"))

    def test_garbage_before_frame_is_resynced(self):
        r = decode_line(b"\xfe600120 60 0 13")
        self.assertEqual(r.parsed, Frame(600120, 60, 0))
        self.assertTrue(r.rejected)

    def test_broken_frame_is_rejected(self):
        r = decode_line(b"600120 60 0 14")
        self.assertIsNone(r.parsed)
        self.assertTrue(r.rejected)


class LinkStatsTest(unittest.TestCase):
    def test_counters_and_pvd_accumulation(self):
        st = LinkStats()
        for raw in [b"600120 60 2 11", b"PVD low cnt=10 now=0", b"PVD low cnt=12 now=0",
                    b"BOOT clk=12000000 icf=15 target=0 rst=por", b"PVD low cnt=3 now=0",
                    b"PVD low cnt=1 now=0", b"garbage", b"ERR no_zerocross_signal", b"ERR tcxo_lock_failed clk=48000000"]:
            st.account(decode_line(raw))
        self.assertEqual(st.frames, 1)
        self.assertEqual(st.rejected_total, 2)
        # 最初のPVD行は1回、次は+2、BOOT後は0から数え直して+3、cntが減った(BOOT取りこぼし)ので+1
        self.assertEqual(st.pvd_total, 1 + 2 + 3 + 1)
        self.assertEqual((st.boots, st.boot_clk, st.boot_rst), (1, 12000000, "por"))
        self.assertEqual(st.line_errors, 1)
        self.assertEqual((st.no_signal_errors, st.tcxo_errors), (1, 1))



def _with_chk(body: str) -> bytes:
    """body(末尾の空白込み)にチェックサムを付けた行"""
    from freqlink import checksum
    return (body + "%02X" % checksum(body)).encode()


class ReportStatusTest(unittest.TestCase):
    def test_report(self):
        from freqlink import Report
        r = decode_line(_with_chk("R 3 120 4294967295 "))
        self.assertEqual(r.parsed, Report(3, 120, 4294967295))
        self.assertFalse(r.rejected)

    def test_report_bad_checksum_or_fields(self):
        good = _with_chk("R 3 120 99 ")
        bad = good[:-1] + (b"0" if good[-1:] != b"0" else b"1")
        self.assertIsNone(decode_line(bad).parsed)
        self.assertIsNone(decode_line(_with_chk("R 3 120 ")).parsed)      # 欄が足りない
        self.assertIsNone(decode_line(_with_chk("R 3 x 99 ")).parsed)     # 数字でない
        self.assertIsNone(decode_line(_with_chk("R 3 1 4294967296 ")).parsed)  # uint32を超える

    def test_status(self):
        from freqlink import Status
        r = decode_line(_with_chk("S rej=5 pvd=2 nosig=0 "))
        self.assertEqual(r.parsed, Status(5, 2, 0, None))
        r = decode_line(_with_chk("S rej=5 pvd=2 nosig=1 sc=120 th=114 oc=999 lco=879 hp=1 future=7 "))
        self.assertEqual(r.parsed.nosig, 1)
        self.assertEqual(r.parsed.diag, {"sc": 120, "th": 114, "oc": 999, "lco": 879, "hp": 1})
        self.assertIsNone(decode_line(b"S rej=5 pvd=2 nosig=0 00").parsed)  # チェックサム不一致

    def test_resync_to_report(self):
        from freqlink import Report
        r = decode_line(b"\xff\x00garb" + _with_chk("R 1 6 1000 "))
        self.assertEqual(r.parsed, Report(1, 6, 1000))
        self.assertTrue(r.rejected)

    def test_boot_tick_rep(self):
        r = decode_line(b"BOOT clk=12000000 icf=15 target=0 gate=1000 rst=por tick=1500000 rep=6")
        self.assertEqual((r.parsed.tick, r.parsed.rep, r.parsed.rst), (1500000, 6, "por"))

    def test_status_accumulation(self):
        st = LinkStats()
        for raw in [_with_chk("S rej=100 pvd=3 nosig=0 "), _with_chk("S rej=104 pvd=3 nosig=0 "),
                    _with_chk("S rej=110 pvd=5 nosig=1 "), b"BOOT clk=12000000 icf=15 target=0 rst=por",
                    _with_chk("S rej=2 pvd=1 nosig=0 "), _with_chk("S rej=1 pvd=0 nosig=0 "),
                    _with_chk("R 1 0 5 ")]:
            st.account(decode_line(raw))
        # 最初のS行は基準だけ。+4、+6(pvd+2)、BOOT後は0から(+2, pvd+1)、減った(取りこぼした再起動)ので+1
        self.assertEqual(st.rejected_total, 4 + 6 + 2 + 1)
        self.assertEqual(st.pvd_total, 2 + 1 + 0)
        self.assertEqual(st.no_signal_errors, 1)
        self.assertEqual(st.reports, 1)


if __name__ == "__main__":
    unittest.main()
