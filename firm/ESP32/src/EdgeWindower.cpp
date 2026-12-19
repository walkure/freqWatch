#include <EdgeWindower.h>

#include <algorithm>

namespace {

constexpr int64_t US = 1000000;

int64_t floorDiv(int64_t a, int64_t b) {
  int64_t q = a / b;
  if ((a % b != 0) && ((a < 0) != (b < 0))) {
    q--;
  }
  return q;
}

int64_t ceilDiv(int64_t a, int64_t b) {
  return -floorDiv(-a, b);
}

int64_t absI64(int64_t v) {
  return v < 0 ? -v : v;
}

// a/bの四捨五入(b > 0)
int64_t rdiv(int64_t a, int64_t b) {
  return floorDiv(2 * a + b, 2 * b);
}

} // namespace

EdgeWindower::EdgeWindower(uint32_t tickHz, uint32_t fitK)
    : tickHz_(tickHz), fitK_(fitK < 1 ? 1 : (fitK > MAX_FIT_K ? MAX_FIT_K : fitK)),
      residTicks_(FIT_RESID_MAX_US * (int64_t)tickHz / US), edgeJumpTicks_(EDGE_JUMP_MAX_US * (int64_t)tickHz / US),
      offs_(), offsCount_(0), offsHead_(0), reps_(), head_(0), count_(0), haveNextSec_(false), nextSec_(0),
      havePrevBound_(false), prevBound_(), prevBoundFit_(0), prevBoundPos_(0), prevBoundIts_(0), stats_() {}

int64_t EdgeWindower::tsToUs(uint64_t ts) const {
  return (int64_t)((ts / tickHz_) * (uint64_t)US + (ts % tickHz_) * (uint64_t)US / tickHz_);
}

void EdgeWindower::popFront() {
  head_ = (head_ + 1) % MAX_REPORTS;
  count_--;
}

void EdgeWindower::restart() {
  haveNextSec_ = false;
  havePrevBound_ = false;
  stats_.restarts++;
}

void EdgeWindower::add(uint32_t seg, uint32_t n, uint64_t ts, int64_t arrivalUs) {
  if (count_ > 0) {
    const Rep &last = at(count_ - 1);
    if (ts <= last.ts || seg < last.seg || (seg == last.seg && n <= last.n)) {
      return; // 時刻か番号が戻った(起きないはず)。順番を崩さないよう捨てる
    }
  }
  const int64_t tsUs = tsToUs(ts);
  const int64_t x = arrivalUs - tsUs;
  if (offsCount_ > 0) {
    int64_t m = offs_[0];
    for (size_t i = 1; i < offsCount_; i++) {
      if (offs_[i] < m) m = offs_[i];
    }
    // tsが連続していない(キャプチャの64ビット化を誤った)なら対応づけをやり直す。上側は、割り込みが
    // 遅れた場合と区別するため大きめにしてある
    if (x < m - OFFSET_RESET_BELOW_US || x > m + OFFSET_RESET_ABOVE_US) {
      offsCount_ = 0;
      offsHead_ = 0;
      stats_.offsetReset++;
    }
  }
  if (offsCount_ < OFFSET_WINDOW) {
    offs_[offsCount_++] = x;
  } else {
    offs_[offsHead_] = x;
    offsHead_ = (offsHead_ + 1) % OFFSET_WINDOW;
  }
  int64_t minOff = offs_[0];
  for (size_t i = 1; i < offsCount_; i++) {
    if (offs_[i] < minOff) minOff = offs_[i];
  }

  if (count_ == MAX_REPORTS) {
    popFront();
    stats_.trimmed++;
  }
  reps_[(head_ + count_) % MAX_REPORTS] = Rep{seg, n, ts, tsUs + minOff};
  count_++;
}

bool EdgeWindower::freqBetween(const Rep &a, int64_t aFit, const Rep &b, int64_t bFit, uint32_t *out) const {
  if (a.seg != b.seg || b.n <= a.n || bFit <= aFit) {
    return false;
  }
  const uint64_t dn = (uint64_t)(b.n - a.n);
  const uint64_t dts = (uint64_t)(bFit - aFit);
  *out = (uint32_t)((dn * tickHz_ * 10000ULL * (uint64_t)FIT_SCALE + dts / 2) / dts);
  return true;
}

