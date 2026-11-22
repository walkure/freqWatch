#include "FreqLink.h"

#include <Arduino.h>
#include <string.h>

#include "FreqLinkParser.h"

namespace {

// 【2026-11 SoftwareSerial(GPIO4)→ハードウェアUART0(GPIO3)】SoftwareSerialは9600bpsに
// 落としても、2時間に十数回程度の1バイト化け・改行欠落が残った(CH32V003側の生出力をFTDIで
// 同時に見ると正常だったので、化けはESP8266の受信側で起きていた)。SoftwareSerialはエッジ割り込みの
// 時刻からビットを復元する方式なので、割り込みの遅れにも、ビット途中の短いノイズにも弱い。
// ハードウェアUARTはビット中央でサンプリングしてFIFOに貯めるので、どちらにも強い。

// 最長の行より十分大きい固定バッファ。溢れたら行全体を捨てて再同期する。
// 最長はERR no_zerocross_signalの診断値付き行で、全項目がuint32_t最大桁でも約90文字。
constexpr size_t LINE_BUF_SIZE = 128;

// 一定時間新しい有効フレームが来なければfreqLinkRead()はNaNを返す
constexpr uint32_t FREQLINK_STALE_MS = 3000;

// freqLinkEnd()後はSerialを止めず(診断出力と兼用のため)、受信バイトを読み捨てる
bool s_active = false;

char   s_lineBuf[LINE_BUF_SIZE];
size_t s_lineLen = 0;

float    s_lastFreq   = NAN;
uint32_t s_lastFreqX10000 = 0;
uint32_t s_lastFreqMs  = 0;
uint32_t s_frameCount  = 0;
uint32_t s_errorCount  = 0;
uint16_t s_lastRejectedCount = 0;

uint32_t s_tcxoErrorCount   = 0;
uint32_t s_lastTcxoErrorMs  = 0;
uint32_t s_lastTcxoClockHz  = 0;

uint32_t s_noSignalErrorCount  = 0;
uint32_t s_lastNoSignalErrorMs = 0;
FreqLinkNoSignalDiag s_lastNoSignalDiag = {};

uint32_t s_rejectedTotal = 0;

// 直近FRAME_HISTORY件の有効フレームの値(freq_x10000)。s_frameCount(=そのフレームの通し番号+1)で引く。
// main.cppのload()が「前回の処理以降に届いたフレーム」を1件ずつ取り出すために使う。
constexpr uint32_t FRAME_HISTORY = 8;
uint32_t s_frameHistory[FRAME_HISTORY] = {};

uint32_t s_bootCount          = 0;
uint32_t s_lastBootClockHz    = 0;
uint32_t s_lastBootIcf        = 0;
uint32_t s_lastBootTargetSamples = 0;
char     s_lastBootRst[24]       = ""; // 直近のBOOT行のrst=(リセット原因、例"por")。無ければ空文字列

// PVD low行: CH32V003側のcntはCH32V003の再起動で0に戻るので、ESP8266側で増分を積算して
// 「ESP8266起動以降の累計」にする(statusの他の累計カウンタと意味をそろえるため)。
// 直近に受けたcnt(BOOT行を受けたら0に戻す)。PVD_CNT_UNKNOWNはESP8266起動後まだ基準が無い状態:
// ESP8266だけが再起動した(CH32V003は動き続けている)場合、最初に受けた行のcntにはESP8266起動前の
// 分も含まれるので、そのまま足すと二重に数えてしまう。行はcntが増えた直後(1秒以内)にしか送られない
// ので、最初の1行は「1回増えた」とだけ数える(同じ1秒に複数回あった分は数え漏れるが、二重計上よりよい)
constexpr uint32_t PVD_CNT_UNKNOWN = 0xFFFFFFFFu;
uint32_t s_pvdLastCnt = PVD_CNT_UNKNOWN;
uint32_t s_pvdTotal   = 0;

// hasOverrun()/hasRxError()は呼ぶとフラグがクリアされる仕様なので、freqLinkLoop()から毎回
// ポーリングして積算する。フラグなので、1回のポーリング間に複数回起きても1回として数える。
uint32_t s_uartOverrunCount = 0;
uint32_t s_uartRxErrorCount = 0;

void resetLineBuf() {
  s_lineLen = 0;
}

// 既知の行頭プレフィックス。frameは数字・空白・大文字16進のみで構成されるため、
// これらの文字列が偶然フレームの中に出現することはない。
// 改行バイトの欠落で2つの行が連結されてしまった場合に、先頭以外の位置にこれらのプレフィックスが
// 見つかれば、そこから新しいメッセージが始まっていると判断して再同期する
// (「化けたフレーム1個のせいで以降の受信が壊れないように」というPROTOCOL.mdの方針を、
// 改行欠落によるオーバーフロー時にも実効的に保つための仕組み)。
constexpr const char *kResyncPrefixes[] = {"ERR ", "BOOT ", "PVD "};
constexpr size_t      kResyncPrefixCount = sizeof(kResyncPrefixes) / sizeof(kResyncPrefixes[0]);

// buf[1..len)の範囲で既知プレフィックスの出現を探す(先頭=0は今回の行の開始位置であり、
// それ自体がプレフィックス一致していれば元々パース側で受理されているはずなので、
// 探索対象から除外する)。見つかればその開始位置を返し、無ければSIZE_MAXを返す。
size_t findResyncOffset(const char *buf, size_t len) {
  for (size_t pos = 1; pos < len; pos++) {
    for (size_t p = 0; p < kResyncPrefixCount; p++) {
      size_t plen = strlen(kResyncPrefixes[p]);
      if (pos + plen <= len && memcmp(buf + pos, kResyncPrefixes[p], plen) == 0) {
        return pos;
      }
    }
  }
  return (size_t)-1;
}

// 1行分(line[0..len))を既知の形式として解釈する。どれにも一致しなければfalse。
bool dispatchLine(const char *line, size_t len) {
  uint32_t clockHz;
  if (freqLinkParseTcxoError(line, len, &clockHz)) {
    s_tcxoErrorCount++;
    s_lastTcxoErrorMs = millis();
    s_lastTcxoClockHz = clockHz;
    return true;
  }

  FreqLinkNoSignalDiag diag;
  if (freqLinkParseNoSignalError(line, len, &diag)) {
    s_noSignalErrorCount++;
    s_lastNoSignalErrorMs = millis();
    s_lastNoSignalDiag = diag;
    return true;
  }

  uint32_t clockHzBoot, icf, targetSamples;
  if (freqLinkParseBootAnnounce(line, len, &clockHzBoot, &icf, &targetSamples, s_lastBootRst, sizeof(s_lastBootRst))) {
    s_bootCount++;
    s_lastBootClockHz       = clockHzBoot;
    s_lastBootIcf            = icf;
    s_lastBootTargetSamples = targetSamples;
    s_pvdLastCnt            = 0; // CH32V003が再起動したのでPVDのcntも0から数え直される
    return true;
  }

  uint32_t pvdCnt, pvdNow;
  if (freqLinkParsePvdLow(line, len, &pvdCnt, &pvdNow)) {
    // 通常はcntが増えた分を足す。cntが減っていたら(BOOT行を取りこぼしたままCH32V003が再起動した)
    // 再起動後の値をそのまま足す
    if (s_pvdLastCnt == PVD_CNT_UNKNOWN) {
      s_pvdTotal += 1;
    } else {
      s_pvdTotal += (pvdCnt >= s_pvdLastCnt) ? (pvdCnt - s_pvdLastCnt) : pvdCnt;
    }
    s_pvdLastCnt = pvdCnt;
    (void)pvdNow;
    return true;
  }

  uint32_t freqX10000;
  uint16_t sampleCount;
  uint16_t rejectedCount;
  if (freqLinkParseFrame(line, len, &freqX10000, &sampleCount, &rejectedCount)) {
    s_lastFreq  = (float)freqX10000 / 10000.0f;
    s_lastFreqX10000 = freqX10000;
    s_lastFreqMs = millis();
    s_frameHistory[s_frameCount % FRAME_HISTORY] = freqX10000;
    s_frameCount++;
    s_lastRejectedCount = rejectedCount;
    s_rejectedTotal += rejectedCount;
    (void)sampleCount; // 現状は診断以上の用途は無いが、契約上は将来変わりうるので保持だけしておく
    return true;
  }
  return false;
}

// frameに現れうる文字(数字・空白・大文字16進)か
bool isFrameChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || c == ' ';
}

