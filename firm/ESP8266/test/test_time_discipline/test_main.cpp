// NtpCalc(NTPの要求・応答・往復の遅れの補正)とTimeDiscipline(TCXOで進めてNTPで合わせる時刻)、
// TimeVote(NICTをほかの源で確かめる判断と、時計を大きく動かしてよいか)のユニットテスト。
//
// 実行: pio test -e native

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unity.h>

#include "../../src/NtpCalc.h"
#include "../../src/TimeDiscipline.h"
#include "../../src/TimeVote.h"

namespace {

constexpr int64_t US = 1000000;

void putBe64(uint8_t *p, uint64_t v) {
  for (int i = 7; i >= 0; i--) {
    p[i] = (uint8_t)v;
    v >>= 8;
  }
}

uint64_t unixUsToNtp(int64_t us) {
  int64_t sec = us / US + 2208988800LL;
  int64_t rem = us % US;
  uint64_t frac = (uint64_t)(((unsigned __int128)rem << 32) / US);
  return ((uint64_t)(uint32_t)sec << 32) | frac;
}

void makeResponse(uint8_t *buf, uint64_t origin, int64_t t2, int64_t t3, uint8_t li = 0, uint8_t stratum = 1, uint8_t mode = 4) {
  memset(buf, 0, NTP_PACKET_SIZE);
  buf[0] = (uint8_t)((li << 6) | (4 << 3) | mode);
  buf[1] = stratum;
  putBe64(buf + 24, origin);
  putBe64(buf + 32, unixUsToNtp(t2));
  putBe64(buf + 40, unixUsToNtp(t3));
}

// 真の時刻T[µs]に対する各時計。ESP8266の水晶は8.8ppm遅く、TCXOは0.8ppm遅い(2026-12-17の実測に近い値)
struct Clocks {
  double espRate = -8.8e-6;
  double tcxoRate = -0.8e-6;
  int64_t mono0 = 5 * US;
  int64_t tcxo0 = 123 * US;
  int64_t uartDelay = 3500; // 報告が届くまでの最小の遅れ
  int64_t mono(int64_t T) const { return mono0 + T + (int64_t)llround(espRate * (double)T); }
  int64_t tcxo(int64_t T) const { return tcxo0 + T + (int64_t)llround(tcxoRate * (double)T); }
  int64_t minOff(int64_t T) const { return mono(T) + uartDelay - tcxo(T); }
};

constexpr int64_t REAL0 = 1797433075LL * US; // 実時刻 = REAL0 + T
constexpr int64_t RTT = 10000;                // 測定の往復(特に断らない限りどの組も同じ)

double noise(unsigned &seed, int64_t amp) {
  seed = seed * 1103515245u + 12345u;
  return ((double)((seed >> 8) % 20001) / 10000.0 - 1.0) * (double)amp;
}

} // namespace

void setUp() {}
void tearDown() {}

void test_offset_delay_symmetric() {
  // サーバーは自分の時計より+250ms進んでいて、片道10ms、サーバー内1ms
  int64_t t1 = 1000 * US, t2 = t1 + 250000 + 10000, t3 = t2 + 1000, t4 = t3 - 250000 + 10000;
  int64_t theta, delay;
  ntpOffsetDelay(t1, t2, t3, t4, &theta, &delay);
  TEST_ASSERT_EQUAL_INT64(250000, theta);
  TEST_ASSERT_EQUAL_INT64(20000, delay);
}

void test_offset_delay_asymmetric_is_half() {
  // 行き2ms・帰り18msなら、θは片道の差の半分(8ms)だけずれる(補正しないlwIPなら帰りの18ms全部)
  int64_t t1 = 0, t2 = 2000, t3 = 2000, t4 = 20000;
  int64_t theta, delay;
  ntpOffsetDelay(t1, t2, t3, t4, &theta, &delay);
  TEST_ASSERT_EQUAL_INT64(-8000, theta);
  TEST_ASSERT_EQUAL_INT64(20000, delay);
}

