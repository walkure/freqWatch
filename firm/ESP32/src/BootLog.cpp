#include <BootLog.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

namespace {

constexpr uint32_t MAGIC = 0x6c6f6731; // "log1"
constexpr size_t RING_SIZE = 4096;
constexpr size_t LOG_LINE_BYTES = 192; // 1回に書く長さ。超えた分は輪には入らない(UARTには全部出る)

// RTC_NOINIT_ATTRはリセットのたびに0にされない。電源を入れた直後は中身がでたらめなので、
// magicと、magicとheadから作ったcheckが合うときだけ信じる
struct Ring {
  uint32_t magic;
  uint32_t head; // これまでに書いた合計バイト数(輪の中の位置はhead % RING_SIZE)
  uint32_t check;
  char buf[RING_SIZE];
};
RTC_NOINIT_ATTR Ring ring;

portMUX_TYPE ringMux = portMUX_INITIALIZER_UNLOCKED;
char *previous = nullptr;
size_t previousLen = 0;
vprintf_like_t originalVprintf = nullptr;

uint32_t checkOf(uint32_t head) {
  return MAGIC ^ head ^ 0xa5a5a5a5;
}

void append(const char *s, size_t n) {
  portENTER_CRITICAL(&ringMux);
  for (size_t i = 0; i < n; i++) {
    ring.buf[ring.head % RING_SIZE] = s[i];
    ring.head++;
  }
  ring.check = checkOf(ring.head);
  portEXIT_CRITICAL(&ringMux);
}

int ringVprintf(const char *fmt, va_list args) {
  va_list copy;
  va_copy(copy, args);
  char line[LOG_LINE_BYTES];
  const int n = vsnprintf(line, sizeof(line), fmt, copy);
  va_end(copy);
  if (n > 0) {
    append(line, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1);
  }
  return originalVprintf ? originalVprintf(fmt, args) : vprintf(fmt, args);
}

} // namespace

void bootLogStart() {
  if (ring.magic == MAGIC && ring.check == checkOf(ring.head) && ring.head > 0) {
    const size_t len = ring.head < RING_SIZE ? ring.head : RING_SIZE;
    const size_t start = ring.head < RING_SIZE ? 0 : ring.head % RING_SIZE;
    previous = static_cast<char *>(malloc(len + 1));
    if (previous) {
      for (size_t i = 0; i < len; i++) {
        previous[i] = ring.buf[(start + i) % RING_SIZE];
      }
      previous[len] = '\0';
      size_t from = 0;
      if (ring.head > RING_SIZE) {
        // 輪が一周していたら、先頭は行の途中なので次の行から
        const char *nl = static_cast<const char *>(memchr(previous, '\n', len));
        from = nl ? (size_t)(nl - previous) + 1 : len;
      }
      memmove(previous, previous + from, len - from + 1);
      previousLen = len - from;
    }
  }
  ring.magic = MAGIC;
  ring.head = 0;
  ring.check = checkOf(0);
  originalVprintf = esp_log_set_vprintf(ringVprintf);
}

const char *bootLogPrevious(size_t *len) {
  *len = previousLen;
  return previous ? previous : "";
}

void bootLogMark(const char *fmt, ...) {
  char line[LOG_LINE_BYTES];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(line, sizeof(line) - 1, fmt, args);
  va_end(args);
  if (n < 0) {
    return;
  }
  if ((size_t)n > sizeof(line) - 2) {
    n = sizeof(line) - 2;
  }
  line[n++] = '\n';
  append(line, (size_t)n);
}
