#pragma once

#include <stddef.h>
#include <stdint.h>

// 立ち下がりのエッジ1本ごとの記録から、実時刻の1秒ごとの周波数を作る純粋ロジック
// (ESP-IDFに依存しない。test/test_edge_windowerでネイティブにテストする)。
// ESP8266ファームのFreqWindower(../ESP8266/src/FreqWindower.h、CH32V003の累計報告を受けて区切る)を、
// ESP32が自分で捉えたエッジ用に書き直したもの。規則の出どころは../CH32V003/PROTOCOL.mdと
// ../CH32V003/host/windower.py。違いと理由はDEVLOG.mdの「区切りの当てはめ」の節。
//
// - 1件 = エッジ1本(seg, n, ts)。segはエッジが途切れずに続いている区間の番号、nは区間の中の通し番号、
//   tsはキャプチャの時刻(tickHz)。13ms未満の間隔のエッジを捨てること、30ms以上空いたら区間を変える
//   ことはcaptures.cppの割り込みでしている。
// - tsを単調な時計(esp_timer_get_time())に対応づける。割り込みで読んだ時刻 − ts/tick の直近
//   OFFSET_WINDOW件の最小値に合わせる(割り込みの遅れが一番小さかったエッジ)。
// - 各秒Nについて、推定時刻がNに一番近いエッジを区切りのエッジにする。その前後BOUNDARY_FIT_K本
//   (同じ区間)の(n, ts)に最小二乗で直線を当てはめ、直線の上でちょうど秒Nの位置を区切りにする
//   (周期数は1/CYC_SCALE周期の整数)。区切りのエッジ1本がずれても、その分が1/(2K+1)に薄まる。
// - 直線からFIT_RESID_MAX_USより離れたエッジは、一番離れたものから外して当て直す(最大MAX_FIT_DROPS本。
//   外した本数をwFitDに数える)。それでも収まらなければ、区切りのエッジを通り、前後の間隔の中央値を
//   傾きにした直線を使う(wFitX)。
// - 補間した窓の長さが1秒からWINDOW_LEN_DEV_MAX_US以上外れたら(時刻の対応づけが飛んだ)、その秒は
//   当てはめた区切りのエッジの位置で区切った値を出す(wItpX)。
// - 出さない秒: 区切りが無い(wNoB)、2つの区切りの区間が違う(wSeg)、区切りのエッジが区間の最初(wHead)・
//   最後(wTail)、区切りから区切りまでの長さが周期数×1周期(中央値)とEDGE_JUMP_MAX_USより食い違う(wEdge)。
// - 周波数は整数だけで計算する: f×10000 = round(Δ周期数 × tickHz × 10000 ÷ Δts)。
//   Δ周期数×tickHz×10000がuint64に収まるよう、tickHzは約20MHz以下にする(ESP32では10MHzで渡す)。

struct EdgeWindowStats {
  uint32_t emitted;        // 出した秒
  uint32_t noBoundary;     // 区切りにできるエッジが無かった秒(信号断など)
  uint32_t segBreak;       // 前の区切りと区間が違ったので出さなかった秒
  uint32_t tailDrop;       // 区切りのエッジが区間の最後(信号断の直前)だったので出さなかった秒
  uint32_t badEdge;        // 区切りから区切りまでの長さが周期数と合わなかったので出さなかった秒
  uint32_t segHead;        // 区切りのエッジが区間の最初だったので出さなかった秒
  uint32_t offsetReset;    // 時刻の対応づけをやり直した回数
  uint32_t fitDropped;     // 当てはめで外したエッジの数
  uint32_t fitFallback;    // 外しきれず、当てはめをあきらめた区切りの数
  uint32_t interpFallback; // 補間した窓の長さが1秒から外れ、区切りのエッジの位置で区切った秒
  uint32_t trimmed;        // 溜めきれずに捨てたエッジ(emit()が長く呼ばれなかった)
  uint32_t restarts;       // restart()の回数(時計が飛んだ)
};

