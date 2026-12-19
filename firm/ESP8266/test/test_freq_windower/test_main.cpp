// FreqWindower(累計報告からESP8266の秒ごとの周波数を作る)のユニットテスト。
// Python送信の ../../CH32V003/host/test_windower.py と同じ場面を、ESP8266と同じ呼び方
// (毎秒emit()、NTP同期前は仮の秒、同期したらrebase())で確かめる。
//
// 実行: pio test -e native

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unity.h>

#include <vector>

#include "../../src/FreqWindower.h"

namespace {

constexpr uint32_t TICK = 1500000;
constexpr int64_t  US = 1000000;

struct SimRep {
  double   arrival; // 届いた時刻(秒、単調な時計)
  uint32_t seg, n, ts;
  double   edge;    // エッジの真の時刻(秒)
};

struct Gap { double a, b; };

// 真の時刻tで来るエッジから、6周期ごとの報告を作る(windower.pyのmake_reportsと同じ)。gaps中はエッジ無し
std::vector<SimRep> makeReports(double freq = 60.0, double t0 = 100.3, double dur = 30.0, uint32_t ts0 = 123456,
                                std::vector<Gap> gaps = {}, double lat = 0.004, double jitter = 0.002, unsigned seed = 1,
                                double chirp = 0.0) {
  srand(seed);
  std::vector<SimRep> out;
  uint32_t seg = 1, n = 0;
  bool     havePrev = false;
  double   prevT = 0;
  // chirp(Hz/秒)を与えると、周波数がfreqから一定の速さで変わっていく(各周期の長さはその周期の始まりの周波数で決める)
  double tc = t0;
  for (long k = 0;; k++) {
    double t = chirp != 0.0 ? tc : t0 + k / freq;
    tc = t + 1.0 / (freq + chirp * (t - t0));
    if (t >= t0 + dur) break;
    bool inGap = false;
    for (auto &g : gaps) {
      if (g.a <= t && t < g.b) inGap = true;
    }
    if (inGap) continue;
    if (havePrev && t - prevT > 0.030) {
      seg++;
      n = 0;
    } else if (havePrev) {
      n++;
    }
    havePrev = true;
    prevT = t;
    if (n % 6 == 0) {
      uint32_t ts = (uint32_t)(ts0 + (uint64_t)llround((t - t0) * TICK));
      out.push_back({t + lat + jitter * rand() / (double)RAND_MAX, seg, n, ts, t});
    }
  }
  return out;
}

struct Out { int64_t t; uint32_t f; };

void collect(int64_t t, uint32_t f, void *ctx) {
  static_cast<std::vector<Out> *>(ctx)->push_back({t, f});
}

// 到着順にadd()し、時計の秒が変わるたびに(+0.02秒)emit()する。offは実時刻−単調な時計(秒)
std::vector<Out> run(FreqWindower &w, const std::vector<SimRep> &reps, double endSec, double off = 0.0,
                     double stallFrom = -1, double stallTo = -1) {
  std::vector<Out> out;
  size_t i = 0;
  for (long sec = (long)floor(reps[0].arrival) + 1; sec <= endSec; sec++) {
    double now = sec + 0.02;
    if (stallFrom <= now && now < stallTo) continue; // 処理が止まっている
    while (i < reps.size() && reps[i].arrival <= now) {
      double arr = reps[i].arrival;
      if (stallFrom <= arr && arr < stallTo) arr = stallTo; // 止まっていた間の分はまとめて届く
      w.add(reps[i].seg, reps[i].n, reps[i].ts, (int64_t)llround(arr * US));
      i++;
    }
    w.emit((int64_t)llround(off * US), (int64_t)llround((now + off) * US), collect, &out);
  }
  return out;
}

void expectConsecutive(const std::vector<Out> &out) {
  TEST_ASSERT_TRUE(out.size() > 0);
  for (size_t i = 1; i < out.size(); i++) {
    TEST_ASSERT_EQUAL_INT64(out[i - 1].t + 1, out[i].t);
  }
}

void expectAllNear(const std::vector<Out> &out, uint32_t expect, uint32_t delta) {
  for (auto &o : out) {
    TEST_ASSERT_UINT32_WITHIN_MESSAGE(delta, expect, o.f, "freq");
  }
}

bool has(const std::vector<Out> &out, int64_t t) {
  for (auto &o : out) {
    if (o.t == t) return true;
  }
  return false;
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

void test_every_second_once(void) {
  FreqWindower w;
  auto out = run(w, makeReports(59.987, 100.3, 40), 140);
  expectConsecutive(out);
  TEST_ASSERT_TRUE(out.front().t <= 103);
  TEST_ASSERT_TRUE(out.back().t >= 138);
  expectAllNear(out, 599870, 2);
}

void test_integer_rounding(void) {
  // 59周期 / 1500001tick → 59*1.5e6*1e4/1500001 = 589999.6 → 590000
  FreqWindower w;
  std::vector<SimRep> reps;
  for (int k = 0; k <= 30; k++) {
    reps.push_back({100.3 + k * 0.1 + 0.004, 1, (uint32_t)(k * 6), (uint32_t)llround(k * 150000.0), 0});
  }
  auto out = run(w, reps, 104);
  expectAllNear(out, 600000, 0);
}

void test_ts_wrap(void) {
  FreqWindower w;
  auto out = run(w, makeReports(60.0, 100.3, 20, 0xFFFFFFFFu - 5 * TICK), 120);
  expectConsecutive(out);
  expectAllNear(out, 600000, 2);
}

void test_signal_gap(void) {
  FreqWindower w;
  auto out = run(w, makeReports(60.0, 100.3, 30, 123456, {{110.5, 113.2}}), 130);
  expectAllNear(out, 600000, 2);
  TEST_ASSERT_FALSE(has(out, 112));
  TEST_ASSERT_FALSE(has(out, 113));
  TEST_ASSERT_TRUE(has(out, 110));
  TEST_ASSERT_TRUE(has(out, 116));
}

void test_short_gap_changes_seg(void) {
  FreqWindower w;
  auto out = run(w, makeReports(60.0, 100.3, 20, 123456, {{110.40, 110.43}}), 120);
  expectAllNear(out, 600000, 2);
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().segBreak);
}

void test_host_stall_keeps_boundaries(void) {
  // ESP8266の処理が2.5秒止まって報告がまとめて届いても、区切りは推定時刻で決まるので欠けない
  FreqWindower w;
  auto out = run(w, makeReports(60.0, 100.3, 30), 130, 0.0, 110.5, 113.0);
  expectConsecutive(out);
  expectAllNear(out, 600000, 2);
  TEST_ASSERT_EQUAL_UINT32(0, w.stats().trimmed);
}

void test_reboot_without_boot_line(void) {
  auto a = makeReports(60.0, 100.3, 10);
  auto b = makeReports(60.0, 111.0, 10, 777); // 再起動でseg=1、tsも別の値から
  a.insert(a.end(), b.begin(), b.end());
  FreqWindower w;
  auto out = run(w, a, 125);
  expectAllNear(out, 600000, 2);
  for (size_t i = 1; i < out.size(); i++) {
    TEST_ASSERT_TRUE(out[i - 1].t < out[i].t);
  }
  TEST_ASSERT_TRUE(has(out, 120));
}

void test_shifted_edge_is_not_used(void) {
  // 区間の途中で1つの報告のパルスが4ms遅れた。それを区切りにする秒と次の秒は出さない
  auto reps = makeReports(60.0, 100.3, 20);
  size_t k = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (fabs(reps[i].edge - 110.0) < fabs(reps[k].edge - 110.0)) k = i;
  }
  reps[k].ts += 6000;
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_FALSE(has(out, 110));
  TEST_ASSERT_FALSE(has(out, 111));
  TEST_ASSERT_TRUE(has(out, 109));
  TEST_ASSERT_TRUE(has(out, 112));
  TEST_ASSERT_EQUAL_UINT32(2, w.stats().badEdge);
  expectAllNear(out, 600000, 0);
}

