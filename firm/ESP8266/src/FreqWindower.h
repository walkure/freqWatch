#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003の累計報告(R行)から、ESP8266の時計の1秒ごとの周波数を作る純粋ロジック
// (Arduino/ESP8266 APIに依存しない。test/test_freq_windowerでネイティブにテストする)。
// 規則は ../CH32V003/PROTOCOL.md「1秒の区切り方」「抜き差し・瞬断への対策」で、
// Python送信の ../CH32V003/host/windower.py と同じ。時刻はすべてマイクロ秒の整数で持つ。
//
// - 報告のts(CH32V003のTIM2の値)を、ESP8266の単調な時計(micros64())に対応づける。報告が届くたびに
//   「届いた時刻 − ts/tick」を求め、直近OFFSET_WINDOW件の最小値(受信の遅れが一番小さかった報告)に合わせる。
//   報告の推定時刻 = ts/tick + その最小値。推定時刻は届いた時点で決め、後から直さない。
// - 各秒Nについて、推定時刻がNに一番近い報告(±0.5秒以内)を区切りの報告にし、前の秒の区切りからの値をt=Nにする。
// - 区切りは、区切りの報告のまわりに当てはめた直線(下)の上で、ちょうど秒Nの位置にとる(区切りの補間)。周期数は
//   1/CYC_SCALE周期の整数で持つ。補間しないと窓は[N−1, N]から最大±0.05秒(50Hzで±0.06秒)ずれ、周波数が60Hzの
//   すぐ近くに留まるとそのずれが同じ向きに続く(DEVLOG.md §13)。補間した窓の長さが1秒からWINDOW_LEN_DEV_MAX_US
//   以上外れたら(時刻の対応づけが飛んだ)、その秒は区切りの報告の位置で区切った値を出す(wItpX)。
// - 区切りの時刻は、区切りの報告のtsそのものではなく、その前後BOUNDARY_FIT_K件(同じ区間)の報告の(n, ts)に
//   最小二乗で直線を当てはめ、区切りのnでの値を使う(区切りの当てはめ)。区切りの報告1件のエッジが波形の乱れで
//   ずれても、その分が薄まる。どれかの報告の直線からの残差がFIT_RESID_MAX_TICKSを超えたら当てはめをやめ、
//   tsをそのまま使う(wFitX)。区切りの報告の後ろに同じ区間の報告がk+1件届くまでその秒は決めない。
//   区間の最初と最後のk+1件は区切りにも当てはめにも使わない(../CH32V003/BRINGUP_LOG.md 7.16節)。
// - 周波数は整数だけで計算する: f×10000 = round(Δn' × tick × 10000 ÷ (Δts' × CYC_SCALE/FIT_SCALE))。Δn'は区切りの
//   周期数(×CYC_SCALE)の差、Δts'は区切りの時刻(ts×FIT_SCALEの整数)の差。割り算は1回。
// - 出さない秒: 区切りが無い、2つの区切りの区間(seg)が違う、区切りの報告が区間の最初(次の秒も出さない)・最後、
//   区切りから区切りまでの長さが、周りの報告の間隔から求めた1周期の長さ(中央値)×周期数と合わない(wEdge。
//   区切りのパルスがずれた、間でパルスを数え損ねた)。
//
// 「秒N」は emit() に渡す monoToRealUs で決まる。NTP同期前は0を渡して起動からの秒(仮の秒)で区切り、
// 仮タイムスタンプとして積んでおく。同期したら rebase() で続きの秒を実時刻へ移す。仮の秒の区切りは
// ちょうど1秒おきなので、MqttUplinkの付け替え(四捨五入)をしても t は欠けも重複もしない。

struct FreqWindowStats {
  uint32_t emitted;     // 出した秒
  uint32_t noBoundary;  // 区切りにできる報告が無かった秒(信号断など)
  uint32_t segBreak;    // 区切りはあったが、前の区切りと区間(seg)が違ったので出さなかった秒
  uint32_t tailDrop;    // 区切りの報告が区間の最後(信号断の直前)だったので出さなかった秒
  uint32_t badEdge;     // 区切りから区切りまでの長さが周期数と合わなかった(パルスがずれた・数え損ねた)ので出さなかった秒
  uint32_t segHead;     // 区切りの報告が区間の最初で、ずれていないか確かめられなかったので出さなかった秒
  uint32_t offsetReset; // 時刻の対応づけをやり直した回数
  uint32_t fitFallback; // 当てはめの残差が大きく、区切りの報告のtsをそのまま使った区切りの数(wFitX)
  uint32_t interpFallback; // 補間した窓の長さが1秒から外れ、区切りの報告の位置で区切った値を出した秒(wItpX)
  uint32_t trimmed;     // 溜めきれずに捨てた報告(emit()が長く呼ばれなかった)
};

