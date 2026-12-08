#include "FreqLinkParser.h"

#include <string.h>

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
  return memcmp(line + pos, literal, literalLen) == 0;
}

// 行末が "<空白><16進2桁>" で、その2桁が行頭から空白までのXORと一致するか。
// 一致すれば、チェックサムの直前の空白の位置(=本文の終わり)を*outBodyEndに返す。
bool checksumOk(const char *line, size_t len, size_t *outBodyEnd) {
  if (len < 3 || line[len - 3] != ' ') {
    return false;
  }
  uint8_t chk = 0;
  for (size_t i = 0; i < len - 2; i++) {
    chk ^= (uint8_t)line[i];
  }
  uint8_t parsed;
  if (!parseHexByte(line + len - 2, &parsed) || parsed != chk) {
    return false;
  }
  *outBodyEnd = len - 3;
  return true;
}

// [pos, end) の次の空白区切りトークンを取り出す。posは区切りの空白を指していること。
// 取り出せればtrueで、*tok/*tokLenに入れ、*posをトークンの直後へ進める。
bool nextToken(const char *line, size_t end, size_t *pos, const char **tok, size_t *tokLen) {
  if (*pos >= end || line[*pos] != ' ') {
    return false;
  }
  size_t start = *pos + 1;
  size_t p = start;
  while (p < end && line[p] != ' ') {
    p++;
  }
  *tok = line + start;
  *tokLen = p - start;
  *pos = p;
  return true;
}

// "key=値"のトークンを分ける。'='が無ければfalse。
bool splitKeyValue(const char *tok, size_t tokLen, size_t *eq) {
  for (size_t i = 0; i < tokLen; i++) {
    if (tok[i] == '=') {
      *eq = i;
      return true;
    }
  }
  return false;
}

bool keyIs(const char *tok, size_t eq, const char *name) {
  size_t n = strlen(name);
  return eq == n && memcmp(tok, name, n) == 0;
}

} // namespace

bool freqLinkParseReport(const char *line, size_t len, uint32_t *outSeg, uint32_t *outN, uint32_t *outTs) {
  if (!matchAt(line, len, 0, "R", 1)) {
    return false;
  }
  size_t bodyEnd;
  if (!checksumOk(line, len, &bodyEnd)) {
    return false;
  }
  uint32_t v[3];
  size_t   pos = 1;
  for (int i = 0; i < 3; i++) {
    const char *tok;
    size_t      tokLen;
    if (!nextToken(line, bodyEnd, &pos, &tok, &tokLen) || !parseUInt(tok, tokLen, 0xFFFFFFFFu, &v[i])) {
      return false;
    }
  }
  if (pos != bodyEnd) {
    return false; // 欄が多い
  }
  *outSeg = v[0];
  *outN   = v[1];
  *outTs  = v[2];
  return true;
}

