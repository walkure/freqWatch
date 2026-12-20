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
// - 4回はNTP_SERVERSの1つ(ふだんは先頭のNICT)に送る。使える応答が無い組が3組続けば次の源へ替える(起動直後は1組で)。
// - 確かめ(TimeVote.h、RFC 8633 3.2節): 起動時、1時間ごと、測った時刻が今の時計から1秒以上・当てはめから
//   20ms(TimeDiscipline::REJECT_US)を超えて違うとき、NICT以外を使っているときは、4回の後に残りの源へ
//   1回ずつ(55〜58秒)問い合わせ、5つの源の多数決(3つ以上が100ms以内で一致)を取る。
//   NICTだけが多数と食い違ったら、その測定は使わず合意の中で往復の一番短い源へ替え(当てはめは始め直す)、
//   時計は合意の値に合わせる。NICTが合意に戻ったらNICTへ戻す。
//
// システムの時計(gettimeofday()・time(NULL)。WireGuard、status、送る秒の判定、1秒の区切りの予備に使う):
// - 1組ごとにsettimeofday()で合わせる。TCXOの当てはめ(TimeDiscipline)ができていて、測った時刻と
//   1秒未満しか違わなければ当てはめの時刻で、そうでなければ測った時刻そのもので合わせる。
// - ただし初めて合わせるときと、1秒以上動かすときは、多数決の合意と一致する時刻だけにする。ビルドした日より
//   前には合わせず、時刻が合った後に1000秒を超えて未来へは合意があっても動かさない(TimeVote::judgeStep)。
//   NTPの誤りで時計が未来へ飛ぶと、WireGuardのハンドシェイクが相手に捨てられ続けるため(DEVLOG.md 14節)。
// - 当てはめができている間は1秒ごとに比べ、2ms以上ずれていたら合わせ直す(ESP8266の水晶で約4分ごと)。

// NTPサーバーの一覧(互いに独立した源。先頭を当てはめに使う)。
// time.google.comはうるう秒の前後に時刻をずらす(リープスミア)ので、ずらさないサーバーと混ぜない。
constexpr size_t NTP_SERVER_COUNT = 5;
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
  uint32_t stepsHeld;   // 合わせるのを見送った回数(合意が無い・1000秒を超えて未来・ビルド日より前)
  uint32_t checks;      // 多数決の確かめをした回数
  uint32_t primarySwitches; // 当てはめに使う源を替えた回数
  uint32_t primary;     // 今当てはめに使っている源(NTP_SERVERSの番号)
};

void ntpClockBegin();

// loop()から毎回呼ぶ。wifiUpはWiFiが繋がっているか
void ntpClockLoop(bool wifiUp);

// FreqWindowerの対応づけ(FreqWindower::mapping())と今のmicros64()を渡す。毎回呼んでよい
void ntpClockObserveMapping(uint32_t epoch, int64_t minOffUs, int64_t monoUs);

// micros64()の値monoUsでの「実時刻 − micros64()」(TCXOの当てはめ)。まだ無ければfalse
bool ntpClockMonoToReal(int64_t monoUs, int64_t *thetaUs);

NtpClockStats ntpClockStats();