bool EdgeWindower::fitLine(size_t bi, int64_t *den, int64_t *numC, int64_t *numS) {
  const Rep &b = at(bi);
  // 区切りのエッジからの相対値で計算する(xは±K、yは±K周期分のtickなので、積の和もint64に十分収まる)
  const size_t cnt = 2 * fitK_ + 1;
  int64_t xs[2 * MAX_FIT_K + 1];
  int64_t ys[2 * MAX_FIT_K + 1];
  bool used[2 * MAX_FIT_K + 1];
  for (size_t j = 0; j < cnt; j++) {
    const Rep &r = at(bi - fitK_ + j);
    xs[j] = (int64_t)r.n - (int64_t)b.n;
    ys[j] = (int64_t)(r.ts - b.ts);
    used[j] = true;
  }
  for (uint32_t drops = 0;; drops++) {
    int64_t c = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (size_t j = 0; j < cnt; j++) {
      if (!used[j]) continue;
      c++;
      sx += xs[j];
      sy += ys[j];
      sxx += xs[j] * xs[j];
      sxy += xs[j] * ys[j];
    }
    *den = c * sxx - sx * sx;
    *numC = sy * sxx - sx * sxy; // 切片(x=0での値) = numC / den
    *numS = c * sxy - sx * sy;   // 傾き = numS / den
    if (*den <= 0) {
      stats_.fitFallback++;
      return false;
    }
    int64_t worst = -1;
    size_t worstJ = 0;
    for (size_t j = 0; j < cnt; j++) {
      if (!used[j]) continue;
      const int64_t r = absI64(ys[j] * *den - *numC - *numS * xs[j]);
      if (r > worst) {
        worst = r;
        worstJ = j;
      }
    }
    if (worst <= residTicks_ * *den) {
      stats_.fitDropped += drops;
      return true;
    }
    if (drops == MAX_FIT_DROPS) {
      stats_.fitDropped += drops;
      stats_.fitFallback++;
      return false;
    }
    used[worstJ] = false;
  }
}

void EdgeWindower::line(size_t bi, bool haveFit, int64_t den, int64_t numC, int64_t numS, int64_t *cF, int64_t *sF) const {
  if (haveFit) {
    *cF = rdiv(numC * FIT_SCALE, den);
    *sF = rdiv(numS * FIT_SCALE, den);
    return;
  }
  // 区切りのエッジを通り、前後の間隔の中央値を傾きにする
  const size_t kk = fitK_;
  int64_t pers[2 * MAX_FIT_K];
  for (size_t j = 0; j < 2 * kk; j++) {
    const Rep &x = at(bi - kk + j);
    const Rep &y = at(bi - kk + j + 1);
    pers[j] = floorDiv((int64_t)(y.ts - x.ts) * FIT_SCALE, (int64_t)(y.n - x.n));
  }
  std::sort(pers, pers + 2 * kk);
  *cF = 0;
  *sF = pers[kk];
}

void EdgeWindower::boundaryAt(size_t bi, int64_t cF, int64_t sF, int64_t realSec, int64_t offUs, int64_t *pos, int64_t *its) const {
  const Rep &b = at(bi);
  // bの推定時刻から秒Nまでの時間をtick×FIT_SCALEにする(nearest()で±0.5秒以内なので、積はint64に収まる)
  const int64_t y = rdiv((realSec * US - (b.estUs + offUs)) * (int64_t)tickHz_ * FIT_SCALE, US);
  const int64_t x = rdiv((y - cF) * CYC_SCALE, sF);
  *pos = (int64_t)b.n * CYC_SCALE + x;
  *its = (int64_t)b.ts * FIT_SCALE + y;
}