void test_run_of_shifted_reports_is_not_used(void) {
  // ずれた報告が3つ続いた(50Hz地域で実測した形: 余計なパルスを有効エッジにして約9.4ms早い)。
  // 区切りの前後もずれているので、前後と比べるだけでは見逃す。区切りから区切りまでの長さで捨てる
  auto reps = makeReports(60.0, 100.3, 20);
  size_t k = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (fabs(reps[i].edge - 110.0) < fabs(reps[k].edge - 110.0)) k = i;
  }
  for (size_t j = k - 1; j <= k + 1; j++) {
    reps[j].ts -= 14100;
  }
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_FALSE(has(out, 110));
  TEST_ASSERT_FALSE(has(out, 111));
  TEST_ASSERT_TRUE(has(out, 109));
  TEST_ASSERT_TRUE(has(out, 112));
  expectAllNear(out, 600000, 0);
}

void test_extra_cycle_between_boundaries_is_not_used(void) {
  // 区切りと区切りの間で余計なパルスを1周期として数えた(50Hz地域で実測、+1Hz相当)。
  // 区切りの報告自体はずれていないので、前後と比べるだけでは見逃す
  auto reps = makeReports(60.0, 100.3, 20);
  for (auto &r : reps) {
    if (r.edge > 109.5) r.n += 1;
  }
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_FALSE(has(out, 110));
  TEST_ASSERT_TRUE(has(out, 109));
  TEST_ASSERT_TRUE(has(out, 111));
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().badEdge);
  expectAllNear(out, 600000, 0);
}

