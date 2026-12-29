#include <MqttUplink.h>

#include <atomic>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/time.h>

#include <Wifi.h>
#include <const.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wireguard.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip_addr.h"
#include "lwip/priv/tcpip_priv.h" // tcpip_api_call()
#include "mqtt_client.h"
#include "ping/ping_sock.h"

namespace {

constexpr const char *TAG = "uplink";

uint32_t nowMs() {
  return (uint32_t)(esp_timer_get_time() / 1000);
}

std::string mqttTopic, statusTopic, errorTopic, bootlogTopic;

// 前の回のログ(BootLog)。<bootlogTopic>/0〜/7にretainで分けて送る。受け手(receiver)はmqtt_topic_prefixの下
// (power/freq/#)を購読し、知らないサブトピックはログに文句を出すので、その外(power/freq-bootlog/<機器ID>)に送る
constexpr size_t BOOTLOG_PARTS = 8;
constexpr size_t BOOTLOG_PART_BYTES = 640; // esp-mqttの送信バッファ(1024バイト)に収める
std::atomic<bool> bootlogReady{false};
const char *bootlogData = nullptr;
size_t bootlogLen = 0;
char bootlogHeader[96];
size_t bootlogNextPart = 0;

// 電波を出してよい、実時刻の秒の中の範囲(µs)。区切りの当てはめに使うエッジ(秒の変わり目の前後0.2秒)を避ける。
// 値は秒Nの区切りが決まる+0.22秒過ぎに積まれるので、その直後から送れるようにしてある
constexpr int64_t SEND_PHASE_BEGIN_US = 250000;
constexpr int64_t SEND_PHASE_END_US = 700000;

bool inSendPhase() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return tv.tv_usec >= SEND_PHASE_BEGIN_US && tv.tv_usec < SEND_PHASE_END_US;
}

// ---------------------------------------------------------------------------
// WireGuard
//
// lwIPの関数はlwIPのタスク(tcpip_thread)からしか安全に呼べない(コアロックは無効)。WireGuardの
// ライブラリはnetifの追加やDNSの問い合わせ、ピアの状態の読み出しをそのまま行うので、
// tcpip_api_call()でlwIPのタスクに実行させる。
// ---------------------------------------------------------------------------
wireguard_ctx_t ctx = {};
wireguard_config_t wgConfig = ESP_WIREGUARD_CONFIG_DEFAULT();
bool wgInitialized = false; // esp_wireguard_init()が済んだ
bool wgReady = false;       // esp_wireguard_connect()が成功し、まだつなぎ直していない
bool wgNeedConnect = false; // WireGuardを(つなぎ直しも含めて)つなぐ必要がある
uint32_t wgLastAttemptMs = 0;
constexpr uint32_t WG_RETRY_MS = 5000;

struct WgCall {
  struct tcpip_api_call_data base; // 先頭に置く(tcpip_api_call()がこの型として渡してくる)
  esp_err_t (*fn)();
  esp_err_t result;
};

err_t wgCallTrampoline(struct tcpip_api_call_data *data) {
  WgCall *call = reinterpret_cast<WgCall *>(data);
  call->result = call->fn();
  return ERR_OK;
}

// fnをlwIPのタスクで実行し、終わるまで待つ
esp_err_t runInTcpip(esp_err_t (*fn)()) {
  WgCall call = {};
  call.fn = fn;
  call.result = ESP_FAIL;
  tcpip_api_call(wgCallTrampoline, &call.base);
  return call.result;
}

esp_err_t wgConnectInTcpip() {
  if (!wgInitialized) {
    wgConfig.private_key = wg_private_key;
    wgConfig.preshared_key = (wg_preshared_key && wg_preshared_key[0]) ? wg_preshared_key : nullptr;
    wgConfig.public_key = wg_peer_public_key;
    wgConfig.endpoint = wg_endpoint_host;
    wgConfig.port = wg_endpoint_port;
    wgConfig.address = wg_local_address;
    wgConfig.netmask = wg_netmask;
    esp_err_t err = esp_wireguard_init(&wgConfig, &ctx);
    if (err != ESP_OK) {
      return err;
    }
    wgInitialized = true;
  }
  // 失敗してnetifが無い(ctx.netif == NULL)ままdisconnectを呼ぶとNULL参照で落ちるので、あるときだけ
  if (ctx.netif != NULL) {
    esp_wireguard_disconnect(&ctx);
  }
  return esp_wireguard_connect(&ctx);
}

