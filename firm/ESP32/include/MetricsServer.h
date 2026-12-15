#pragma once

#include <stdint.h>

// /metrics(Prometheus形式の周波数)を返すHTTPサーバーを始める
void metricsServerStart();

// /metricsで返す周波数を更新する(周波数×10000の整数。0なら測れていない)
void metricsSetFreqX10000(uint32_t freqX10000);
