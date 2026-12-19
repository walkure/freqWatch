#pragma once

#include <stdint.h>

// キャプチャ割り込みで、エッジ1本ごとに行う判定(ESP-IDFに依存しない。test/test_edge_windowerで確かめる)。
// 割り込みの中から呼ぶので、割り算を使わず、ヘッダの中に書いてインライン展開させる。

// 32ビットのキャプチャ値(80MHzで約53.7秒で一周する)を64ビットに延ばす。前のエッジから長く空いて
// 一周以上回った分は、割り込みで読んだ単調な時計(µs)の経過から足す。
// lastTs/lastCap/lastArrUs: 前のエッジ(捨てたエッジも含む)の値。ticksPerUs: キャプチャの1µsあたりのtick
inline uint64_t extendCapture(uint64_t lastTs, uint32_t lastCap, int64_t lastArrUs, uint32_t cap, int64_t arrUs,
                              uint32_t ticksPerUs) {
  const uint32_t d32 = cap - lastCap;
  const int64_t elapsedUs = arrUs - lastArrUs;
  uint64_t wraps = 0;
  // 一周の半分(約27秒)より空いたときだけ数える。経過tickと32ビットの差の食い違いを、一周の単位に丸める
  if (elapsedUs > 20 * 1000000LL) {
    const uint64_t elapsedTicks = (uint64_t)elapsedUs * ticksPerUs;
    if (elapsedTicks > d32) {
      wraps = (elapsedTicks - d32 + (1ULL << 31)) >> 32;
    }
  }
  return lastTs + d32 + (wraps << 32);
}

// 13ms未満の間隔のエッジを捨て、30msより空いたら区間(seg)を変える(../CH32V003/PROTOCOL.mdと同じ規則)。
// 60Hzの1周期は16.7msなので、13ms未満はノイズのパルス。30msより空いたのはエッジを取りこぼしたか、信号が途切れた。
struct EdgeFilter {
  uint64_t minTicks; // これ未満の間隔は捨てる
  uint64_t gapTicks; // これより空いたら区間を変える
  bool     haveAcc = false;
  uint64_t lastAcc = 0;
  uint32_t seg = 0;
  uint32_t n = 0;
  uint32_t accepted = 0;
  uint32_t rejected = 0;
  uint32_t segments = 0;

  // 採ったならtrueで、*outSeg・*outNにそのエッジの区間と番号を入れる
  bool accept(uint64_t ts, uint32_t *outSeg, uint32_t *outN) {
    if (haveAcc) {
      const uint64_t d = ts - lastAcc;
      if (d < minTicks) {
        rejected++;
        return false;
      }
      // nが2^31に届いたら(60Hzで約1.1年)区間を変え、番号の比較が一周で崩れないようにする
      if (d > gapTicks || n >= 0x7fffffffu) {
        seg++;
        n = 0;
        segments++;
      } else {
        n++;
      }
    } else {
      seg++;
      n = 0;
      segments++;
      haveAcc = true;
    }
    lastAcc = ts;
    accepted++;
    *outSeg = seg;
    *outN = n;
    return true;
  }
};