esp_err_t wgPeerIsUpInTcpip() {
  if (ctx.netif == NULL) {
    return ESP_FAIL;
  }
  return esp_wireguard_peer_is_up(&ctx);
}

esp_err_t wgAddBrokerInTcpip() {
  return esp_wireguard_add_allowed_ip(&ctx, mqtt_broker_tunnel_ip, wg_netmask);
}

esp_err_t wgForceHandshakeInTcpip() {
  if (ctx.netif == NULL) {
    return ESP_FAIL;
  }
  return esp_wireguard_force_handshake(&ctx);
}

// WireGuardがつながっていて、ピアとの鍵が有効か
bool peerUp() {
  return wgReady && runInTcpip(wgPeerIsUpInTcpip) == ESP_OK;
}

// ---------------------------------------------------------------------------
// ping監視(ESP-IDFのping_sock)。実時刻の毎分7秒・37秒に4発打ち、3発以上失敗したら異常と判定して
// WireGuardの再ハンドシェイクを起こし、MQTTをつなぎ直させる。WireGuardのピアが上がってから打つ。
// 7秒・37秒はESP8266ファームと同じ(人が決める定期処理が集まりがちな0秒・30秒を避けた素数)。
// 秒の+0.3秒から0.1秒おきに打ち、4発目(+0.6秒)まで送信の範囲(SEND_PHASE_*)に収める。
// ---------------------------------------------------------------------------
constexpr uint32_t PING_INTERVAL_SEC = 30;
constexpr uint32_t PING_PHASE_SEC = 7;
constexpr int64_t PING_OFFSET_US = 300000;
std::atomic<bool> pingActive{false};
std::atomic<bool> pingRunning{false}; // pingのタスクが終わったらfalseにする
std::atomic<bool> evPingFailed{false};
int64_t lastPingSlot = -1; // 実時刻の30秒枠の番号。-1は「次の確認で今の枠を記録するだけ」
uint32_t lastPingMs = 0;   // NTP同期前に最後に打った時刻

void startPing() {
  pingActive = true;
  lastPingSlot = -1;
  lastPingMs = nowMs();
}

// pingを止める。打っている途中の結果は、pingActiveがfalseなので捨てられる
void stopPing() {
  pingActive = false;
  evPingFailed = false;
}

void onPingEnd(esp_ping_handle_t hdl, void *) {
  uint32_t sent = 0, received = 0;
  esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &sent, sizeof(sent));
  esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));
  // 打っている途中でWiFiが切れた・つなぎ直した(pingを止めた)なら、その結果は捨てる
  if (pingActive && sent - received > 2) {
    evPingFailed = true;
  }
  esp_ping_delete_session(hdl);
  pingRunning = false;
}

void startPingSession() {
  if (pingRunning) {
    return; // 前回のpingがまだ終わっていない
  }
  esp_ping_config_t config = ESP_PING_DEFAULT_CONFIG();
  if (ipaddr_aton(mqtt_broker_tunnel_ip, &config.target_addr) != 1) {
    return;
  }
  config.count = 4;
  config.interval_ms = 100;
  config.timeout_ms = 1000;
  esp_ping_callbacks_t cbs = {};
  cbs.on_ping_end = onPingEnd;
  esp_ping_handle_t hdl;
  if (esp_ping_new_session(&config, &cbs, &hdl) != ESP_OK) {
    return;
  }
  pingRunning = true;
  if (esp_ping_start(hdl) != ESP_OK) {
    esp_ping_delete_session(hdl);
    pingRunning = false;
  }
}

