#pragma once

#include <stdint.h>

#include "esp_err.h"

// GPIO34の立ち下がりをMCPWMでキャプチャし、パルス間隔を数える
esp_err_t setupCapture();

// 前回呼んでから今回までに数えた分を取り出して、カウンタを0に戻す。
// 公称周波数±6Hzに入る間隔だけで求めた周波数を、10000倍した整数(四捨五入)で返す。
// 範囲内の間隔が1つも無ければfalse
bool takeCapturedFreqX10000(uint32_t *freqX10000);
