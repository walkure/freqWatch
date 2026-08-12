#include "MqttUplink.h"

#include <ArduinoJson.h>
#include <AsyncMqttClient.h>
#include <ESP8266WiFi.h>
#include <Pinger.h>
#include <Ticker.h>
#include <esp_wireguard.h>

extern const char place[];

// TEMP: 検証用。wireguardif.cで定義した、遅延復号・遅延送信のポーリング関数
extern "C" void wireguardif_poll_deferred_rx(void);
extern "C" void wireguardif_poll_deferred_tx(void);

// TEMP: 検証用。WireGuardをバイパスしてLAN上のブローカーに直結し、WireGuard自体が
// GPIO ISRジッタの原因かどうかを切り分ける。検証後にこの#defineごと削除すること
#define MQTT_BYPASS_WIREGUARD
#undef MQTT_BYPASS_WIREGUARD // バイパス検証済み(ジッタ半減を確認)。次はWireGuard有効のまま送信タイミングと相関を見る
#ifdef MQTT_BYPASS_WIREGUARD
constexpr uint8_t BYPASS_BROKER_IP[4] = {192,168,0,200};
constexpr uint16_t BYPASS_BROKER_PORT = 11883;
#endif

// --- WireGuard / MQTT config (defined in config.cpp) ---
extern const char wgPrivateKey[];
extern const char wgPeerPublicKey[];
extern const char wgEndpointHost[];
const extern uint16_t wgEndpointPort;
extern const char wgLocalAddress[];
extern const char wgNetmask[];

extern const char mqttBrokerTunnelIP[];
const extern uint16_t mqttBrokerPort;
extern const char mqttUsername[];
extern const char mqttPassword[];