// 実時刻の毎分PING_PHASE_SEC秒・+30秒の+0.3秒にpingを打つ。枠の時刻を飛ばしても、枠が変わったことで拾う
void schedulePing() {
  if (!pingActive) {
    return;
  }
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  if (epochValid(tv.tv_sec)) {
    const int64_t nowUs = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec;
    int64_t slot = (nowUs - PING_PHASE_SEC * 1000000LL - PING_OFFSET_US) / (PING_INTERVAL_SEC * 1000000LL);
    if (lastPingSlot < 0) {
      lastPingSlot = slot; // ピアが上がった直後・同期した直後は、今の枠を記録するだけ
    } else if (slot != lastPingSlot) {
      lastPingSlot = slot;
      startPingSession();
    }
  } else if ((uint32_t)(nowMs() - lastPingMs) >= PING_INTERVAL_SEC * 1000) {
    lastPingMs = nowMs();
    startPingSession();
  }
}

// ---------------------------------------------------------------------------
// MQTT(esp-mqtt)。切れたら自分でつなぎ直す(reconnect_timeout_msおき)
// ---------------------------------------------------------------------------
esp_mqtt_client_handle_t mqttClient = nullptr;
bool mqttStarted = false;
std::atomic<bool> mqttConnected{false};
constexpr int MQTT_KEEPALIVE_SEC = 30;
constexpr int MQTT_RECONNECT_MS = 5000;
// PUBACKが来ないQoS1をesp-mqttが送り直すまでの時間。既定の1秒では、少し遅れただけで重複が増える
constexpr int MQTT_RETRANSMIT_MS = 10000;

// WiFi(再)接続後、MQTTを始めるまでの段階。待ちは送信タスクを止めず、毎回条件を確認するだけにする
enum class LinkStage { Idle, WaitPeer, WaitTime };
LinkStage linkStage = LinkStage::Idle;
uint32_t lastStageCheckMs = 0;
constexpr uint32_t STAGE_CHECK_INTERVAL_MS = 1000;

// ---------------------------------------------------------------------------
// 送信待ちキュー
//
// 測定のタスクが積み(push)、送信タスクが送り、PUBACKはesp-mqttのタスクから届く。どれも
// stateMuxを取ってから触る(取っている間はブロックする関数を呼ばない)。
// 各件に通し番号(seq)を付け、PUBACK待ち(inflight)は番号で対応付ける。満杯で先頭を捨てても
// 対応がずれない。
// ---------------------------------------------------------------------------
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

struct SampleQueue {
  // 1Hzでおよそ5分ぶん。receiverは溜まり分をまとめて受けるので、ESP8266と同じ量にしておく
  static constexpr size_t CAPACITY = 300;
  struct Entry { uint32_t seq; uint32_t freqX10000; time_t ts; };
  Entry buf[CAPACITY];
  size_t head = 0, len = 0;
  uint32_t nextSeq = 1;
  void push(uint32_t freqX10000, time_t ts) {
    buf[(head + len) % CAPACITY] = {nextSeq++, freqX10000, ts};
    if (len < CAPACITY) { len++; return; }
    head = (head + 1) % CAPACITY; // 満杯なら最古の1件を捨てる
  }
  const Entry *front() const { return len ? &buf[head] : nullptr; }
  // seqの件(無ければnullptr)
  const Entry *find(uint32_t seq) const {
    if (!len || seq < buf[head].seq) return nullptr;
    size_t i = seq - buf[head].seq;
    return i < len ? &buf[(head + i) % CAPACITY] : nullptr;
  }
  void pop() { if (len) { head = (head + 1) % CAPACITY; len--; } }
};
SampleQueue sampleQueue;