class EdgeWindower {
public:
  static constexpr size_t   OFFSET_WINDOW = 50;                // 対応づけに使う直近のエッジ数(60Hzで約0.8秒)
  static constexpr int64_t  OFFSET_RESET_BELOW_US = 1000000;   // 最小値よりこれだけ小さい → tsが連続していない
  static constexpr int64_t  OFFSET_RESET_ABOVE_US = 30000000;  // 最小値よりこれだけ大きい → 同上
  static constexpr int64_t  BOUNDARY_MAX_US = 500000;          // 区切りに使えるエッジは秒の変わり目からこの範囲まで
  static constexpr int64_t  FINALIZE_WAIT_US = 2000000;        // 後ろのエッジが来なくても、秒Nからこれだけたったら決める
  static constexpr int64_t  MAX_CATCHUP_SEC = 3600;            // これ以上遅れていたら古い秒は飛ばす
  static constexpr int64_t  EDGE_JUMP_MAX_US = 667;            // 区切り間の長さと周期数×1周期の差の上限(windower.pyの1000tick)
  static constexpr size_t   SPAN_MAX_INTERVALS = 64;           // 1周期の中央値に使う間隔の数の上限
  static constexpr int64_t  PERIOD_SCALE = 64;                 // 中央値は1周期×PERIOD_SCALEの整数で持つ
  static constexpr uint32_t BOUNDARY_FIT_K = 12;               // 当てはめに使う前後のエッジ数(60Hzで±0.2秒)
  static constexpr uint32_t MAX_FIT_K = 16;
  static constexpr int64_t  FIT_RESID_MAX_US = 50;             // 当てはめた直線からの残差の上限
  static constexpr uint32_t MAX_FIT_DROPS = 3;                 // 当てはめで外すエッジの上限
  static constexpr int64_t  FIT_SCALE = 64;                    // 当てはめた区切りの時刻は ts×FIT_SCALE の整数で持つ
  static constexpr int64_t  CYC_SCALE = 1 << 20;               // 補間した区切りの周期数の単位(FIT_SCALEの倍数)
  static constexpr int64_t  WINDOW_LEN_DEV_MAX_US = 20000;     // 補間した窓の長さと1秒の差の上限
  static constexpr size_t   MAX_REPORTS = 256;                 // 溜めておくエッジ(60Hzで約4秒)

  typedef void (*EmitFn)(int64_t t, uint32_t freqX10000, void *ctx);

  // tickHz: tsの分解能。fitK: 当てはめに使う前後のエッジ数(1〜MAX_FIT_K)
  explicit EdgeWindower(uint32_t tickHz, uint32_t fitK = BOUNDARY_FIT_K);

  // エッジを1本渡す。tsは単調に増える64ビットの値、arrivalUsは割り込みで読んだ単調な時計
  void add(uint32_t seg, uint32_t n, uint64_t ts, int64_t arrivalUs);

  // 決められる秒まで進め、1秒ごとに fn(t, freqX10000, ctx) を呼ぶ。呼んだ回数を返す。
  // monoToRealUs: 実時刻[us] − 単調な時計[us]。realNowUs: 今の実時刻[us]
  size_t emit(int64_t monoToRealUs, int64_t realNowUs, EmitFn fn, void *ctx);

  // 実時刻が飛んだ(NTPで時刻を書き換えた)。次のemit()で、その時点の実時刻の秒から区切り直す
  void restart();

  const EdgeWindowStats &stats() const { return stats_; }
  size_t pendingReports() const { return count_; }

private:
  struct Rep {
    uint32_t seg;
    uint32_t n;
    uint64_t ts;
    int64_t  estUs; // 推定時刻(単調な時計)
  };

  const Rep &at(size_t i) const { return reps_[(head_ + i) % MAX_REPORTS]; }
  void popFront();
  int64_t tsToUs(uint64_t ts) const;
  bool nearest(int64_t realSec, int64_t offUs, size_t *outIndex) const;
  static bool sameSeg(const Rep &x, const Rep &y) { return x.seg == y.seg && x.n < y.n; }
  void segAround(size_t bi, bool *before, bool *arrived, bool *after) const;
  // at(bi)の前後k本の最小二乗(外れたエッジは外して当て直す)。収まらなければfalse
  bool fitLine(size_t bi, int64_t *den, int64_t *numC, int64_t *numS);
  void line(size_t bi, bool haveFit, int64_t den, int64_t numC, int64_t numS, int64_t *cF, int64_t *sF) const;
  void boundaryAt(size_t bi, int64_t cF, int64_t sF, int64_t realSec, int64_t offUs, int64_t *pos, int64_t *its) const;
  bool freqInterp(const Rep &a, int64_t aPos, int64_t aIts, const Rep &b, int64_t bPos, int64_t bIts, uint32_t *out) const;
  bool spanOk(const Rep &a, size_t bi) const;
  bool freqBetween(const Rep &a, int64_t aFit, const Rep &b, int64_t bFit, uint32_t *out) const;

  uint32_t tickHz_;
  uint32_t fitK_;
  int64_t  residTicks_;
  int64_t  edgeJumpTicks_;

  int64_t offs_[OFFSET_WINDOW];
  size_t  offsCount_;
  size_t  offsHead_;

  Rep    reps_[MAX_REPORTS];
  size_t head_;
  size_t count_;

  bool    haveNextSec_;
  int64_t nextSec_;
  bool    havePrevBound_;
  Rep     prevBound_;
  int64_t prevBoundFit_;
  int64_t prevBoundPos_;
  int64_t prevBoundIts_;

  EdgeWindowStats stats_;
};