void test_request_and_response_roundtrip() {
  uint8_t req[NTP_PACKET_SIZE];
  const uint64_t cookie = 0x0123456789ABCDEFULL;
  ntpBuildRequest(req, cookie);
  TEST_ASSERT_EQUAL_HEX8(0x23, req[0]);
  uint8_t res[NTP_PACKET_SIZE];
  const int64_t t2 = 1797433075LL * US + 123456, t3 = t2 + 789;
  makeResponse(res, cookie, t2, t3);
  int64_t g2, g3;
  TEST_ASSERT_TRUE(ntpParseResponse(res, sizeof(res), cookie, &g2, &g3));
  TEST_ASSERT_INT64_WITHIN(1, t2, g2);
  TEST_ASSERT_INT64_WITHIN(1, t3, g3);
}

void test_response_rejections() {
  uint8_t res[NTP_PACKET_SIZE];
  const uint64_t cookie = 42;
  const int64_t t = 1797433075LL * US;
  int64_t a, b;
  makeResponse(res, cookie + 1, t, t);
  TEST_ASSERT_FALSE(ntpParseResponse(res, sizeof(res), cookie, &a, &b)); // 別の要求への応答
  makeResponse(res, cookie, t, t, 3);
  TEST_ASSERT_FALSE(ntpParseResponse(res, sizeof(res), cookie, &a, &b)); // サーバーが同期していない
  makeResponse(res, cookie, t, t, 0, 0);
  TEST_ASSERT_FALSE(ntpParseResponse(res, sizeof(res), cookie, &a, &b)); // KoD
  makeResponse(res, cookie, t, t, 0, 1, 3);
  TEST_ASSERT_FALSE(ntpParseResponse(res, sizeof(res), cookie, &a, &b)); // サーバーモードでない
  makeResponse(res, cookie, t, t);
  TEST_ASSERT_FALSE(ntpParseResponse(res, NTP_PACKET_SIZE - 1, cookie, &a, &b)); // 短い
}

// 15分ごとに±2msの測定。1時間目以降、誤差は測定のばらつき程度(最大2.5ms以内、平均0.8ms以内)
void test_tracks_tcxo_rate_between_samples() {
  Clocks c;
  TimeDiscipline d;
  unsigned seed = 7;
  int64_t worst = 0;
  double  sum = 0;
  long    cnt = 0;
  for (int64_t T = 0; T <= 6 * 3600 * US; T += 10 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    if (T % (900 * US) == 0) {
      int64_t m = c.mono(T);
      TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m + (int64_t)noise(seed, 2000), RTT));
    }
    if (T >= 3600 * US) {
      int64_t m = c.mono(T), th;
      TEST_ASSERT_TRUE(d.monoToReal(m, &th));
      int64_t err = llabs((m + th) - (REAL0 + T));
      if (err > worst) worst = err;
      sum += (double)err;
      cnt++;
    }
  }
  TEST_ASSERT_LESS_THAN_INT64(2500, worst);
  TEST_ASSERT_LESS_THAN_INT64(800, (int64_t)(sum / cnt));
  TEST_ASSERT_INT32_WITHIN(300, 800, d.rateppb()); // TCXOが0.8ppm遅いので、S = 実時刻 − τ は τ に対して+0.8ppmで増える
}

// 測定が無い間(WiFi断)も、TCXOの速さで進むので、2時間で数ms以内
void test_holdover_without_samples() {
  Clocks c;
  TimeDiscipline d;
  for (int64_t T = 0; T <= 2 * 3600 * US; T += 10 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    if (T % (900 * US) == 0) {
      int64_t m = c.mono(T);
      d.addSample(m, REAL0 + T - m, RTT);
    }
  }
  int64_t T = 4 * 3600 * US;
  d.observeMapping(1, c.minOff(T), c.mono(T));
  int64_t m = c.mono(T), th;
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(500, REAL0 + T, m + th);
  // 比べると、ESP8266の水晶のままなら同じ2時間で約63msずれる
}