void handleLine() {
  // 末尾の'\r'は取り除く("\r\n"終端でも"\n"のみでも受け付ける)
  size_t len = s_lineLen;
  if (len > 0 && s_lineBuf[len - 1] == '\r') {
    len--;
  }

  if (!dispatchLine(s_lineBuf, len)) {
    s_errorCount++;
    // 弾いた行の生の内容を出す(lerrが何で増えたかをシリアルで確認するため。CH32V003の電源断時のゴミ等)。
    Serial.print(F("LERR reject len="));
    Serial.print(len);
    Serial.print(F(" content=["));
    Serial.write((const uint8_t *)s_lineBuf, len);
    Serial.println(F("]"));

    // 【2026-11-17】CH32V003の電源が落ちる/立ち上がる間はTX線が不定になり、改行の無いゴミ
    // (0x00・フレーミングエラー等)が受信される。その直後のBOOT行がゴミと連結された1行になり、
    // 行全体を捨てていたためch32v_bootが送られなかった(3.3V抜き差し試験で実測)。行頭以外に
    // 既知のプレフィックスがあればそこから、無ければ最後のframe外の文字の直後から解釈し直す
    // (frameはチェックサム付きなので、切り出し位置を誤っても誤受理はしない)。
    size_t resyncAt = findResyncOffset(s_lineBuf, len);
    if (resyncAt == (size_t)-1) {
      resyncAt = len;
      while (resyncAt > 0 && isFrameChar(s_lineBuf[resyncAt - 1])) {
        resyncAt--;
      }
      if (resyncAt == 0) {
        return; // 全体がframeの文字だけで構成されている=単に壊れたframe
      }
    }
    if (resyncAt < len && dispatchLine(s_lineBuf + resyncAt, len - resyncAt)) {
      Serial.print(F("LERR resync ok at="));
      Serial.println(resyncAt);
    }
  }
}

} // namespace