bool EdgeWindower::freqInterp(const Rep &a, int64_t aPos, int64_t aIts, const Rep &b, int64_t bPos, int64_t bIts, uint32_t *out) const {
  if (a.seg != b.seg || b.n <= a.n || bPos <= aPos || bIts <= aIts) {
    return false;
  }
  const int64_t dtsF = bIts - aIts;
  const int64_t oneSec = (int64_t)tickHz_ * FIT_SCALE;
  // 窓の長さが1秒から外れていたら使わない(時刻の対応づけが飛んだ)。先に大きさを確かめてから掛け算する
  if (dtsF > 4 * oneSec || absI64(dtsF * US - oneSec * US) > WINDOW_LEN_DEV_MAX_US * oneSec) {
    return false;
  }
  // Δ周期数×CYC_SCALE×tickHz×10000 は 66Hz・10MHzで約6.9e18。uint64(約1.8e19)に収まる
  const uint64_t dpos = (uint64_t)(bPos - aPos);
  const uint64_t dts = (uint64_t)dtsF * (uint64_t)(CYC_SCALE / FIT_SCALE);
  *out = (uint32_t)((dpos * tickHz_ * 10000ULL + dts / 2) / dts);
  return true;
}

bool EdgeWindower::nearest(int64_t realSec, int64_t offUs, size_t *outIndex) const {
  bool found = false;
  int64_t bestD = BOUNDARY_MAX_US;
  for (size_t i = 0; i < count_; i++) {
    const int64_t d = at(i).estUs + offUs - realSec * US;
    if (d > BOUNDARY_MAX_US) {
      break;
    }
    if (absI64(d) <= bestD) {
      bestD = absI64(d);
      *outIndex = i;
      found = true;
    }
  }
  return found;
}

void EdgeWindower::segAround(size_t bi, bool *before, bool *arrived, bool *after) const {
  // 区間の最初と最後のエッジは抜き差しで時刻がずれやすいので、区切りにも当てはめにも使わない。当てはめに使う
  // 前後k本の外側にもう1本ずつ同じ区間のエッジを求めるのはそのため
  const size_t k = fitK_ + 1;
  *before = bi >= k;
  for (size_t i = bi - (*before ? k : 0); *before && i < bi; i++) {
    if (!sameSeg(at(i), at(i + 1))) {
      *before = false;
    }
  }
  *arrived = bi + k < count_;
  *after = true;
  const size_t last = std::min(bi + k, count_ - 1);
  for (size_t i = bi; i < last; i++) {
    if (!sameSeg(at(i), at(i + 1))) {
      *after = false;
    }
  }
}

bool EdgeWindower::spanOk(const Rep &a, size_t bi) const {
  const Rep &b = at(bi);
  const Rep &c = at(bi + 1);
  // aより (n_b − n_a) 周期前のエッジから、bの次のエッジまでの間隔で、1周期の長さ×PERIOD_SCALEの中央値を求める。
  // 間隔が多すぎるときは後ろ(bの次のエッジに近い側)のSPAN_MAX_INTERVALS個を使う
  const int64_t loN = (int64_t)a.n - (int64_t)(b.n - a.n);
  int64_t pers[SPAN_MAX_INTERVALS];
  size_t total = 0;
  const Rep *prev = nullptr;
  for (size_t i = 0; i < count_; i++) {
    const Rep &r = at(i);
    if (r.seg != b.seg || (int64_t)r.n < loN || r.n > c.n) {
      continue;
    }
    if (prev != nullptr && r.n > prev->n) {
      const int64_t p = (int64_t)(r.ts - prev->ts) * PERIOD_SCALE / (int64_t)(r.n - prev->n);
      pers[total % SPAN_MAX_INTERVALS] = p; // 多すぎれば古い側から上書き(順番は中央値に関係しない)
      total++;
    }
    prev = &r;
  }
  const size_t np = total < SPAN_MAX_INTERVALS ? total : SPAN_MAX_INTERVALS;
  if (np == 0) {
    return false;
  }
  std::sort(pers, pers + np);
  const int64_t p = pers[np / 2];
  const int64_t dev = (int64_t)(b.ts - a.ts) * PERIOD_SCALE - (int64_t)(b.n - a.n) * p;
  return absI64(dev) <= edgeJumpTicks_ * PERIOD_SCALE;
}