// CH32V003が再起動して、tsが別の値から始まった(対応づけのやり直し)。θはつながる
void test_remap_keeps_time_continuous() {
  Clocks c;
  TimeDiscipline d;
  for (int64_t T = 0; T <= 2 * 3600 * US; T += 10 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    if (T % (900 * US) == 0) {
      int64_t m = c.mono(T);
      d.addSample(m, REAL0 + T - m, RTT);
    }
  }
  int64_t T = 2 * 3600 * US + 5 * US, th;
  int64_t m = c.mono(T);
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(500, REAL0 + T, m + th);
  c.tcxo0 -= 987654321; // 再起動でtsが別の値から始まる
  // やり直した直後の最小値は報告1件分で、受信の遅れが3ms多く乗っている。落ち着くまではモデルを出さない
  d.observeMapping(2, c.minOff(T) + 3000, m);
  TEST_ASSERT_FALSE(d.monoToReal(m, &th));
  TEST_ASSERT_EQUAL_UINT32(1, d.remaps());
  T += 7 * US; // 待つのは単調な時計で6秒(水晶が遅いので真の時間では少し長い)
  m = c.mono(T);
  d.observeMapping(2, c.minOff(T), m);
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(100, REAL0 + T, m + th); // つないだ後も真の時刻どおり(待つ間の水晶の誤差は約60µs)
  // その後も合っている
  T += 1800 * US;
  d.observeMapping(2, c.minOff(T), c.mono(T));
  m = c.mono(T);
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(500, REAL0 + T, m + th);
}

// 1回だけ大きく外れた測定は捨て、3回続いたら始め直す
void test_outlier_rejected_then_restart() {
  Clocks c;
  TimeDiscipline d;
  int64_t T = 0;
  for (; T <= 3600 * US; T += 10 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    if (T % (900 * US) == 0) {
      int64_t m = c.mono(T);
      d.addSample(m, REAL0 + T - m, RTT);
    }
  }
  int64_t m = c.mono(T), th;
  d.observeMapping(1, c.minOff(T), c.mono(T));
  TEST_ASSERT_FALSE(d.addSample(m, REAL0 + T - m + 50000, RTT));
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(300, REAL0 + T, m + th);
  TEST_ASSERT_EQUAL_UINT32(1, d.rejected());
  // 実時刻が本当に0.5秒変わった
  TEST_ASSERT_FALSE(d.addSample(m, REAL0 + T - m + 500000, RTT));
  TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m + 500000, RTT));
  TEST_ASSERT_EQUAL_UINT32(1, d.restarts());
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(300, REAL0 + T + 500000, m + th);
}

// 往復が長い組は片道だけ待たされて片寄る(ESPrの実測: 往復14msの組は-3.7ms、24〜30msの組は+2.0ms)。
// 長い組は使わず、当てはめは短い組の値に沿う
void test_slow_samples_not_used() {
  Clocks c;
  TimeDiscipline d;
  unsigned seed = 3;
  int64_t T = 0;
  for (int i = 0; i < 24; i++, T += 900 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    int64_t m = c.mono(T);
    const bool slowOne = (i % 3) != 0; // 3組に2組が長い
    if (slowOne) {
      TEST_ASSERT_FALSE(d.addSample(m, REAL0 + T - m + 6000 + (int64_t)noise(seed, 1000), 25000));
    } else {
      TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m + (int64_t)noise(seed, 1000), 14000));
    }
  }
  TEST_ASSERT_EQUAL_UINT32(16, d.slow());
  d.observeMapping(1, c.minOff(T), c.mono(T));
  int64_t m = c.mono(T), th;
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(1000, REAL0 + T, m + th);
}

