#include "UartTap.h"

#include <Arduino.h>
#include <ESPAsyncTCP.h>
#include <sys/time.h>

namespace {

AsyncServer  s_server(UART_TAP_PORT);
AsyncClient *s_clients[UART_TAP_MAX_CLIENTS] = {};
uint32_t     s_dropped[UART_TAP_MAX_CLIENTS] = {};

// ESPAsyncTCPのコールバックはSDKのシステムタスクから呼ばれ、loop()とは協調的に交互に動く
// (同時には走らない)ので、s_clientsに排他は要らない。

void onDisconnect(void *arg, AsyncClient *c) {
  for (int i = 0; i < UART_TAP_MAX_CLIENTS; i++) {
    if (s_clients[i] == c) {
      s_clients[i] = nullptr;
    }
  }
  delete c;
}

void onClient(void *arg, AsyncClient *c) {
  for (int i = 0; i < UART_TAP_MAX_CLIENTS; i++) {
    if (s_clients[i] == nullptr) {
      s_clients[i] = c;
      s_dropped[i] = 0;
      c->setNoDelay(true);
      c->onDisconnect(onDisconnect, nullptr);
      c->onData([](void *, AsyncClient *, void *, size_t) {}, nullptr); // 入力は読み捨てる
      static const char hello[] = "# freq-esp8266 uart tap\n";
      c->add(hello, sizeof(hello) - 1);
      c->send();
      return;
    }
  }
  // 満席: すぐ閉じる(onDisconnectで解放される)
  c->onDisconnect(onDisconnect, nullptr);
  c->close(true);
}

void sendTo(int i, const char *prefix, size_t prefixLen, const char *line, size_t len) {
  AsyncClient *c = s_clients[i];
  if (c == nullptr || !c->connected()) {
    return;
  }
  char note[32];
  size_t noteLen = 0;
  if (s_dropped[i] > 0) {
    noteLen = (size_t)snprintf(note, sizeof(note), "# dropped %lu\n", (unsigned long)s_dropped[i]);
  }
  if (c->space() < noteLen + prefixLen + len + 1) {
    s_dropped[i]++;
    return;
  }
  if (noteLen > 0) {
    c->add(note, noteLen);
    s_dropped[i] = 0;
  }
  c->add(prefix, prefixLen);
  c->add(line, len);
  c->add("\n", 1);
  c->send();
}

} // namespace

void uartTapBegin() {
  s_server.onClient(onClient, nullptr);
  s_server.setNoDelay(true);
  s_server.begin();
}

void uartTapLine(const char *line, size_t len) {
  bool any = false;
  for (int i = 0; i < UART_TAP_MAX_CLIENTS; i++) {
    any = any || s_clients[i] != nullptr;
  }
  if (!any) {
    return;
  }
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  char   prefix[24];
  size_t prefixLen = (size_t)snprintf(prefix, sizeof(prefix), "%lu.%03lu ", (unsigned long)tv.tv_sec,
                                      (unsigned long)(tv.tv_usec / 1000));
  for (int i = 0; i < UART_TAP_MAX_CLIENTS; i++) {
    sendTo(i, prefix, prefixLen, line, len);
  }
}