void test_50hz_site_level_jitter_is_accepted(void) {
  // 50Hz地域の明け方に実測した大きさの揺れ(1つの報告が+400tick、前後差で約800tick)では区切りを捨てない
  auto reps = makeReports(60.0, 100.3, 20);
  size_t k = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (fabs(reps[i].edge - 110.0) < fabs(reps[k].edge - 110.0)) k = i;
  }
  reps[k].ts += 400;
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_TRUE(has(out, 110));
  TEST_ASSERT_TRUE(has(out, 111));
  TEST_ASSERT_EQUAL_UINT32(0, w.stats().badEdge);
}

void test_last_report_before_gap_is_not_used(void) {
  auto reps = makeReports(60.0, 100.3, 20, 123456, {{110.01, 114.0}});
  size_t last = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (reps[i].edge < 110.01) last = i;
  }
  TEST_ASSERT_TRUE(fabs(reps[last].edge - 110.0) < 0.05);
  reps[last].ts += 200; // 約130µs遅れたエッジ
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_FALSE(has(out, 110));
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().tailDrop);
  expectAllNear(out, 600000, 0);
  TEST_ASSERT_TRUE(has(out, 109));
  TEST_ASSERT_TRUE(has(out, 116));
}

void test_small_jitter_is_accepted(void) {
  auto reps = makeReports(60.0, 100.3, 20);
  srand(3);
  for (auto &r : reps) {
    r.ts += (uint32_t)(rand() % 61) - 30;
  }
  FreqWindower w;
  auto out = run(w, reps, 121);
  TEST_ASSERT_EQUAL_UINT32(0, w.stats().badEdge);
  expectAllNear(out, 600000, 30); // 両端±30tick = 最大約0.0024Hz
}

// 区切りの報告の後ろに同じ区間の報告が BOUNDARY_FIT_K+1 件(当てはめに使う分と、それが区間の最後でないことを
// 確かめる1件)届くまで、(または待ち時間切れまで)その秒は決めない。k=0(以前の方式)なら1件
void waitsFor(uint32_t fitK) {
  auto reps = makeReports(60.0, 100.3, 10);
  FreqWindower w(fitK);
  std::vector<Out> out;
  size_t upto = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (reps[i].edge < 105.01) upto = i;
  }
  for (size_t i = 0; i <= upto; i++) {
    w.add(reps[i].seg, reps[i].n, reps[i].ts, (int64_t)llround(reps[i].arrival * US));
  }
  for (size_t j = 1; j <= fitK + 1; j++) {
    w.emit(0, (int64_t)llround((reps[upto + j - 1].arrival + 0.001) * US), collect, &out);
    TEST_ASSERT_FALSE(has(out, 105));
    w.add(reps[upto + j].seg, reps[upto + j].n, reps[upto + j].ts, (int64_t)llround(reps[upto + j].arrival * US));
  }
  w.emit(0, (int64_t)llround((reps[upto + fitK + 1].arrival + 0.001) * US), collect, &out);
  TEST_ASSERT_TRUE(has(out, 105));
}

