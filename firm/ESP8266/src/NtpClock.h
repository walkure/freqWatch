#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

// 時刻はすべてここで合わせる(lwIPのSNTP・configTime()は使わない。DEVLOG.md 12節)。
// 計算はTimeDiscipline・NtpCalc(ネイティブでテスト)、ここはlwIPのUDP/DNSと送る時刻の管理だけ。
//
// なぜSNTPを使わないか: lwIPのSNTPは1回の応答の送信時刻をそのまま時計に入れ、往復の遅れを補正しない。
// ESP8266はWiFiの省電力(modem sleep)で受信が数十ms待たされることがあり、合わせるたびに十数〜数十ms
// 遅れた(試験機で-26.7ms、-15.6ms)。ここでは4回送って往復の一番短い回を使い、往復の遅れも補正する。
//
// 問い合わせ(4回を1組。1秒おき→2秒おきに送り、往復の一番短かった1回を使う):
// - 時刻がまだ無い間(起動直後): WiFiがつながったらすぐ1組送り、使える応答が無ければ10秒後に次のサーバーで
//   やり直す。送る間隔はmillis()で決める。NTPはWireGuardを通らずWiFiから直接出るので、WireGuardより先に
//   時刻が合う(WireGuardの接続開始には時刻が要る)。
// - 時刻が合った後: 毎時11・26・41・56分の47・49・51・53秒。CH32V003の再起動後は次の47秒にも1組。
//   statusの23秒・pingの7秒/37秒とは重ならない(DEVLOG.md 10.3節)。
// - NTP_SERVERSの先頭に送り、1組で使える応答が1つも無ければ次からは次のサーバーへ替える。
//
// システムの時計(gettimeofday()・time(NULL)。WireGuard、status、送る秒の判定、1秒の区切りの予備に使う):
// - 1組ごとにsettimeofday()で合わせる。TCXOの当てはめ(TimeDiscipline)ができていて、測った時刻と
//   1秒未満しか違わなければ当てはめの時刻で、そうでなければ測った時刻そのもので合わせる。
// - 当てはめができている間は1秒ごとに比べ、2ms以上ずれていたら合わせ直す(ESP8266の水晶で約4分ごと)。

// NTPサーバーの一覧。先頭から使い、使える応答が無かったら次へ替える。
// time.google.comはうるう秒の前後に時刻をずらす(リープスミア)ので、ずらさないサーバーと混ぜない。
constexpr size_t NTP_SERVER_COUNT = 2;
extern const char *const NTP_SERVERS[NTP_SERVER_COUNT];

struct NtpClockStats {
  uint32_t bursts;      // 問い合わせた組の数
  uint32_t failed;      // 使える応答が1つも無かった組の数
  uint32_t accepted;    // 当てはめに使った測定
  uint32_t rejected;    // 当てはめから外れて捨てた測定
  uint32_t slow;        // 往復が直近の最短より長くて使わなかった測定
  uint32_t restarts;    // 続けて外れたので当てはめを始め直した回数
  int32_t  lastDelayUs; // 最後の組の、往復の一番短かった測定の往復の遅れ
  int32_t  lastSysErrUs; // そのときのシステムの時計 − 測った実時刻(前に合わせてから水晶でずれた分)
  int32_t  lastResidUs; // 最後に使った測定の、使う前の当てはめからの外れ
  int32_t  rateppb;     // TCXOに対する実時刻の進みの差(ppb)
  uint32_t clockSets;   // システムの時計をsettimeofday()で合わせた回数
};

void ntpClockBegin();

// loop()から毎回呼ぶ。wifiUpはWiFiが繋がっているか
void ntpClockLoop(bool wifiUp);

// FreqWindowerの対応づけ(FreqWindower::mapping())と今のmicros64()を渡す。毎回呼んでよい
void ntpClockObserveMapping(uint32_t epoch, int64_t minOffUs, int64_t monoUs);

// micros64()の値monoUsでの「実時刻 − micros64()」(TCXOの当てはめ)。まだ無ければfalse
bool ntpClockMonoToReal(int64_t monoUs, int64_t *thetaUs);

NtpClockStats ntpClockStats();
