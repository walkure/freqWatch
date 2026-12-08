#include "FreqWindower.h"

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

} // namespace

FreqWindower::FreqWindower()
    : tickHz_(TICK_HZ_DEFAULT), boot_(0), haveLastTs_(false), lastTs32_(0), ts64_(0), offs_(), offsCount_(0), offsHead_(0),
      reps_(), head_(0), count_(0), haveNextSec_(false), nextSec_(0), havePrevBound_(false), prevBound_(), stats_() {}

void FreqWindower::onBoot(uint32_t tickHz) {
  boot_++;
  haveLastTs_ = false;
  offsCount_ = 0;
  offsHead_ = 0;
  if (tickHz != 0) {
    tickHz_ = tickHz;
  }
}

int64_t FreqWindower::tsToUs(uint64_t ts64) const {
  return (int64_t)((ts64 / tickHz_) * (uint64_t)US + (ts64 % tickHz_) * (uint64_t)US / tickHz_);
}

void FreqWindower::popFront() {
  head_ = (head_ + 1) % MAX_REPORTS;
  count_--;
}

void FreqWindower::add(uint32_t seg, uint32_t n, uint32_t ts, int64_t arrivalUs) {
  if (count_ > 0) {
    const Rep &last = at(count_ - 1);
    if (last.boot == boot_ && (seg < last.seg || (seg == last.seg && n < last.n))) {
      onBoot(0); // BOOT行を取りこぼしたままCH32V003が再起動した
    }
  }
  if (!haveLastTs_) {
    ts64_ = ts;
  } else {
    ts64_ += (uint32_t)(ts - lastTs32_); // tsは2^32で一周する
  }
  lastTs32_ = ts;
  haveLastTs_ = true;

  int64_t tsUs = tsToUs(ts64_);
  int64_t x = arrivalUs - tsUs;
  if (offsCount_ > 0) {
    int64_t m = offs_[0];
    for (size_t i = 1; i < offsCount_; i++) {
      if (offs_[i] < m) m = offs_[i];
    }
    // tsが連続していない(長い信号断でtsが一周した、BOOT行を取りこぼしたまま再起動した)なら対応づけをやり直す。
    // 上側はESP8266の処理が止まって報告が遅れて届いた場合と区別するため大きめにしてある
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
  reps_[(head_ + count_) % MAX_REPORTS] = Rep{boot_, seg, n, ts64_, tsUs + minOff};
  count_++;
}

bool FreqWindower::freqBetween(const Rep &a, const Rep &b, uint32_t tickHz, uint32_t *out) {
  if (a.boot != b.boot || a.seg != b.seg || b.n <= a.n || b.ts64 <= a.ts64) {
    return false;
  }
  uint64_t dn = (uint64_t)(b.n - a.n);
  uint64_t dts = b.ts64 - a.ts64;
  *out = (uint32_t)((dn * tickHz * 10000ULL + dts / 2) / dts);
  return true;
}

bool FreqWindower::nearest(int64_t realSec, int64_t offUs, size_t *outIndex) const {
  bool    found = false;
  int64_t bestD = BOUNDARY_MAX_US;
  for (size_t i = 0; i < count_; i++) {
    int64_t d = at(i).estUs + offUs - realSec * US;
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

bool FreqWindower::prevInSeg(size_t bi) const {
  if (bi == 0) {
    return false;
  }
  const Rep &a = at(bi - 1);
  const Rep &b = at(bi);
  return a.boot == b.boot && a.seg == b.seg && a.n < b.n;
}

bool FreqWindower::spanOk(const Rep &a, size_t bi) const {
  const Rep &b = at(bi);
  const Rep &c = at(bi + 1);
  // aより (n_b − n_a) 周期前の報告から、bの次の報告までの間隔で、1周期の長さ×PERIOD_SCALEの中央値を求める。
  // 間隔が多すぎるときは後ろ(bの次の報告に近い側)のSPAN_MAX_INTERVALS個を使う(windower.pyと同じ)
  const int64_t loN = (int64_t)a.n - (int64_t)(b.n - a.n);
  int64_t pers[SPAN_MAX_INTERVALS];
  size_t  total = 0;
  const Rep *prev = nullptr;
  for (size_t i = 0; i < count_; i++) {
    const Rep &r = at(i);
    if (r.boot != b.boot || r.seg != b.seg || (int64_t)r.n < loN || r.n > c.n) {
      continue;
    }
    if (prev != nullptr && r.n > prev->n) {
      int64_t p = (int64_t)(r.ts64 - prev->ts64) * PERIOD_SCALE / (int64_t)(r.n - prev->n);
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
  const int64_t dev = (int64_t)(b.ts64 - a.ts64) * PERIOD_SCALE - (int64_t)(b.n - a.n) * p;
  return absI64(dev) <= EDGE_JUMP_MAX_TICKS * PERIOD_SCALE;
}

size_t FreqWindower::emit(int64_t monoToRealUs, int64_t realNowUs, EmitFn fn, void *ctx) {
  size_t out = 0;
  if (count_ == 0) {
    return out;
  }
  const int64_t off = monoToRealUs;
  if (!haveNextSec_) {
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
    const bool    timedOut = realNowUs > n * US + FINALIZE_WAIT_US;
    // 秒Nより後の報告が来ていれば、Nに一番近い報告はもう変わらない(報告は時刻順に来る)
    if (!(latest > n * US || timedOut)) {
      break;
    }
    size_t bi = 0;
    bool   found = nearest(n, off, &bi);
    bool   lastOfSeg = false;
    if (found) {
      if (bi + 1 >= count_) {
        if (!timedOut) {
          break; // 区切りの報告の次がまだ来ていない
        }
        lastOfSeg = true;
      } else {
        const Rep &b = at(bi);
        const Rep &nxt = at(bi + 1);
        lastOfSeg = nxt.boot != b.boot || nxt.seg != b.seg;
      }
    }

    bool useAsBound = found;
    Rep  b = found ? at(bi) : Rep{};
    if (!found) {
      stats_.noBoundary++;
    } else if (lastOfSeg) {
      stats_.tailDrop++;
    } else if (!prevInSeg(bi)) {
      stats_.segHead++;
      useAsBound = false; // 次の秒もこの報告からは数えない
    } else if (havePrevBound_) {
      uint32_t f;
      if (!freqBetween(prevBound_, b, tickHz_, &f)) {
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
    havePrevBound_ = useAsBound;
    if (useAsBound) {
      prevBound_ = b;
    }
    nextSec_ = n + 1;
    // もう区切りに使わない古い報告を捨てる
    while (count_ > 0 && at(0).estUs + off < (n - 1) * US) {
      popFront();
    }
  }
  return out;
}

void FreqWindower::rebase(int64_t offsetUs) {
  if (!haveNextSec_) {
    return; // まだ1秒も区切っていない。次のemit()が実時刻で始める
  }
  int64_t last = nextSec_ - 1;
  nextSec_ = floorDiv(last * US + offsetUs + US / 2, US) + 1;
}