void test_waits_for_next_reports(void) {
  waitsFor(FreqWindower::BOUNDARY_FIT_K);
}

void test_k0_waits_for_one_report(void) {
  waitsFor(0);
}

size_t nearestTo(const std::vector<SimRep> &reps, double t) {
  size_t k = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (fabs(reps[i].edge - t) < fabs(reps[k].edge - t)) k = i;
  }
  return k;
}

uint32_t valueAt(const std::vector<Out> &out, int64_t t) {
  for (auto &o : out) {
    if (o.t == t) return o.f;
  }
  TEST_FAIL_MESSAGE("no value");
  return 0;
}

void test_fit_thins_out_shifted_boundary(void) {
  // 区切りの報告が30tick(20µs)ずれたとき、当てはめると誤差が約1/5になる
  auto reps = makeReports(60.0, 100.3, 20, 123456, {}, 0.004, 0.002);
  for (auto &r : reps) r.arrival = r.edge + 0.004; // 区切りに選ぶ報告を揺らさない
  reps[nearestTo(reps, 110.0)].ts += 30;
  FreqWindower w0(0), w2;
  auto o0 = run(w0, reps, 121);
  auto o2 = run(w2, reps, 121);
  TEST_ASSERT_INT32_WITHIN(1, -12, (int32_t)valueAt(o0, 110) - 600000);
  TEST_ASSERT_INT32_WITHIN(1, 12, (int32_t)valueAt(o0, 111) - 600000);
  TEST_ASSERT_INT32_WITHIN(3, 0, (int32_t)valueAt(o2, 110) - 600000);
  TEST_ASSERT_INT32_WITHIN(3, 0, (int32_t)valueAt(o2, 111) - 600000);
  TEST_ASSERT_EQUAL_UINT32(0, w2.stats().fitFallback);
}

void test_far_shifted_neighbor_is_not_fitted(void) {
  // 区切りの隣の報告がノイズのパルスで約9.5ms早い(50Hz地域で実測した形)。当てはめに入れると区切りが
  // 引きずられるので、残差で見つけて当てはめをやめる(wFitX)。外れた値は出さない
  for (double freq : {50.0, 60.0}) {
    for (int side : {-1, 1, 2}) {
      auto reps = makeReports(freq, 100.3, 20);
      reps[nearestTo(reps, 110.0) + side].ts -= 14250;
      FreqWindower w;
      auto out = run(w, reps, 121);
      TEST_ASSERT_TRUE(w.stats().fitFallback > 0);
      expectAllNear(out, (uint32_t)(freq * 10000), 3);
    }
  }
}

void test_shifted_first_and_last_reports_are_not_fitted(void) {
  // 抜き差しで区間の最初の報告が+4000tick、最後の報告が+200tickずれた。区切りにも当てはめにも使わない
  auto reps = makeReports(60.0, 100.3, 20, 123456, {{110.01, 114.0}});
  size_t last = 0, first = 0;
  for (size_t i = 0; i < reps.size(); i++) {
    if (reps[i].edge < 110.01) last = i;
  }
  first = last + 1;
  reps[last].ts += 200;
  reps[first].ts += 4000;
  FreqWindower w;
  auto out = run(w, reps, 121);
  expectAllNear(out, 600000, 3);
  TEST_ASSERT_TRUE(has(out, 109));
  TEST_ASSERT_TRUE(has(out, 117));
}

