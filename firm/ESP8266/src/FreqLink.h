#pragma once

#include <stdint.h>

#include "FreqLinkParser.h"

// CH32V003周波数センサーからのUART受信モジュール(ハードウェアUART0のRX=GPIO3、受信専用)。
// フレーム契約は ../CH32V003/PROTOCOL.md を参照。
//
// UART0のTX(GPIO1)は診断出力(Serial.print)と兼用で、送受信は同じボーレートになる。
// Serial.begin()はmain.cppのsetup()でFREQLINK_BAUDを使って行う。
// 開発ボードESPr DeveloperではGPIO3にFT231XSのTXDも470Ω経由でつながっているため、
// ESP8266へ書き込むときはCH32V003のTX線を外すこと。また、PC側からCOM8へ何も送信しないこと。
//
// 「observationとtransmissionの分離」の考え方:
// freqLinkLoop()をmain loop()から毎回無条件に呼び、受信できたバイトを貯めて
// 1行分揃うたびにパースする。freqLinkRead()は直近の有効値をいつでも即座に返す。
//
// パース本体(FreqLinkParser.h)はネイティブユニットテスト済み。CH32V003実機からの
// 受信自体は確認済み(../CH32V003/SETUP.md 12章参照)。以前のGPIO12直接キャプチャ(FreqCapture)は
// 本モジュールへの切替後に削除した。

// CH32V003側のUART_BAUD(../CH32V003/src/main.c)と必ず合わせること。ESP8266のROMブートローダと
// 同じ速度なので、1本のシリアルモニタでブートログから診断出力まで読める。
constexpr uint32_t FREQLINK_BAUD = 74880;

void freqLinkBegin();
void freqLinkEnd();

// main loop()から毎回呼ぶこと(mqttUplinkLoop()と同じ位置づけ)
void freqLinkLoop();

// 直近の有効フレームの周波数[Hz]を返す。一定時間(FREQLINK_STALE_MS)以内に
// 有効フレームが無ければNaNを返す。
// LCD表示等、floatで十分な用途向け。有効性判定(NaN/isfinite)はこちらを使うこと。
float freqLinkRead();

// 直近の有効フレームのfreq_x10000(CH32V003 PROTOCOL.mdと同じ固定小数点、周波数×10000の整数)を
// そのまま返す。floatを経由しないため表現誤差が入らない。有効フレームが一度も無ければ0を返す
// (有効性判定にはfreqLinkRead()のisfinite/NaNを使うこと、この関数自体は鮮度を判定しない)。
// MQTT送信等、CH32V003本来の精度(小数点4桁)をそのまま保ちたい用途向け。
uint32_t freqLinkReadFixedPoint();

// 以下の累計カウンタはすべてESP8266起動以降の累計(freqLinkBegin()では0に戻らない)。
uint32_t freqLinkFrameCount();
uint32_t freqLinkErrorCount(); // 行として解釈できなかった数(lerr)

// 有効フレームのrejected_countの累計
uint32_t freqLinkRejectedTotal();

// 直近の有効フレームのrejected_count(今回バッチ内でのノイズ棄却数、PROTOCOL.md参照)
uint16_t freqLinkLastRejectedCount();

// CH32V003がTCXOロック失敗を報告しているか(一定時間以内にERR行を受信していればtrue)。
// trueの間はfreqLinkRead()もNaNを返す(有効フレームが来ないため)が、呼び出し側はこれを見て
// 「単に通信が止まっている」ではなく「CH32V003側がTCXO異常を検知して観測を停止している」と
// 区別して報告できる。
bool freqLinkTcxoErrorActive();

// freqLinkTcxoErrorActive()がtrueの間、直近に報告されたclk=の値(HSIフォールバックなら48000000)
uint32_t freqLinkTcxoErrorClockHz();

// 起動からの累計TCXOエラー行受信数
uint32_t freqLinkTcxoErrorCount();

// CH32V003がゼロクロスパルス未検出(フォトカプラ故障・配線断・AC側停電等)を報告しているか
// (一定時間以内にERR行を受信していればtrue)。TCXOエラーとは別の故障モードとして区別できる。
bool freqLinkNoSignalErrorActive();

// 起動からの累計no_zerocross_signalエラー行受信数
uint32_t freqLinkNoSignalErrorCount();

// 直近に受信したno_zerocross_signal行の診断値(一度も受信していなければvalid=false)
FreqLinkNoSignalDiag freqLinkLastNoSignalDiag();

// ESP8266起動以降にCH32V003からBOOT行を受信した回数。1を超えたら、運用中にCH32V003が
// (電源瞬断等で)想定外に再起動したことを意味する。
uint32_t freqLinkBootCount();

// 直近のBOOT行のclk=/icf=/target=の値(一度も受信していなければ全て0)
uint32_t freqLinkLastBootClockHz();
uint32_t freqLinkLastBootIcf();
uint32_t freqLinkLastBootTargetSamples();

// UART0ハードウェアが検出した受信オーバーラン(受信バッファ溢れ)の累計回数。
// 増えている場合、freqLinkLoop()の呼び出し間隔が長すぎる(loop()がブロックされている)ことを疑う。
uint32_t freqLinkUartOverrunCount();

// UART0ハードウェアが検出した受信エラー(フレーミングエラー・パリティエラー)の累計回数。
// 増えている場合、信号線のノイズやボーレートのずれを疑う。
uint32_t freqLinkUartRxErrorCount();

// 直近のBOOT行のrst=(CH32V003のリセット原因、例: "por"、"por+pin")。未受信・rst=無しなら空文字列
const char *freqLinkLastBootRst();

// ESP8266起動以降にCH32V003が報告した電源電圧低下(PVD、VDD<2.9V)の累計回数。
// CH32V003側の累計(PVD low cnt=)はCH32V003の再起動で0に戻るので、増分をESP8266側で積算している。
uint32_t freqLinkPvdLowTotal();

// 有効フレームの通し番号seq(0始まり。freqLinkFrameCount()-1が最新)のfreq_x10000を返す。
// 直近8件だけ保持しており、それより古いもの・まだ届いていないものはfalse。
bool freqLinkFrameBySeq(uint32_t seq, uint32_t *outFreqX10000);
