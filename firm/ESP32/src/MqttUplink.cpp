#include "MqttUplink.h"

#include <ArduinoJson.h>
#include <AsyncMqttClient.h>
#include <WiFi.h>
#include <esp_wireguard.h>
#include <lwip/priv/tcpip_priv.h> // tcpip_api_call()
#include <ping/ping_sock.h>

#include <const.h>

namespace {

String mqttClientIdStr, mqttTopicStr;
IPAddress mqttBrokerIP;

// ---------------------------------------------------------------------------
// WireGuard
//
// このArduino coreのlwIPはコアロック(LWIP_TCPIP_CORE_LOCKING)が無効で、lwIPの関数はlwIPのタスク
// (tcpip_thread)からしか安全に呼べない。WireGuardのライブラリはnetifの追加やDNSの問い合わせ、
// ピアの状態の読み出しをそのまま行うので、tcpip_api_call()でlwIPのタスクに実行させる。
// ---------------------------------------------------------------------------
wireguard_ctx_t ctx = {0};
wireguard_config_t wg_config = ESP_WIREGUARD_CONFIG_DEFAULT();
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
    wg_config.private_key = wg_private_key;
    wg_config.preshared_key = (wg_preshared_key && wg_preshared_key[0]) ? wg_preshared_key : nullptr;
    wg_config.public_key = wg_peer_public_key;
    wg_config.endpoint = wg_endpoint_host;
    wg_config.port = wg_endpoint_port;
    wg_config.address = wg_local_address;
    wg_config.netmask = wg_netmask;
    esp_err_t err = esp_wireguard_init(&wg_config, &ctx);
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
// 他のタスクからloop()への知らせ。コールバックではこれを立てるだけにする
// ---------------------------------------------------------------------------
volatile bool evWifiGotIP = false;        // WiFiのイベントタスク
volatile bool evWifiDisconnected = false; // WiFiのイベントタスク
volatile bool evMqttDisconnected = false; // AsyncTCPのタスク
volatile bool evPingFailed = false;       // pingのタスク
volatile bool pingRunning = false;        // pingのタスクが終わったらfalseにする

// ---------------------------------------------------------------------------
// MQTT
// ---------------------------------------------------------------------------
AsyncMqttClient mqttClient;

// 再接続の予定(0なら予定なし)。ESP8266版のTicker(2秒後にconnect)の代わり
uint32_t mqttReconnectAtMs = 0;
bool mqttReconnectPending = false;
constexpr uint32_t MQTT_RECONNECT_DELAY_MS = 2000;

// MQTTの接続を始めてから、接続・切断のどちらのコールバックもまだ来ていない間true。
// AsyncMqttClient::connect()は状態をCONNECTINGにしてからTCPの接続を始めるが、その場で失敗すると
// どちらのコールバックも来ずにCONNECTINGのまま残り、以後のconnect()は何もしなくなる
// (ESP8266版で見つかった問題)。MQTT_CONNECT_STUCK_MSを過ぎても決着しなければ切断状態に戻す。
volatile bool mqttConnecting = false;
uint32_t mqttConnectStartMs = 0;
constexpr uint32_t MQTT_CONNECT_STUCK_MS = 120000;

// ---------------------------------------------------------------------------
// ping監視(ESP-IDFのping_sock)。実時刻の毎分7秒・37秒に4発打ち、3発以上失敗したら異常と判定して
// MQTTを切り、WireGuardの再ハンドシェイクを起こす。WireGuardのピアが上がっている間だけ打つ。
// ---------------------------------------------------------------------------
constexpr uint32_t PING_INTERVAL_SEC = 30;
constexpr uint32_t PING_PHASE_SEC = 7;
bool pingActive = false;
int64_t lastPingSlot = -1; // 実時刻の30秒枠の番号。-1は「次の確認で今の枠を記録するだけ」
uint32_t lastPingMs = 0;   // NTP同期前に最後に打った時刻

void startPing() {
  pingActive = true;
  lastPingSlot = -1;
  lastPingMs = millis();
}

// pingを止める。打っている途中の結果は、pingActiveがfalseなので捨てられる
void stopPing() {
  pingActive = false;
  evPingFailed = false;
}

void onPingEnd(esp_ping_handle_t hdl, void *args) {
  uint32_t sent = 0, received = 0;
  esp_ping_get_profile(hdl, ESP_PING_PROF_REQUEST, &sent, sizeof(sent));
  esp_ping_get_profile(hdl, ESP_PING_PROF_REPLY, &received, sizeof(received));
  // 打っている途中でWiFiが切れた・ピアが落ちた(pingを止めた)なら、その結果は捨てる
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
  config.interval_ms = 200;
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

// 実時刻の毎分PING_PHASE_SEC秒・+30秒にpingを打つ。loop()が止まって枠の秒を飛ばしても、
// 枠が変わったことで拾う(枠の途中で1回だけ打つ)
void schedulePing() {
  if (!pingActive) {
    return;
  }
  time_t now = time(nullptr);
  if (epochValid(now)) {
    int64_t slot = ((int64_t)now - PING_PHASE_SEC) / PING_INTERVAL_SEC;
    if (lastPingSlot < 0) {
      lastPingSlot = slot; // ピアが上がった直後・同期した直後は、今の枠を記録するだけ
    } else if (slot != lastPingSlot) {
      lastPingSlot = slot;
      startPingSession();
    }
  } else if ((uint32_t)(millis() - lastPingMs) >= PING_INTERVAL_SEC * 1000) {
    lastPingMs = millis();
    startPingSession();
  }
}

// WiFi(再)接続後、MQTT接続を始めるまでの段階。待ちはloop()を止めず、毎回条件を確認するだけにする
enum class LinkStage { Idle, WaitPeer, WaitTime };
LinkStage linkStage = LinkStage::Idle;
uint32_t lastStageCheckMs = 0;
constexpr uint32_t STAGE_CHECK_INTERVAL_MS = 1000;

// ---------------------------------------------------------------------------
// 送信待ちキュー
// ---------------------------------------------------------------------------
struct SampleQueue {
  // 1Hzでおよそ5分ぶん。receiverは溜まり分をまとめて受けるので、ESP8266と同じ量にしておく
  static constexpr size_t CAPACITY = 300;
  struct Entry { uint32_t freqX10000; time_t ts; };
  Entry buf[CAPACITY];
  size_t head = 0, len = 0;
  // 満杯なら最古の1件を捨ててtrueを返す
  bool push(const Entry &e) {
    buf[(head + len) % CAPACITY] = e;
    if (len < CAPACITY) { len++; return false; }
    head = (head + 1) % CAPACITY;
    return true;
  }
  // 先頭からi番目(0=先頭)
  bool at(size_t i, Entry &out) const { if (i >= len) return false; out = buf[(head + i) % CAPACITY]; return true; }
  void pop() { if (len) { head = (head + 1) % CAPACITY; len--; } }
};
SampleQueue sampleQueue; // loop()のタスクだけが触る

// 送信済み・PUBACK待ちの周波数データ。キューの先頭からinflightCount件がこの状態で、inflight[i]が
// キューの先頭からi番目に対応する。PUBACKが返ってきたものだけをキューから消す(ESP8266版と同じ)。
// PUBACKのコールバックはAsyncTCPのタスクから来るので、inflight・inflightCountはinflightMuxで守る。
constexpr size_t INFLIGHT_MAX = 5;
constexpr uint32_t INFLIGHT_TIMEOUT_MS = 15000; // これを過ぎてもPUBACKが来なければ送り直す
struct InflightEntry { uint16_t packetId; bool acked; uint32_t sentMs; };
InflightEntry inflight[INFLIGHT_MAX];
size_t inflightCount = 0;
portMUX_TYPE inflightMux = portMUX_INITIALIZER_UNLOCKED;

// 呼ぶ側でinflightMuxを取っておくこと
void dropInflightHeadLocked() {
  for (size_t i = 1; i < inflightCount; i++) inflight[i - 1] = inflight[i];
  if (inflightCount) inflightCount--;
}

// inflightに登録する前に届いたPUBACKのpacketId(0は空き)。inflightMuxで守る
constexpr size_t EARLY_ACK_MAX = INFLIGHT_MAX * 2;
uint16_t earlyAcks[EARLY_ACK_MAX] = {};
size_t earlyAckNext = 0;

uint32_t lastHealthyMs = 0;

// ---------------------------------------------------------------------------
// コールバック(他のタスク)
// ---------------------------------------------------------------------------
void onMqttConnect(bool sessionPresent) {
  mqttConnecting = false;
  Serial.printf("MQTT connected. sessionPresent=%d\n", sessionPresent);
}

void onMqttDisconnect(AsyncMqttClientDisconnectReason reason) {
  mqttConnecting = false;
  Serial.printf("MQTT disconnected. reason=%u\n", (unsigned)reason);
  evMqttDisconnected = true;
}

void onMqttPublishAcked(uint16_t packetId) {
  portENTER_CRITICAL(&inflightMux);
  bool matched = false;
  for (size_t i = 0; i < inflightCount; i++) {
    if (inflight[i].packetId == packetId) {
      inflight[i].acked = true;
      matched = true;
      break;
    }
  }
  if (!matched) {
    // publish()が戻ってinflightに登録する前にPUBACKが届いた(AsyncTCPのタスクは別に動いている)。
    // 登録するときに照らし合わせられるよう覚えておく
    earlyAcks[earlyAckNext] = packetId;
    earlyAckNext = (earlyAckNext + 1) % EARLY_ACK_MAX;
  }
  portEXIT_CRITICAL(&inflightMux);
}

void onWifiGotIP(WiFiEvent_t event, WiFiEventInfo_t info) {
  evWifiGotIP = true;
}

void onWifiDisconnected(WiFiEvent_t event, WiFiEventInfo_t info) {
  evWifiDisconnected = true;
}

// ---------------------------------------------------------------------------
// loop()のタスクでの処理
// ---------------------------------------------------------------------------
void connectToMqtt() {
  if (mqttClient.connected()) {
    return;
  }
  if (!mqttConnecting) {
    mqttConnecting = true;
    mqttConnectStartMs = millis();
  }
  mqttClient.connect();
}

void handleMqttDisconnected() {
  if (WiFi.isConnected() && peerUp()) {
    mqttReconnectPending = true;
    mqttReconnectAtMs = millis() + MQTT_RECONNECT_DELAY_MS;
  } else if (WiFi.isConnected()) {
    // ピアが数分以上応答しないとpeer_is_upが偽になる(esp_wireguard v0.4.8)。待機段階に戻し、
    // ピアが上がり直したらそこから接続させる(ESP8266版のonMqttDisconnect()を参照)
    linkStage = LinkStage::WaitPeer;
    stopPing();
  }
}

void drainSampleQueue() {
  // PUBACKが返ってきた分を先頭から消す(MQTTは順に応答するので、通常は先頭から順に届く)
  portENTER_CRITICAL(&inflightMux);
  size_t acked = 0;
  while (inflightCount > 0 && inflight[0].acked) {
    dropInflightHeadLocked();
    acked++;
  }
  portEXIT_CRITICAL(&inflightMux);
  for (size_t i = 0; i < acked; i++) {
    sampleQueue.pop();
  }
  if (acked > 0) {
    lastHealthyMs = millis();
  }

  if (!mqttClient.connected()) {
    portENTER_CRITICAL(&inflightMux);
    inflightCount = 0; // 再接続後に先頭から送り直す
    portEXIT_CRITICAL(&inflightMux);
    return;
  }

  // 先頭のPUBACKが長時間来なければ、届かなかったものとして送り直す
  portENTER_CRITICAL(&inflightMux);
  if (inflightCount > 0 && (uint32_t)(millis() - inflight[0].sentMs) > INFLIGHT_TIMEOUT_MS) {
    inflightCount = 0;
  }
  size_t count = inflightCount;
  portEXIT_CRITICAL(&inflightMux);

  if (count == 0 && sampleQueue.len == 0) {
    lastHealthyMs = millis(); // つながっていて、送るものが無い
  }

  SampleQueue::Entry e;
  while (count < INFLIGHT_MAX && sampleQueue.at(count, e)) {
    // 固定小数点のまま"整数部.小数部4桁"にする(floatの表現誤差を持ち込まない)
    char freqStr[16];
    snprintf(freqStr, sizeof(freqStr), "%lu.%04lu",
             (unsigned long)(e.freqX10000 / 10000), (unsigned long)(e.freqX10000 % 10000));

    StaticJsonDocument<64> doc;
    doc["t"] = (uint32_t)e.ts;
    doc["f"] = serialized(freqStr);
    char payload[64];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    uint16_t id = mqttClient.publish(mqttTopicStr.c_str(), 1, true, payload, len);
    if (id == 0) {
      break; // 送れなかった。次のloop()で再試行
    }
    portENTER_CRITICAL(&inflightMux);
    bool ackedEarly = false;
    for (size_t i = 0; i < EARLY_ACK_MAX; i++) {
      if (earlyAcks[i] == id) {
        earlyAcks[i] = 0;
        ackedEarly = true;
        break;
      }
    }
    inflight[count] = {id, ackedEarly, millis()};
    inflightCount = ++count;
    portEXIT_CRITICAL(&inflightMux);
  }
}

} // namespace

void mqttUplinkSetup() {
  mqttClientIdStr = String("freq-esp32-") + device_id;
  mqttTopicStr = String(mqtt_topic_prefix) + device_id; // 例: power/freq/kyoto-esp32
  mqttBrokerIP.fromString(mqtt_broker_tunnel_ip);
  lastHealthyMs = millis();

  mqttClient.onConnect(onMqttConnect);
  mqttClient.onDisconnect(onMqttDisconnect);
  mqttClient.onPublish(onMqttPublishAcked);
  mqttClient.setServer(mqttBrokerIP, mqtt_broker_port);
  mqttClient.setClientId(mqttClientIdStr.c_str());
  mqttClient.setCleanSession(false);
  if (mqtt_username && mqtt_username[0]) {
    mqttClient.setCredentials(mqtt_username, mqtt_password);
  }

  WiFi.onEvent(onWifiGotIP, ARDUINO_EVENT_WIFI_STA_GOT_IP);
  WiFi.onEvent(onWifiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
}

void mqttUplinkLoop() {
  if (evWifiDisconnected) {
    evWifiDisconnected = false;
    stopPing();
  }

  if (evWifiGotIP) {
    evWifiGotIP = false;
    stopPing(); // WireGuardをつなぎ直すので、ピアが上がるまで止める
    wgReady = false;
    wgNeedConnect = true;
    wgLastAttemptMs = millis() - WG_RETRY_MS; // すぐ試す
    linkStage = LinkStage::Idle;
  }

  if (wgNeedConnect && WiFi.isConnected() && (uint32_t)(millis() - wgLastAttemptMs) >= WG_RETRY_MS) {
    wgLastAttemptMs = millis();
    esp_err_t err = runInTcpip(wgConnectInTcpip);
    if (err == ESP_OK) {
      wgNeedConnect = false;
      wgReady = true;
      linkStage = LinkStage::WaitPeer;
      lastStageCheckMs = millis() - STAGE_CHECK_INTERVAL_MS; // 次の確認をすぐ行う
    } else {
      Serial.printf("WireGuard connect failed (%s), retrying in 5 s\n", esp_err_to_name(err));
    }
  }

  if (linkStage != LinkStage::Idle && (uint32_t)(millis() - lastStageCheckMs) >= STAGE_CHECK_INTERVAL_MS) {
    lastStageCheckMs = millis();
    if (linkStage == LinkStage::WaitPeer && peerUp()) {
      runInTcpip(wgAddBrokerInTcpip);
      linkStage = LinkStage::WaitTime;
      startPing(); // トンネルが通ってからpingの死活監視を始める(最初は次の枠から)
    }
    if (linkStage == LinkStage::WaitTime && epochValid(time(nullptr))) {
      linkStage = LinkStage::Idle;
      connectToMqtt();
    }
  }

  if (evMqttDisconnected) {
    evMqttDisconnected = false;
    handleMqttDisconnected();
  }

  if (mqttReconnectPending && (int32_t)(millis() - mqttReconnectAtMs) >= 0) {
    mqttReconnectPending = false;
    connectToMqtt();
  }

  if (evPingFailed) {
    evPingFailed = false;
    Serial.println("ping failed, forcing MQTT disconnect and WireGuard handshake");
    // グレースフルなdisconnect()は死んだトンネル越しにACKを待ち続けるので、force=trueで即座に切る
    mqttClient.disconnect(true);
    runInTcpip(wgForceHandshakeInTcpip);
  }

  // MQTTの接続がCONNECTINGのまま固まっていたら(mqttConnectingの説明を参照)、切断状態に戻してつなぎ直す
  if (mqttConnecting && !mqttClient.connected() &&
      (uint32_t)(millis() - mqttConnectStartMs) >= MQTT_CONNECT_STUCK_MS) {
    Serial.println("MQTT connect stuck, resetting");
    mqttConnecting = false;
    mqttClient.disconnect(true);
    if (WiFi.isConnected() && peerUp()) {
      connectToMqtt();
    }
  }

  schedulePing();
  drainSampleQueue();
}

void mqttUplinkPush(uint32_t freqX10000, time_t ts) {
  if (sampleQueue.push({freqX10000, ts})) {
    // 満杯で最古の1件(=PUBACK待ちの先頭かもしれない)を捨てたので、対応関係を1つずらす
    portENTER_CRITICAL(&inflightMux);
    dropInflightHeadLocked();
    portEXIT_CRITICAL(&inflightMux);
  }
}

bool mqttUplinkConnected() {
  return mqttClient.connected();
}

size_t mqttUplinkQueueLength() {
  return sampleQueue.len;
}

uint32_t mqttUplinkLastHealthyMs() {
  return lastHealthyMs;
}
