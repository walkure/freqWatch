#pragma once

#include <stddef.h>
#include <stdint.h>

#include "FreqLinkParser.h"
#include "FreqWindower.h"

// CH32V003周波数センサーからのUART受信モジュール(ハードウェアUART0のRX=GPIO3、受信専用)。
// 形式は ../CH32V003/PROTOCOL.md を参照(2026-11-25以降の累計報告R行・状態行S行。旧形式の1秒フレームは読まない)。
//
// UART0のTX(GPIO1)は診断出力(Serial.print)と兼用で、送受信は同じボーレートになる。
// Serial.begin()はmain.cppのsetup()でFREQLINK_BAUDを使って行う。
// 開発ボードESPr DeveloperではGPIO3にFT231XSのTXDも470Ω経由でつながっているため、
// ESP8266へ書き込むときはCH32V003のTX線を外すこと。また、PC側からCOM8へ何も送信しないこと。
//
// freqLinkLoop()をmain loop()から毎回無条件に呼び、受信できたバイトを貯めて1行分揃うたびに解釈する。
// R行は届いた時刻(micros64())と一緒にFreqWindowerへ渡し、freqLinkEmitSeconds()で1秒ごとの値を取り出す。
// 行の解釈(FreqLinkParser)と1秒の区切り(FreqWindower)はネイティブユニットテスト済み。

// CH32V003側のUART_BAUD(../CH32V003/src/main.c)と必ず合わせること。ESP8266のROMブートローダと
// 同じ速度なので、1本のシリアルモニタでブートログから診断出力まで読める。
constexpr uint32_t FREQLINK_BAUD = 74880;

void freqLinkBegin();
void freqLinkEnd();

// 受けた1行(末尾のCRは除く。解釈できなかった行も含む)ごとに呼ぶ関数を登録する(UartTapでLANへ流す用)。
// 解釈より前に、freqLinkLoop()の中(loop()の文脈)から呼ばれる。nullptrで解除
typedef void (*FreqLinkLineTap)(const char *line, size_t len);
void freqLinkSetLineTap(FreqLinkLineTap tap);

// main loop()から毎回呼ぶこと(mqttUplinkLoop()と同じ位置づけ)
void freqLinkLoop();

// 決められる秒まで1秒ごとの値を作り、1秒ごとに fn(t, freqX10000, ctx) を呼ぶ(FreqWindower::emit())。
// main loop()から毎回呼ぶ。monoToRealUs: 実時刻[us] − micros64()(NTP同期前は0)。
// realNowUs: 今の実時刻[us](NTP同期前はmicros64())。同期前のtは起動からの秒(仮の秒)になる。
size_t freqLinkEmitSeconds(int64_t monoToRealUs, int64_t realNowUs, FreqWindower::EmitFn fn, void *ctx);

// NTP同期を初めて検知したときに1回呼ぶ。仮の秒の続きを実時刻の秒から始める(FreqWindower::rebase())。
// MqttUplinkの付け替え(mqttUplinkResolveProvisional())と同じoffsetUsを渡すこと。
void freqLinkRebase(int64_t offsetUs);

// 1秒の区切りの統計(出した秒、出さなかった理由ごとの秒数)
const FreqWindowStats &freqLinkWindowStats();

// 報告の時刻の対応づけ(FreqWindower::mapping())。NtpClockがTCXOの時間軸に使う。まだ報告が無ければfalse
bool freqLinkMapping(int64_t *minOffUs, uint32_t *epoch);

// 直近に出した1秒の値の周波数[Hz]を返す。一定時間(FREQLINK_STALE_MS)以内に出していなければNaN。
// LCD表示・/metrics等、floatで十分な用途向け。有効性判定(NaN/isfinite)もこちらを使うこと。
// MQTTへはfreqLinkEmitSeconds()の固定小数点値をそのまま送る(floatを経由しない)。
float freqLinkRead();

// 以下の累計カウンタはすべてESP8266起動以降の累計(freqLinkBegin()では0に戻らない)。
uint32_t freqLinkReportCount(); // 受理したR行の数
uint32_t freqLinkErrorCount();  // 行として解釈できなかった数(lerr)