class FreqWindower {
public:
  static constexpr uint32_t TICK_HZ_DEFAULT = 1500000;  // TCXO 12MHz / (PSC 7 + 1)
  static constexpr size_t   OFFSET_WINDOW = 50;         // 対応づけに使う直近の報告数(約5秒)
  static constexpr int64_t  OFFSET_RESET_BELOW_US = 1000000;   // 最小値よりこれだけ小さい → tsが連続していない
  static constexpr int64_t  OFFSET_RESET_ABOVE_US = 30000000;  // 最小値よりこれだけ大きい → 同上
  static constexpr int64_t  BOUNDARY_MAX_US = 500000;   // 区切りに使える報告は秒の変わり目からこの範囲まで
  static constexpr int64_t  FINALIZE_WAIT_US = 2000000; // 次の報告が来なくても、秒Nからこれだけたったら決める
  static constexpr int64_t  MAX_CATCHUP_SEC = 3600;     // これ以上遅れていたら古い秒は飛ばす
  static constexpr int64_t  EDGE_JUMP_MAX_TICKS = 1000;  // 区切り間の長さと周期数×1周期の差の上限(667µs)。根拠はwindower.pyと同じ
  static constexpr size_t   SPAN_MAX_INTERVALS = 64;     // 1周期の中央値に使う報告の間隔の数の上限(windower.pyと同じ)
  static constexpr int64_t  PERIOD_SCALE = 64;           // 中央値は1周期×PERIOD_SCALEの整数で持つ(windower.pyと同じ)
  static constexpr uint32_t BOUNDARY_FIT_K = 2;          // 区切りの当てはめに使う前後の報告数。根拠はwindower.pyと同じ
  static constexpr int64_t  FIT_SCALE = 64;              // 当てはめた区切りの時刻は ts×FIT_SCALE の整数で持つ(windower.pyと同じ)
  static constexpr int64_t  FIT_RESID_MAX_TICKS = 300;   // 当てはめた直線からの残差の上限。根拠はwindower.pyと同じ
  static constexpr int64_t  CYC_SCALE = 1 << 20;         // 補間した区切りの周期数の単位(windower.pyと同じ。FIT_SCALEの倍数)
  static constexpr int64_t  WINDOW_LEN_DEV_MAX_US = 20000; // 補間した窓の長さと1秒の差の上限(windower.pyと同じ)
  static constexpr size_t   MAX_REPORTS = 80;           // 溜めておく報告(約8秒。UARTの受信バッファ2048バイト≒6秒より長く)

  typedef void (*EmitFn)(int64_t t, uint32_t freqX10000, void *ctx);

  // boundaryFitK: 区切りの当てはめに使う前後の報告数(0なら区切りの報告のtsをそのまま使う、以前の方式。テスト用)
  // interpolate: 区切りを秒Nの位置へ補間する(falseなら区切りの報告の位置で区切る、以前の方式。テスト用)
  explicit FreqWindower(uint32_t boundaryFitK = BOUNDARY_FIT_K, bool interpolate = true);

  // CH32V003が再起動した(BOOT行)。tsの連続性と対応づけを捨てる。tickHzが0なら今の値のまま
  void onBoot(uint32_t tickHz);

  // R行を1件渡す。arrivalUsは届いた時刻(単調な時計、micros64())
  void add(uint32_t seg, uint32_t n, uint32_t ts, int64_t arrivalUs);

  // 決められる秒まで進め、1秒ごとに fn(t, freqX10000, ctx) を呼ぶ。呼んだ回数を返す。
  // monoToRealUs: 実時刻[us] − 単調な時計[us](同期前は0)。realNowUs: 今の実時刻[us](同期前は単調な時計)。
  size_t emit(int64_t monoToRealUs, int64_t realNowUs, EmitFn fn, void *ctx);

  // NTP同期した。それまで monoToRealUs=0 で出した秒(仮の秒)の続きを、実時刻の秒から始める。
  // 最後に出した仮の秒Lの区切りは実時刻 L + offsetUs/1e6 にあるので、四捨五入した秒の次から続ける
  // (MqttUplink.hのprovisionalToRealSec()と同じ式)。
  void rebase(int64_t offsetUs);