// 送信済み・PUBACK待ちの件。PUBACKが返ってきたものだけをキューから消す(ESP8266版と同じ)。
// 同時にPUBACK待ちにするのはINFLIGHT_MAX件まで(溜まり分を一度に送り込まない)。
// MQTTが切れてもPUBACK待ちのままにする(esp-mqttは送信済みのQoS1を自分で送り直す)。
// INFLIGHT_TIMEOUT_MSを過ぎても返ってこなければ、esp-mqttが諦めた(outboxの期限切れ)とみなして
// こちらから送り直す。esp-mqttのoutboxの期限(既定30秒)より長くしておく。
constexpr size_t INFLIGHT_MAX = 5;
constexpr uint32_t INFLIGHT_TIMEOUT_MS = 45000;
struct InflightEntry { int msgId; uint32_t seq; bool acked; uint32_t sentMs; };
InflightEntry inflight[INFLIGHT_MAX];
size_t inflightCount = 0;
uint32_t nextSendSeq = 0; // 次に送る件のseq(0ならキューの先頭から)

// 登録する前に届いたPUBACKのmsg_id(0は空き)
constexpr size_t EARLY_ACK_MAX = INFLIGHT_MAX * 2;
int earlyAcks[EARLY_ACK_MAX] = {};
size_t earlyAckNext = 0;

std::atomic<uint32_t> lastHealthyMs{0};

// statusとerrorの送信待ち(1件ずつ。新しいものが来たら上書きする)
constexpr size_t STATUS_MAX = 768;
constexpr size_t ERROR_MAX = 192;
char pendingStatus[STATUS_MAX];
char pendingError[ERROR_MAX];
bool statusPending = false;
bool errorPending = false;

// 以下、stateMuxを取ってから呼ぶ
void removeInflightLocked(size_t i) {
  for (size_t j = i + 1; j < inflightCount; j++) inflight[j - 1] = inflight[j];
  inflightCount--;
}

void onPublishedLocked(int msgId) {
  for (size_t i = 0; i < inflightCount; i++) {
    if (inflight[i].msgId == msgId) {
      inflight[i].acked = true;
      return;
    }
  }
  // enqueue()が戻って登録する前にPUBACKが届いた(esp-mqttのタスクは別に動いている)
  earlyAcks[earlyAckNext] = msgId;
  earlyAckNext = (earlyAckNext + 1) % EARLY_ACK_MAX;
}

void onMqttEvent(void *, esp_event_base_t, int32_t eventId, void *eventData) {
  auto *event = static_cast<esp_mqtt_event_handle_t>(eventData);
  switch ((esp_mqtt_event_id_t)eventId) {
  case MQTT_EVENT_CONNECTED:
    mqttConnected = true;
    ESP_LOGI(TAG, "MQTT connected. sessionPresent=%d", event->session_present);
    break;
  case MQTT_EVENT_DISCONNECTED:
    mqttConnected = false;
    ESP_LOGW(TAG, "MQTT disconnected");
    break;
  case MQTT_EVENT_PUBLISHED:
    portENTER_CRITICAL(&stateMux);
    onPublishedLocked(event->msg_id);
    portEXIT_CRITICAL(&stateMux);
    break;
  case MQTT_EVENT_ERROR:
    if (event->error_handle) {
      ESP_LOGW(TAG, "MQTT error type=%d sock_errno=%d",
               event->error_handle->error_type, event->error_handle->esp_transport_sock_errno);
    }
    break;
  default:
    break;
  }
}

void setupMqtt() {
  static std::string uri, clientId;
  uri = std::string("mqtt://") + mqtt_broker_tunnel_ip + ":" + std::to_string(mqtt_broker_port);
  clientId = std::string("freq-esp32-") + device_id;
  mqttTopic = std::string(mqtt_topic_prefix) + device_id; // 例: power/freq/kyoto-esp32
  statusTopic = mqttTopic + "/status";
  errorTopic = mqttTopic + "/error";
  std::string base(mqtt_topic_prefix);
  if (!base.empty() && base.back() == '/') {
    base.pop_back();
  }
  bootlogTopic = base + "-bootlog/" + device_id; // 例: power/freq-bootlog/kyoto-esp32

  esp_mqtt_client_config_t config = {};
  config.broker.address.uri = uri.c_str();
  config.credentials.client_id = clientId.c_str();
  if (mqtt_username && mqtt_username[0]) {
    config.credentials.username = mqtt_username;
    config.credentials.authentication.password = mqtt_password;
  }
  config.session.disable_clean_session = true;
  config.session.keepalive = MQTT_KEEPALIVE_SEC;
  config.network.reconnect_timeout_ms = MQTT_RECONNECT_MS;
  config.session.message_retransmit_timeout = MQTT_RETRANSMIT_MS;
  mqttClient = esp_mqtt_client_init(&config);
  esp_mqtt_client_register_event(mqttClient, MQTT_EVENT_ANY, onMqttEvent, nullptr);
}

