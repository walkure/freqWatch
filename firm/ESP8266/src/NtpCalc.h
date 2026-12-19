#pragma once

#include <stddef.h>
#include <stdint.h>

// NTPの要求・応答と、往復の遅れを補正した時刻の差の計算(RFC 5905 / RFC 4330)。
// Arduino/ESP8266 APIに依存しない(test/test_time_disciplineでネイティブにテストする)。
//
// lwIPのSNTP(configTime())は SNTP_COMP_ROUNDTRIP=0 でビルドされていて、サーバーが応答を送り出した時刻を
// そのまま時計に入れる。そのため時計は「サーバーから届くまでの時間」だけ遅れ、その量も毎回変わる
// (DEVLOG.md 12節。そのためSNTPは使っていない)。ここでは送った時刻t1と受けた時刻t4を自分で持ち、
// 往復の遅れを補正する。

constexpr size_t NTP_PACKET_SIZE = 48;

// 要求を作る。transmit timestampの欄に cookie を入れ、応答のorigin timestampと照らして、
// 自分の要求への応答かを確かめる(古い応答や他所からのパケットを捨てる)。
void ntpBuildRequest(uint8_t *buf, uint64_t cookie);

// 応答を確かめ、サーバーが要求を受けた時刻t2と応答を送った時刻t3を、Unix時刻のマイクロ秒で返す。
// サーバーモード・バージョン・同期済み(LI≠3、stratum 1〜15)・origin=cookieでなければfalse。
bool ntpParseResponse(const uint8_t *buf, size_t len, uint64_t cookie, int64_t *t2Us, int64_t *t3Us);

// t1/t4は自分の時計(何でもよい。ESP8266ではmicros64())、t2/t3はサーバーの時刻。
// *thetaUs = サーバーの時刻 − 自分の時計(往復の真ん中での値)、*delayUs = 往復からサーバー内の時間を引いたもの。
void ntpOffsetDelay(int64_t t1, int64_t t2, int64_t t3, int64_t t4, int64_t *thetaUs, int64_t *delayUs);
