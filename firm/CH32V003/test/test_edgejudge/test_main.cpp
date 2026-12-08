// EdgeJudge(エッジのずれの判定)のユニットテスト。
// 実行: pio test -e native
// 周期は1.5MHzのティック(60Hzで25000)。ばらつきは決まった擬似乱数で作る。

#include <unity.h>

#include "../../src/EdgeJudge.h"

namespace {

uint32_t s_rng = 12345;

// -amp..+amp の一様な整数
int32_t jitter(int32_t amp) {
  s_rng = s_rng * 1103515245u + 12345u;
  return (int32_t)((s_rng >> 8) % (uint32_t)(2 * amp + 1)) - amp;
}

// 学習が済むまで通常の周期を入れる。判定できるようになったらtrue
bool learn(EdgeJudge *ej, int32_t amp) {
  uint32_t dev;
  for (int i = 0; i < EJ_RING_SIZE + EJ_WARMUP; i++) {
    if (edgeJudgePeriod(ej, (uint32_t)(25000 + jitter(amp)), &dev) != EJ_NOT_READY) {
      return false; // 早すぎる
    }
  }
  return edgeJudgeThreshold(ej) > 0;
}

// 通常の周期をn個入れて、ずれと判定された数を返す
int feedNormal(EdgeJudge *ej, int n, int32_t amp, uint32_t base = 25000) {
  int jumps = 0;
  uint32_t dev;
  for (int i = 0; i < n; i++) {
    if (edgeJudgePeriod(ej, (uint32_t)((int32_t)base + jitter(amp)), &dev) == EJ_JUMP) {
      jumps++;
    }
  }
  return jumps;
}

} // namespace

void setUp(void) { s_rng = 12345; }
void tearDown(void) {}

void test_not_ready_until_learned(void) {
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  TEST_ASSERT_EQUAL_UINT32(0, edgeJudgeThreshold(&ej));
  TEST_ASSERT_TRUE(learn(&ej, 1));
  TEST_ASSERT_EQUAL_UINT32(EJ_FLOOR_TICKS, edgeJudgeThreshold(&ej)); // ばらつきが±1ティックなら下限
}

void test_no_false_jumps_small_jitter(void) {
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 3);
  TEST_ASSERT_EQUAL_INT(0, feedNormal(&ej, 200000, 3)); // 約55分
}

void test_no_false_jumps_large_jitter_and_threshold_scales(void) {
  // ばらつきが大きい基板(±40ティック)でも誤判定せず、しきい値がそれに合わせて大きくなる
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 40);
  TEST_ASSERT_EQUAL_INT(0, feedNormal(&ej, 200000, 40));
  uint32_t th = edgeJudgeThreshold(&ej);
  TEST_ASSERT_TRUE(th > 80);   // 最大のdev(約80)より上
  TEST_ASSERT_TRUE(th < 400);  // それでも117µs(175ティック)級のずれは…下の別テストで確かめる
}

void test_scale_does_not_drift_down(void) {
  // ばらつきが1〜2ティックしかなくても、移動平均の切り捨てで0へ偏らない(学習後と長時間後でほぼ同じ)
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 10);
  feedNormal(&ej, 20000, 10);
  uint32_t a = edgeJudgeThreshold(&ej);
  feedNormal(&ej, 200000, 10);
  uint32_t b = edgeJudgeThreshold(&ej);
  TEST_ASSERT_UINT32_WITHIN(a / 5 + 1, a, b);
}

void test_shifted_edge_gives_two_jumps(void) {
  // 1つのエッジが175ティック(約117µs)前にずれた: その周期は短く、次の周期は長くなる
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 3);
  feedNormal(&ej, 1000, 3);
  uint32_t dev;
  TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, 25000 - 175, &dev));
  TEST_ASSERT_EQUAL_UINT32(175, dev);
  TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, 25000 + 175, &dev));
  TEST_ASSERT_EQUAL(EJ_NORMAL, edgeJudgePeriod(&ej, 25000, &dev));
  TEST_ASSERT_EQUAL_INT(0, feedNormal(&ej, 10000, 3));
}

void test_shift_detected_on_noisy_board(void) {
  // ばらつき±20ティックの基板でも、175ティックのずれは捕まえる
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 20);
  feedNormal(&ej, 20000, 20);
  uint32_t dev;
  TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, 25000 - 175, &dev));
  TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, 25000 + 175, &dev));
}

void test_step_gives_one_jump(void) {
  // 電圧が下がったまま: エッジが1回だけ100ティックずれ、その後は同じだけずれたまま(周期は元どおり)
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 3);
  feedNormal(&ej, 1000, 3);
  uint32_t dev;
  TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, 25000 + 100, &dev));
  TEST_ASSERT_EQUAL_INT(0, feedNormal(&ej, 10000, 3));
}