void test_reports_resuming_after_wait_timeout_give_no_bad_value(void) {
  // 区切りの報告の後ろの報告が待ち時間(2秒)を過ぎても渡されず、区間の最後として扱った後に、同じ区間の
  // 報告がまとめて渡される。次の秒はその報告から数えるが、外れた値を出さない
  for (uint32_t k : {0u, FreqWindower::BOUNDARY_FIT_K}) {
    auto reps = makeReports(60.0, 100.3, 30);
    FreqWindower w(k);
    std::vector<Out> out;
    size_t i = 0;
    for (long sec = 101; sec < 135; sec++) {
      double now = sec + 0.02;
      if (!(110.1 <= now && now < 112.5)) { // この間は報告が渡されず、emit()だけ呼ばれる
        while (i < reps.size() && reps[i].arrival <= now) {
          w.add(reps[i].seg, reps[i].n, reps[i].ts, (int64_t)llround(reps[i].arrival * US));
          i++;
        }
      }
      w.emit(0, (int64_t)llround(now * US), collect, &out);
    }
    TEST_ASSERT_TRUE(w.stats().tailDrop > 0);
    TEST_ASSERT_TRUE(out.size() > 20);
    expectAllNear(out, 600000, 3);
  }
}

// NTP同期前は仮の秒(単調な時計の秒)で出し、同期したらrebase()して実時刻で続ける。
// 仮の秒はMqttUplinkのprovisionalToRealSec()(四捨五入)で付け替えられる。付け替えた後のtが
// 欠けも重複もなく続くこと(同期のずれの端数をいろいろ変えて試す)
void test_presync_rebase_is_continuous(void) {
  for (int frac = 0; frac < 20; frac++) {
    const double  off = 1795600000.0 + frac * 0.05 + 0.013;
    const int64_t offUs = (int64_t)llround(off * US);
    auto reps = makeReports(60.0, 100.3, 40, 123456, {}, 0.004, 0.002, (unsigned)frac + 1);
    FreqWindower w;
    std::vector<Out> provisional, real;
    size_t i = 0;
    const double syncAt = 118.37; // 同期した単調な時計の時刻
    bool synced = false;
    for (long sec = 101; sec <= 140; sec++) {
      double now = sec + 0.02;
      while (i < reps.size() && reps[i].arrival <= now) {
        w.add(reps[i].seg, reps[i].n, reps[i].ts, (int64_t)llround(reps[i].arrival * US));
        i++;
      }
      if (!synced && now >= syncAt) {
        synced = true;
        w.rebase(offUs);
      }
      if (synced) {
        w.emit(offUs, (int64_t)llround((now + off) * US), collect, &real);
      } else {
        w.emit(0, (int64_t)llround(now * US), collect, &provisional);
      }
    }
    std::vector<Out> all;
    for (auto &p : provisional) {
      // MqttUplink.hのprovisionalToRealSec()と同じ式
      int64_t realT = ((int64_t)p.t * US + offUs + US / 2) / US;
      all.push_back({realT, p.f});
    }
    all.insert(all.end(), real.begin(), real.end());
    TEST_ASSERT_TRUE(provisional.size() >= 15);
    TEST_ASSERT_TRUE(real.size() >= 15);
    expectConsecutive(all);
    expectAllNear(all, 600000, 2);
  }
}

// 周波数が一定の速さで変わるとき、出した値と真の窓[N−1, N](推定時刻で。遅れlatの分だけ真の時刻より後)の
// 平均周波数との差(×10000)の最大。windower.pyの_chirp_errors()と同じ
double chirpMaxError(bool interpolate, double freq, double chirp) {
  const double lat = 0.004, t0 = 100.3;
  FreqWindower w(FreqWindower::BOUNDARY_FIT_K, interpolate);
  auto out = run(w, makeReports(freq, t0, 40, 123456, {}, lat, 0.0, 1, chirp), 140);
  TEST_ASSERT_TRUE(out.size() > 30);
  double mx = 0;
  for (auto &o : out) {
    double mid = o.t - 0.5 - lat - 0.5 / freq; // 周波数は半周期遅れた時刻の値(makeReportsの作り方)
    double e = fabs((double)o.f - (freq + chirp * (mid - t0)) * 10000);
    if (e > mx) mx = e;
  }
  return mx;
}

void test_interpolated_window_is_exactly_one_second(void) {
  // 区切りを秒Nへ補間すれば、周波数が変わっていても窓は[N−1, N]の平均になる。補間しないと最大±0.05秒ずれる
  TEST_ASSERT_TRUE(chirpMaxError(true, 60.0, 0.05) <= 1.5);
  TEST_ASSERT_TRUE(chirpMaxError(false, 60.0, 0.05) > 10);
}