size_t EdgeWindower::emit(int64_t monoToRealUs, int64_t realNowUs, EmitFn fn, void *ctx) {
  size_t out = 0;
  if (count_ == 0) {
    return out;
  }
  const int64_t off = monoToRealUs;
  if (!haveNextSec_) {
    // 溜まっているエッジのうち、今の実時刻で区切れる最初の秒から始める
    nextSec_ = ceilDiv(at(0).estUs + off - BOUNDARY_MAX_US, US);
    haveNextSec_ = true;
  }
  if (realNowUs - nextSec_ * US > MAX_CATCHUP_SEC * US) {
    nextSec_ = floorDiv(realNowUs, US) - MAX_CATCHUP_SEC;
    havePrevBound_ = false;
  }
  while (count_ > 0) {
    const int64_t n = nextSec_;
    const int64_t latest = at(count_ - 1).estUs + off;
    const bool timedOut = realNowUs > n * US + FINALIZE_WAIT_US;
    // 秒Nより後のエッジが来ていれば、Nに一番近いエッジはもう変わらない(エッジは時刻順に来る)
    if (!(latest > n * US || timedOut)) {
      break;
    }
    size_t bi = 0;
    const bool found = nearest(n, off, &bi);
    bool lastOfSeg = false;
    bool headOfSeg = false;
    if (found) {
      bool before, arrived, after;
      segAround(bi, &before, &arrived, &after);
      if (after && !arrived) {
        if (!timedOut) {
          break; // 区切りのエッジの後ろのエッジがまだ揃っていない
        }
        lastOfSeg = true;
      } else {
        lastOfSeg = !after;
      }
      headOfSeg = !before;
    }

    bool useAsBound = found;
    Rep b = found ? at(bi) : Rep{};
    // 当てはめない区切り(区間の最後として出さなかった秒)も次の秒の起点に残るので、tsそのものを持たせておく
    int64_t bFit = found ? (int64_t)b.ts * FIT_SCALE : 0;
    int64_t bPos = found ? (int64_t)b.n * CYC_SCALE : 0;
    int64_t bIts = bFit;
    if (!found) {
      stats_.noBoundary++;
    } else if (lastOfSeg) {
      stats_.tailDrop++;
    } else if (headOfSeg) {
      stats_.segHead++;
      useAsBound = false; // 次の秒もこのエッジからは数えない
    } else {
      int64_t den = 0, numC = 0, numS = 0;
      const bool haveFit = fitLine(bi, &den, &numC, &numS);
      if (haveFit) {
        bFit += rdiv(numC * FIT_SCALE, den);
      }
      int64_t cF, sF;
      line(bi, haveFit, den, numC, numS, &cF, &sF);
      boundaryAt(bi, cF, sF, n, off, &bPos, &bIts);
      if (havePrevBound_) {
        uint32_t f;
        bool ok = freqInterp(prevBound_, prevBoundPos_, prevBoundIts_, b, bPos, bIts, &f);
        if (!ok) {
          ok = freqBetween(prevBound_, prevBoundFit_, b, bFit, &f);
          if (ok) {
            stats_.interpFallback++;
          }
        }
        if (!ok) {
          stats_.segBreak++;
        } else if (!spanOk(prevBound_, bi)) {
          // bがずれていれば次の秒も同じ判定で落ちる。ずれていなければ次の秒は出せる
          stats_.badEdge++;
        } else {
          fn(n, f, ctx);
          stats_.emitted++;
          out++;
        }
      }
    }
    havePrevBound_ = useAsBound;
    if (useAsBound) {
      prevBound_ = b;
      prevBoundFit_ = bFit;
      prevBoundPos_ = bPos;
      prevBoundIts_ = bIts;
    }
    nextSec_ = n + 1;
    // もう区切りに使わない古いエッジを捨てる
    while (count_ > 0 && at(0).estUs + off < (n - 1) * US) {
      popFront();
    }
  }
  return out;
}
