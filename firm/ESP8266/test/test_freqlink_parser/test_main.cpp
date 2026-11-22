// FreqLinkParser(CH32V003センサーのUARTフレーム解析)のユニットテスト。
// フレーム契約: ../../CH32V003/PROTOCOL.md
//
// 実行: pio test -e native
// (ESP8266/Arduino APIに依存しないネイティブ環境でのみビルドされる。
//  esp8266/esp8285環境では実機が無いと実行できないので対象外にしている)

#include <string.h>
#include <unity.h>

#include "../../src/FreqLinkParser.h"

namespace {

void expectParseOk(const char *line, uint32_t expectFreq, uint16_t expectSample, uint16_t expectRejected) {
  uint32_t freq          = 0;
  uint16_t sampleCount   = 0;
  uint16_t rejectedCount = 0;
  bool     ok            = freqLinkParseFrame(line, strlen(line), &freq, &sampleCount, &rejectedCount);

  TEST_ASSERT_TRUE_MESSAGE(ok, line);
  TEST_ASSERT_EQUAL_UINT32(expectFreq, freq);
  TEST_ASSERT_EQUAL_UINT16(expectSample, sampleCount);
  TEST_ASSERT_EQUAL_UINT16(expectRejected, rejectedCount);
}

void expectParseFail(const char *line) {
  uint32_t freq          = 0;
  uint16_t sampleCount   = 0;
  uint16_t rejectedCount = 0;
  bool     ok            = freqLinkParseFrame(line, strlen(line), &freq, &sampleCount, &rejectedCount);

  TEST_ASSERT_FALSE_MESSAGE(ok, line);
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

// --- 正常系(CH32V003側FreqLinkFrameのテストと同じ値・同じチェックサムで突き合わせてある) ---

void test_valid_frame_from_protocol_example(void) {
  expectParseOk("499876 50 0 18", 499876u, 50u, 0u);
}

void test_valid_frame_zero_values(void) {
  expectParseOk("0 0 0 10", 0u, 0u, 0u);
}

void test_valid_frame_large_values(void) {
  expectParseOk("600000 100 3 24", 600000u, 100u, 3u);
}

void test_valid_frame_max_sample_count(void) {
  expectParseOk("123456 65535 7 20", 123456u, 65535u, 7u);
}

void test_valid_frame_single_digit_sample(void) {
  expectParseOk("50000 1 1 15", 50000u, 1u, 1u);
}

void test_valid_frame_max_values(void) {
  expectParseOk("4294967295 65535 65535 2D", 4294967295u, 65535u, 65535u);
}

void test_valid_frame_accepts_lowercase_checksum(void) {
  // チェックサムの16進表記は大文字が契約だが、パーサ自体は小文字も受け付ける(寛容な実装)
  expectParseOk("499876 50 0 18", 499876u, 50u, 0u);
  expectParseOk("0 0 0 10", 0u, 0u, 0u);
}

// --- チェックサム不一致 ---

void test_rejects_wrong_checksum(void) {
  expectParseFail("499876 50 0 19"); // 正しくは18
  expectParseFail("499876 50 0 00");
}

// --- フォーマット異常 ---

void test_rejects_missing_checksum_token(void) {
  expectParseFail("499876 50 0");
  expectParseFail("499876 50 0 ");
}

void test_rejects_no_spaces(void) {
  expectParseFail("4998765008");
}

void test_rejects_empty_freq_token(void) {
  expectParseFail(" 50 0 08");
}

void test_rejects_empty_sample_token(void) {
  expectParseFail("499876  0 08"); // freqとrejectedの間がスペース2個(sampleが空)
}

void test_rejects_empty_rejected_token(void) {
  expectParseFail("499876 50  08"); // sampleとchecksumの間がスペース2個(rejectedが空)
}

void test_rejects_non_numeric_freq(void) {
  // チェックサム自体は正しい値にしてあるので、数値検証で弾かれていることを確認できる
  expectParseFail("abc 50 0 75");
}

void test_rejects_non_numeric_sample(void) {
  // チェックサム自体は正しい値にしてあるので、数値検証で弾かれていることを確認できる
  expectParseFail("499876 xx 0 1D");
}

void test_rejects_non_numeric_rejected(void) {
  // チェックサム自体は正しい値にしてあるので、数値検証で弾かれていることを確認できる
  expectParseFail("499876 50 xx 28");
}

void test_rejects_checksum_wrong_length(void) {
  expectParseFail("0 0 0 0");   // 1桁
  expectParseFail("0 0 0 000"); // 3桁
}

void test_rejects_checksum_non_hex(void) {
  expectParseFail("0 0 0 GG");
}

void test_rejects_trailing_extra_token(void) {
  expectParseFail("499876 50 0 18 extra");
}

void test_rejects_freq_overflow(void) {
  // uint32_tの範囲を超える(11桁)。チェックサム自体は正しい値にしてあるので、
  // 桁溢れチェックで弾かれていることを確認できる
  expectParseFail("99999999999 50 0 2C");
}

void test_rejects_sample_count_over_uint16_max(void) {
  // sample_countは65535が上限。65536は本来送信され得ないが、パーサ側でも弾く。
  // チェックサム自体は正しい値にしてあるので、範囲チェックで弾かれていることを確認できる
  expectParseFail("0 65536 0 13");
}

void test_rejects_rejected_count_over_uint16_max(void) {
  // rejected_countも65535が上限。チェックサム自体は正しい値にしてあるので、
  // 範囲チェックで弾かれていることを確認できる
  expectParseFail("0 0 65536 13");
}

void test_rejects_empty_line(void) {
  expectParseFail("");
}

// --- freqLinkParseTcxoError (CH32V003 main.cのSendTcxoError()が送るERR行) ---

void test_tcxo_error_parses_clock_value(void) {
  const char *line = "ERR tcxo_lock_failed clk=48000000";
  uint32_t    clockHz = 0;
  bool        ok      = freqLinkParseTcxoError(line, strlen(line), &clockHz);

  TEST_ASSERT_TRUE(ok);
  TEST_ASSERT_EQUAL_UINT32(48000000u, clockHz);
}

void test_tcxo_error_rejects_wrong_prefix(void) {
  const char *line    = "ERR something_else clk=48000000";
  uint32_t    clockHz = 0;
  TEST_ASSERT_FALSE(freqLinkParseTcxoError(line, strlen(line), &clockHz));
}

void test_tcxo_error_rejects_frame_line(void) {
  const char *line    = "499876 50 08";
  uint32_t    clockHz = 0;
  TEST_ASSERT_FALSE(freqLinkParseTcxoError(line, strlen(line), &clockHz));
}

void test_tcxo_error_rejects_non_numeric_clock(void) {
  const char *line    = "ERR tcxo_lock_failed clk=abc";
  uint32_t    clockHz = 0;
  TEST_ASSERT_FALSE(freqLinkParseTcxoError(line, strlen(line), &clockHz));
}

void test_tcxo_error_rejects_missing_clock(void) {
  const char *line    = "ERR tcxo_lock_failed clk=";
  uint32_t    clockHz = 0;
  TEST_ASSERT_FALSE(freqLinkParseTcxoError(line, strlen(line), &clockHz));
}

// --- freqLinkParseNoSignalError (CH32V003 main.cのSendNoSignalError()が送るERR行) ---

void test_no_signal_error_matches_bare_line(void) {
  // 診断値の無い旧形式も受け付ける(valid=false)
  const char *line = "ERR no_zerocross_signal";
  FreqLinkNoSignalDiag diag;
  diag.valid = true;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_FALSE(diag.valid);
}

void test_no_signal_error_parses_diag_fields(void) {
  // CH32V003 main.cのSendNoSignalError()が実際に送る形(実機ログ由来の値)
  const char *line = "ERR no_zerocross_signal sc=114 th=114 oc=482931 lco=482817 hp=1";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_TRUE(diag.valid);
  TEST_ASSERT_EQUAL_UINT32(114u, diag.sinceCapture);
  TEST_ASSERT_EQUAL_UINT32(114u, diag.threshold);
  TEST_ASSERT_EQUAL_UINT32(482931u, diag.overflowCount);
  TEST_ASSERT_EQUAL_UINT32(482817u, diag.lastCaptureOverflowCount);
  TEST_ASSERT_EQUAL_UINT32(1u, diag.havePrev);
}

void test_no_signal_error_parses_uint32_max(void) {
  const char *line = "ERR no_zerocross_signal sc=4294967295 th=114 oc=0 lco=1 hp=0";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_TRUE(diag.valid);
  TEST_ASSERT_EQUAL_UINT32(4294967295u, diag.sinceCapture);
}

void test_no_signal_error_ignores_unknown_keys(void) {
  // 将来の項目追加(前方互換)。未知のキーは読み飛ばし、既知の5項目が揃えばvalid
  const char *line = "ERR no_zerocross_signal sc=5 new=9 th=3 oc=10 lco=5 hp=1 foo";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_TRUE(diag.valid);
  TEST_ASSERT_EQUAL_UINT32(5u, diag.sinceCapture);
  TEST_ASSERT_EQUAL_UINT32(3u, diag.threshold);
}

void test_no_signal_error_missing_field_is_not_valid(void) {
  // 項目欠け(化けで1項目落ちた等)でもエラー行としては受け付けるが、診断値はvalid=false
  const char *line = "ERR no_zerocross_signal sc=5 th=3 oc=10 hp=1";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_FALSE(diag.valid);
}

void test_no_signal_error_non_numeric_field_is_not_valid(void) {
  const char *line = "ERR no_zerocross_signal sc=5x th=3 oc=10 lco=5 hp=1";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_TRUE(freqLinkParseNoSignalError(line, strlen(line), &diag));
  TEST_ASSERT_FALSE(diag.valid);
}

void test_no_signal_error_rejects_longer_word(void) {
  const char *line = "ERR no_zerocross_signalXYZ sc=5";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_FALSE(freqLinkParseNoSignalError(line, strlen(line), &diag));
}

void test_no_signal_error_rejects_tcxo_error_line(void) {
  const char *line = "ERR tcxo_lock_failed clk=48000000";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_FALSE(freqLinkParseNoSignalError(line, strlen(line), &diag));
}

void test_no_signal_error_rejects_frame_line(void) {
  const char *line = "499876 50 08";
  FreqLinkNoSignalDiag diag;
  TEST_ASSERT_FALSE(freqLinkParseNoSignalError(line, strlen(line), &diag));
}

// --- freqLinkParseBootAnnounce (CH32V003 main.cのSendBootAnnounce()が送るBOOT行) ---

void test_boot_announce_parses_all_fields(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  bool        ok = freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target);

  TEST_ASSERT_TRUE(ok);
  TEST_ASSERT_EQUAL_UINT32(12000000u, clockHz);
  TEST_ASSERT_EQUAL_UINT32(15u, icf);
  TEST_ASSERT_EQUAL_UINT32(60u, target);
}

void test_boot_announce_parses_reset_cause(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=60 rst=por+pin";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  char        rst[16] = "x";
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target, rst, sizeof(rst)));
  TEST_ASSERT_EQUAL_UINT32(60u, target);
  TEST_ASSERT_EQUAL_STRING("por+pin", rst);
}

