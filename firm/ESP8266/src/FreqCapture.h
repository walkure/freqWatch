#pragma once

// GPIO12のゼロクロス割り込みから電源周波数を測定するモジュール

void freqCaptureBegin();
void freqCaptureEnd();

// 直近の測定区間の周波数を返す。サンプルが無ければNaN
float freqCaptureRead();
