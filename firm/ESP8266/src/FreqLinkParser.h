#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003センサーからのUARTフレームを解釈する純粋ロジック(Arduino/ESP8266 APIに依存しない)。
// フレーム契約は ../CH32V003/PROTOCOL.md を参照:
//   "<freq_x10000> <sample_count> <rejected_count> <checksum>"  (checksumは大文字2桁16進)
// line は "\r\n" を含まない1行分のバイト列を渡すこと(行の切り出しは呼び出し側の責務)。
//
// 成功したらtrueを返し、outFreqX10000/outSampleCount/outRejectedCountに値を書き込む。
// チェックサム不一致・フォーマット異常の場合はfalseを返し、出力先は書き換えない。
bool freqLinkParseFrame(const char *line, size_t len, uint32_t *outFreqX10000, uint16_t *outSampleCount, uint16_t *outRejectedCount);

// CH32V003がTCXOロック失敗時に送るエラー行("ERR tcxo_lock_failed clk=<SystemCoreClock>")を
// 認識する。frameとは異なりチェックサムが無い生ログなので、プレフィックス一致+clk値の
// 数値検証のみで判定する。一致したらtrueを返し、outClockHzにclk=の値を書き込む。
bool freqLinkParseTcxoError(const char *line, size_t len, uint32_t *outClockHz);

// ERR no_zerocross_signal行に付く診断値(CH32V003 PROTOCOL.md参照)。単位はいずれもTIM2の
// オーバーフロー回数(TCXO 12MHz/PSC=7構成で1回≒43.7ms)。hpのみ0/1のフラグ。
struct FreqLinkNoSignalDiag {
  bool     valid;        // 5項目すべてを読み取れたときだけtrue(診断値無しの旧形式ならfalse)
  uint32_t sinceCapture; // sc=  直近の有効キャプチャからの経過
  uint32_t threshold;    // th=  無信号と判定する閾値
  uint32_t overflowCount;            // oc=  判定時点のオーバーフロー累計
  uint32_t lastCaptureOverflowCount; // lco= 直近の有効キャプチャ時点のオーバーフロー累計
  uint32_t havePrev;     // hp=  起動後に有効キャプチャが1回でもあったか(0/1)
};

// CH32V003がゼロクロスパルス未検出(フォトカプラ故障・配線断・AC側停電等)時に送るエラー行
// ("ERR no_zerocross_signal[ sc=.. th=.. oc=.. lco=.. hp=..]")を認識する。
// "ERR no_zerocross_signal"の直後が行末か空白であれば一致とみなし、trueを返す。
// 後続の"key=値"は既知のキーだけ読み取り、未知のキーは読み飛ばす(将来の項目追加への前方互換)。
// outDiagには常に書き込む(診断値が揃わなければvalid=false)。
bool freqLinkParseNoSignalError(const char *line, size_t len, FreqLinkNoSignalDiag *outDiag);

// CH32V003が電源電圧低下(PVD、下降2.9V)の回数が増えた時に送る行("PVD low cnt=<累計> now=<0|1>")を
// 認識する。cntはCH32V003起動以降の累計(CH32V003の再起動で0に戻る)、nowは送信時点でVDDが閾値未満なら1。
// cnt=は必須、now=は省略時0。未知のキーは読み飛ばす。一致したらtrueを返し、outCount/outNowに書き込む。
bool freqLinkParsePvdLow(const char *line, size_t len, uint32_t *outCount, uint32_t *outNow);

// CH32V003が起動直後に1回だけ送るBOOT行("BOOT clk=<SystemCoreClock> icf=<IC2F値> target=<TARGET_SAMPLES>")
// を認識する。clk/icf/targetはビルド時固定値で実行中は変化しないが、SWD無しで確認できるように
// するためと、この行の出現自体を再起動イベントの通知として使うために毎回送る。
// 一致したらtrueを返し、outClockHz/outIcf/outTargetSamplesに値を書き込む。
// target=の後ろには省略可能な"key=値"が続く。rst=(リセット原因、例: "por+pin")はoutRstに
// NUL終端で書き込む(rstSize-1文字で切り詰め、rst=が無ければ空文字列。outRst=nullptrなら読まない)。
// 未知のキーは読み飛ばす(前方互換)。
bool freqLinkParseBootAnnounce(const char *line, size_t len, uint32_t *outClockHz, uint32_t *outIcf, uint32_t *outTargetSamples,
                               char *outRst = nullptr, size_t rstSize = 0);