// ping失敗時。トンネルの向こうが応答しないので、MQTTの接続も捨ててつなぎ直させる。
// 接続中にdisconnectを頼むと、esp-mqttは接続を切ってから自動再接続の待ち(reconnect_timeout_ms)に入る
void forceMqttReconnect() {
  if (mqttStarted && mqttConnected) {
    esp_mqtt_client_disconnect(mqttClient);
  }
}

// 前の回のログを、まだ送っていない部分から積む。使わない番号は空のretainで消す(前の回より短いとき)。
// 積めなければ次の周期で続きから
void sendBootlogParts() {
  if (!bootlogReady.load()) {
    return;
  }
  const size_t parts = (bootlogLen + BOOTLOG_PART_BYTES - 1) / BOOTLOG_PART_BYTES;
  static char payload[sizeof(bootlogHeader) + BOOTLOG_PART_BYTES + 32];
  while (bootlogNextPart < BOOTLOG_PARTS) {
    const size_t i = bootlogNextPart;
    int len = 0;
    if (i < parts) {
      const size_t off = i * BOOTLOG_PART_BYTES;
      const size_t n = (bootlogLen - off) < BOOTLOG_PART_BYTES ? (bootlogLen - off) : BOOTLOG_PART_BYTES;
      len = snprintf(payload, sizeof(payload), "# part %u/%u %s\n", (unsigned)(i + 1), (unsigned)parts, bootlogHeader);
      memcpy(payload + len, bootlogData + off, n);
      len += (int)n;
    } else {
      payload[0] = '\0'; // esp-mqttは長さ0ならstrlen()で測る
    }
    const std::string topic = bootlogTopic + "/" + std::to_string(i);
    if (esp_mqtt_client_enqueue(mqttClient, topic.c_str(), payload, len, 1, 1, true) < 0) {
      return;
    }
    bootlogNextPart++;
  }
  bootlogReady = false;
}

// 送信待ちのstatus/errorを1件積む(QoS1)。積めたら送信待ちを消す
void sendPendingAux(const std::string &topic, const char *buf, size_t bufSize, bool *pending, bool retain) {
  static char copy[STATUS_MAX];
  portENTER_CRITICAL(&stateMux);
  const bool have = *pending;
  if (have) {
    memcpy(copy, buf, bufSize);
  }
  portEXIT_CRITICAL(&stateMux);
  if (!have) {
    return;
  }
  const int len = (int)strnlen(copy, bufSize);
  if (esp_mqtt_client_enqueue(mqttClient, topic.c_str(), copy, len, 1, retain ? 1 : 0, true) < 0) {
    return;
  }
  portENTER_CRITICAL(&stateMux);
  // 積んでいる間に新しいものが来ていたら、それは次の周期に送る
  if (strncmp(copy, buf, bufSize) == 0) {
    *pending = false;
  }
  portEXIT_CRITICAL(&stateMux);
}