namespace {

// PROGMEMポインタは接続の生存期間ずっと保持されるため、setup()冒頭で安定したRAM領域にコピーする
String wgPrivateKeyStr, wgPeerPublicKeyStr, wgEndpointHostStr, wgLocalAddressStr, wgNetmaskStr;
String mqttBrokerTunnelIPStr, mqttUsernameStr, mqttPasswordStr, mqttClientIdStr, mqttTopicStr;
IPAddress mqttBrokerIP;

void loadRuntimeConfig() {
  wgPrivateKeyStr = FPSTR(wgPrivateKey);
  wgPeerPublicKeyStr = FPSTR(wgPeerPublicKey);
  wgEndpointHostStr = FPSTR(wgEndpointHost);
  wgLocalAddressStr = FPSTR(wgLocalAddress);
  wgNetmaskStr = FPSTR(wgNetmask);

  mqttBrokerTunnelIPStr = FPSTR(mqttBrokerTunnelIP);
  mqttBrokerIP.fromString(mqttBrokerTunnelIPStr);
  mqttUsernameStr = FPSTR(mqttUsername);
  mqttPasswordStr = FPSTR(mqttPassword);

  mqttClientIdStr = String(F("freq-esp8266-")) + FPSTR(place);
  mqttTopicStr = String(F("power/freq/")) + FPSTR(place);
}

wireguard_ctx_t ctx = {0};
wireguard_config_t wg_config = ESP_WIREGUARD_CONFIG_DEFAULT();
bool wgInitialized = false;

AsyncMqttClient mqttClient;
Ticker mqttReconnectTimer;

Pinger mqPinger;
Ticker pingTicker;
bool doPing = false;
bool doTimeout = false;
constexpr uint32_t PING_INTERVAL_SEC = 30; // 常時稼働機のためトンネルへの定常負荷を抑える間隔。4発中3発以上失敗で異常判定

bool doWifiReconnect = false;
bool timeSynced = false;

struct SampleQueue {
  static constexpr size_t CAPACITY = 300; // 1Hzでおよそ5分ぶん
  struct Entry { float freq; time_t ts; };
  Entry buf[CAPACITY];
  size_t head = 0, len = 0;
  void push(const Entry &e) {
    buf[(head + len) % CAPACITY] = e;
    if (len < CAPACITY) len++; else head = (head + 1) % CAPACITY;
  }
  bool front(Entry &out) const { if (!len) return false; out = buf[head]; return true; }
  void pop() { if (len) { head = (head + 1) % CAPACITY; len--; } }
};
SampleQueue sampleQueue;

void connectToWireguard() {
  wg_config.private_key = wgPrivateKeyStr.c_str();
  wg_config.public_key = wgPeerPublicKeyStr.c_str();
  wg_config.endpoint = wgEndpointHostStr.c_str();
  wg_config.port = wgEndpointPort;
  wg_config.address = wgLocalAddressStr.c_str();
  wg_config.netmask = wgNetmaskStr.c_str();

  esp_wireguard_init(&wg_config, &ctx);
  esp_wireguard_connect(&ctx);
}

void connectToMqtt() {
  mqttClient.connect();
}

void onMqttConnect(bool sessionPresent) {
  Serial.print(F("MQTT connected. sessionPresent="));
  Serial.println(sessionPresent);
}

void onMqttDisconnect(AsyncMqttClientDisconnectReason reason) {
  Serial.print(F("MQTT disconnected. reason="));
  Serial.println((uint8_t)reason);
#ifdef MQTT_BYPASS_WIREGUARD
  if (WiFi.isConnected()) {
#else
  if (WiFi.isConnected() && esp_wireguard_peer_is_up(&ctx) == ESP_OK) {
#endif
    mqttReconnectTimer.once(2, connectToMqtt);
  }
}

void drainSampleQueue() {
  SampleQueue::Entry e;
  while (sampleQueue.front(e)) {
    StaticJsonDocument<64> doc;
    doc["t"] = (uint32_t)e.ts;
    doc["f"] = e.freq;
    char payload[64];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    auto id = mqttClient.publish(mqttTopicStr.c_str(), 1, true, payload, len);
    if (id == 0) break; // 未接続。残りは次のloop()で再試行
    sampleQueue.pop();
  }
}

} // namespace

void mqttUplinkSetup() {
  loadRuntimeConfig();

  mqttClient.onConnect(onMqttConnect);
  mqttClient.onDisconnect(onMqttDisconnect);
#ifdef MQTT_BYPASS_WIREGUARD
  mqttClient.setServer(IPAddress(BYPASS_BROKER_IP[0],BYPASS_BROKER_IP[1],BYPASS_BROKER_IP[2],BYPASS_BROKER_IP[3]), BYPASS_BROKER_PORT);
#else
  mqttClient.setServer(mqttBrokerIP, mqttBrokerPort);
#endif
  mqttClient.setClientId(mqttClientIdStr.c_str());
  mqttClient.setCleanSession(false);
  if (mqttUsernameStr.length() > 0) {
    mqttClient.setCredentials(mqttUsernameStr.c_str(), mqttPasswordStr.c_str());
  }

  mqPinger.OnEnd([](const PingerResponse &r){
    if (r.TotalSentRequests - r.TotalReceivedResponses > 2) {
      doTimeout = true;
    }
    return true;
  });
}

void mqttUplinkOnWifiGotIP() {
#ifndef MQTT_BYPASS_WIREGUARD
  pingTicker.attach(PING_INTERVAL_SEC, [](){ doPing = true; });
#endif
  doWifiReconnect = true;
}

void mqttUplinkOnWifiDisconnected() {
  pingTicker.detach();
}

void mqttUplinkLoop() {
  if (doWifiReconnect) {
    doWifiReconnect = false;
#ifdef MQTT_BYPASS_WIREGUARD
    if (!timeSynced) { while (time(NULL) < 100) { delay(1000); } timeSynced = true; }
    connectToMqtt();
    return;
#else
    if (!wgInitialized) {
      connectToWireguard();
      wgInitialized = true;
    } else {
      esp_wireguard_disconnect(&ctx);
      if (esp_wireguard_connect(&ctx) != ESP_OK) return; // 次のgot-IP/disconnectサイクルで再試行される
    }
    while (esp_wireguard_peer_is_up(&ctx) != ESP_OK) { delay(1000); } // ここはloop()内なので安全(WiFiEventHandlerではない)
    esp_wireguard_add_allowed_ip(&ctx, mqttBrokerTunnelIPStr.c_str(), wgNetmaskStr.c_str());
    if (!timeSynced) { while (time(NULL) < 100) { delay(1000); } timeSynced = true; }
    connectToMqtt();
    return;
#endif
  }

#ifndef MQTT_BYPASS_WIREGUARD
  if (doTimeout) {
    doTimeout = false;
    // グレースフルなdisconnect()は死んだトンネル越しにACKを待ち続け、_stateがDISCONNECTEDに戻らないまま
    // 以降の再接続が永久にブロックされるため、force=trueで即座に状態をリセットする
    mqttClient.disconnect(true);
    esp_wireguard_force_handshake(&ctx);
  }

  if (doPing) {
    doPing = false;
    mqPinger.Ping(mqttBrokerIP, 4, 200);   // タイムアウト(ms)の引数を忘れずに(Pinger::Pingにデフォルト値はない)
  }

  wireguardif_poll_deferred_rx(); // TEMP: 検証用。遅延させた受信復号をここで実行する
#endif

  drainSampleQueue();

#ifndef MQTT_BYPASS_WIREGUARD
  wireguardif_poll_deferred_tx(); // TEMP: 検証用。遅延させた実送信をここで実行する
#endif
}

void mqttUplinkPush(float freq, time_t ts) {
  sampleQueue.push({freq, ts});
}
