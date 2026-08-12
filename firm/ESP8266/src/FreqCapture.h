#pragma once

#include <stdint.h>

// GPIO12のゼロクロス割り込みから電源周波数を測定するモジュール

void freqCaptureBegin();
void freqCaptureEnd();

// 直近の測定区間の周波数を返す。サンプルが無ければNaN
float freqCaptureRead();

// TEMP: 診断用。直近のfreqCaptureRead()が対象とした区間の、有効サンプル数と
// ノイズとして棄却されたサンプル数。検証後に削除すること
uint16_t freqCaptureLastSampleCount();
uint32_t freqCaptureLastNoiseCount();

// TEMP: 診断用。直近の区間内で、ノイズ棄却されなかった個々のパルスの瞬時周波数の
// 最小値・最大値。サンプルが無ければNaN。検証後に削除すること
float freqCaptureLastMinInstFreq();
float freqCaptureLastMaxInstFreq();
