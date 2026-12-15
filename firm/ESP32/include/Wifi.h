#pragma once

#include <stddef.h>
#include <stdint.h>

// WiFi(STA)・NTP・mDNS(freqdev.local)を始める。切れたら自動でつなぎ直す
void wifiStart();

// IPアドレスを持っているか
bool wifiConnected();

// IPを取得した回数。値が変わったら(再)接続した(WireGuardのつなぎ直しの合図に使う)
uint32_t wifiGotIpCount();

// IPアドレスを"a.b.c.d"で書く(未接続なら空文字列)
void wifiLocalIP(char *buf, size_t len);
