#include "FreqLinkParser.h"

#include <limits.h>

namespace {

// [0, len) の10進数文字列をuint32_tへ変換する。空文字列・非数字・桁溢れ・maxValue超過はfalse。
bool parseUInt(const char *s, size_t len, uint32_t maxValue, uint32_t *out) {
  if (len == 0 || len > 10) {
    return false;
  }

  uint32_t v = 0;
  for (size_t i = 0; i < len; i++) {
    char c = s[i];
    if (c < '0' || c > '9') {
      return false;
    }
    uint32_t d = (uint32_t)(c - '0');
    if (v > (0xFFFFFFFFu - d) / 10u) {
      return false; // uint32_t溢れ
    }
    v = v * 10u + d;
  }

  if (v > maxValue) {
    return false;
  }

  *out = v;
  return true;
}

// 2文字の16進数(大小どちらでも受け付ける)をuint8_tへ変換する
bool parseHexByte(const char *s, uint8_t *out) {
  uint8_t v = 0;
  for (int i = 0; i < 2; i++) {
    char c = s[i];
    v = (uint8_t)(v << 4);
    if (c >= '0' && c <= '9') {
      v = (uint8_t)(v | (uint8_t)(c - '0'));
    } else if (c >= 'A' && c <= 'F') {
      v = (uint8_t)(v | (uint8_t)(c - 'A' + 10));
    } else if (c >= 'a' && c <= 'f') {
      v = (uint8_t)(v | (uint8_t)(c - 'a' + 10));
    } else {
      return false;
    }
  }
  *out = v;
  return true;
}

// lineのpos位置からliteral(literalLen文字)が一致するか
bool matchAt(const char *line, size_t len, size_t pos, const char *literal, size_t literalLen) {
  if (pos + literalLen > len) {
    return false;
  }
  for (size_t i = 0; i < literalLen; i++) {
    if (line[pos + i] != literal[i]) {
      return false;
    }
  }
  return true;
}

} // namespace

bool freqLinkParseFrame(const char *line, size_t len, uint32_t *outFreqX10000, uint16_t *outSampleCount, uint16_t *outRejectedCount) {
  // 第1トークン(freq_x10000)の終端スペースを探す
  size_t freqEnd = 0;
  while (freqEnd < len && line[freqEnd] != ' ') {
    freqEnd++;
  }
  if (freqEnd == 0 || freqEnd >= len) {
    return false; // トークンが空、またはスペースが見つからない
  }

  // 第2トークン(sample_count)の終端スペースを探す
  size_t sampleStart = freqEnd + 1;
  size_t sampleEnd    = sampleStart;
  while (sampleEnd < len && line[sampleEnd] != ' ') {
    sampleEnd++;
  }
  if (sampleEnd == sampleStart || sampleEnd >= len) {
    return false;
  }

  // 第3トークン(rejected_count)の終端スペースを探す
  size_t rejectedStart = sampleEnd + 1;
  size_t rejectedEnd    = rejectedStart;
  while (rejectedEnd < len && line[rejectedEnd] != ' ') {
    rejectedEnd++;
  }
  if (rejectedEnd == rejectedStart || rejectedEnd >= len) {
    return false;
  }

  // 残りは第4トークン(checksum, ちょうど2文字であること)
  size_t chkStart = rejectedEnd + 1;
  size_t chkLen    = len - chkStart;
  if (chkLen != 2) {
    return false;
  }

  // チェックサムはfreq_x10000の文字列+' '+sample_countの文字列+' '+rejected_countの文字列+' '
  // (=line[0..chkStart))のXOR
  uint8_t expectedChk = 0;
  for (size_t i = 0; i < chkStart; i++) {
    expectedChk ^= (uint8_t)line[i];
  }

  uint8_t parsedChk;
  if (!parseHexByte(line + chkStart, &parsedChk)) {
    return false;
  }
  if (parsedChk != expectedChk) {
    return false;
  }

  uint32_t freqX10000;
  if (!parseUInt(line, freqEnd, 0xFFFFFFFFu, &freqX10000)) {
    return false;
  }

  uint32_t sampleCount;
  if (!parseUInt(line + sampleStart, sampleEnd - sampleStart, 65535u, &sampleCount)) {
    return false;
  }

  uint32_t rejectedCount;
  if (!parseUInt(line + rejectedStart, rejectedEnd - rejectedStart, 65535u, &rejectedCount)) {
    return false;
  }

  *outFreqX10000    = freqX10000;
  *outSampleCount   = (uint16_t)sampleCount;
  *outRejectedCount = (uint16_t)rejectedCount;
  return true;
}

