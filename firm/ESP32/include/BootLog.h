#pragma once

#include <stddef.h>
#include <stdint.h>

// 再起動の直前のログを残す。ESP_LOGの出力(UARTにも今までどおり出す)と、bootLogMark()の行を
// RTCのメモリ(リセットでは消えず、電源を切ると消える)の輪に書いておく。起動したら前の回の中身を
// 取り出し、MQTTで送る(MqttUplink)。UARTをつないでいなくても、再起動の前に何があったかが分かる。
//
// パニックの表示(esp_rom_printf)はESP_LOGを通らないので残らない。代わりにESP-IDFがフラッシュの
// coredumpパーティションに書くコアダンプから、落ちたタスク・PC・例外の理由・バックトレースを読み、
// 前の回のログの先頭に"PANIC ..."の1行として付ける(読んだら消す)。

// 起動したらできるだけ早く、ESP_LOGを使う前に一度だけ呼ぶ。前の回のログを取り出し、輪を空にして
// ESP_LOGの出力を輪にも書くようにする
void bootLogStart();

// 前の回のログ(古い順、途中で切れた先頭の行は除く)。無ければ長さ0
// (電源を入れた後・RTCのメモリが壊れていた)
const char *bootLogPrevious(size_t *len);

// 輪にだけ1行書く(UARTには出さない)。改行は付ける
void bootLogMark(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
