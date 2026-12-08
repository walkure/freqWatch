#pragma once

#include <stddef.h>
#include <stdint.h>

// CH32V003センサーからのUARTの行を解釈する純粋ロジック(Arduino/ESP8266 APIに依存しない)。
// 形式は ../CH32V003/PROTOCOL.md を参照。
// line は "\r\n" を含まない1行分のバイト列を渡すこと(行の切り出しは呼び出し側の責務)。
// どの関数も、一致しなければfalseを返し、出力先は書き換えない。
//
// 2026-11-25までの1秒フレーム("<freq_x10000> <sample_count> <rejected_count> <checksum>")と、
// ERR no_zerocross_signal行・PVD low行は読まない(新しい形式ではR行・S行に置き換わった)。
// 古い形式の解析はgitの履歴にある。

// 報告行 "R <seg> <n> <ts> <checksum>"(checksumは行頭から直前の空白までのXOR、大文字・小文字どちらも可)
bool freqLinkParseReport(const char *line, size_t len, uint32_t *outSeg, uint32_t *outN, uint32_t *outTs);

// S行のnosig=1のときだけ付く判定値。単位はいずれもTIM2のオーバーフロー回数(1回≒43.7ms)。hpのみ0/1。
struct FreqLinkNoSignalDiag {
  bool     valid;        // 5項目すべてを読み取れたときだけtrue
  uint32_t sinceCapture; // sc=  直近の有効キャプチャからの経過
  uint32_t threshold;    // th=  無信号と判定する閾値
  uint32_t overflowCount;            // oc=  判定時点のオーバーフロー累計
  uint32_t lastCaptureOverflowCount; // lco= 直近の有効キャプチャ時点のオーバーフロー累計
  uint32_t havePrev;     // hp=  起動後に有効キャプチャが1回でもあったか(0/1)
};

// 状態行 "S <key>=<値> ... <checksum>" の中身。無いキーはhaveXxx=false。
struct FreqLinkStatusLine {
  bool     haveRej, havePvd, haveRovr;
  uint32_t rej;   // 起動後に棄却したパルスの累計
  uint32_t pvd;   // 起動後にVDDがPVD閾値を下回った回数の累計
  uint32_t rovr;  // 送る前に上書きされたR行の累計
  bool     nosig; // nosig=1ならtrue
  FreqLinkNoSignalDiag diag; // nosig=1で5項目が揃ったときだけvalid
  // 入力がLowだった幅(前回のS行からの分、単位はTIM2のティック)。lwn>0で4項目が揃ったときだけhaveLw=true。
  // PC817のCTRの劣化を見るためのもので、周波数の計算には使わない(../CH32V003/PROTOCOL.md)
  bool     haveLw;
  uint32_t lwn, lws, lwmin, lwmax;
  bool     haveLwx;
  uint32_t lwx; // CH32V003起動後に幅を測れなかった周期の累計(0のときは送られない)
};

// 状態行を解釈する。チェックサムが合えばtrue。未知のキー・値が数字でないキーは読み飛ばす(前方互換)。
bool freqLinkParseStatus(const char *line, size_t len, FreqLinkStatusLine *out);

// CH32V003がTCXOロック失敗時に送るエラー行("ERR tcxo_lock_failed clk=<SystemCoreClock>")を
// 認識する。チェックサムの無い行なので、プレフィックス一致+clk値の数値検証のみで判定する。
bool freqLinkParseTcxoError(const char *line, size_t len, uint32_t *outClockHz);

// BOOT行の中身。
struct FreqLinkBootLine {
  uint32_t clockHz;       // clk=
  uint32_t icf;           // icf=
  uint32_t targetSamples; // target=(旧方式の名残、今は0)
  uint32_t tickHz;        // tick=(R行のtsの単位)。無ければ0
  uint32_t reportEvery;   // rep=(何周期ごとに報告するか)。無ければ0
  char     rst[24];       // rst=(リセット原因、例"por+pin")。無ければ空文字列。長ければ切り詰める
};

// CH32V003が起動直後に1回だけ送るBOOT行("BOOT clk=<n> icf=<n> target=<n>[ key=値 ...]")を認識する。
// clk/icf/targetは必須でこの順。target=の後ろのkey=値は既知のもの(rst/tick/rep)だけ読み、
// 未知のキーは読み飛ばす(前方互換)。
bool freqLinkParseBootAnnounce(const char *line, size_t len, FreqLinkBootLine *out);