// CH32V003がノイズとして棄却したパルスの累計。S行のrej(CH32V003起動後の累計)の増分を積算したもの
uint32_t freqLinkRejectedTotal();

// S行のrovr(CH32V003が送る前に上書きしたR行の累計)の直近の値
uint32_t freqLinkLastReportOverrun();

// CH32V003がTCXOロック失敗を報告しているか(一定時間以内にERR行を受信していればtrue)。
// trueの間はR行が来ないのでfreqLinkRead()もNaNを返すが、呼び出し側はこれを見て
// 「単に通信が止まっている」ではなく「CH32V003側がTCXO異常を検知して観測を停止している」と区別して報告できる。
bool freqLinkTcxoErrorActive();

// freqLinkTcxoErrorActive()がtrueの間、直近に報告されたclk=の値(HSIフォールバックなら48000000)
uint32_t freqLinkTcxoErrorClockHz();

// 起動からの累計TCXOエラー行受信数
uint32_t freqLinkTcxoErrorCount();

// CH32V003がゼロクロスパルス未検出(フォトカプラ故障・配線断・AC側停電等)を報告しているか
// (一定時間以内にnosig=1のS行を受信していればtrue)。
bool freqLinkNoSignalErrorActive();

// 起動からの累計nosig=1のS行受信数
uint32_t freqLinkNoSignalErrorCount();

// 直近に受信したnosig=1のS行の判定値(揃っていなければvalid=false)
FreqLinkNoSignalDiag freqLinkLastNoSignalDiag();

// ESP8266起動以降にCH32V003からBOOT行を受信した回数。1を超えたら、運用中にCH32V003が
// (電源瞬断等で)想定外に再起動したことを意味する。
uint32_t freqLinkBootCount();

// 直近のBOOT行のclk=/icf=/target=の値(一度も受信していなければ全て0)
uint32_t freqLinkLastBootClockHz();
uint32_t freqLinkLastBootIcf();
uint32_t freqLinkLastBootTargetSamples();

// 直近のBOOT行のrst=(CH32V003のリセット原因、例: "por"、"por+pin")。未受信・rst=無しなら空文字列
const char *freqLinkLastBootRst();

// UART0ハードウェアが検出した受信オーバーラン(受信バッファ溢れ)の累計回数。
// 増えている場合、freqLinkLoop()の呼び出し間隔が長すぎる(loop()がブロックされている)ことを疑う。
uint32_t freqLinkUartOverrunCount();

// UART0ハードウェアが検出した受信エラー(フレーミングエラー・パリティエラー)の累計回数。
// 増えている場合、信号線のノイズやボーレートのずれを疑う。
uint32_t freqLinkUartRxErrorCount();

// ESP8266起動以降にCH32V003が報告した電源電圧低下(PVD、VDD<2.9V)の累計回数。
// S行のpvd(CH32V003起動後の累計)はCH32V003の再起動で0に戻るので、増分をESP8266側で積算している。
uint32_t freqLinkPvdLowTotal();

// 入力がLowだった幅(PC817のLEDが点いている時間)の集計。CTRが年月で下がると縮むので、フォトカプラの劣化を
// 基板を外さずに見るために使う(../CH32V003/PROTOCOL.md のS行lwn/lws/lwmin/lwmax)。単位はTIM2のティック。
struct FreqLinkLowWidth {
  uint32_t n;   // 幅を測れた周期の数
  uint64_t sum; // 幅の合計(平均はsum/n)
  uint32_t min, max;
};

// 前回呼んでからの集計を返し、集計を0に戻す(statusの送信ごとに1回呼ぶ)
FreqLinkLowWidth freqLinkTakeLowWidth();

// ESP8266起動以降に、CH32V003がLowの幅を測れなかった周期の累計(S行lwxの増分の積算)
uint32_t freqLinkLowWidthExcludedTotal();

// R行のts・Lowの幅の単位(TIM2のティック周波数)。BOOT行のtick=、無ければ既定の1.5MHz
uint32_t freqLinkTickHz();
