// FreqLinkParser(CH32V003センサーのUARTの行の解析)のユニットテスト。
// 形式: ../../CH32V003/PROTOCOL.md
//
// 実行: pio test -e native
// (ESP8266/Arduino APIに依存しないネイティブ環境でのみビルドされる)
// チェックサムの期待値は、CH32V003側のテスト(../../CH32V003/test/test_freqlinkframe)と
// Python送信(../../CH32V003/host/freqlink.py の checksum())で計算したもの。

#include <string.h>
#include <unity.h>

#include "../../src/FreqLinkParser.h"

void setUp(void) {}
void tearDown(void) {}

// --- freqLinkParseReport ---

void expectReport(const char *line, uint32_t seg, uint32_t n, uint32_t ts) {
  uint32_t s = 0, nn = 0, t = 0;
  TEST_ASSERT_TRUE_MESSAGE(freqLinkParseReport(line, strlen(line), &s, &nn, &t), line);
  TEST_ASSERT_EQUAL_UINT32(seg, s);
  TEST_ASSERT_EQUAL_UINT32(n, nn);
  TEST_ASSERT_EQUAL_UINT32(ts, t);
}

void expectReportFail(const char *line) {
  uint32_t s = 0, nn = 0, t = 0;
  TEST_ASSERT_FALSE_MESSAGE(freqLinkParseReport(line, strlen(line), &s, &nn, &t), line);
}

void test_report_valid_lines_from_firmware_tests(void) {
  expectReport("R 1 0 0 63", 1u, 0u, 0u);
  expectReport("R 3 120 4294967295 5F", 3u, 120u, 4294967295u);
  expectReport("R 4294967295 4294967295 4294967295 5F", 4294967295u, 4294967295u, 4294967295u);
  expectReport("R 1 6 1000 54", 1u, 6u, 1000u);
}

void test_report_accepts_lowercase_checksum(void) {
  expectReport("R 3 120 4294967295 5f", 3u, 120u, 4294967295u);
}

void test_report_rejects_bad_lines(void) {
  expectReportFail("R 1 0 0 64");                 // チェックサム不一致
  expectReportFail("R 3 120 72");                 // 欄が足りない(チェックサムは正しい)
  expectReportFail("R 3 120 99 7 45");            // 欄が多い(チェックサムは正しい)
  expectReportFail("R 1 0 0 6");                  // チェックサムが1桁
  expectReportFail("R 1 0 0 GG");
  expectReportFail("R 1 0 4294967296 63");        // uint32超え
  expectReportFail("S rej=0 pvd=0 rovr=0 nosig=0 09");
  expectReportFail("499876 50 0 18");             // 旧形式のフレーム
  expectReportFail("");
  expectReportFail("R");
}

// --- freqLinkParseStatus ---

void test_status_normal(void) {
  const char *line = "S rej=0 pvd=0 rovr=0 nosig=0 09";
  FreqLinkStatusLine st;
  TEST_ASSERT_TRUE(freqLinkParseStatus(line, strlen(line), &st));
  TEST_ASSERT_TRUE(st.haveRej && st.havePvd && st.haveRovr);
  TEST_ASSERT_EQUAL_UINT32(0u, st.rej);
  TEST_ASSERT_FALSE(st.nosig);
  TEST_ASSERT_FALSE(st.diag.valid);
}

void test_status_nosig_with_diag(void) {
  const char *line = "S rej=12 pvd=3 rovr=1 nosig=1 sc=120 th=114 oc=99999 lco=99879 hp=1 65";
  FreqLinkStatusLine st;
  TEST_ASSERT_TRUE(freqLinkParseStatus(line, strlen(line), &st));
  TEST_ASSERT_EQUAL_UINT32(12u, st.rej);
  TEST_ASSERT_EQUAL_UINT32(3u, st.pvd);
  TEST_ASSERT_EQUAL_UINT32(1u, st.rovr);
  TEST_ASSERT_TRUE(st.nosig);
  TEST_ASSERT_TRUE(st.diag.valid);
  TEST_ASSERT_EQUAL_UINT32(120u, st.diag.sinceCapture);
  TEST_ASSERT_EQUAL_UINT32(114u, st.diag.threshold);
  TEST_ASSERT_EQUAL_UINT32(99999u, st.diag.overflowCount);
  TEST_ASSERT_EQUAL_UINT32(99879u, st.diag.lastCaptureOverflowCount);
  TEST_ASSERT_EQUAL_UINT32(1u, st.diag.havePrev);
}

