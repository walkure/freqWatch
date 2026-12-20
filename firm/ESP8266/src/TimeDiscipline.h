#pragma once

#include <stddef.h>
#include <stdint.h>

// ESP8266の単調な時計(micros64())から実時刻への差θを、CH32V003のTCXOの刻みで進め、NTPの測定で合わせる。
// Arduino/ESP8266 APIに依存しない(test/test_time_disciplineでネイティブにテストする)。
//
// なぜ: ESP8266の水晶は約9ppm遅れ、lwIPのSNTPは1時間ごとにしか合わせず往復の遅れも補正しないので、
// 実時刻(gettimeofday())は1時間で約30ms遅れては段差で戻り、合わせた直後も片道の遅れの分ずれていた。
// その時計で1秒を区切っていたため、窓がPC817基板より平均41ms(27〜70ms)遅れていた(DEVLOG.md 12節)。
//
// やり方:
// - TCXOの時間軸τ: FreqWindowerの「micros64() − ts/tick」の最小値(minOff)を使い、τ = mono − minOff + k。
//   CH32V003の再起動などで対応づけがやり直される(epochが変わる)と minOff が飛ぶので、τがつながるよう
//   k に差を足す。やり直した直後の minOff は報告1件分で受信の遅れが乗っているので、REMAP_SETTLE_US 待って
//   (FreqWindowerの最小値の窓が埋まってから)差を取る。待つ間は valid() が false(呼ぶ側はSNTPの時計を使う)。
//   その間に進んだ分はESP8266の水晶の速さになるが、数秒なら無視できる(9ppm×6秒で約50µs)。
// - NTPの測定1回(往復の一番短かったもの)ごとに、S = 実時刻 − τ を記録する。直近 MAX_SAMPLES 件のSに
//   τの直線を当てはめる(傾き = TCXOと実時刻の速さの差。実測で約0.8ppm)。点の範囲が MIN_RATE_SPAN_US
//   より短い間は、傾きは前の値(最初は0)のまま切片だけ合わせる。
// - 当てはめが3点以上あるとき、直線から REJECT_US を超えて外れた測定は捨てる。REJECT_RESET 回続けて
//   外れたら、実時刻のほうが本当に変わったとみて、点を捨ててその測定から始め直す。
// - 往復が長い測定は使わない。往復が長い組は片道だけが待たされていて、測った時刻が往復の差の半分ほど
//   片寄る(ESPrの21時間分で、往復14msの組と24〜30msの組の平均の差が約5.7ms。混ぜるとばらつきが
//   1.5msから3msになり、どちらが多いかで当てはめがふらつく。DEVLOG.md 12節)。直近 DELAY_WINDOW 組の
//   往復の最小に DELAY_MARGIN_US を足した値より長い測定は使わず、当てはめもその範囲の点だけで行う。
//   経路が変わって往復が全部長くなっても、DELAY_WINDOW 組たてば最小がそれに追いつく。
// - θ(mono) = S(τ(mono)) − (mono − τ(mono))。
class TimeDiscipline {
public:
  static constexpr size_t   MAX_SAMPLES = 16;                   // 15分ごとなら4時間分(8点では傾きの揺れで誤差が約1ms)
  static constexpr int64_t  MIN_RATE_SPAN_US = 1800LL * 1000000; // 傾きを求めるのに要る点の範囲(30分)
  static constexpr int64_t  REJECT_US = 20000;                   // 当てはめからこれを超えて外れた測定は捨てる
  static constexpr uint32_t REJECT_RESET = 3;                    // 続けて外れたら始め直す回数
  static constexpr double   MAX_RATE = 20e-6;                    // 傾きの上限(TCXOの誤差は数ppm以下のはず)
  static constexpr int64_t  REMAP_SETTLE_US = 6000000;           // 対応づけのやり直しから、つなぐまで待つ時間
  static constexpr size_t   DELAY_WINDOW = 8;                    // 往復の最小を取る組の数(15分ごとなら2時間)
  static constexpr int64_t  DELAY_MARGIN_US = 4000;              // 往復の最小からこれを超えて長い測定は使わない

  TimeDiscipline();

  // FreqWindowerの対応づけ(minOffUs = mono − TCXO時刻 の最小値)と、やり直しの回数。monoUsは今の単調な時計。
  // 毎回呼んでよい
  void observeMapping(uint32_t epoch, int64_t minOffUs, int64_t monoUs);

  // NTPの測定1回。monoUs: 測った時点の単調な時計、thetaUs: 実時刻 − 単調な時計、delayUs: 往復。
  // 使ったらtrue(対応づけがまだ無い、往復が長い、当てはめから外れて捨てた、ならfalse)
  bool addSample(int64_t monoUs, int64_t thetaUs, int64_t delayUs);

  // 点と往復の記録を捨てて始め直す(傾きとTCXOの時間軸は残す)。測るサーバーを替えたとき:
  // サーバーごとに経路の片寄りと往復が違うので、混ぜると当てはめが段差でふらつき、往復の上限も合わない
  void restart();

  // 単調な時計monoUsでの θ(実時刻 − 単調な時計)。当てはめがまだ無ければfalse
  bool monoToReal(int64_t monoUs, int64_t *thetaUs) const;

  bool     valid() const { return count_ > 0 && haveMap_ && !remapPending_; }
  uint32_t accepted() const { return accepted_; }
  uint32_t rejected() const { return rejected_; }
  uint32_t slow() const { return slow_; } // 往復が長くて使わなかった測定
  uint32_t restarts() const { return restarts_; }
  uint32_t remaps() const { return remaps_; }
  // 傾き(TCXOに対する実時刻の進みの差)×1e9
  int32_t  rateppb() const { return (int32_t)(rate_ * 1e9 + (rate_ >= 0 ? 0.5 : -0.5)); }
  // 最後に使った測定の、使う前の当てはめからの外れ(µs)。始め直した直後・最初は0
  int32_t  lastResidualUs() const { return lastResid_; }

private:
  void refit();
  int64_t predictS(int64_t tau) const;

  bool     haveMap_;
  uint32_t epoch_;
  int64_t  minOff_;
  int64_t  k_;
  bool     remapPending_;
  int64_t  remapOldMinOff_;
  int64_t  remapAtMono_;

  int64_t tau_[MAX_SAMPLES];
  int64_t s_[MAX_SAMPLES];
  int64_t dly_[MAX_SAMPLES];
  size_t  count_;
  size_t  head_;

  double  rate_;  // Sのτに対する傾き
  int64_t refTau_;
  double  refS_;

  int64_t recentDelay_[DELAY_WINDOW]; // 直近の組の往復(使わなかった組も入れる)
  size_t  recentCount_;
  size_t  recentHead_;
  int64_t delayLimit_;                // 今使ってよい往復の上限

  uint32_t consecRej_;
  uint32_t slow_;
  uint32_t accepted_;
  uint32_t rejected_;
  uint32_t restarts_;
  uint32_t remaps_;
  int32_t  lastResid_;
};
