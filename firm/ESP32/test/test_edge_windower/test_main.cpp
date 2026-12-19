// EdgeWindower(エッジ1本ごとの記録から実時刻の1秒ごとの周波数を作る)と、EdgeFilter・extendCapture
// (キャプチャ割り込みでの判定)のユニットテスト。ESP32と同じ呼び方(50msおきにエッジを渡してemit())で確かめる。
//
// 実行: pio test -e native

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <unity.h>

#include <vector>

#include <EdgeFilter.h>
#include <EdgeWindower.h>

namespace {

constexpr uint32_t TICK = 10000000; // ESP32はキャプチャの80MHzを8で割って10MHzで渡す
constexpr int64_t  US = 1000000;
// 実時刻 − 単調な時計。整数秒にして、実時刻の秒の変わり目が単調な時計の秒の変わり目と同じになるようにする
constexpr int64_t  OFF_US = 1700000000LL * US;

struct SimEdge {
  double   t;       // 真の時刻(秒、単調な時計)
  double   arrival; // 割り込みで読んだ時刻(秒)
  uint64_t ts;
};

struct Gap { double a, b; };

double uniform() {
  return rand() / (double)RAND_MAX;
}

// 平均0・標準偏差sdの、ほぼ正規分布の値(一様乱数12個の和)
double gauss(double sd) {
  double s = 0;
  for (int i = 0; i < 12; i++) s += uniform();
  return (s - 6.0) * sd;
}

struct SimOpts {
  double freq = 60.0123;
  double t0 = 100.3;
  double dur = 30.0;
  double jitterSd = 0.0;        // エッジの時刻の揺れ(秒)
  double shiftAtSecond = 0.0;   // 秒の変わり目に一番近いエッジだけをずらす量(秒)
  std::vector<Gap> gaps;
  unsigned seed = 1;
};

std::vector<SimEdge> makeEdges(const SimOpts &o) {
  srand(o.seed);
  std::vector<SimEdge> out;
  for (long k = 0;; k++) {
    double t = o.t0 + k / o.freq;
    if (t >= o.t0 + o.dur) break;
    bool inGap = false;
    for (auto &g : o.gaps) {
      if (g.a <= t && t < g.b) inGap = true;
    }
    if (inGap) continue;
    double te = t + gauss(o.jitterSd);
    if (o.shiftAtSecond != 0.0 && fabs(t - floor(t + 0.5)) < 0.5 / o.freq) {
      te += o.shiftAtSecond;
    }
    // 割り込みは20〜50µs遅れて時刻を読む
    out.push_back({te, te + 20e-6 + 30e-6 * uniform(), (uint64_t)llround(te * TICK) + 987654321ULL});
  }
  return out;
}

struct Emitted { int64_t t; uint32_t f; };

void collect(int64_t t, uint32_t f, void *ctx) {
  static_cast<std::vector<Emitted> *>(ctx)->push_back({t, f});
}

// ESP32のmain.cppと同じく、50msおきに届いたエッジをEdgeFilterに通してEdgeWindowerに渡し、emit()する。
// jumpAt秒にjumpUsだけ実時刻を飛ばす(NTPで時刻を書き換えた)
std::vector<Emitted> run(EdgeWindower &w, const std::vector<SimEdge> &edges, double until,
                         double jumpAt = -1, int64_t jumpUs = 0) {
  std::vector<Emitted> out;
  EdgeFilter filt;
  filt.minTicks = 13 * TICK / 1000;
  filt.gapTicks = 30 * TICK / 1000;
  size_t i = 0;
  int64_t off = OFF_US;
  bool jumped = false;
  for (double now = 100.0; now < until; now += 0.05) {
    while (i < edges.size() && edges[i].arrival <= now) {
      uint32_t seg, n;
      if (filt.accept(edges[i].ts, &seg, &n)) {
        w.add(seg, n, edges[i].ts, (int64_t)llround(edges[i].arrival * US));
      }
      i++;
    }
    if (jumpAt >= 0 && !jumped && now >= jumpAt) {
      off += jumpUs;
      jumped = true;
      w.restart();
    }
    const int64_t mono = (int64_t)llround(now * US);
    w.emit(off, mono + off, collect, &out);
  }
  return out;
}

uint32_t truth(double f) {
  return (uint32_t)llround(f * 10000);
}

void test_constant_frequency_is_exact() {
  SimOpts o;
  auto edges = makeEdges(o);
  EdgeWindower w(TICK);
  auto out = run(w, edges, 132.0);
  TEST_ASSERT_GREATER_OR_EQUAL(27, out.size());
  for (size_t k = 0; k < out.size(); k++) {
    TEST_ASSERT_INT_WITHIN(1, truth(o.freq), out[k].f);
    if (k > 0) TEST_ASSERT_EQUAL_INT64(out[k - 1].t + 1, out[k].t); // tは1秒ずつ、欠けも重複も無い
  }
  // 最初の値は、区間の最初のK+1本を区切りに使わないので、2本目の区切りがとれる秒
  TEST_ASSERT_EQUAL_INT64(1700000000LL + 102, out[0].t);
  TEST_ASSERT_EQUAL_UINT32(0, w.stats().fitDropped);
}

// 区切りに来るエッジだけが100µsずれても(MEASUREMENT_NOTESの、Arduino版で値を上下に動かしていたずれ)、
// 当てはめで外されて値は動かない
void test_shifted_boundary_edge_is_dropped() {
  SimOpts o;
  o.shiftAtSecond = 100e-6;
  auto edges = makeEdges(o);
  EdgeWindower w(TICK);
  auto out = run(w, edges, 132.0);
  TEST_ASSERT_GREATER_OR_EQUAL(27, out.size());
  for (auto &e : out) TEST_ASSERT_INT_WITHIN(1, truth(o.freq), e.f);
  TEST_ASSERT_GREATER_OR_EQUAL(27, w.stats().fitDropped);
  TEST_ASSERT_EQUAL_UINT32(0, w.stats().fitFallback);
}

// エッジ1本あたり9µsの揺れ(MEASUREMENT_NOTESの見積もり)。区切りの2本だけで決めると1秒の値の標準偏差は
// 約7.6(60×√2×9µs)。前後12本の当てはめで約1.5まで下がる見込み
void test_jitter_is_averaged() {
  SimOpts o;
  o.jitterSd = 9e-6;
  o.dur = 300.0;
  o.seed = 7;
  auto edges = makeEdges(o);
  EdgeWindower w(TICK);
  auto out = run(w, edges, 402.0);
  TEST_ASSERT_GREATER_OR_EQUAL(290, out.size());
  double s = 0, ss = 0;
  for (auto &e : out) {
    double d = (double)e.f - truth(o.freq);
    s += d;
    ss += d * d;
  }
  const double mean = s / out.size();
  const double sd = sqrt(ss / out.size() - mean * mean);
  printf("jitter 9us: mean=%.2f sd=%.2f n=%u\n", mean, sd, (unsigned)out.size());
  TEST_ASSERT_TRUE(fabs(mean) < 0.5);
  TEST_ASSERT_TRUE(sd < 2.5);
}

// 信号が途切れた前後の秒は出さず、値を作らない
void test_gap_skips_seconds() {
  SimOpts o;
  o.gaps = {{110.2, 110.7}};
  auto edges = makeEdges(o);
  EdgeWindower w(TICK);
  auto out = run(w, edges, 132.0);
  for (auto &e : out) {
    TEST_ASSERT_INT_WITHIN(1, truth(o.freq), e.f);
    // 110秒は区切りのエッジ(110.0秒)の後ろにK+1本が揃わない(区間の最後)。111秒は窓が信号断にかかる。
    // 112秒の窓[111, 112]は信号が戻った後の区間だけで作れる(111秒の区切りの前に同じ区間のエッジが18本ある)
    TEST_ASSERT_TRUE(e.t != 1700000000LL + 110 && e.t != 1700000000LL + 111);
  }
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().tailDrop);
  TEST_ASSERT_EQUAL_UINT32(1, w.stats().segBreak);
  TEST_ASSERT_GREATER_OR_EQUAL(25, out.size());
}