bool freqLinkParseTcxoError(const char *line, size_t len, uint32_t *outClockHz) {
  static const char prefix[] = "ERR tcxo_lock_failed clk=";
  constexpr size_t  prefixLen = sizeof(prefix) - 1;

  if (len <= prefixLen) {
    return false;
  }
  for (size_t i = 0; i < prefixLen; i++) {
    if (line[i] != prefix[i]) {
      return false;
    }
  }

  uint32_t clockHz;
  if (!parseUInt(line + prefixLen, len - prefixLen, 0xFFFFFFFFu, &clockHz)) {
    return false;
  }

  *outClockHz = clockHz;
  return true;
}

bool freqLinkParseNoSignalError(const char *line, size_t len, FreqLinkNoSignalDiag *outDiag) {
  static const char expected[] = "ERR no_zerocross_signal";
  constexpr size_t  expectedLen = sizeof(expected) - 1;

  if (!matchAt(line, len, 0, expected, expectedLen)) {
    return false;
  }
  // "ERR no_zerocross_signalXYZ"のような別の語を誤って受け付けないよう、直後は行末か空白に限る
  if (len > expectedLen && line[expectedLen] != ' ') {
    return false;
  }

  struct Key { const char *name; size_t nameLen; uint32_t *dst; };
  FreqLinkNoSignalDiag diag = {};
  const Key keys[] = {
    {"sc", 2, &diag.sinceCapture},
    {"th", 2, &diag.threshold},
    {"oc", 2, &diag.overflowCount},
    {"lco", 3, &diag.lastCaptureOverflowCount},
    {"hp", 2, &diag.havePrev},
  };
  constexpr size_t keyCount = sizeof(keys) / sizeof(keys[0]);
  uint32_t found = 0; // keys[]の各要素を読めたかのビットマスク

  size_t pos = expectedLen;
  while (pos < len) {
    pos++; // 区切りの空白を飛ばす
    size_t tokStart = pos;
    while (pos < len && line[pos] != ' ') {
      pos++;
    }
    size_t tokLen = pos - tokStart;
    const char *tok = line + tokStart;

    size_t eq = 0;
    while (eq < tokLen && tok[eq] != '=') {
      eq++;
    }
    if (eq == tokLen) {
      continue; // "key=値"の形でないトークンは無視する
    }
    for (size_t k = 0; k < keyCount; k++) {
      if (eq == keys[k].nameLen && matchAt(tok, tokLen, 0, keys[k].name, keys[k].nameLen)) {
        if (parseUInt(tok + eq + 1, tokLen - eq - 1, 0xFFFFFFFFu, keys[k].dst)) {
          found |= (1u << k);
        }
        break;
      }
    }
  }

  diag.valid = (found == (1u << keyCount) - 1);
  *outDiag = diag;
  return true;
}