void test_status_unknown_keys_and_missing_keys(void) {
  // 未知のキーは読み飛ばす。rovrが無い(古い/別の送り手)
  const char *a = "S rej=5 pvd=2 nosig=1 sc=120 th=114 oc=999 lco=879 hp=1 future=7 48";
  FreqLinkStatusLine st;
  TEST_ASSERT_TRUE(freqLinkParseStatus(a, strlen(a), &st));
  TEST_ASSERT_FALSE(st.haveRovr);
  TEST_ASSERT_TRUE(st.diag.valid);
  // 判定値が揃っていなければvalid=false
  const char *b = "S rej=1 nosig=1 sc=1 th=2 7D";
  TEST_ASSERT_TRUE(freqLinkParseStatus(b, strlen(b), &st));
  TEST_ASSERT_TRUE(st.nosig);
  TEST_ASSERT_FALSE(st.diag.valid);
  TEST_ASSERT_FALSE(st.havePvd);
  // 値が数字でないキーは無かったことにする
  const char *c = "S rej=x pvd=3 nosig=0 76";
  TEST_ASSERT_TRUE(freqLinkParseStatus(c, strlen(c), &st));
  TEST_ASSERT_FALSE(st.haveRej);
  TEST_ASSERT_EQUAL_UINT32(3u, st.pvd);
}

void test_status_low_width(void) {
  // Lowの幅(2026-12追加)。4項目が揃ったときだけhaveLw
  const char *a = "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 lwmin=11100 lwmax=11130 lwx=3 4E";
  FreqLinkStatusLine st;
  TEST_ASSERT_TRUE(freqLinkParseStatus(a, strlen(a), &st));
  TEST_ASSERT_TRUE(st.haveLw);
  TEST_ASSERT_EQUAL_UINT32(58u, st.lwn);
  TEST_ASSERT_EQUAL_UINT32(644670u, st.lws);
  TEST_ASSERT_EQUAL_UINT32(11100u, st.lwmin);
  TEST_ASSERT_EQUAL_UINT32(11130u, st.lwmax);
  TEST_ASSERT_TRUE(st.haveLwx);
  TEST_ASSERT_EQUAL_UINT32(3u, st.lwx);
  // 欠けていればhaveLw=falseで値は0
  const char *b = "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 1E";
  TEST_ASSERT_TRUE(freqLinkParseStatus(b, strlen(b), &st));
  TEST_ASSERT_FALSE(st.haveLw);
  TEST_ASSERT_EQUAL_UINT32(0u, st.lwn);
  TEST_ASSERT_FALSE(st.haveLwx);
  // 古いCH32V003(項目なし)
  const char *c = "S rej=0 pvd=0 rovr=0 nosig=0 09";
  TEST_ASSERT_TRUE(freqLinkParseStatus(c, strlen(c), &st));
  TEST_ASSERT_FALSE(st.haveLw);
  TEST_ASSERT_FALSE(st.haveLwx);
}

void test_status_rejects_bad_checksum(void) {
  const char *line = "S rej=0 pvd=0 rovr=0 nosig=0 08";
  FreqLinkStatusLine st;
  TEST_ASSERT_FALSE(freqLinkParseStatus(line, strlen(line), &st));
  const char *r = "R 1 0 0 63";
  TEST_ASSERT_FALSE(freqLinkParseStatus(r, strlen(r), &st));
}

