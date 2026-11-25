#include "MqttUplink.h"

#include <ArduinoJson.h>
#include <AsyncMqttClient.h>
#include <ESP8266WiFi.h>
#include <Pinger.h>
#include <Ticker.h>
#include <esp_wireguard.h>

extern const char place[];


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
String mqttBrokerTunnelIPStr, mqttUsernameStr, mqttPasswordStr, mqttClientIdStr, mqttTopicStr, mqttErrorTopicStr, mqttStatusTopicStr;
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
  mqttErrorTopicStr = mqttTopicStr + F("/error"); // 例: power/freq/<place>/error
  mqttStatusTopicStr = mqttTopicStr + F("/status"); // 例: power/freq/<place>/status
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

// WiFi(再)接続後、MQTT接続を始めるまでの段階。以前はmqttUplinkLoop()の中でWireGuardの相手が
// つながるまで・NTPで時刻が合うまでdelay(1000)で待ち続けていたが、その間loop()全体が止まり
// (実機で約20秒、相手が戻らなければ無期限)、CH32V003からのUART受信が溢れ(uOvf/lerr)、周波数の
// 観測も止まっていた。待ちは段階として持ち、毎回のloop()では条件を確認するだけにする。
enum class LinkStage { Idle, WaitPeer, WaitTime };
LinkStage linkStage = LinkStage::Idle;
uint32_t lastStageCheckMs = 0;
constexpr uint32_t STAGE_CHECK_INTERVAL_MS = 1000;

struct SampleQueue {
  static constexpr size_t CAPACITY = 300; // 1Hzでおよそ5分ぶん
  // freqX10000は固定小数点(周波数×10000の整数)。float変換による表現誤差を持ち込まないため、
  // CH32V003から来た値をそのまま(FreqLink.hのfreqLinkReadFixedPoint())保持する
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
  // 末尾(最新)の1件を消す
  void popBack() { if (len) { len--; } }
  Entry &ref(size_t i) { return buf[(head + i) % CAPACITY]; }
};
SampleQueue sampleQueue;

// 送信済み・PUBACK待ちの周波数データ。キューの先頭からinflightCount件がこの状態で、
// inflight[i]がキューの先頭からi番目に対応する。PUBACKが返ってきたものだけをキューから消す。
//
// 【2026-11修正】以前はpublish()が受け付けた時点でキューから消していた。そのため、
//   (1) WiFiが切れてからMQTTの切断を検知するまでの約30秒間にpublishした分は、届かないまま消えて
//       欠落した(実機で40秒分欠落)
//   (2) 通信断からの復帰直後に溜まった分(最大300件)を一気にpublishすると、AsyncMqttClientが
//       全件をPUBACK待ちとしてRAMに抱え、空きヒープが約4.8KBまで減った(以前の一括送信中の
//       ハードウェアWDTリセットもこれが原因と考えられる)
// PUBACK待ちを最大INFLIGHT_MAX件に絞り、届いたことを確認してから消すことで両方を防ぐ。
// MQTTが切れたら、PUBACK待ちの分は再接続後に送り直す(QoS1なので購読側に同じtが2回届くことはある)。
constexpr size_t   INFLIGHT_MAX = 5;
constexpr uint32_t INFLIGHT_TIMEOUT_MS = 15000; // これを過ぎてもPUBACKが来なければ送り直す
struct InflightEntry { uint16_t packetId; bool acked; uint32_t sentMs; };
InflightEntry inflight[INFLIGHT_MAX];
size_t inflightCount = 0;

void dropInflightHead() {
  for (size_t i = 1; i < inflightCount; i++) inflight[i - 1] = inflight[i];
  if (inflightCount) inflightCount--;
}

// AsyncMqttClientのPUBACK受信コールバック(非同期のTCP処理から呼ばれる)。印を付けるだけにする
void onMqttPublishAcked(uint16_t packetId) {
  for (size_t i = 0; i < inflightCount; i++) {
    if (inflight[i].packetId == packetId) {
      inflight[i].acked = true;
      return;
    }
  }
}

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
  if (WiFi.isConnected() && esp_wireguard_peer_is_up(&ctx) == ESP_OK) {
    mqttReconnectTimer.once(2, connectToMqtt);
  }
  else if (WiFi.isConnected()) {
    // 【2026-11 esp_wireguard v0.4.8追従】v0.4.8(上流#19)で古い鍵も期限切れで破棄されるようになり、
    // 相手が数分以上応答しないとpeer_is_upが偽になる。v0.4.2では古い鍵が消えないバグのおかげで
    // peer_is_upが真のままだったため、上のifで再接続が予約され続けていた。偽になったまま放置すると、
    // ping失敗時のmqttClient.disconnect(true)は切断済みなら何もしない(=このコールバックも来ない)ので、
    // WiFiが切れ直すまでMQTTが永久に止まる。loop()側の待機段階に戻し、ピアがupに戻ったら
    // (鍵が無効な間はライブラリが5秒おきにハンドシェイクを試みる)そこから接続させる。
    linkStage = LinkStage::WaitPeer;
  }
}