  const FreqWindowStats &stats() const { return stats_; }
  uint32_t tickHz() const { return tickHz_; }
  size_t pendingReports() const { return count_; }

  // 今の対応づけ: *minOffUs = 単調な時計 − ts/tick の直近の最小値、*epoch = 対応づけをやり直した回数
  // (CH32V003の再起動・tsの飛びで増える)。まだ報告が無ければfalse。TimeDisciplineがTCXOの時間軸に使う
  bool mapping(int64_t *minOffUs, uint32_t *epoch) const {
    if (offsCount_ == 0) return false;
    *minOffUs = minOff_;
    *epoch = mapEpoch_;
    return true;
  }

private:
  struct Rep {
    uint32_t boot;
    uint32_t seg;
    uint32_t n;
    uint64_t ts64;
    int64_t  estUs; // 推定時刻(単調な時計)
  };

  const Rep &at(size_t i) const { return reps_[(head_ + i) % MAX_REPORTS]; }
  void popFront();
  int64_t tsToUs(uint64_t ts64) const;
  bool nearest(int64_t realSec, int64_t offUs, size_t *outIndex) const;
  // xの次のyが同じ起動・同じ区間で、xより後の報告か
  static bool sameSeg(const Rep &x, const Rep &y);
  // 区切りの報告at(bi)の前に同じ区間の報告がk+1件あるか(*before)、後ろのk+1件がもう届いたか(*arrived)、
  // 届いている後ろの報告(最大k+1件)が同じ区間か(*after)。windower.pyの_seg_around()と同じ
  void segAround(size_t bi, bool *before, bool *arrived, bool *after) const;
  // 区切りの報告at(bi)の前後k件の最小二乗。残差が大きければfalse(fitFallbackを数える)
  bool fitSums(size_t bi, int64_t *den, int64_t *numC, int64_t *numS);
  // at(bi)のまわりの直線を、bからの相対で返す: *cF = b.nでのts − b.ts、*sF = 1周期あたりのts(どちらも×FIT_SCALE)。
  // haveFitがfalseなら、bを通り、前後k件(k=0なら1件)の報告の間隔の中央値を傾きにする(windower.pyの_line())
  void line(size_t bi, bool haveFit, int64_t den, int64_t numC, int64_t numS, int64_t *cF, int64_t *sF) const;
  // 区切りの補間: 直線の上で実時刻realSecの位置の周期数×CYC_SCALEとts×FIT_SCALE
  void boundaryAt(size_t bi, int64_t cF, int64_t sF, int64_t realSec, int64_t offUs, int64_t *pos, int64_t *its) const;
  // 補間した区切りからの周波数。窓の長さが1秒から外れていればfalse
  bool freqInterp(const Rep &a, int64_t aPos, int64_t aIts, const Rep &b, int64_t bPos, int64_t bIts, uint32_t *out) const;
  // 前の区切りaから区切りat(bi)までの長さが周期数と合っているか。aとat(bi)は同じ区間、at(bi+1)もある前提
  bool spanOk(const Rep &a, size_t bi) const;
  // aからbまでの周波数。aFit/bFitは当てはめた区切りの時刻(ts×FIT_SCALE)
  bool freqBetween(const Rep &a, int64_t aFit, const Rep &b, int64_t bFit, uint32_t *out) const;

  uint32_t fitK_;
  bool     interpolate_;

  uint32_t tickHz_;
  uint32_t boot_;
  bool     haveLastTs_;
  uint32_t lastTs32_;
  uint64_t ts64_;

  int64_t offs_[OFFSET_WINDOW];
  size_t  offsCount_;
  size_t  offsHead_;
  int64_t  minOff_;   // offs_の最小値(最後のadd()の時点)
  uint32_t mapEpoch_; // 対応づけをやり直した回数

  Rep    reps_[MAX_REPORTS];
  size_t head_;
  size_t count_;

  bool    haveNextSec_;
  int64_t nextSec_;
  bool    havePrevBound_;
  Rep     prevBound_;
  int64_t prevBoundFit_; // prevBound_の当てはめた時刻(ts×FIT_SCALE)
  int64_t prevBoundPos_; // 補間した区切りの周期数(×CYC_SCALE)
  int64_t prevBoundIts_; // 補間した区切りの時刻(ts×FIT_SCALE)

  FreqWindowStats stats_;
};
