// FreqLinkFrame(CH32V003送信フレーム構築)のユニットテスト。
// フレーム契約: ../../PROTOCOL.md
//
// 実行: pio test -e native
// (CH32V/SPL依存の無いネイティブ環境でのみビルドされる。実機は不要)

#include <string.h>
#include <unity.h>

#include "../../src/FreqLinkFrame.h"

namespace {

void expectFrame(uint32_t freqX10000, uint16_t sampleCount, uint16_t rejectedCount, const char *expected) {
  char   buf[64];
  size_t expectedLen = strlen(expected);

  size_t len = freqLinkBuildFrame(freqX10000, sampleCount, rejectedCount, buf, sizeof(buf));

  TEST_ASSERT_EQUAL_UINT32(expectedLen, len);
  TEST_ASSERT_EQUAL_UINT8_ARRAY((const uint8_t *)expected, (const uint8_t *)buf, expectedLen);
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

// --- 正常系(ESP8266側FreqLinkParserのテストと同じ値・同じチェックサムで突き合わせてある) ---

void test_builds_frame_from_protocol_example(void) {
  expectFrame(499876u, 50u, 0u, "499876 50 0 18\r\n");
}

void test_builds_frame_zero_values(void) {
  expectFrame(0u, 0u, 0u, "0 0 0 10\r\n");
}

void test_builds_frame_large_values(void) {
  expectFrame(600000u, 100u, 3u, "600000 100 3 24\r\n");
}

void test_builds_frame_max_sample_count(void) {
  expectFrame(123456u, 65535u, 7u, "123456 65535 7 20\r\n");
}

void test_builds_frame_single_digit_sample(void) {
  expectFrame(50000u, 1u, 1u, "50000 1 1 15\r\n");
}

void test_builds_frame_max_values(void) {
  // freq_x10000がuint32_tの最大値、sample_count/rejected_countがuint16_tの最大値の場合
  expectFrame(4294967295u, 65535u, 65535u, "4294967295 65535 65535 2D\r\n");
}

// --- バッファ不足 ---

void test_returns_zero_when_buffer_too_small(void) {
  char buf[8]; // "499876 50 0 18\r\n"(16バイト)には足りない
  size_t len = freqLinkBuildFrame(499876u, 50u, 0u, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_UINT32(0u, len);
}

void test_returns_zero_for_zero_length_buffer(void) {
  char buf[1];
  size_t len = freqLinkBuildFrame(0u, 0u, 0u, buf, 0);
  TEST_ASSERT_EQUAL_UINT32(0u, len);
}

void test_succeeds_with_exact_size_buffer(void) {
  // "0 0 0 10\r\n" はちょうど10バイト
  char buf[10];
  size_t len = freqLinkBuildFrame(0u, 0u, 0u, buf, sizeof(buf));
  TEST_ASSERT_EQUAL_UINT32(10u, len);
  TEST_ASSERT_EQUAL_UINT8_ARRAY((const uint8_t *)"0 0 0 10\r\n", (const uint8_t *)buf, 10);
}

int main(int argc, char **argv) {
  UNITY_BEGIN();

  RUN_TEST(test_builds_frame_from_protocol_example);
  RUN_TEST(test_builds_frame_zero_values);
  RUN_TEST(test_builds_frame_large_values);
  RUN_TEST(test_builds_frame_max_sample_count);
  RUN_TEST(test_builds_frame_single_digit_sample);
  RUN_TEST(test_builds_frame_max_values);

  RUN_TEST(test_returns_zero_when_buffer_too_small);
  RUN_TEST(test_returns_zero_for_zero_length_buffer);
  RUN_TEST(test_succeeds_with_exact_size_buffer);

  return UNITY_END();
}