// 実時刻が1時間飛んでも(NTPで時刻を書き換えた)、restart()の後は新しい秒で区切り続ける
void test_restart_after_clock_jump() {
  SimOpts o;
  auto edges = makeEdges(o);
  EdgeWindower w(TICK);
  auto out = run(w, edges, 132.0, 115.0, 3600LL * US);
  size_t after = 0;
  for (auto &e : out) {
    TEST_ASSERT_INT_WITHIN(1, truth(o.freq), e.f);
    if (e.t > 1700000000LL + 3600) after++;
  }
  TEST_ASSERT_GREATER_OR_EQUAL(14, after);
  TEST_ASSERT_TRUE(w.stats().noBoundary < 5); // 飛んだ1時間を1秒ずつたどらない
}

void test_filter_rejects_noise_and_opens_segments() {
  EdgeFilter f;
  f.minTicks = 13 * 80000;
  f.gapTicks = 30 * 80000;
  const uint64_t P = 80000000 / 60;
  uint32_t seg, n;
  TEST_ASSERT_TRUE(f.accept(1000, &seg, &n));
  TEST_ASSERT_EQUAL_UINT32(1, seg);
  TEST_ASSERT_FALSE(f.accept(1000 + 2 * 80000, &seg, &n)); // 2ms後のノイズ
  TEST_ASSERT_TRUE(f.accept(1000 + P, &seg, &n));
  TEST_ASSERT_EQUAL_UINT32(1, n);
  TEST_ASSERT_TRUE(f.accept(1000 + 3 * P, &seg, &n)); // 1本取りこぼした → 区間を変える
  TEST_ASSERT_EQUAL_UINT32(2, seg);
  TEST_ASSERT_EQUAL_UINT32(0, n);
  TEST_ASSERT_EQUAL_UINT32(1, f.rejected);
  TEST_ASSERT_EQUAL_UINT32(2, f.segments);
}

void test_extend_capture_counts_wraps() {
  // ふつうの間隔: 32ビットの差だけ
  TEST_ASSERT_EQUAL_UINT64(5000000000ULL + 1333333, extendCapture(5000000000ULL, 0xFFFF0000u, 1000, 0xFFFF0000u + 1333333, 1000 + 16667, 80));
  // 100秒空いた(80MHzで約1.86周): 経過時間から周回を足す
  const uint64_t elapsed = 100ULL * 80000000ULL + 12345;
  const uint32_t cap = (uint32_t)(0x10000000u + elapsed);
  TEST_ASSERT_EQUAL_UINT64(7000000000ULL + elapsed, extendCapture(7000000000ULL, 0x10000000u, 0, cap, 100000000 + 40, 80));
}

} // namespace

void setUp() {}
void tearDown() {}

int main(int, char **) {
  UNITY_BEGIN();
  RUN_TEST(test_constant_frequency_is_exact);
  RUN_TEST(test_shifted_boundary_edge_is_dropped);
  RUN_TEST(test_jitter_is_averaged);
  RUN_TEST(test_gap_skips_seconds);
  RUN_TEST(test_restart_after_clock_jump);
  RUN_TEST(test_filter_rejects_noise_and_opens_segments);
  RUN_TEST(test_extend_capture_counts_wraps);
  return UNITY_END();
}
