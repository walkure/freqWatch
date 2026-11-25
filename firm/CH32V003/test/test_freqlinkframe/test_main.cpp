// FreqLinkFrame(CH32V003が送る R行・S行の組み立て)のユニットテスト。
// 形式: ../../PROTOCOL.md「累計報告行」
//
// 実行: pio test -e native
// (CH32V/SPL依存の無いネイティブ環境でのみビルドされる。実機は不要)
// 期待値のチェックサムは、受信側のPython実装(../../host/freqlink.py の checksum())で計算したもの。

#include <string.h>
#include <unity.h>

#include "../../src/FreqLinkFrame.h"

namespace {

void expectReport(uint32_t seg, uint32_t n, uint32_t ts, const char *expected) {
  char   buf[64];
  size_t expectedLen = strlen(expected);
  size_t len = freqLinkBuildReport(seg, n, ts, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_UINT32(expectedLen, len);
  TEST_ASSERT_EQUAL_UINT8_ARRAY((const uint8_t *)expected, (const uint8_t *)buf, expectedLen);
}

void expectStatus(const FreqLinkStatus &st, const char *expected) {
  char   buf[128];
  size_t expectedLen = strlen(expected);
  size_t len = freqLinkBuildStatus(&st, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_UINT32(expectedLen, len);
  TEST_ASSERT_EQUAL_UINT8_ARRAY((const uint8_t *)expected, (const uint8_t *)buf, expectedLen);
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

void test_report_min(void) {
  expectReport(1u, 0u, 0u, "R 1 0 0 63\r\n");
}

void test_report_typical(void) {
  expectReport(3u, 120u, 4294967295u, "R 3 120 4294967295 5F\r\n");
}

void test_report_max_values(void) {
  // 最長の行(39バイト)
  expectReport(4294967295u, 4294967295u, 4294967295u, "R 4294967295 4294967295 4294967295 5F\r\n");
}

void test_status_normal(void) {
  FreqLinkStatus st = {};
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 09\r\n");
}

void test_status_nosig_has_diag(void) {
  FreqLinkStatus st = {};
  st.rej = 12; st.pvd = 3; st.rovr = 1; st.nosig = 1;
  st.sc = 120; st.th = 114; st.oc = 99999; st.lco = 99879; st.hp = 1;
  expectStatus(st, "S rej=12 pvd=3 rovr=1 nosig=1 sc=120 th=114 oc=99999 lco=99879 hp=1 65\r\n");
}

void test_status_no_diag_when_signal_present(void) {
  // nosig=0なら、判定値が入っていても送らない
  FreqLinkStatus st = {};
  st.sc = 5; st.th = 114;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 09\r\n");
}

void test_returns_zero_when_buffer_too_small(void) {
  char buf[11]; // "R 1 0 0 63\r\n"(12バイト)には1バイト足りない
  TEST_ASSERT_EQUAL_UINT32(0u, freqLinkBuildReport(1u, 0u, 0u, buf, sizeof(buf)));
  FreqLinkStatus st = {};
  TEST_ASSERT_EQUAL_UINT32(0u, freqLinkBuildStatus(&st, buf, sizeof(buf)));
}

void test_returns_zero_for_zero_length_buffer(void) {
  char buf[1];
  TEST_ASSERT_EQUAL_UINT32(0u, freqLinkBuildReport(1u, 0u, 0u, buf, 0));
}

void test_succeeds_with_exact_size_buffer(void) {
  char buf[12];
  TEST_ASSERT_EQUAL_UINT32(12u, freqLinkBuildReport(1u, 0u, 0u, buf, sizeof(buf)));
  TEST_ASSERT_EQUAL_UINT8_ARRAY((const uint8_t *)"R 1 0 0 63\r\n", (const uint8_t *)buf, 12);
}

int main(int argc, char **argv) {
  UNITY_BEGIN();

  RUN_TEST(test_report_min);
  RUN_TEST(test_report_typical);
  RUN_TEST(test_report_max_values);
  RUN_TEST(test_status_normal);
  RUN_TEST(test_status_nosig_has_diag);
  RUN_TEST(test_status_no_diag_when_signal_present);
  RUN_TEST(test_returns_zero_when_buffer_too_small);
  RUN_TEST(test_returns_zero_for_zero_length_buffer);
  RUN_TEST(test_succeeds_with_exact_size_buffer);

  return UNITY_END();
}