// 最初の組が長い往復で片寄っていても、後から短い組が来たら最初の点は当てはめから外れる
void test_first_slow_sample_dropped_later() {
  Clocks c;
  TimeDiscipline d;
  int64_t T = 0;
  d.observeMapping(1, c.minOff(T), c.mono(T));
  int64_t m = c.mono(T), th;
  TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m + 8000, 30000)); // 最初の組は必ず使う
  T += 120 * US;
  d.observeMapping(1, c.minOff(T), c.mono(T));
  m = c.mono(T);
  TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m, 12000));
  TEST_ASSERT_TRUE(d.monoToReal(m, &th));
  TEST_ASSERT_INT64_WITHIN(200, REAL0 + T, m + th); // 2点の平均(+4ms)ではなく短い組の値
}

// 経路が変わって往復が全部長くなっても、DELAY_WINDOW 組たてば最小が追いついてまた使う
void test_delay_limit_follows_path_change() {
  Clocks c;
  TimeDiscipline d;
  int64_t T = 0;
  for (int i = 0; i < 4; i++, T += 900 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    int64_t m = c.mono(T);
    TEST_ASSERT_TRUE(d.addSample(m, REAL0 + T - m, 10000));
  }
  int used = 0, firstUsed = -1;
  for (int i = 0; i < 12; i++, T += 900 * US) {
    d.observeMapping(1, c.minOff(T), c.mono(T));
    int64_t m = c.mono(T);
    if (d.addSample(m, REAL0 + T - m, 30000)) {
      used++;
      if (firstUsed < 0) firstUsed = i;
    }
  }
  TEST_ASSERT_EQUAL_INT((int)TimeDiscipline::DELAY_WINDOW - 1, firstUsed);
  TEST_ASSERT_EQUAL_INT(12 - firstUsed, used);
}

void test_no_mapping_no_model() {
  TimeDiscipline d;
  int64_t th;
  TEST_ASSERT_FALSE(d.addSample(1000, 2000, RTT));
  TEST_ASSERT_FALSE(d.monoToReal(1000, &th));
}

// ---- TimeVote ----
static const int64_t SEC = 1000000;
static const int64_t MS = 1000;
static const int64_t YEAR = 365LL * 86400 * SEC;
static const int64_t NOW = 1797700000LL * SEC; // 2026-12頃
static const int64_t FLOOR = 1797500000LL * SEC;

// NICTとほかの4つが数ms〜十数msの片寄りで一致: 支持4、反対なし
static void test_judge_all_agree() {
  TimeVote::Sample p = {0, 0, 12 * MS};
  TimeVote::Sample o[] = {{1, 1 * MS, 22 * MS}, {2, 8 * MS, 65 * MS}, {3, -3 * MS, 45 * MS}, {4, 2 * MS, 15 * MS}};
  TimeVote::Judgement j = TimeVote::judge(p, o, 4);
  TEST_ASSERT_EQUAL_UINT32(4, j.supporters);
  TEST_ASSERT_EQUAL_UINT32(0, j.opposers.count);
  TEST_ASSERT_TRUE(j.corroborated());
  TEST_ASSERT_FALSE(j.contradicted());
}

// NICTだけが1年先: 反対4、NICTは狂っている。替える先は反対の組で往復の一番短い源
static void test_judge_primary_wrong() {
  TimeVote::Sample p = {0, YEAR, 12 * MS};
  TimeVote::Sample o[] = {{1, 1 * MS, 22 * MS}, {2, 8 * MS, 65 * MS}, {3, -3 * MS, 45 * MS}, {4, 2 * MS, 15 * MS}};
  TimeVote::Judgement j = TimeVote::judge(p, o, 4);
  TEST_ASSERT_TRUE(j.contradicted());
  TEST_ASSERT_FALSE(j.corroborated());
  TEST_ASSERT_EQUAL_UINT32(4, j.opposers.count);
  TEST_ASSERT_EQUAL_UINT8(4, j.opposers.best);
  TEST_ASSERT_TRUE(TimeVote::agrees(j.opposers.theta, 0));
}