bool freqLinkParsePvdLow(const char *line, size_t len, uint32_t *outCount, uint32_t *outNow) {
  static const char prefix[] = "PVD low";
  constexpr size_t  prefixLen = sizeof(prefix) - 1;
  if (!matchAt(line, len, 0, prefix, prefixLen)) {
    return false;
  }
  if (len > prefixLen && line[prefixLen] != ' ') {
    return false; // "PVD lowXYZ"のような別の語は受け付けない
  }

  uint32_t count = 0, now = 0;
  bool     haveCount = false;
  size_t   pos = prefixLen;
  while (pos < len) {
    pos++; // 区切りの空白
    size_t tokStart = pos;
    while (pos < len && line[pos] != ' ') {
      pos++;
    }
    size_t      tokLen = pos - tokStart;
    const char *tok    = line + tokStart;
    if (tokLen > 4 && matchAt(tok, tokLen, 0, "cnt=", 4)) {
      haveCount = parseUInt(tok + 4, tokLen - 4, 0xFFFFFFFFu, &count);
      if (!haveCount) {
        return false;
      }
    } else if (tokLen > 4 && matchAt(tok, tokLen, 0, "now=", 4)) {
      if (!parseUInt(tok + 4, tokLen - 4, 1u, &now)) {
        return false;
      }
    }
    // 未知のキーは読み飛ばす(前方互換)
  }
  if (!haveCount) {
    return false; // cnt=は必須
  }

  *outCount = count;
  *outNow   = now;
  return true;
}

bool freqLinkParseBootAnnounce(const char *line, size_t len, uint32_t *outClockHz, uint32_t *outIcf, uint32_t *outTargetSamples,
                               char *outRst, size_t rstSize) {
  static const char p1[] = "BOOT clk=";
  constexpr size_t  p1Len = sizeof(p1) - 1;
  if (!matchAt(line, len, 0, p1, p1Len)) {
    return false;
  }

  size_t pos    = p1Len;
  size_t clkEnd = pos;
  while (clkEnd < len && line[clkEnd] != ' ') {
    clkEnd++;
  }
  if (clkEnd == pos || clkEnd >= len) {
    return false;
  }
  uint32_t clockHz;
  if (!parseUInt(line + pos, clkEnd - pos, 0xFFFFFFFFu, &clockHz)) {
    return false;
  }

  pos = clkEnd + 1;
  static const char p2[] = "icf=";
  constexpr size_t  p2Len = sizeof(p2) - 1;
  if (!matchAt(line, len, pos, p2, p2Len)) {
    return false;
  }
  pos += p2Len;

  size_t icfEnd = pos;
  while (icfEnd < len && line[icfEnd] != ' ') {
    icfEnd++;
  }
  if (icfEnd == pos || icfEnd >= len) {
    return false;
  }
  uint32_t icf;
  if (!parseUInt(line + pos, icfEnd - pos, 0xFFFFFFFFu, &icf)) {
    return false;
  }

  pos = icfEnd + 1;
  static const char p3[] = "target=";
  constexpr size_t  p3Len = sizeof(p3) - 1;
  if (!matchAt(line, len, pos, p3, p3Len)) {
    return false;
  }
  pos += p3Len;

  size_t targetEnd = pos;
  while (targetEnd < len && line[targetEnd] != ' ') {
    targetEnd++;
  }
  uint32_t targetSamples;
  if (!parseUInt(line + pos, targetEnd - pos, 0xFFFFFFFFu, &targetSamples)) {
    return false;
  }

  // target=以降は省略可能な"key=値"の並び。rst=だけ読み取り、未知のキーは読み飛ばす(前方互換)
  if (outRst && rstSize > 0) {
    outRst[0] = '\0';
  }
  pos = targetEnd;
  while (pos < len) {
    pos++; // 区切りの空白
    size_t tokStart = pos;
    while (pos < len && line[pos] != ' ') {
      pos++;
    }
    static const char rstKey[] = "rst=";
    constexpr size_t  rstKeyLen = sizeof(rstKey) - 1;
    if (outRst && rstSize > 0 && matchAt(line, pos, tokStart, rstKey, rstKeyLen)) {
      size_t vLen = pos - tokStart - rstKeyLen;
      if (vLen > rstSize - 1) {
        vLen = rstSize - 1;
      }
      for (size_t i = 0; i < vLen; i++) {
        outRst[i] = line[tokStart + rstKeyLen + i];
      }
      outRst[vLen] = '\0';
    }
  }

  *outClockHz       = clockHz;
  *outIcf           = icf;
  *outTargetSamples = targetSamples;
  return true;
}
