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

// 最長の行より大きい固定バッファ。溢れたら再同期する。
// 最長はS行で、全項目がuint32_t最大桁だとCR込みで284文字(../CH32V003/test/test_freqlinkframeの
// test_status_all_max_fits_in_288)。ふだんは100〜130文字。以前は128で、Lowの幅(2026-12-05)を足した時点で
// 最長の行が収まらなくなっていた(実際の行は短いので溢れてはいなかった)。
constexpr size_t LINE_BUF_SIZE = 320;

// 一定時間新しい1秒の値を出していなければfreqLinkRead()はNaNを返す。
// 値は秒の変わり目から約0.1〜1秒遅れて出る(区切りの報告の次の報告を待つため)ので、余裕を持たせている
constexpr uint32_t FREQLINK_STALE_MS = 3000;

// freqLinkEnd()後はSerialを止めず(診断出力と兼用のため)、受信バイトを読み捨てる
bool s_active = false;

char   s_lineBuf[LINE_BUF_SIZE];
size_t s_lineLen = 0;

FreqWindower s_windower;

FreqLinkLineTap s_lineTap = nullptr;

float    s_lastFreq    = NAN;
uint32_t s_lastFreqMs  = 0;
uint32_t s_reportCount = 0;
uint32_t s_errorCount  = 0;

uint32_t s_tcxoErrorCount   = 0;
uint32_t s_lastTcxoErrorMs  = 0;
uint32_t s_lastTcxoClockHz  = 0;

uint32_t s_noSignalErrorCount  = 0;
uint32_t s_lastNoSignalErrorMs = 0;
FreqLinkNoSignalDiag s_lastNoSignalDiag = {};

uint32_t s_lastReportOverrun = 0;

uint32_t s_bootCount = 0;
FreqLinkBootLine s_lastBoot = {};

// S行のrej/pvdはCH32V003起動後の累計で、CH32V003の再起動で0に戻る。ESP8266側で増分を積算して
// 「ESP8266起動以降の累計」にする(statusの他の累計カウンタと意味をそろえるため)。
// CNT_UNKNOWNはESP8266起動後まだ基準が無い状態: ESP8266だけが再起動した(CH32V003は動き続けている)場合、
// 最初のS行の値にはESP8266起動前の分も含まれるので、最初の1行は基準にするだけで足さない。
// 値が減ったら(BOOT行を取りこぼしたままCH32V003が再起動した)、再起動後の値をそのまま足す。
constexpr uint32_t CNT_UNKNOWN = 0xFFFFFFFFu;
uint32_t s_rejLast = CNT_UNKNOWN;
uint32_t s_pvdLast = CNT_UNKNOWN;
uint32_t s_rejectedTotal = 0;
uint32_t s_pvdTotal      = 0;

// 入力がLowだった幅(S行のlwn/lws/lwmin/lwmax)。freqLinkTakeLowWidth()で取り出すまで積算する。
// lwx(幅を測れなかった周期、CH32V003起動後の累計)はrejと同じく増分を積算する。lwxは0のとき送られないので、
// 来なかったS行は0とみなす(CH32V003が再起動して0に戻ったときも、BOOT行で基準を0にしている)。
FreqLinkLowWidth s_lowWidth = {};
uint32_t s_lwxLast  = CNT_UNKNOWN;
uint32_t s_lwxTotal = 0;

void accumulate(uint32_t v, uint32_t *last, uint32_t *total) {
  if (*last != CNT_UNKNOWN) {
    *total += (v >= *last) ? (v - *last) : v;
  }
  *last = v;
}

// hasOverrun()/hasRxError()は呼ぶとフラグがクリアされる仕様なので、freqLinkLoop()から毎回
// ポーリングして積算する。フラグなので、1回のポーリング間に複数回起きても1回として数える。
uint32_t s_uartOverrunCount = 0;
uint32_t s_uartRxErrorCount = 0;

void resetLineBuf() {
  s_lineLen = 0;
}

// 既知の行頭。チェックサム付きの行(R・S)の中身は数字・空白・小文字の"key="だけなので、これらが偶然
// 行の途中に出ることはない("ERR "の中の"R "は、"ERR "自体の方が先に見つかる)。
// 改行バイトの欠落で2つの行が連結された場合や、CH32V003の電源断の間のゴミの直後に行が続いた場合に、
// 先頭以外の位置にこれらが見つかれば、そこから新しい行が始まっているとみなして読み直す。
constexpr const char *kResyncPrefixes[] = {"R ", "S ", "ERR ", "BOOT "};
constexpr size_t      kResyncPrefixCount = sizeof(kResyncPrefixes) / sizeof(kResyncPrefixes[0]);

// buf[1..len)の範囲で既知の行頭を探す。見つかればその位置、無ければSIZE_MAX。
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
  uint32_t seg, n, ts;
  if (freqLinkParseReport(line, len, &seg, &n, &ts)) {
    s_windower.add(seg, n, ts, (int64_t)micros64());
    s_reportCount++;
    return true;
  }

  FreqLinkStatusLine st;
  if (freqLinkParseStatus(line, len, &st)) {
    if (st.haveRej) {
      accumulate(st.rej, &s_rejLast, &s_rejectedTotal);
    }
    if (st.havePvd) {
      accumulate(st.pvd, &s_pvdLast, &s_pvdTotal);
    }
    if (st.haveRovr) {
      s_lastReportOverrun = st.rovr;
    }
    if (st.haveLw) {
      if (s_lowWidth.n == 0 || st.lwmin < s_lowWidth.min) {
        s_lowWidth.min = st.lwmin;
      }
      if (st.lwmax > s_lowWidth.max) {
        s_lowWidth.max = st.lwmax;
      }
      s_lowWidth.n += st.lwn;
      s_lowWidth.sum += st.lws;
    }
    accumulate(st.haveLwx ? st.lwx : 0, &s_lwxLast, &s_lwxTotal);
    if (st.nosig) {
      s_noSignalErrorCount++;
      s_lastNoSignalErrorMs = millis();
      s_lastNoSignalDiag = st.diag;
    }
    return true;
  }

  uint32_t clockHz;
  if (freqLinkParseTcxoError(line, len, &clockHz)) {
    s_tcxoErrorCount++;
    s_lastTcxoErrorMs = millis();
    s_lastTcxoClockHz = clockHz;
    return true;
  }

  FreqLinkBootLine boot;
  if (freqLinkParseBootAnnounce(line, len, &boot)) {
    s_bootCount++;
    s_lastBoot = boot;
    s_rejLast = 0; // CH32V003が再起動したので累計も0から数え直される
    s_pvdLast = 0;
    s_lwxLast = 0;
    s_windower.onBoot(boot.tickHz); // tick=が無ければ今の値(既定1.5MHz)のまま
    return true;
  }
  return false;
}