// NICTと、NICTを参照する源が一緒に狂っても、独立した3つが反対すれば狂っているとわかる(支持1、反対3)
static void test_judge_correlated_pair_wrong() {
  TimeVote::Sample p = {0, 300 * MS, 12 * MS};
  TimeVote::Sample o[] = {{1, 301 * MS, 13 * MS}, {2, 8 * MS, 65 * MS}, {3, -3 * MS, 45 * MS}, {4, 2 * MS, 15 * MS}};
  TimeVote::Judgement j = TimeVote::judge(p, o, 4);
  TEST_ASSERT_EQUAL_UINT32(1, j.supporters);
  TEST_ASSERT_EQUAL_UINT32(3, j.opposers.count);
  TEST_ASSERT_TRUE(j.contradicted());
}

// NICTを基準にする: 1つ(海外など)だけが外れても、NICTは狂っていない。支持があれば裏付けあり
static void test_judge_single_outlier_does_not_override() {
  TimeVote::Sample p = {0, 0, 12 * MS};
  TimeVote::Sample o[] = {{1, 1 * MS, 22 * MS}, {3, 5 * SEC, 45 * MS}};
  TimeVote::Judgement j = TimeVote::judge(p, o, 2);
  TEST_ASSERT_FALSE(j.contradicted());
  TEST_ASSERT_TRUE(j.corroborated());
  // 2つ同士が互いに反対でまとまらない(ばらばら)なら反対の組にならない
  TimeVote::Sample o2[] = {{1, 2 * SEC, 22 * MS}, {3, 5 * SEC, 45 * MS}};
  j = TimeVote::judge(p, o2, 2);
  TEST_ASSERT_FALSE(j.contradicted());
  TEST_ASSERT_FALSE(j.corroborated());
  // 反対2・支持2は同数なのでNICTのまま
  TimeVote::Sample o3[] = {{1, 1 * MS, 22 * MS}, {4, 2 * MS, 15 * MS}, {2, 3 * SEC, 65 * MS}, {3, 3 * SEC, 45 * MS}};
  j = TimeVote::judge(p, o3, 4);
  TEST_ASSERT_FALSE(j.contradicted());
}

// ほかの源が答えない(回線が怪しい): 裏付けなし、反対なし
static void test_judge_no_others() {
  TimeVote::Sample p = {0, 0, 12 * MS};
  TimeVote::Judgement j = TimeVote::judge(p, nullptr, 0);
  TEST_ASSERT_FALSE(j.corroborated());
  TEST_ASSERT_FALSE(j.contradicted());
  TEST_ASSERT_EQUAL_UINT32(0, TimeVote::largestCluster(nullptr, 0).count);
}

// NICTが答えないとき: ほかが互いに一致すれば回線は生きている、1つだけならそうとは言えない
static void test_cluster_network_ok() {
  TimeVote::Sample o[] = {{1, 1 * MS, 22 * MS}, {2, 8 * MS, 65 * MS}, {4, 2 * MS, 15 * MS}};
  TimeVote::Cluster c = TimeVote::largestCluster(o, 3);
  TEST_ASSERT_EQUAL_UINT32(3, c.count);
  TEST_ASSERT_EQUAL_UINT8(4, c.best);
  TEST_ASSERT_EQUAL_INT64(2 * MS, c.theta);
  TimeVote::Sample one[] = {{4, 2 * MS, 15 * MS}};
  TEST_ASSERT_TRUE(TimeVote::largestCluster(one, 1).count < TimeVote::MIN_NET_OK);
}

// 往復の長い測定は、その半分まで片寄りうるので一致の幅を広げる(台湾へ往復198ms・差-71msの実例)
static void test_vote_long_delay_widens_tolerance() {
  TEST_ASSERT_FALSE(TimeVote::agrees(0, 120 * MS));
  TEST_ASSERT_TRUE(TimeVote::agrees(0, 120 * MS, 200 * MS));
  TimeVote::Sample p = {4, 0, 11 * MS};
  TimeVote::Sample o[] = {{0, -30 * SEC, 14 * MS}, {1, -5 * MS, 40 * MS}, {2, -71 * MS, 198 * MS}};
  TimeVote::Judgement j = TimeVote::judge(p, o, 3);
  TEST_ASSERT_EQUAL_UINT32(2, j.supporters);
  TEST_ASSERT_FALSE(j.contradicted());
  // 1秒の飛びは往復が長くても見分ける
  TEST_ASSERT_FALSE(TimeVote::agrees(0, SEC, 400 * MS));
}

