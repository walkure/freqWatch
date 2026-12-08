#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003からUARTで受けた行を、LAN内のTCPクライアントへそのまま流す(読み取り専用の観測用)。
// 本番基板は箱の中でUARTを外から見られないため、R行・S行・BOOT行・解釈できなかった行を
// `nc <ESP8266のIP> 2323` などで見られるようにする。周波数の計算・MQTTには一切関わらない。
//
// 各行は "<実時刻の秒>.<ミリ秒> <受けた行>\n"(NTP同期前は起動からの秒)。クライアントからの入力は読み捨てる。
// 送り先のバッファが空いていなければ、その行は捨てて数え、次に送れたときに "# dropped <n>" を出す
// (観測のためにloop()を待たせない)。同時に接続できるのはUART_TAP_MAX_CLIENTS台まで。

constexpr uint16_t UART_TAP_PORT        = 2323;
constexpr int      UART_TAP_MAX_CLIENTS = 2;

// setup()で1回呼ぶ。WiFiの接続状態に関係なく待ち受ける(どのアドレスでも受ける)
void uartTapBegin();

// 受けた1行(改行・末尾の'\r'は含まない)を接続中のクライアントへ流す。loop()の文脈から呼ぶこと
void uartTapLine(const char *line, size_t len);