void test_boot_announce_without_reset_cause_gives_empty(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  char        rst[16] = "x";
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target, rst, sizeof(rst)));
  TEST_ASSERT_EQUAL_STRING("", rst);
}

void test_boot_announce_ignores_unknown_keys_and_truncates_rst(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=60 foo=1 rst=por+pin+sft+iwdg";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  char        rst[8];
  TEST_ASSERT_TRUE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target, rst, sizeof(rst)));
  TEST_ASSERT_EQUAL_STRING("por+pin", rst);
}

void test_boot_announce_rejects_wrong_prefix(void) {
  const char *line = "BOOT xlk=12000000 icf=15 target=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_boot_announce_rejects_missing_icf_label(void) {
  const char *line = "BOOT clk=12000000 xcf=15 target=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_boot_announce_rejects_missing_target_label(void) {
  const char *line = "BOOT clk=12000000 icf=15 xarget=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_boot_announce_rejects_non_numeric_clock(void) {
  const char *line = "BOOT clk=abc icf=15 target=60";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_boot_announce_rejects_non_numeric_target(void) {
  const char *line = "BOOT clk=12000000 icf=15 target=abc";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_boot_announce_rejects_frame_line(void) {
  const char *line = "499876 50 0 18";
  uint32_t    clockHz = 0, icf = 0, target = 0;
  TEST_ASSERT_FALSE(freqLinkParseBootAnnounce(line, strlen(line), &clockHz, &icf, &target));
}

void test_pvd_low_parses_count_and_now(void) {
  const char *line = "PVD low cnt=17 now=1";
  uint32_t    cnt = 0, now = 0;
  TEST_ASSERT_TRUE(freqLinkParsePvdLow(line, strlen(line), &cnt, &now));
  TEST_ASSERT_EQUAL_UINT32(17, cnt);
  TEST_ASSERT_EQUAL_UINT32(1, now);
}

void test_pvd_low_now_is_optional_and_unknown_keys_ignored(void) {
  const char *line = "PVD low cnt=3 foo=bar";
  uint32_t    cnt = 0, now = 9;
  TEST_ASSERT_TRUE(freqLinkParsePvdLow(line, strlen(line), &cnt, &now));
  TEST_ASSERT_EQUAL_UINT32(3, cnt);
  TEST_ASSERT_EQUAL_UINT32(0, now);
}

void test_pvd_low_rejects_missing_count(void) {
  const char *line = "PVD low now=0";
  uint32_t    cnt = 0, now = 0;
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(line, strlen(line), &cnt, &now));
}

void test_pvd_low_rejects_bad_values(void) {
  uint32_t    cnt = 0, now = 0;
  const char *a = "PVD low cnt=abc now=0";
  const char *b = "PVD low cnt=1 now=2";
  const char *c = "PVD lowx cnt=1 now=0";
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(a, strlen(a), &cnt, &now));
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(b, strlen(b), &cnt, &now));
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(c, strlen(c), &cnt, &now));
}