void drainSampleQueue() {
  // PUBACKが返ってきた分を先頭から消す(MQTTは順に応答するので、通常は先頭から順に届く)
  while (inflightCount > 0 && inflight[0].acked) {
    dropInflightHead();
    sampleQueue.pop();
  }

  if (!mqttClient.connected()) {
    inflightCount = 0; // 再接続後に先頭から送り直す
    return;
  }

  // 先頭のPUBACKが長時間来なければ、届かなかったものとして送り直す
  if (inflightCount > 0 && (uint32_t)(millis() - inflight[0].sentMs) > INFLIGHT_TIMEOUT_MS) {
    inflightCount = 0;
  }

  SampleQueue::Entry e;
  while (inflightCount < INFLIGHT_MAX && sampleQueue.at(inflightCount, e)) {
    if (!epochValid(e.ts)) {
      break; // 時刻未確定の仮タイムスタンプ(mqttUplinkResolveProvisional()参照)は確定するまで送らない
    }
    // e.freqX10000(固定小数点)を"整数部.小数部4桁"の文字列へ直接変換する。floatを経由しないので
    // 2進浮動小数点の表現誤差が入らず、CH32V003が送ってきた値のまま(本来の精度の4桁ちょうど)が
    // JSONに出力される
    char freqStr[16];
    snprintf(freqStr, sizeof(freqStr), "%lu.%04lu",
             (unsigned long)(e.freqX10000 / 10000), (unsigned long)(e.freqX10000 % 10000));

    StaticJsonDocument<64> doc;
    doc["t"] = (uint32_t)e.ts;
    doc["f"] = serialized(freqStr);
    char payload[64];
    size_t len = serializeJson(doc, payload, sizeof(payload));
    auto id = mqttClient.publish(mqttTopicStr.c_str(), 1, true, payload, len);
    if (id == 0) break; // 送れなかった。次のloop()で再試行
    inflight[inflightCount++] = {id, false, millis()};
  }
}

} // namespace

void mqttUplinkSetup() {
  loadRuntimeConfig();

  mqttClient.onConnect(onMqttConnect);
  mqttClient.onDisconnect(onMqttDisconnect);
  mqttClient.onPublish(onMqttPublishAcked);
  mqttClient.setServer(mqttBrokerIP, mqttBrokerPort);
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
  pingTicker.attach(PING_INTERVAL_SEC, [](){ doPing = true; });
  doWifiReconnect = true;
}

void mqttUplinkOnWifiDisconnected() {
  pingTicker.detach();
}

void mqttUplinkLoop() {
  if (doWifiReconnect) {
    doWifiReconnect = false;
    // WireGuardの接続処理自体はここ(loop()内)で行う。WiFiEventHandlerの中で行うとSoft WDTで
    // 落ちる(CLAUDE.md参照)ため、ハンドラはフラグを立てるだけにしている。
    if (!wgInitialized) {
      connectToWireguard();
      wgInitialized = true;
    } else {
      esp_wireguard_disconnect(&ctx);
      if (esp_wireguard_connect(&ctx) != ESP_OK) {
        linkStage = LinkStage::Idle;
        return; // 次のgot-IP/disconnectサイクルで再試行される
      }
    }
    linkStage = LinkStage::WaitPeer;
    lastStageCheckMs = millis() - STAGE_CHECK_INTERVAL_MS; // 次の確認をすぐ行う
  }

  if (linkStage != LinkStage::Idle && (uint32_t)(millis() - lastStageCheckMs) >= STAGE_CHECK_INTERVAL_MS) {
    lastStageCheckMs = millis();
    if (linkStage == LinkStage::WaitPeer && esp_wireguard_peer_is_up(&ctx) == ESP_OK) {
      esp_wireguard_add_allowed_ip(&ctx, mqttBrokerTunnelIPStr.c_str(), wgNetmaskStr.c_str());
      linkStage = LinkStage::WaitTime;
    }
    if (linkStage == LinkStage::WaitTime && (timeSynced || epochValid(time(NULL)))) {
      timeSynced = true;
      linkStage = LinkStage::Idle;
      connectToMqtt();
    }
  }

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


  drainSampleQueue();
}

bool mqttUplinkConnected() {
  return mqttClient.connected();
}

size_t mqttUplinkQueueLength() {
  return sampleQueue.len;
}

void mqttUplinkPush(uint32_t freqX10000, time_t ts) {
  if (sampleQueue.push({freqX10000, ts})) {
    // 満杯で最古の1件(=PUBACK待ちの先頭かもしれない)を捨てたので、対応関係を1つずらす
    dropInflightHead();
  }
}