void test_interpolated_window_50hz(void) {
  TEST_ASSERT_TRUE(chirpMaxError(true, 50.0, 0.05) <= 1.5);
  TEST_ASSERT_TRUE(chirpMaxError(false, 50.0, 0.05) > 10);
}

void test_interpolated_window_near_60hz_has_no_lasting_offset(void) {
  TEST_ASSERT_TRUE(chirpMaxError(true, 60.0, 0.002) < 1.0);
}

void test_interpolation_with_fit_fallback(void) {
  // 区切りの報告の次の報告が1ms遅れていて当てはめをやめても、中央値の傾きで補間して値は正しい
  auto reps = makeReports(60.0, 100.3, 20, 123456, {}, 0.004, 0.0);
  size_t k = 0;
  while (fabs(reps[k].edge - 110.0) >= 0.06) k++;
  reps[k + 1].ts += 1500;
  FreqWindower w;
  auto out = run(w, reps, 125);
  TEST_ASSERT_TRUE(w.stats().fitFallback > 0);
  for (auto &o : out) {
    if (o.t == 109 || o.t == 112 || o.t == 113) {
      TEST_ASSERT_UINT32_WITHIN(1, 600000, o.f);
    }
  }
  TEST_ASSERT_TRUE(has(out, 109) && has(out, 112) && has(out, 113));
}

void test_mapping_jump_falls_back_to_report_boundaries(void) {
  // 実時刻との対応が途中で0.3秒飛んだ秒は、補間した窓が1秒から外れるので、区切りの報告の位置で区切った値を出す
  auto reps = makeReports(60.0, 100.3, 30, 123456, {}, 0.004, 0.0);
  FreqWindower w;
  std::vector<Out> out;
  size_t i = 0;
  for (long sec = 101; sec <= 130; sec++) {
    double now = sec + 0.02;
    while (i < reps.size() && reps[i].arrival <= now) {
      w.add(reps[i].seg, reps[i].n, reps[i].ts, (int64_t)llround(reps[i].arrival * US));
      i++;
    }
    double off = sec >= 115 ? 0.3 : 0.0;
    w.emit((int64_t)llround(off * US), (int64_t)llround((now + off) * US), collect, &out);
  }
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().interpFallback);
  expectConsecutive(out);
  expectAllNear(out, 600000, 1);
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_every_second_once);
  RUN_TEST(test_integer_rounding);
  RUN_TEST(test_ts_wrap);
  RUN_TEST(test_signal_gap);
  RUN_TEST(test_short_gap_changes_seg);
  RUN_TEST(test_host_stall_keeps_boundaries);
  RUN_TEST(test_reboot_without_boot_line);
  RUN_TEST(test_shifted_edge_is_not_used);
  RUN_TEST(test_50hz_site_level_jitter_is_accepted);
  RUN_TEST(test_run_of_shifted_reports_is_not_used);
  RUN_TEST(test_extra_cycle_between_boundaries_is_not_used);
  RUN_TEST(test_last_report_before_gap_is_not_used);
  RUN_TEST(test_small_jitter_is_accepted);
  RUN_TEST(test_waits_for_next_reports);
  RUN_TEST(test_k0_waits_for_one_report);
  RUN_TEST(test_fit_thins_out_shifted_boundary);
  RUN_TEST(test_far_shifted_neighbor_is_not_fitted);
  RUN_TEST(test_shifted_first_and_last_reports_are_not_fitted);
  RUN_TEST(test_reports_resuming_after_wait_timeout_give_no_bad_value);
  RUN_TEST(test_presync_rebase_is_continuous);
  RUN_TEST(test_interpolated_window_is_exactly_one_second);
  RUN_TEST(test_interpolated_window_50hz);
  RUN_TEST(test_interpolated_window_near_60hz_has_no_lasting_offset);
  RUN_TEST(test_interpolation_with_fit_fallback);
  RUN_TEST(test_mapping_jump_falls_back_to_report_boundaries);
  return UNITY_END();
}