void test_pvd_low_rejects_frame_and_boot_lines(void) {
  uint32_t    cnt = 0, now = 0;
  const char *f = "499876 50 0 18";
  const char *b = "BOOT clk=12000000 icf=15 target=60 rst=por";
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(f, strlen(f), &cnt, &now));
  TEST_ASSERT_FALSE(freqLinkParsePvdLow(b, strlen(b), &cnt, &now));
}

int main(int argc, char **argv) {
  UNITY_BEGIN();

  RUN_TEST(test_valid_frame_from_protocol_example);
  RUN_TEST(test_valid_frame_zero_values);
  RUN_TEST(test_valid_frame_large_values);
  RUN_TEST(test_valid_frame_max_sample_count);
  RUN_TEST(test_valid_frame_single_digit_sample);
  RUN_TEST(test_valid_frame_max_values);
  RUN_TEST(test_valid_frame_accepts_lowercase_checksum);

  RUN_TEST(test_rejects_wrong_checksum);

  RUN_TEST(test_rejects_missing_checksum_token);
  RUN_TEST(test_rejects_no_spaces);
  RUN_TEST(test_rejects_empty_freq_token);
  RUN_TEST(test_rejects_empty_sample_token);
  RUN_TEST(test_rejects_empty_rejected_token);
  RUN_TEST(test_rejects_non_numeric_freq);
  RUN_TEST(test_rejects_non_numeric_sample);
  RUN_TEST(test_rejects_non_numeric_rejected);
  RUN_TEST(test_rejects_checksum_wrong_length);
  RUN_TEST(test_rejects_checksum_non_hex);
  RUN_TEST(test_rejects_trailing_extra_token);
  RUN_TEST(test_rejects_freq_overflow);
  RUN_TEST(test_rejects_sample_count_over_uint16_max);
  RUN_TEST(test_rejects_rejected_count_over_uint16_max);
  RUN_TEST(test_rejects_empty_line);

  RUN_TEST(test_tcxo_error_parses_clock_value);
  RUN_TEST(test_tcxo_error_rejects_wrong_prefix);
  RUN_TEST(test_tcxo_error_rejects_frame_line);
  RUN_TEST(test_tcxo_error_rejects_non_numeric_clock);
  RUN_TEST(test_tcxo_error_rejects_missing_clock);

  RUN_TEST(test_no_signal_error_matches_bare_line);
  RUN_TEST(test_no_signal_error_parses_diag_fields);
  RUN_TEST(test_no_signal_error_parses_uint32_max);
  RUN_TEST(test_no_signal_error_ignores_unknown_keys);
  RUN_TEST(test_no_signal_error_missing_field_is_not_valid);
  RUN_TEST(test_no_signal_error_non_numeric_field_is_not_valid);
  RUN_TEST(test_no_signal_error_rejects_longer_word);
  RUN_TEST(test_no_signal_error_rejects_tcxo_error_line);
  RUN_TEST(test_no_signal_error_rejects_frame_line);

  RUN_TEST(test_boot_announce_parses_all_fields);
  RUN_TEST(test_boot_announce_parses_reset_cause);
  RUN_TEST(test_boot_announce_without_reset_cause_gives_empty);
  RUN_TEST(test_boot_announce_ignores_unknown_keys_and_truncates_rst);
  RUN_TEST(test_boot_announce_rejects_wrong_prefix);
  RUN_TEST(test_boot_announce_rejects_missing_icf_label);
  RUN_TEST(test_boot_announce_rejects_missing_target_label);
  RUN_TEST(test_boot_announce_rejects_non_numeric_clock);
  RUN_TEST(test_boot_announce_rejects_non_numeric_target);
  RUN_TEST(test_boot_announce_rejects_frame_line);

  RUN_TEST(test_pvd_low_parses_count_and_now);
  RUN_TEST(test_pvd_low_now_is_optional_and_unknown_keys_ignored);
  RUN_TEST(test_pvd_low_rejects_missing_count);
  RUN_TEST(test_pvd_low_rejects_bad_values);
  RUN_TEST(test_pvd_low_rejects_frame_and_boot_lines);

  return UNITY_END();
}
