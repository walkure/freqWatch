#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

// GPIO34の立ち下がりをMCPWMでキャプチャし、エッジ1本ごとに(区間, 番号, 時刻)を記録する。
// 13ms未満の間隔のエッジを捨て、30msより空いたら区間を変える(EdgeFilter.h)。
// 記録はリングバッファに溜め、測定のタスクがcaptureTakeEdges()で取り出してEdgeWindowerに渡す。

struct CaptureEdge {
  uint32_t seg;       // エッジが途切れずに続いている区間の番号
  uint32_t n;         // 区間の中の通し番号
  uint64_t ts;        // キャプチャの時刻(captureTickHz()、64ビットに延ばした値)
  int64_t  arrivalUs; // 割り込みで読んだesp_timer_get_time()
};

struct CaptureStats {
  uint32_t accepted;   // 採ったエッジ
  uint32_t rejected;   // 13ms未満の間隔で捨てたエッジ(ノイズのパルス)
  uint32_t segments;   // 区間を始めた回数(取りこぼし・信号断)
  uint32_t overflow;   // リングバッファが一杯で捨てたエッジ
  bool     haveEdge;   // 起動してからエッジを1本でも採ったか
  int64_t  lastEdgeUs; // 最後に採ったエッジのesp_timer_get_time()
};

esp_err_t setupCapture();

// キャプチャの分解能(ESP32ではAPBの80MHz)
uint32_t captureTickHz();

// 溜まっているエッジを古い順に最大max本取り出す。取り出した本数を返す
size_t captureTakeEdges(CaptureEdge *out, size_t max);

CaptureStats captureStats();