void handleLine() {
  // 末尾の'\r'は取り除く("\r\n"終端でも"\n"のみでも受け付ける)
  size_t len = s_lineLen;
  if (len > 0 && s_lineBuf[len - 1] == '\r') {
    len--;
  }
  if (s_lineTap != nullptr) {
    s_lineTap(s_lineBuf, len);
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
    // 既知の行頭があれば、そこから解釈し直す。
    size_t resyncAt = findResyncOffset(s_lineBuf, len);
    if (resyncAt != (size_t)-1 && dispatchLine(s_lineBuf + resyncAt, len - resyncAt)) {
      Serial.print(F("LERR resync ok at="));
      Serial.println(resyncAt);
    }
  }
}

struct EmitCtx {
  FreqWindower::EmitFn fn;
  void *ctx;
};

void onEmit(int64_t t, uint32_t freqX10000, void *ctx) {
  s_lastFreq = (float)freqX10000 / 10000.0f;
  s_lastFreqMs = millis();
  if (s_lastFreqMs == 0) {
    s_lastFreqMs = 1; // 0は「まだ一度も出していない」の意味に使っている
  }
  EmitCtx *e = static_cast<EmitCtx *>(ctx);
  e->fn(t, freqX10000, e->ctx);
}

} // namespace

// 累計カウンタ(reports/lerr/各エラー数/boot/UART/rejected累計)はここでは0に戻さない。
// WiFi再接続のたびにfreqLinkBegin()が呼ばれても、MQTTのstatusトピックで「ESP8266起動以降の累計」として扱えるように。
void freqLinkBegin() {
  resetLineBuf();
  s_lastFreq = NAN;
  s_lastFreqMs = 0;
  s_lastTcxoErrorMs = 0;
  s_lastNoSignalErrorMs = 0;
  s_active = true;
}

void freqLinkEnd() {
  s_active = false;
}

void freqLinkSetLineTap(FreqLinkLineTap tap) {
  s_lineTap = tap;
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
      // 改行が来ないまま溢れた = 典型的には途中の改行バイトが化け/欠落して2行分以上が連結された状態。
      // 先頭以外に既知の行頭が見つかれば、そこから新しい行が始まっているとみなし、それより前の
      // 壊れた分だけを捨てる(見つからなければ全体を捨てる)。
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

size_t freqLinkEmitSeconds(int64_t monoToRealUs, int64_t realNowUs, FreqWindower::EmitFn fn, void *ctx) {
  EmitCtx e = {fn, ctx};
  return s_windower.emit(monoToRealUs, realNowUs, onEmit, &e);
}

void freqLinkRebase(int64_t offsetUs) {
  s_windower.rebase(offsetUs);
}

const FreqWindowStats &freqLinkWindowStats() {
  return s_windower.stats();
}

bool freqLinkMapping(int64_t *minOffUs, uint32_t *epoch) {
  return s_windower.mapping(minOffUs, epoch);
}

float freqLinkRead() {
  if (s_lastFreqMs == 0) {
    return NAN; // まだ一度も1秒の値を出していない
  }
  if ((uint32_t)(millis() - s_lastFreqMs) > FREQLINK_STALE_MS) {
    return NAN; // 一定時間出していない(信号断・CH32V003の停止など)
  }
  return s_lastFreq;
}

uint32_t freqLinkReportCount() {
  return s_reportCount;
}

uint32_t freqLinkErrorCount() {
  return s_errorCount;
}

uint32_t freqLinkRejectedTotal() {
  return s_rejectedTotal;
}

uint32_t freqLinkLastReportOverrun() {
  return s_lastReportOverrun;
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

uint32_t freqLinkBootCount() {
  return s_bootCount;
}

uint32_t freqLinkLastBootClockHz() {
  return s_lastBoot.clockHz;
}

uint32_t freqLinkLastBootIcf() {
  return s_lastBoot.icf;
}

uint32_t freqLinkLastBootTargetSamples() {
  return s_lastBoot.targetSamples;
}

const char *freqLinkLastBootRst() {
  return s_lastBoot.rst;
}

uint32_t freqLinkUartOverrunCount() {
  return s_uartOverrunCount;
}

uint32_t freqLinkUartRxErrorCount() {
  return s_uartRxErrorCount;
}

FreqLinkLowWidth freqLinkTakeLowWidth() {
  FreqLinkLowWidth r = s_lowWidth;
  s_lowWidth = {};
  return r;
}

uint32_t freqLinkLowWidthExcludedTotal() {
  return s_lwxTotal;
}

uint32_t freqLinkTickHz() {
  return s_windower.tickHz();
}

uint32_t freqLinkPvdLowTotal() {
  return s_pvdTotal;
}
