#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003 -> ESP8266 送信フレームの構築(ハードウェア非依存の純粋ロジック)。
// フレーム契約は ../PROTOCOL.md を参照:
//   "<freq_x10000> <sample_count> <rejected_count> <checksum>\r\n"  (checksumは大文字2桁16進)
//
// buf に書き込んだバイト数を返す('\0'終端は付与しない、UART送信でそのまま使う用途のため)。
// buf/bufLenが小さすぎて書ききれない場合は何も書き込まず0を返す。

#ifdef __cplusplus
extern "C" {
#endif

size_t freqLinkBuildFrame(uint32_t freqX10000, uint16_t sampleCount, uint16_t rejectedCount, char *buf, size_t bufLen);

#ifdef __cplusplus
}
#endif