void drainSampleQueue() {
  const uint32_t now = nowMs();
  bool connected = mqttConnected;

  portENTER_CRITICAL(&stateMux);
  // PUBACKが返ってきた分を先頭から消す
  bool progressed = false;
  while (const SampleQueue::Entry *head = sampleQueue.front()) {
    size_t i = 0;
    while (i < inflightCount && inflight[i].seq != head->seq) i++;
    if (i == inflightCount || !inflight[i].acked) break;
    removeInflightLocked(i);
    sampleQueue.pop();
    progressed = true;
  }
  // 満杯で捨てられた件のPUBACK待ちは忘れる
  for (size_t i = 0; i < inflightCount;) {
    if (!sampleQueue.find(inflight[i].seq)) {
      removeInflightLocked(i);
    } else {
      i++;
    }
  }
  // 長時間PUBACKが来なければ、PUBACK待ちを捨てて先頭から送り直す
  if (connected && inflightCount > 0 && (uint32_t)(now - inflight[0].sentMs) > INFLIGHT_TIMEOUT_MS) {
    inflightCount = 0;
    nextSendSeq = 0;
  }
  if (connected && inflightCount == 0 && sampleQueue.len == 0) {
    progressed = true; // つながっていて、送るものが無い
  }
  portEXIT_CRITICAL(&stateMux);
  if (progressed) {
    lastHealthyMs = now;
  }

  if (!connected || !inSendPhase()) {
    return;
  }

  while (true) {
    SampleQueue::Entry e;
    portENTER_CRITICAL(&stateMux);
    const SampleQueue::Entry *head = sampleQueue.front();
    if (head && (nextSendSeq == 0 || nextSendSeq < head->seq)) {
      nextSendSeq = head->seq;
    }
    const SampleQueue::Entry *next = (inflightCount < INFLIGHT_MAX) ? sampleQueue.find(nextSendSeq) : nullptr;
    if (next) {
      e = *next;
    }
    portEXIT_CRITICAL(&stateMux);
    if (!next) {
      break;
    }

    // 固定小数点のまま"整数部.小数部4桁"にする(floatの表現誤差を持ち込まない)
    char payload[64];
    int len = snprintf(payload, sizeof(payload), "{\"t\":%lu,\"f\":%lu.%04lu}", (unsigned long)e.ts,
                       (unsigned long)(e.freqX10000 / 10000), (unsigned long)(e.freqX10000 % 10000));
    int msgId = esp_mqtt_client_enqueue(mqttClient, mqttTopic.c_str(), payload, len, 1, 1, true);
    if (msgId < 0) {
      break; // 積めなかった。次の周期で再試行
    }

    portENTER_CRITICAL(&stateMux);
    bool ackedEarly = false;
    for (size_t i = 0; i < EARLY_ACK_MAX; i++) {
      if (earlyAcks[i] == msgId) {
        earlyAcks[i] = 0;
        ackedEarly = true;
        break;
      }
    }
    if (inflightCount < INFLIGHT_MAX) {
      inflight[inflightCount++] = {msgId, e.seq, ackedEarly, now};
    }
    nextSendSeq = e.seq + 1;
    portEXIT_CRITICAL(&stateMux);
  }

  // errorとstatusは値の後に送る。積めなければ次の周期で再試行する
  sendPendingAux(errorTopic, pendingError, sizeof(pendingError), &errorPending, false);
  sendPendingAux(statusTopic, pendingStatus, sizeof(pendingStatus), &statusPending, true);
  sendBootlogParts();
}