// 累計カウンタ(frames/lerr/各エラー数/boot/UART/rejected累計)はここでは0に戻さない。
// WiFi再接続のたびにfreqLinkBegin()が呼ばれるため、ここで戻すとMQTTのstatusトピックで
// 「ESP8266起動以降の累計」として扱えなくなる。
void freqLinkBegin() {
  resetLineBuf();
  s_lastFreq  = NAN;
  s_lastFreqX10000 = 0;
  s_lastFreqMs = 0;
  s_lastRejectedCount = 0;
  s_lastTcxoErrorMs = 0;
  s_lastNoSignalErrorMs = 0;
  s_active = true;
}

void freqLinkEnd() {
  s_active = false;
}

void freqLinkLoop() {
  if (Serial.hasOverrun()) {
    s_uartOverrunCount++;
  }
  if (Serial.hasRxError()) {
    s_uartRxErrorCount++;
  }

  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (!s_active) {
      continue;
    }

    if (c == '\n') {
      handleLine();
      resetLineBuf();
      continue;
    }

    if (s_lineLen >= LINE_BUF_SIZE) {
      // 改行が来ないまま溢れた = 典型的には途中の改行バイトが化け/欠落して2行分以上が
      // 連結された状態。先頭以外に既知のプレフィックスが見つかれば、そこから新しい
      // メッセージが始まっているとみなし、それより前の壊れた分だけを捨てて再同期する
      // (見つからなければ従来通り全体を捨てる)。
      // オーバーフローした時点までの内容を出す(lerrと同じくシリアルでの確認用)。
      Serial.print(F("LERR overflow len="));
      Serial.print(s_lineLen);
      Serial.print(F(" content=["));
      Serial.write((const uint8_t *)s_lineBuf, s_lineLen);
      Serial.println(F("]"));

      size_t resyncAt = findResyncOffset(s_lineBuf, s_lineLen);
      if (resyncAt != (size_t)-1) {
        size_t keepLen = s_lineLen - resyncAt;
        memmove(s_lineBuf, s_lineBuf + resyncAt, keepLen);
        s_lineLen = keepLen;
      } else {
        resetLineBuf();
      }
      s_errorCount++;
      continue;
    }

    s_lineBuf[s_lineLen++] = c;
  }
}

