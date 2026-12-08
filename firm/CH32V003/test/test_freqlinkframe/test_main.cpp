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
  char   buf[288]; // main.cのSendStatus()と同じ大きさ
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

void test_status_low_width(void) {
  // Lowの幅を測れた周期があればlwn/lws/lwmin/lwmaxを付ける(lwx=0なら付けない)
  FreqLinkStatus st = {};
  st.lwn = 58; st.lws = 644670; st.lwmin = 11100; st.lwmax = 11130;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 lwmin=11100 lwmax=11130 03\r\n");
  st.lwx = 3;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 lwmin=11100 lwmax=11130 lwx=3 4E\r\n");
}

void test_status_low_width_none_but_excluded(void) {
  // lwn=0なら幅の欄は付けない。lwx(累計)は>0なら付き、判定値より前に来る
  FreqLinkStatus st = {};
  st.lwmin = 5; st.lwmax = 6; st.lws = 7; // lwn=0なら送らない
  st.lwx = 7; st.nosig = 1; st.sc = 120; st.th = 114; st.oc = 99999; st.lco = 99879; st.hp = 1;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=1 lwx=7 sc=120 th=114 oc=99999 lco=99879 hp=1 1D\r\n");
}

void test_status_edge_judge(void) {
  // eth>0(ばらつきを学習済み)ならej/emax/eth/ejl/elwを付ける。Lowの幅の後、判定値の前
  FreqLinkStatus st = {};
  st.lwn = 58; st.lws = 644670; st.lwmin = 11100; st.lwmax = 11130;
  st.ej = 2; st.emax = 263; st.eth = 24; st.ejl = 1; st.elw = 290;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 lwmin=11100 lwmax=11130 ej=2 emax=263 eth=24 ejl=1 elw=290 6D\r\n");
  // 学習中(eth=0)なら付けない
  st.eth = 0;
  expectStatus(st, "S rej=0 pvd=0 rovr=0 nosig=0 lwn=58 lws=644670 lwmin=11100 lwmax=11130 03\r\n");
}

void test_status_all_max_fits_in_288(void) {
  // 全キーが最大値でも285バイトで、main.cのバッファ(288)に収まる
  FreqLinkStatus st = {};
  st.rej = st.pvd = st.rovr = 0xFFFFFFFFu; st.nosig = 1;
  st.lwn = st.lws = st.lwmin = st.lwmax = st.lwx = 0xFFFFFFFFu;
  st.ej = st.emax = st.eth = st.ejl = st.elw = 0xFFFFFFFFu;
  st.sc = st.th = st.oc = st.lco = st.hp = 0xFFFFFFFFu;
  expectStatus(st, "S rej=4294967295 pvd=4294967295 rovr=4294967295 nosig=1 lwn=4294967295 lws=4294967295 "
                   "lwmin=4294967295 lwmax=4294967295 lwx=4294967295 ej=4294967295 emax=4294967295 eth=4294967295 "
                   "ejl=4294967295 elw=4294967295 "
                   "sc=4294967295 th=4294967295 oc=4294967295 lco=4294967295 hp=4294967295 47\r\n");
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
  RUN_TEST(test_status_low_width);
  RUN_TEST(test_status_low_width_none_but_excluded);
  RUN_TEST(test_status_edge_judge);
  RUN_TEST(test_status_all_max_fits_in_288);
  RUN_TEST(test_returns_zero_when_buffer_too_small);
  RUN_TEST(test_returns_zero_for_zero_length_buffer);
  RUN_TEST(test_succeeds_with_exact_size_buffer);

  return UNITY_END();
}