void uplinkLoopOnce() {
  static uint32_t seenGotIpCount = 0;
  const uint32_t gotIp = wifiGotIpCount();
  if (gotIp != seenGotIpCount) {
    seenGotIpCount = gotIp;
    stopPing(); // WireGuardをつなぎ直すので、ピアが上がるまで止める
    wgReady = false;
    wgNeedConnect = true;
    wgLastAttemptMs = nowMs() - WG_RETRY_MS; // すぐ試す
    linkStage = LinkStage::Idle;
  }

  if (wgNeedConnect && wifiConnected() && (uint32_t)(nowMs() - wgLastAttemptMs) >= WG_RETRY_MS) {
    wgLastAttemptMs = nowMs();
    esp_err_t err = runInTcpip(wgConnectInTcpip);
    if (err == ESP_OK) {
      wgNeedConnect = false;
      wgReady = true;
      linkStage = LinkStage::WaitPeer;
      lastStageCheckMs = nowMs() - STAGE_CHECK_INTERVAL_MS; // 次の確認をすぐ行う
    } else {
      ESP_LOGW(TAG, "WireGuard connect failed (%s), retrying in 5 s", esp_err_to_name(err));
    }
  }

  if (linkStage != LinkStage::Idle && (uint32_t)(nowMs() - lastStageCheckMs) >= STAGE_CHECK_INTERVAL_MS) {
    lastStageCheckMs = nowMs();
    if (linkStage == LinkStage::WaitPeer && peerUp()) {
      esp_err_t addErr = runInTcpip(wgAddBrokerInTcpip);
      if (addErr != ESP_OK) {
        // 失敗するとブローカ宛てがどのピアにも当たらず、トンネルに何も流れない(CONFIG_WIREGUARD_MAX_SRC_IPS)
        ESP_LOGE(TAG, "WireGuard add allowed_ip for the broker failed (%s)", esp_err_to_name(addErr));
      }
      linkStage = LinkStage::WaitTime;
      startPing(); // トンネルが通ってからpingの死活監視を始める(最初は次の枠から)
    }
    if (linkStage == LinkStage::WaitTime && epochValid(time(nullptr))) {
      linkStage = LinkStage::Idle;
      if (!mqttStarted) {
        // 一度始めたら、以後の切断からはesp-mqttが自分でつなぎ直す
        mqttStarted = esp_mqtt_client_start(mqttClient) == ESP_OK;
      }
    }
  }

  if (evPingFailed) {
    evPingFailed = false;
    if (wifiConnected()) {
      ESP_LOGW(TAG, "ping failed, forcing WireGuard handshake and MQTT reconnect");
      runInTcpip(wgForceHandshakeInTcpip);
      forceMqttReconnect();
    }
  }

  schedulePing();
  drainSampleQueue();
}

void uplinkTask(void *) {
  while (true) {
    uplinkLoopOnce();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

} // namespace

void mqttUplinkStart() {
  lastHealthyMs = nowMs();
  setupMqtt();
  xTaskCreate(uplinkTask, "uplink", 6144, nullptr, 5, nullptr);
}

void mqttUplinkPush(uint32_t freqX10000, time_t ts) {
  portENTER_CRITICAL(&stateMux);
  sampleQueue.push(freqX10000, ts);
  portEXIT_CRITICAL(&stateMux);
}

void mqttUplinkPushStatus(const char *json) {
  portENTER_CRITICAL(&stateMux);
  strlcpy(pendingStatus, json, sizeof(pendingStatus));
  statusPending = true;
  portEXIT_CRITICAL(&stateMux);
}

void mqttUplinkPushBootlog(const char *header, const char *data, size_t len) {
  if (len == 0 || bootlogReady.load()) {
    return;
  }
  strlcpy(bootlogHeader, header, sizeof(bootlogHeader));
  bootlogData = data;
  bootlogLen = len;
  bootlogNextPart = 0;
  bootlogReady = true;
}

void mqttUplinkPushError(const char *json) {
  portENTER_CRITICAL(&stateMux);
  strlcpy(pendingError, json, sizeof(pendingError));
  errorPending = true;
  portEXIT_CRITICAL(&stateMux);
}

bool mqttUplinkConnected() {
  return mqttConnected;
}

size_t mqttUplinkQueueLength() {
  portENTER_CRITICAL(&stateMux);
  size_t len = sampleQueue.len;
  portEXIT_CRITICAL(&stateMux);
  return len;
}

uint32_t mqttUplinkUnhealthyMs() {
  // 先にlastHealthyMsを読む。逆だと、読む間に送信のタスク(別のコアで動く)がより新しい時刻を書き、
  // 差が負になってuint32では約42億msになる(順調なのに再起動していた。12/28 19:58)
  const uint32_t healthy = lastHealthyMs.load();
  const int32_t elapsed = (int32_t)(nowMs() - healthy);
  return elapsed > 0 ? (uint32_t)elapsed : 0;
}