bool freqLinkParseStatus(const char *line, size_t len, FreqLinkStatusLine *out) {
  if (!matchAt(line, len, 0, "S", 1)) {
    return false;
  }
  size_t bodyEnd;
  if (!checksumOk(line, len, &bodyEnd)) {
    return false;
  }

  FreqLinkStatusLine st = {};
  FreqLinkNoSignalDiag diag = {};
  struct Key { const char *name; uint32_t *dst; bool *have; };
  bool     haveDiag[5] = {};
  bool     haveLw[4] = {};
  uint32_t nosig = 0;
  bool     haveNosig = false;
  const Key keys[] = {
    {"rej", &st.rej, &st.haveRej},
    {"pvd", &st.pvd, &st.havePvd},
    {"rovr", &st.rovr, &st.haveRovr},
    {"nosig", &nosig, &haveNosig},
    {"sc", &diag.sinceCapture, &haveDiag[0]},
    {"th", &diag.threshold, &haveDiag[1]},
    {"oc", &diag.overflowCount, &haveDiag[2]},
    {"lco", &diag.lastCaptureOverflowCount, &haveDiag[3]},
    {"hp", &diag.havePrev, &haveDiag[4]},
    {"lwn", &st.lwn, &haveLw[0]},
    {"lws", &st.lws, &haveLw[1]},
    {"lwmin", &st.lwmin, &haveLw[2]},
    {"lwmax", &st.lwmax, &haveLw[3]},
    {"lwx", &st.lwx, &st.haveLwx},
  };

  size_t pos = 1;
  const char *tok;
  size_t      tokLen;
  while (nextToken(line, bodyEnd, &pos, &tok, &tokLen)) {
    size_t eq;
    if (!splitKeyValue(tok, tokLen, &eq)) {
      continue; // "key=値"の形でないトークンは無視する
    }
    for (const Key &k : keys) {
      if (keyIs(tok, eq, k.name)) {
        uint32_t v;
        if (parseUInt(tok + eq + 1, tokLen - eq - 1, 0xFFFFFFFFu, &v)) {
          *k.dst = v;
          *k.have = true;
        }
        break;
      }
    }
  }

  st.nosig = haveNosig && nosig == 1;
  diag.valid = st.nosig && haveDiag[0] && haveDiag[1] && haveDiag[2] && haveDiag[3] && haveDiag[4];
  st.diag = diag;
  st.haveLw = haveLw[0] && haveLw[1] && haveLw[2] && haveLw[3] && st.lwn > 0;
  if (!st.haveLw) {
    st.lwn = st.lws = st.lwmin = st.lwmax = 0;
  }
  *out = st;
  return true;
}

bool freqLinkParseTcxoError(const char *line, size_t len, uint32_t *outClockHz) {
  static const char prefix[] = "ERR tcxo_lock_failed clk=";
  constexpr size_t  prefixLen = sizeof(prefix) - 1;

  if (len <= prefixLen || !matchAt(line, len, 0, prefix, prefixLen)) {
    return false;
  }
  uint32_t clockHz;
  if (!parseUInt(line + prefixLen, len - prefixLen, 0xFFFFFFFFu, &clockHz)) {
    return false;
  }
  *outClockHz = clockHz;
  return true;
}

bool freqLinkParseBootAnnounce(const char *line, size_t len, FreqLinkBootLine *out) {
  if (!matchAt(line, len, 0, "BOOT", 4)) {
    return false;
  }
  FreqLinkBootLine b = {};
  size_t pos = 4;
  const char *tok;
  size_t      tokLen;

  // clk= icf= target= は必須でこの順
  static const char *const required[] = {"clk", "icf", "target"};
  uint32_t *const requiredDst[] = {&b.clockHz, &b.icf, &b.targetSamples};
  for (int i = 0; i < 3; i++) {
    size_t eq;
    if (!nextToken(line, len, &pos, &tok, &tokLen) || !splitKeyValue(tok, tokLen, &eq) || !keyIs(tok, eq, required[i]) ||
        !parseUInt(tok + eq + 1, tokLen - eq - 1, 0xFFFFFFFFu, requiredDst[i])) {
      return false;
    }
  }

  // 以降は省略可能な"key=値"の並び
  while (nextToken(line, len, &pos, &tok, &tokLen)) {
    size_t eq;
    if (!splitKeyValue(tok, tokLen, &eq)) {
      continue;
    }
    const char *val = tok + eq + 1;
    size_t      valLen = tokLen - eq - 1;
    if (keyIs(tok, eq, "rst")) {
      if (valLen > sizeof(b.rst) - 1) {
        valLen = sizeof(b.rst) - 1;
      }
      memcpy(b.rst, val, valLen);
      b.rst[valLen] = '\0';
    } else if (keyIs(tok, eq, "tick")) {
      uint32_t v;
      if (parseUInt(val, valLen, 0xFFFFFFFFu, &v)) {
        b.tickHz = v;
      }
    } else if (keyIs(tok, eq, "rep")) {
      uint32_t v;
      if (parseUInt(val, valLen, 0xFFFFFFFFu, &v)) {
        b.reportEvery = v;
      }
    }
  }
  *out = b;
  return true;
}
