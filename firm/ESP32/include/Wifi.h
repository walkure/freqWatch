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

// つながっているAPの電波の強さ(dBm)。つながっていなければ0
int wifiRssi();

// SNTPで時刻を合わせた記録(statusトピック用)
struct SntpStats {
  uint32_t syncs;         // 合わせた回数
  int64_t lastSyncMonoUs; // 最後に合わせたesp_timer_get_time()(まだなら0)
  int64_t lastDeltaUs;    // 最後に合わせたときの、サーバの時刻 − 自分の時計(初回は時刻を書き換えた後に測るので約0)
  int64_t pendingUs;      // adjtime()でまだ合わせ終わっていない量
  int lastServer;         // 最後に返事をしたサーバの番号(ESP_SNTP_SERVER_LISTの順、0から。まだなら-1)
  char lastServerIp[16];  // そのサーバのアドレス("a.b.c.d"。まだなら空)
};
SntpStats wifiSntpStats();

// つながっていたWi-Fiが切れた記録(statusトピック・errorトピック用)。つなぎ直しの試行中の失敗は数えない
struct WifiDisconnectStats {
  uint32_t count; // つながっていた状態から切れた回数
  int reason;     // 最後に切れたときの理由(wifi_err_reason_t。まだなら0)
  int64_t epoch;  // そのときの実時刻(epoch秒。まだ・時刻が合う前なら0)
};
WifiDisconnectStats wifiDisconnectStats();