float freqLinkRead() {
  if (s_lastFreqMs == 0) {
    return NAN; // まだ一度も有効フレームを受信していない
  }
  if ((uint32_t)(millis() - s_lastFreqMs) > FREQLINK_STALE_MS) {
    return NAN; // 一定時間フレームが来ていない
  }
  return s_lastFreq;
}

uint32_t freqLinkReadFixedPoint() {
  return s_lastFreqX10000;
}

uint32_t freqLinkFrameCount() {
  return s_frameCount;
}

uint32_t freqLinkErrorCount() {
  return s_errorCount;
}

uint16_t freqLinkLastRejectedCount() {
  return s_lastRejectedCount;
}

bool freqLinkTcxoErrorActive() {
  if (s_lastTcxoErrorMs == 0) {
    return false;
  }
  return (uint32_t)(millis() - s_lastTcxoErrorMs) <= FREQLINK_STALE_MS;
}

uint32_t freqLinkTcxoErrorClockHz() {
  return s_lastTcxoClockHz;
}

uint32_t freqLinkTcxoErrorCount() {
  return s_tcxoErrorCount;
}

bool freqLinkNoSignalErrorActive() {
  if (s_lastNoSignalErrorMs == 0) {
    return false;
  }
  return (uint32_t)(millis() - s_lastNoSignalErrorMs) <= FREQLINK_STALE_MS;
}

uint32_t freqLinkNoSignalErrorCount() {
  return s_noSignalErrorCount;
}

FreqLinkNoSignalDiag freqLinkLastNoSignalDiag() {
  return s_lastNoSignalDiag;
}

uint32_t freqLinkRejectedTotal() {
  return s_rejectedTotal;
}

uint32_t freqLinkBootCount() {
  return s_bootCount;
}

uint32_t freqLinkLastBootClockHz() {
  return s_lastBootClockHz;
}

uint32_t freqLinkLastBootIcf() {
  return s_lastBootIcf;
}

uint32_t freqLinkLastBootTargetSamples() {
  return s_lastBootTargetSamples;
}

uint32_t freqLinkUartOverrunCount() {
  return s_uartOverrunCount;
}

uint32_t freqLinkUartRxErrorCount() {
  return s_uartRxErrorCount;
}

const char *freqLinkLastBootRst() {
  return s_lastBootRst;
}

uint32_t freqLinkPvdLowTotal() {
  return s_pvdTotal;
}

bool freqLinkFrameBySeq(uint32_t seq, uint32_t *outFreqX10000) {
  // seqは0始まりの通し番号。まだ届いていないか、古すぎて履歴から消えたものはfalse
  if (seq >= s_frameCount || s_frameCount - seq > FRAME_HISTORY) {
    return false;
  }
  *outFreqX10000 = s_frameHistory[seq % FRAME_HISTORY];
  return true;
}