static void test_step_small_always() {
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW + 3 * MS, false, FLOOR) == TimeVote::Step::Set);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW - 999 * MS, false, FLOOR) == TimeVote::Step::Set);
}

// 1秒以上は合意と一致するときだけ
static void test_step_large_needs_consensus() {
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW - 30 * SEC, false, FLOOR) == TimeVote::Step::HoldUnconfirmed);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW - 30 * SEC, true, FLOOR) == TimeVote::Step::Set);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW + 30 * SEC, true, FLOOR) == TimeVote::Step::Set);
}

// 時刻が合った後、1000秒を超えて未来へは合意があっても動かさない(過去へは合意があれば動かす)
static void test_step_panic_forward() {
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW + YEAR, true, FLOOR) == TimeVote::Step::HoldPanic);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW + 999 * SEC, true, FLOOR) == TimeVote::Step::Set);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, NOW, NOW - 2000 * SEC, true, FLOOR) == TimeVote::Step::Set);
}

// 起動直後は合意と一致するときだけ。どんな場合もビルド日より前には合わせない
static void test_step_first_and_floor() {
  TEST_ASSERT_TRUE(TimeVote::judgeStep(false, 5 * SEC, NOW, false, FLOOR) == TimeVote::Step::HoldUnconfirmed);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(false, 5 * SEC, NOW, true, FLOOR) == TimeVote::Step::Set);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(false, 5 * SEC, FLOOR - SEC, true, FLOOR) == TimeVote::Step::HoldFloor);
  TEST_ASSERT_TRUE(TimeVote::judgeStep(true, FLOOR + 10 * SEC, FLOOR - SEC, true, FLOOR) == TimeVote::Step::HoldFloor);
}

static void test_build_date_floor() {
  TEST_ASSERT_EQUAL_INT64(1797724800LL - 86400, TimeVote::buildDateFloorSec("Dec 20 2026")); // 2026-12-20 00:00 UTC の前日
  TEST_ASSERT_EQUAL_INT64(1767225600LL - 86400, TimeVote::buildDateFloorSec("Jan  1 2026"));
  TEST_ASSERT_EQUAL_INT64(0, TimeVote::buildDateFloorSec("???"));
}

int main(int, char **) {
  UNITY_BEGIN();
  RUN_TEST(test_offset_delay_symmetric);
  RUN_TEST(test_offset_delay_asymmetric_is_half);
  RUN_TEST(test_request_and_response_roundtrip);
  RUN_TEST(test_response_rejections);
  RUN_TEST(test_tracks_tcxo_rate_between_samples);
  RUN_TEST(test_holdover_without_samples);
  RUN_TEST(test_remap_keeps_time_continuous);
  RUN_TEST(test_outlier_rejected_then_restart);
  RUN_TEST(test_slow_samples_not_used);
  RUN_TEST(test_first_slow_sample_dropped_later);
  RUN_TEST(test_delay_limit_follows_path_change);
  RUN_TEST(test_no_mapping_no_model);
  RUN_TEST(test_judge_all_agree);
  RUN_TEST(test_judge_primary_wrong);
  RUN_TEST(test_judge_correlated_pair_wrong);
  RUN_TEST(test_judge_single_outlier_does_not_override);
  RUN_TEST(test_judge_no_others);
  RUN_TEST(test_cluster_network_ok);
  RUN_TEST(test_vote_long_delay_widens_tolerance);
  RUN_TEST(test_step_small_always);
  RUN_TEST(test_step_large_needs_consensus);
  RUN_TEST(test_step_panic_forward);
  RUN_TEST(test_step_first_and_floor);
  RUN_TEST(test_build_date_floor);
  return UNITY_END();
}