// --- freqLinkParseTcxoError ---

void test_tcxo_error(void) {
  uint32_t    clockHz = 0;
  const char *ok = "ERR tcxo_lock_failed clk=48000000";
  TEST_ASSERT_TRUE(freqLinkParseTcxoError(ok, strlen(ok), &clockHz));
  TEST_ASSERT_EQUAL_UINT32(48000000u, clockHz);
  const char *bad[] = {"ERR something_else clk=48000000", "ERR tcxo_lock_failed clk=abc", "ERR tcxo_lock_failed clk=",
                       "R 1 0 0 63"};
  for (const char *b : bad) {
    TEST_ASSERT_FALSE_MESSAGE(freqLinkParseTcxoError(b, strlen(b), &clockHz), b);
  }
}

// --- freqLinkParseBootAnnounce ---

void test_boot_new_format(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=0 rst=por tick=1500000 rep=6";
  FreqLinkBootLine b;
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(line, strlen(line), &b));
  TEST_ASSERT_EQUAL_UINT32(12000000u, b.clockHz);
  TEST_ASSERT_EQUAL_UINT32(15u, b.icf);
  TEST_ASSERT_EQUAL_UINT32(0u, b.targetSamples);
  TEST_ASSERT_EQUAL_STRING("por", b.rst);
  TEST_ASSERT_EQUAL_UINT32(1500000u, b.tickHz);
  TEST_ASSERT_EQUAL_UINT32(6u, b.reportEvery);
}

void test_boot_old_format_and_unknown_keys(void) {
  FreqLinkBootLine b;
  const char *old = "BOOT clk=12000000 icf=15 target=0 gate=1000 rst=por+pin";
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(old, strlen(old), &b));
  TEST_ASSERT_EQUAL_STRING("por+pin", b.rst);
  TEST_ASSERT_EQUAL_UINT32(0u, b.tickHz);
  const char *bare = "BOOT clk=12000000 icf=15 target=60";
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(bare, strlen(bare), &b));
  TEST_ASSERT_EQUAL_UINT32(60u, b.targetSamples);
  TEST_ASSERT_EQUAL_STRING("", b.rst);
  const char *longRst = "BOOT clk=1 icf=2 target=3 foo rst=por+pin+sft+iwdg+wwdg+lpwr+xyz";
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(longRst, strlen(longRst), &b));
  TEST_ASSERT_EQUAL_UINT32(sizeof(b.rst) - 1, strlen(b.rst));
}

void test_boot_rejects_bad_lines(void) {
  FreqLinkBootLine b;
  const char *bad[] = {"BOOT xlk=12000000 icf=15 target=60", "BOOT clk=12000000 xcf=15 target=60",
                       "BOOT clk=12000000 icf=15 xarget=60", "BOOT clk=abc icf=15 target=60",
                       "BOOT clk=12000000 icf=15 target=abc", "BOOT clk=12000000 icf=15", "BOOTclk=1 icf=2 target=3",
                       "R 1 0 0 63"};
  for (const char *l : bad) {
    TEST_ASSERT_FALSE_MESSAGE(freqLinkParseBootAnnounce(l, strlen(l), &b), l);
  }
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_report_valid_lines_from_firmware_tests);
  RUN_TEST(test_report_accepts_lowercase_checksum);
  RUN_TEST(test_report_rejects_bad_lines);
  RUN_TEST(test_status_normal);
  RUN_TEST(test_status_nosig_with_diag);
  RUN_TEST(test_status_unknown_keys_and_missing_keys);
  RUN_TEST(test_status_low_width);
  RUN_TEST(test_status_rejects_bad_checksum);
  RUN_TEST(test_tcxo_error);
  RUN_TEST(test_boot_new_format);
  RUN_TEST(test_boot_old_format_and_unknown_keys);
  RUN_TEST(test_boot_rejects_bad_lines);
  return UNITY_END();
}
