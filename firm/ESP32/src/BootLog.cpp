#include <BootLog.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_core_dump.h"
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

// コアダンプがあれば1行にまとめてbufに書き、消す。無ければ0
size_t takePanicLine(char *buf, size_t size) {
  if (esp_core_dump_image_check() != ESP_OK) {
    return 0;
  }
  esp_core_dump_summary_t summary;
  int n = 0;
  if (esp_core_dump_get_summary(&summary) == ESP_OK) {
    n = snprintf(buf, size, "PANIC task=%.16s pc=0x%08lx cause=%lu vaddr=0x%08lx elf=%.16s bt=", summary.exc_task,
                 (unsigned long)summary.exc_pc, (unsigned long)summary.ex_info.exc_cause,
                 (unsigned long)summary.ex_info.exc_vaddr, (const char *)summary.app_elf_sha256);
    for (uint32_t i = 0; i < summary.exc_bt_info.depth && i < 16 && n > 0 && (size_t)n < size; i++) {
      n += snprintf(buf + n, size - n, "%s0x%08lx", i ? "," : "", (unsigned long)summary.exc_bt_info.bt[i]);
    }
    if (n > 0 && (size_t)n < size && summary.exc_bt_info.corrupted) {
      n += snprintf(buf + n, size - n, " (corrupted)");
    }
  } else {
    n = snprintf(buf, size, "PANIC (core dump found, summary unreadable)");
  }
  if (n < 0) {
    n = 0;
  }
  if ((size_t)n > size - 2) {
    n = size - 2;
  }
  buf[n++] = '\n';
  buf[n] = '\0';
  esp_core_dump_image_erase();
  return (size_t)n;
}

} // namespace

void bootLogStart() {
  char panicLine[400];
  const size_t panicLen = takePanicLine(panicLine, sizeof(panicLine));
  const bool ringValid = ring.magic == MAGIC && ring.check == checkOf(ring.head) && ring.head > 0;
  const size_t len = ringValid ? (ring.head < RING_SIZE ? ring.head : RING_SIZE) : 0;
  if (panicLen > 0 || len > 0) {
    // 先頭にパニックの1行、その後に前の回のログ
    previous = static_cast<char *>(malloc(panicLen + len + 1));
  }
  if (previous) {
    memcpy(previous, panicLine, panicLen);
    char *log = previous + panicLen;
    const size_t start = ring.head < RING_SIZE ? 0 : ring.head % RING_SIZE;
    for (size_t i = 0; i < len; i++) {
      log[i] = ring.buf[(start + i) % RING_SIZE];
    }
    log[len] = '\0';
    size_t from = 0;
    if (ringValid && ring.head > RING_SIZE) {
      // 輪が一周していたら、先頭は行の途中なので次の行から
      const char *nl = static_cast<const char *>(memchr(log, '\n', len));
      from = nl ? (size_t)(nl - log) + 1 : len;
    }
    memmove(log, log + from, len - from + 1);
    previousLen = panicLen + len - from;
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