void mqttUplinkResolveProvisional(int64_t offsetUs, time_t now) {
  // 仮タイムスタンプの観測は、NTP同期前の時計(起動からの経過秒、ESP8266コアではmicros64()/1e6)の
  // 秒が変わった直後に行っている。同期後の時計とのずれoffsetUs(=同期後の時刻[us]-micros64())を
  // 足せば、その観測(=仮の秒の変わり目b)の実時刻になる。
  // 実時刻の秒へは切り捨てでなく四捨五入で寄せる(provisionalToRealSec())。同期後のtは「実時刻の秒
  // (N-1, N]に届いたフレーム → t=N」なので、仮の観測が集めた(b-1, b]の大半が入る秒はround(b)になる。
  // 【2026-11修正】以前は切り捨てで、bの端数が大きい(例: .87)と仮の観測が全部1秒早いtになり、
  // 同期直後の秒が空いて毎回起動直後にtが1秒欠けていた(フレーム自体は欠けていない)。
  // 仮タイムスタンプの件は時刻確定前の分なので、常にキューの末尾側にまとまっている。
  size_t converted = 0;
  for (size_t i = 0; i < sampleQueue.len; i++) {
    SampleQueue::Entry &e = sampleQueue.ref(i);
    if (epochValid(e.ts)) {
      continue;
    }
    e.ts = provisionalToRealSec(e.ts, offsetUs);
    converted++;
  }
  // 観測は同期より前なのでb<同期時刻<now+1、四捨五入してもnow+1を超えることは本来無いが、念のため
  // それより先のものは捨てる。now/now+1になったもの(同期前最後の観測と同期後最初のload()が同じ秒に
  // 入った)は残し、main.cppのpushNewFrames()側でその秒まで使用済みとして扱う
  size_t dropped = 0;
  SampleQueue::Entry last;
  while (sampleQueue.len > inflightCount && sampleQueue.at(sampleQueue.len - 1, last) && last.ts > now + 1) {
    sampleQueue.popBack();
    dropped++;
  }
  Serial.print(F("time synced: provisional samples converted="));
  Serial.print(converted);
  Serial.print(F(" dropped="));
  Serial.print(dropped);
  Serial.print(F(" offsetUs="));
  Serial.println((long long)offsetUs);
}

void mqttUplinkPushError(const char *errorType, uint32_t detail) {
  // 周波数データ(mqttUplinkPush())とは異なり、再接続後の再送のためにキューへ積まない。
  // CH32V003側はエラー状態が続く限り1秒おきに同じ内容を送り続けるので、未接続時に
  // 1回取りこぼしても次の周期で再度publishを試みることになり、実害は無い
  StaticJsonDocument<96> doc;
  doc["t"] = (uint32_t)time(nullptr);
  doc["type"] = errorType;
  doc["detail"] = detail;
  char payload[96];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  mqttClient.publish(mqttErrorTopicStr.c_str(), 1, false, payload, len);
}

void mqttUplinkPushNoSignalError(bool hasDiag, uint32_t sc, uint32_t th, uint32_t oc, uint32_t lco, uint32_t hp) {
  // キューに積まない理由はmqttUplinkPushError()と同じ
  StaticJsonDocument<256> doc;
  doc["t"] = (uint32_t)time(nullptr);
  doc["type"] = "no_zerocross_signal";
  doc["detail"] = 0;
  if (hasDiag) {
    doc["sc"] = sc;
    doc["th"] = th;
    doc["oc"] = oc;
    doc["lco"] = lco;
    doc["hp"] = hp;
  }
  char payload[192];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  mqttClient.publish(mqttErrorTopicStr.c_str(), 1, false, payload, len);
}

bool mqttUplinkPushCh32vBoot(time_t seenAt, uint32_t clockHz, uint32_t icf, uint32_t targetSamples, const char *rst) {
  StaticJsonDocument<256> doc;
  doc["t"] = (uint32_t)seenAt;
  doc["type"] = "ch32v_boot";
  doc["detail"] = clockHz;
  doc["icf"] = icf;
  doc["target"] = targetSamples;
  if (rst && rst[0] != '\0') {
    doc["rst"] = rst;
  }
  char payload[160];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  return mqttClient.publish(mqttErrorTopicStr.c_str(), 1, false, payload, len) != 0;
}

void mqttUplinkPushStatus(const MqttUplinkStatus &st) {
  StaticJsonDocument<512> doc;
  doc["t"] = (uint32_t)time(nullptr);
  doc["up"] = st.uptimeSec;
  doc["frames"] = st.frames;
  doc["lerr"] = st.lineErrors;
  doc["uovf"] = st.uartOverruns;
  doc["uerr"] = st.uartRxErrors;
  doc["rej"] = st.rejectedTotal;
  doc["tcxo"] = st.tcxoErrors;
  doc["nosig"] = st.noSignalErrors;
  doc["boot"] = st.ch32vBoots;
  doc["clk"] = st.bootClk;
  doc["icf"] = st.bootIcf;
  doc["target"] = st.bootTarget;
  doc["rst"] = st.bootRst ? st.bootRst : "";
  doc["pvd"] = st.pvdLow;
  char payload[384];
  size_t len = serializeJson(doc, payload, sizeof(payload));
  mqttClient.publish(mqttStatusTopicStr.c_str(), 1, true, payload, len);
}