void test_slow_frequency_change_is_not_a_jump(void) {
  // 周波数がゆっくり変わる(60Hzで0.1Hz/秒は、1周期あたり約0.7ティックの変化)
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 3);
  int jumps = 0;
  uint32_t dev;
  for (int i = 0; i < 6000; i++) {
    uint32_t p = (uint32_t)(25000 + i * 7 / 10 + jitter(3));
    if (edgeJudgePeriod(&ej, p, &dev) == EJ_JUMP) {
      jumps++;
    }
  }
  TEST_ASSERT_EQUAL_INT(0, jumps);
}

void test_disturbance_does_not_inflate_threshold(void) {
  // 数周期の乱れの後もしきい値は変わらない(ずれと判定した周期は学習に使わない)
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 3);
  feedNormal(&ej, 1000, 3);
  uint32_t before = edgeJudgeThreshold(&ej);
  uint32_t dev;
  const int32_t burst[] = {-400, 300, -250, 600, -500, 200, -300, 400, -150, 350};
  for (int32_t b : burst) {
    TEST_ASSERT_EQUAL(EJ_JUMP, edgeJudgePeriod(&ej, (uint32_t)(25000 + b), &dev));
  }
  TEST_ASSERT_EQUAL_UINT32(before, edgeJudgeThreshold(&ej));
  TEST_ASSERT_EQUAL_INT(0, feedNormal(&ej, 1000, 3));
}

void test_relearn_when_jitter_grows_for_good(void) {
  // ばらつきがずっと大きくなった: EJ_RELEARN_AFTER周期続いたら学習し直し、その後は落ち着く
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 2);
  feedNormal(&ej, 1000, 2);
  int jumps = feedNormal(&ej, 3000, 100);
  TEST_ASSERT_TRUE(jumps > 0);
  TEST_ASSERT_TRUE(edgeJudgeThreshold(&ej) > 100);
  TEST_ASSERT_TRUE(feedNormal(&ej, 100000, 100) < 5);
}

void test_restart_keeps_learned_scale(void) {
  // 信号断: 基準の周期は捨てるが、ばらつきは覚えたまま。EJ_RING_SIZE周期で判定に戻る
  EdgeJudge ej;
  edgeJudgeInit(&ej);
  learn(&ej, 20);
  feedNormal(&ej, 5000, 20);
  uint32_t th = edgeJudgeThreshold(&ej);
  edgeJudgeRestart(&ej);
  uint32_t dev;
  for (int i = 0; i < EJ_RING_SIZE; i++) {
    TEST_ASSERT_EQUAL(EJ_NOT_READY, edgeJudgePeriod(&ej, 25000, &dev));
  }
  TEST_ASSERT_EQUAL_UINT32(th, edgeJudgeThreshold(&ej));
  TEST_ASSERT_EQUAL(EJ_NORMAL, edgeJudgePeriod(&ej, 25000, &dev));
}

void test_disturbance_during_warmup_is_tolerated(void) {
  // 学習中に乱れが数周期混ざっても、中央値なのでしきい値は乱れの無い場合とほぼ同じ
  // (平均で学習すると500ティックの乱れ3つで約8倍に膨らむ)
  uint32_t th[2];
  for (int k = 0; k < 2; k++) {
    s_rng = 777;
    EdgeJudge ej;
    edgeJudgeInit(&ej);
    uint32_t dev;
    for (int i = 0; i < EJ_RING_SIZE + EJ_WARMUP; i++) {
      int32_t extra = (k == 1 && (i == 15 || i == 16 || i == 30)) ? 500 : 0;
      edgeJudgePeriod(&ej, (uint32_t)(25000 + jitter(3) + extra), &dev);
    }
    th[k] = edgeJudgeThreshold(&ej);
  }
  TEST_ASSERT_TRUE(th[0] > 0);
  TEST_ASSERT_TRUE(th[1] <= th[0] + 8); // 中央値が1ティック動く程度まで
}

int main(int argc, char **argv) {
  UNITY_BEGIN();
  RUN_TEST(test_not_ready_until_learned);
  RUN_TEST(test_no_false_jumps_small_jitter);
  RUN_TEST(test_no_false_jumps_large_jitter_and_threshold_scales);
  RUN_TEST(test_scale_does_not_drift_down);
  RUN_TEST(test_shifted_edge_gives_two_jumps);
  RUN_TEST(test_shift_detected_on_noisy_board);
  RUN_TEST(test_step_gives_one_jump);
  RUN_TEST(test_slow_frequency_change_is_not_a_jump);
  RUN_TEST(test_disturbance_does_not_inflate_threshold);
  RUN_TEST(test_relearn_when_jitter_grows_for_good);
  RUN_TEST(test_restart_keeps_learned_scale);
  RUN_TEST(test_disturbance_during_warmup_is_tolerated);
  return UNITY_END();
}
