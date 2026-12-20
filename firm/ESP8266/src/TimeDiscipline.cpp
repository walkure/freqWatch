#include "TimeDiscipline.h"

#include <math.h>

TimeDiscipline::TimeDiscipline()
    : haveMap_(false), epoch_(0), minOff_(0), k_(0), remapPending_(false), remapOldMinOff_(0), remapAtMono_(0), tau_(), s_(), dly_(), count_(0), head_(0), rate_(0.0), refTau_(0), refS_(0.0),
      recentDelay_(), recentCount_(0), recentHead_(0), delayLimit_(0), consecRej_(0), slow_(0), accepted_(0), rejected_(0), restarts_(0), remaps_(0), lastResid_(0) {}

void TimeDiscipline::observeMapping(uint32_t epoch, int64_t minOffUs, int64_t monoUs) {
  if (haveMap_ && epoch != epoch_) {
    // 対応づけがやり直された。τ = mono − minOff + k がつながるよう、落ち着いてから k を動かす
    if (!remapPending_) {
      remapOldMinOff_ = minOff_;
    }
    remapPending_ = true;
    remapAtMono_ = monoUs;
    remaps_++;
  }
  haveMap_ = true;
  epoch_ = epoch;
  minOff_ = minOffUs;
  if (remapPending_ && monoUs - remapAtMono_ >= REMAP_SETTLE_US) {
    k_ += minOff_ - remapOldMinOff_;
    remapPending_ = false;
  }
}

int64_t TimeDiscipline::predictS(int64_t tau) const {
  return (int64_t)llround(refS_ + rate_ * (double)(tau - refTau_));
}

void TimeDiscipline::refit() {
  // 点はリングに入っている。新しい順に関係なく平均と傾きを求める。往復が上限を超える点は使わない
  // (上限は後から下がることがある。使える点が無ければ全部使う)
  bool use[MAX_SAMPLES];
  size_t n = 0;
  for (size_t i = 0; i < count_; i++) {
    use[i] = dly_[i] <= delayLimit_;
    if (use[i]) n++;
  }
  if (n == 0) {
    for (size_t i = 0; i < count_; i++) use[i] = true;
    n = count_;
  }
  const int64_t base = tau_[0];
  double mt = 0, ms = 0;
  int64_t minT = 0, maxT = 0;
  bool first = true;
  for (size_t i = 0; i < count_; i++) {
    if (!use[i]) continue;
    mt += (double)(tau_[i] - base);
    ms += (double)s_[i];
    if (first || tau_[i] < minT) minT = tau_[i];
    if (first || tau_[i] > maxT) maxT = tau_[i];
    first = false;
  }
  mt /= n;
  ms /= n;
  if (n >= 2 && maxT - minT >= MIN_RATE_SPAN_US) {
    double sxx = 0, sxy = 0;
    for (size_t i = 0; i < count_; i++) {
      if (!use[i]) continue;
      double dx = (double)(tau_[i] - base) - mt;
      sxx += dx * dx;
      sxy += dx * ((double)s_[i] - ms);
    }
    double r = sxy / sxx;
    if (r > MAX_RATE) r = MAX_RATE;
    if (r < -MAX_RATE) r = -MAX_RATE;
    rate_ = r;
    refTau_ = base + (int64_t)llround(mt);
    refS_ = ms;
  } else {
    // 範囲が短い: 傾きは前の値のまま、点を通るよう切片だけ合わせる
    double a = 0;
    for (size_t i = 0; i < count_; i++) {
      if (!use[i]) continue;
      a += (double)s_[i] - rate_ * (double)(tau_[i] - maxT);
    }
    refTau_ = maxT;
    refS_ = a / n;
  }
}

bool TimeDiscipline::addSample(int64_t monoUs, int64_t thetaUs, int64_t delayUs) {
  // 往復は使うかどうかに関わらず覚え、直近の組の最小から上限を決める
  recentDelay_[recentHead_] = delayUs;
  recentHead_ = (recentHead_ + 1) % DELAY_WINDOW;
  if (recentCount_ < DELAY_WINDOW) recentCount_++;
  int64_t minDelay = recentDelay_[0];
  for (size_t i = 1; i < recentCount_; i++) {
    if (recentDelay_[i] < minDelay) minDelay = recentDelay_[i];
  }
  delayLimit_ = minDelay + DELAY_MARGIN_US;
  if (!haveMap_ || remapPending_) {
    return false;
  }
  if (count_ > 0 && delayUs > delayLimit_) {
    slow_++;
    refit(); // 上限が下がったなら、それを超える古い点を外す
    return false;
  }
  const int64_t tau = monoUs - minOff_ + k_;
  const int64_t s = thetaUs + minOff_ - k_; // 実時刻 − τ = θ + mono − τ
  int64_t resid = 0;
  if (count_ > 0) {
    resid = s - predictS(tau);
  }
  if (count_ >= 3 && (resid > REJECT_US || resid < -REJECT_US)) {
    rejected_++;
    if (++consecRej_ < REJECT_RESET) {
      return false;
    }
    // 続けて外れた: 実時刻のほうが変わったとみて始め直す(傾きは残す)
    count_ = 0;
    head_ = 0;
    restarts_++;
    resid = 0;
  }
  consecRej_ = 0;
  if (count_ < MAX_SAMPLES) {
    tau_[count_] = tau;
    s_[count_] = s;
    dly_[count_] = delayUs;
    count_++;
  } else {
    tau_[head_] = tau;
    s_[head_] = s;
    dly_[head_] = delayUs;
    head_ = (head_ + 1) % MAX_SAMPLES;
  }
  lastResid_ = (int32_t)resid;
  accepted_++;
  refit();
  return true;
}

void TimeDiscipline::restart() {
  count_ = 0;
  head_ = 0;
  recentCount_ = 0;
  recentHead_ = 0;
  consecRej_ = 0;
  restarts_++;
}

bool TimeDiscipline::monoToReal(int64_t monoUs, int64_t *thetaUs) const {
  if (!valid()) {
    return false;
  }
  const int64_t tau = monoUs - minOff_ + k_;
  *thetaUs = predictS(tau) - minOff_ + k_;
  return true;
}
