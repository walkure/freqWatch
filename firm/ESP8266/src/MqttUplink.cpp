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
extern const char wgPresharedKey[]; // 空文字列なら事前共有鍵を使わない
extern const char wgPeerPublicKey[];
extern const char wgEndpointHost[];
const extern uint16_t wgEndpointPort;
extern const char wgLocalAddress[];
extern const char wgNetmask[];

extern const char mqttBrokerTunnelIP[];
const extern uint16_t mqttBrokerPort;
extern const char mqttUsername[];
extern const char mqttPassword[];
extern const char mqttTopicPrefix[]; // 本番は"power/freq/"

namespace {

// PROGMEMポインタは接続の生存期間ずっと保持されるため、setup()冒頭で安定したRAM領域にコピーする
String wgPrivateKeyStr, wgPresharedKeyStr, wgPeerPublicKeyStr, wgEndpointHostStr, wgLocalAddressStr, wgNetmaskStr;
String mqttBrokerTunnelIPStr, mqttUsernameStr, mqttPasswordStr, mqttClientIdStr, mqttTopicStr, mqttErrorTopicStr, mqttStatusTopicStr;
IPAddress mqttBrokerIP;

void loadRuntimeConfig() {
  wgPrivateKeyStr = FPSTR(wgPrivateKey);
  wgPresharedKeyStr = FPSTR(wgPresharedKey);
  wgPeerPublicKeyStr = FPSTR(wgPeerPublicKey);
  wgEndpointHostStr = FPSTR(wgEndpointHost);
  wgLocalAddressStr = FPSTR(wgLocalAddress);
  wgNetmaskStr = FPSTR(wgNetmask);

  mqttBrokerTunnelIPStr = FPSTR(mqttBrokerTunnelIP);
  mqttBrokerIP.fromString(mqttBrokerTunnelIPStr);
  mqttUsernameStr = FPSTR(mqttUsername);
  mqttPasswordStr = FPSTR(mqttPassword);

  mqttClientIdStr = String(F("freq-esp8266-")) + FPSTR(place);
  mqttTopicStr = String(FPSTR(mqttTopicPrefix)) + FPSTR(place); // 例: power/freq/<place>
  mqttErrorTopicStr = mqttTopicStr + F("/error"); // 例: power/freq/<place>/error
  mqttStatusTopicStr = mqttTopicStr + F("/status"); // 例: power/freq/<place>/status
}

wireguard_ctx_t ctx = {0};
wireguard_config_t wg_config = ESP_WIREGUARD_CONFIG_DEFAULT();
bool wgInitialized = false;  // esp_wireguard_init()が済んだ
bool wgReady = false;        // esp_wireguard_connect()が成功し、まだつなぎ直していない
bool wgNeedConnect = false;  // WireGuardを(つなぎ直しも含めて)つなぐ必要がある
uint32_t wgLastAttemptMs = 0;
constexpr uint32_t WG_RETRY_MS = 5000;

AsyncMqttClient mqttClient;
Ticker mqttReconnectTimer;

// MQTTの接続を始めてから、接続・切断のどちらのコールバックもまだ来ていない間true。
// 【2026-12】AsyncMqttClient::connect()は状態をCONNECTINGにしてからTCPの接続を始めるが、
// tcp_new()のメモリ不足や経路が無いことでその場で失敗すると、どちらのコールバックも来ずに
// CONNECTINGのまま残り、以後のconnect()は何もしなくなる。トンネルが正常ならpingも成功するので、
// 再起動までMQTTが止まる。MQTT_CONNECT_STUCK_MSを過ぎても決着しなければ、強制的に切断状態へ
// 戻してつなぎ直す(mqttUplinkLoop())。ふつうの接続失敗(相手が応答しない)はTCPの再送が尽きて
// 切断のコールバックが来るので、それより十分長くしてある。
bool mqttConnecting = false;
uint32_t mqttConnectStartMs = 0;
constexpr uint32_t MQTT_CONNECT_STUCK_MS = 120000;

Pinger mqPinger;
bool doPing = false;
constexpr uint32_t PING_INTERVAL_SEC = 30; // 常時稼働機のためトンネルへの定常負荷を抑える間隔。4発中3発以上失敗で失敗
// 1回失敗したらPING_RETRY_MS後に打ち直し、それも失敗したときだけMQTTを切ってハンドシェイクをやり直す。
// 1回で切っていた頃は、無線・APが1秒ほど詰まるだけで切れていた(DEVLOG.md 15節)。
// 1回目の4発が終わってから5秒後なので、打ち直しは:13/:43ごろ。status(:23)・NTP(:47〜:58)と重ならない。
constexpr uint32_t PING_RETRY_MS = 5000;
bool pingEnded = false;         // OnEndが来た(結果はpingEndedFailed)。処理はloop()で行う
bool pingEndedFailed = false;
bool pingIsRetry = false;       // 最後に打ったのが再試行か
bool pingRetryPending = false;  // 再試行を待っている
uint32_t pingRetryAtMs = 0;     // 1回目の失敗を処理した時刻
uint32_t pingRetries = 0;       // status pgr: 1回目が失敗して打ち直した回数
uint32_t pingDrops = 0;         // status pgx: 再試行も失敗してMQTTを切った回数

// MQTTの切断を、誰が切ったかで分けて数える(status mqo/mqw/mqf/mqr、DEVLOG.md 15.8節)。
// AsyncMqttClientが渡す理由は、ネットワーク由来ならどれもTCP_DISCONNECTED(0)で区別できない
// (受信タイムアウト・PINGRESP切れ・ブローカー側から閉じた・こちらのdisconnect(true)がすべて0)。
// こちらで切るときは直前に印を付け、切断のコールバック(close(true)の中から同期で呼ばれる)で見る。
bool mqttEstablished = false;       // CONNACKを受けてから切れるまで真
bool mqttDropByPing = false;        // pingの見張りが今切ろうとしている(切断のコールバックで見る)
bool wifiLostSinceMqttConnect = false; // MQTTがつながってから、WiFiが切れた・WireGuardをつなぎ直した
uint32_t mqttDropOther = 0;   // status mqo: つながっていたMQTTが、こちらが切ったのでもWiFiでもなく切れた回数
                              //   (受信タイムアウト・PINGRESP切れ・ブローカー側から閉じた。pingの見張りの分はpgx)
uint32_t mqttDropWifi = 0;    // status mqw: つながっていたMQTTが、WiFiの切断・WireGuardのつなぎ直しの後に切れた回数
uint32_t mqttConnectFails = 0; // status mqf: 接続を始めたがCONNACKまで行かずに終わった回数(固まったのを切った分も)
uint32_t mqttRefused = 0;     // status mqr: ライブラリの理由が0以外だった回数(ブローカーが断った・メモリ不足など)

uint32_t heapMin = UINT32_MAX; // status hmin: 起動してからの空きヒープの最小値(mqttUplinkLoop()ごとに見る)

// pingは実時刻の毎分7秒・37秒に打つ。statusのpublish(main.cppのload()、毎分23秒)と14〜16秒ずらし、
// 電流を引く通信が同じ秒に重ならないようにする。以前は30秒のTickerでWiFi接続時刻が起点だったため、
// 起動ごとに秒が変わり、statusと重なることがあった(DEVLOG.md 10.1・10.3節)。
// NTP同期前は実時刻が無いので、millis()で30秒ごとに打つ。
// 秒は0・30秒や5秒刻みを避けて素数にする(人が決める定期処理はそこに集まりがちで、記録の偏りと見分けにくい)
constexpr uint32_t PING_PHASE_SEC = 7;
// pingはWireGuardのピアが上がってから打つ(トンネルが無い間に打っても失敗するだけで、要らない
// MQTT切断と再ハンドシェイクを起こす)。WiFiが切れたとき・WireGuardをつなぎ直すとき・ピアが落ちて
// WaitPeerに戻ったときに止め、ピアが上がったら再開する。
bool pingActive = false;
int64_t lastPingSlot = -1;      // 実時刻の30秒枠の番号。-1は「次の確認で今の枠を記録するだけ」
uint32_t lastPingMs = 0;        // ピアが上がった時刻・NTP同期前に最後に打った時刻

static void startPing() {
  pingActive = true;
  lastPingSlot = -1;
  lastPingMs = millis();
}

// pingを止める。未処理のping・失敗の判定も捨てる(止める前の状態についての判定なので)
static void stopPing() {
  pingActive = false;
  doPing = false;
  pingEnded = false;
  pingIsRetry = false;
  pingRetryPending = false;
}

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
  // 1Hzで20分ぶん(1件8バイト、9.6KB)。【2026-12-29】300件(5分)から伸ばした。朝に無線・APが詰まって
  // MQTTが数分続けて切れることがあり(DEVLOG.md 15.9節)、5分を超えると欠ける。空きヒープは本番で約25KB
  // あったので、増やす4.8KBを引いても約20KB残る(ESPr Developerで一晩問題なかった水準)。それ以上伸ばす
  // なら、statusのhminで本番の空きの最小値を見てから決める
  static constexpr size_t CAPACITY = 1200;
  // freqX10000は固定小数点(周波数×10000の整数)。float変換による表現誤差を持ち込まないため、
  // CH32V003から来た値をそのまま(FreqLink.hのfreqLinkReadFixedPoint())保持する。
  // tsはtime_t(64ビット)だと詰め物込みで1件16バイトになるので、32ビットで持つ(2106年まで足りる。
  // NTP同期前の仮タイムスタンプ=起動からの秒もそのまま入る)
  struct Entry { uint32_t freqX10000; uint32_t ts; };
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

// WireGuardを(つなぎ直しも含めて)つなぐ。成功したらtrue。
// 【2026-12】以前は失敗するとWiFiが切れてつながり直すまで再試行せず、最初の接続は戻り値も見て
// いなかった。失敗したらloop()から5秒おきに再試行する(WG_RETRY_MS)。失敗してnetifが無い
// (ctx.netif == NULL)ままesp_wireguard_disconnect()・peer_is_up()を呼ぶとNULL参照で落ちるので、
// netifがあるときだけdisconnectし、ピアの確認はpeerUp()を通す。
bool tryConnectWireguard() {
  if (!wgInitialized) {
    wg_config.private_key = wgPrivateKeyStr.c_str();
    wg_config.preshared_key = wgPresharedKeyStr.length() > 0 ? wgPresharedKeyStr.c_str() : nullptr;
    wg_config.public_key = wgPeerPublicKeyStr.c_str();
    wg_config.endpoint = wgEndpointHostStr.c_str();
    wg_config.port = wgEndpointPort;
    wg_config.address = wgLocalAddressStr.c_str();
    wg_config.netmask = wgNetmaskStr.c_str();
    if (esp_wireguard_init(&wg_config, &ctx) != ESP_OK) {
      return false;
    }
    wgInitialized = true;
  }
  if (ctx.netif != NULL) {
    esp_wireguard_disconnect(&ctx);
  }
  return esp_wireguard_connect(&ctx) == ESP_OK;
}

// WireGuardがつながっていて、ピアとの鍵が有効か
bool peerUp() {
  return wgReady && ctx.netif != NULL && esp_wireguard_peer_is_up(&ctx) == ESP_OK;
}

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

void onMqttConnect(bool sessionPresent) {
  mqttConnecting = false;
  mqttEstablished = true;
  wifiLostSinceMqttConnect = false;
  Serial.print(F("MQTT connected. sessionPresent="));
  Serial.println(sessionPresent);
}

void onMqttDisconnect(AsyncMqttClientDisconnectReason reason) {
  mqttConnecting = false;
  if ((uint8_t)reason != 0) {
    mqttRefused++;
  }
  if (!mqttEstablished) {
    mqttConnectFails++;
  } else if (mqttDropByPing) {
    // pgxで数えている
  } else if (wifiLostSinceMqttConnect || !WiFi.isConnected()) {
    mqttDropWifi++;
  } else {
    mqttDropOther++;
  }
  mqttEstablished = false;
  Serial.print(F("MQTT disconnected. reason="));
  Serial.println((uint8_t)reason);
  if (WiFi.isConnected() && peerUp()) {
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
    stopPing(); // ピアが上がり直したらloop()側で再開する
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
    // 打っている途中でWiFiが切れた・ピアが落ちた(pingを止めた)なら、その結果は捨てる。古い結果で
    // つなぎ直した後のMQTTを切ったり、再ハンドシェイクを起こしたりしないため
    if (pingActive) {
      pingEndedFailed = r.TotalSentRequests - r.TotalReceivedResponses > 2;
      pingEnded = true;
    }
    return true;
  });
}

void mqttUplinkOnWifiGotIP() {
  stopPing(); // WireGuardをつなぎ直すので、ピアが上がるまで止める
  doWifiReconnect = true;
  wifiLostSinceMqttConnect = true;
}

void mqttUplinkOnWifiDisconnected() {
  stopPing();
  wifiLostSinceMqttConnect = true;
}

// 実時刻の毎分PING_PHASE_SEC秒・+30秒にdoPingを立てる。loop()が止まって枠の秒を飛ばしても、
// 枠が変わったことで拾う(枠の途中で1回だけ打つ)。
static void schedulePing() {
  if (!pingActive) {
    return;
  }
  time_t now = time(NULL);
  if (epochValid(now)) {
    int64_t slot = ((int64_t)now - PING_PHASE_SEC) / PING_INTERVAL_SEC;
    if (lastPingSlot < 0) {
      lastPingSlot = slot; // ピアが上がった直後・同期した直後は、今の枠を記録するだけ
    } else if (slot != lastPingSlot) {
      lastPingSlot = slot;
      doPing = true;
    }
  } else if ((uint32_t)(millis() - lastPingMs) >= PING_INTERVAL_SEC * 1000) {
    lastPingMs = millis();
    doPing = true;
  }
}

void mqttUplinkLoop() {
  // 空きヒープの最小値。ESP.getFreeHeap()はumm_mallocの数え値を読むだけで軽い。loop()の合間(非同期の
  // TCP処理の中)だけの落ち込みは拾えないが、溜めた分の送信・つなぎ直しの後の状態は見える
  uint32_t heapNow = ESP.getFreeHeap();
  if (heapNow < heapMin) {
    heapMin = heapNow;
  }

  if (doWifiReconnect) {
    doWifiReconnect = false;
    // WireGuardの接続処理自体はここ(loop()内)で行う。WiFiEventHandlerの中で行うとSoft WDTで
    // 落ちる(CLAUDE.md参照)ため、ハンドラはフラグを立てるだけにしている。
    wgReady = false; // つなぎ直す間はピアの確認をしない(peerUp()が偽)
    wgNeedConnect = true;
    wgLastAttemptMs = millis() - WG_RETRY_MS; // すぐ試す
    linkStage = LinkStage::Idle;
  }

  if (wgNeedConnect && WiFi.isConnected() && (uint32_t)(millis() - wgLastAttemptMs) >= WG_RETRY_MS) {
    wgLastAttemptMs = millis();
    if (tryConnectWireguard()) {
      wgNeedConnect = false;
      wgReady = true;
      linkStage = LinkStage::WaitPeer;
      lastStageCheckMs = millis() - STAGE_CHECK_INTERVAL_MS; // 次の確認をすぐ行う
    } else {
      Serial.println(F("WireGuard connect failed, retrying in 5 s"));
    }
  }

  if (linkStage != LinkStage::Idle && (uint32_t)(millis() - lastStageCheckMs) >= STAGE_CHECK_INTERVAL_MS) {
    lastStageCheckMs = millis();
    if (linkStage == LinkStage::WaitPeer && peerUp()) {
      esp_wireguard_add_allowed_ip(&ctx, mqttBrokerTunnelIPStr.c_str(), wgNetmaskStr.c_str());
      linkStage = LinkStage::WaitTime;
      startPing(); // トンネルが通ってからpingの死活監視を始める(最初は次の枠から)
    }
    if (linkStage == LinkStage::WaitTime && (timeSynced || epochValid(time(NULL)))) {
      timeSynced = true;
      linkStage = LinkStage::Idle;
      connectToMqtt();
    }
  }

  if (pingEnded) {
    pingEnded = false;
    if (!pingEndedFailed) {
      if (pingIsRetry) {
        Serial.println(F("ping retry ok"));
      }
    } else if (!pingIsRetry) {
      pingRetries++;
      pingRetryPending = true;
      pingRetryAtMs = millis();
      Serial.println(F("ping failed, retrying in 5 s"));
    } else {
      pingDrops++;
      Serial.println(F("ping failed twice, reconnecting MQTT and WireGuard"));
      // グレースフルなdisconnect()は死んだトンネル越しにACKを待ち続け、_stateがDISCONNECTEDに戻らないまま
      // 以降の再接続が永久にブロックされるため、force=trueで即座に状態をリセットする
      mqttDropByPing = true;
      mqttClient.disconnect(true);
      mqttDropByPing = false;
      esp_wireguard_force_handshake(&ctx);
    }
  }

  // MQTTの接続がCONNECTINGのまま固まっていたら(mqttConnectingの説明を参照)、強制的に切断状態に
  // 戻してつなぎ直す。disconnect(true)はCONNECTINGなら状態をDISCONNECTEDにし、TCPが残っていれば
  // 閉じる(そのときは切断のコールバックも来る)。
  if (mqttConnecting && !mqttClient.connected() &&
      (uint32_t)(millis() - mqttConnectStartMs) >= MQTT_CONNECT_STUCK_MS) {
    Serial.println(F("MQTT connect stuck, resetting"));
    mqttConnecting = false;
    mqttClient.disconnect(true);
    if (WiFi.isConnected() && peerUp()) {
      connectToMqtt();
    }
  }

  schedulePing();
  if (pingRetryPending) {
    doPing = false; // 再試行を待つ間の定期の枠は再試行で兼ねる(5秒なので通常は来ない)
    if ((uint32_t)(millis() - pingRetryAtMs) >= PING_RETRY_MS) {
      pingRetryPending = false;
      pingIsRetry = true;
      mqPinger.Ping(mqttBrokerIP, 4, 200);
    }
  } else if (doPing) {
    doPing = false;
    pingIsRetry = false;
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
  if (sampleQueue.push({freqX10000, (uint32_t)ts})) {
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
    e.ts = (uint32_t)provisionalToRealSec(e.ts, offsetUs);
    converted++;
  }
  // 観測は同期より前なのでb<同期時刻<now+1、四捨五入してもnow+1を超えることは本来無いが、念のため
  // それより先のものは捨てる。同期後の秒は、main.cppのemitSeconds()がfreqLinkRebase()で同じ四捨五入の
  // 次の秒から続けるので、付け替えた秒と重ならない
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
  StaticJsonDocument<896> doc; // 48項目。ESP8266では1項目16バイト(キーと文字列はポインタで持つ)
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
  doc["lwn"] = st.lowWidthN;
  if (st.lowWidthN > 0) {
    doc["lw"] = st.lowWidthAvgUs;
    doc["lwmin"] = st.lowWidthMinUs;
    doc["lwmax"] = st.lowWidthMaxUs;
    doc["lwd"] = st.lowWidthDutyX10000;
  }
  doc["lwx"] = st.lowWidthExcluded;
  doc["tsrc"] = st.clockFromNtp ? 1 : 0;
  doc["tdif"] = st.clockDiffUs;
  doc["trate"] = st.clockRatePpb;
  doc["ntpb"] = st.ntpBursts;
  doc["ntpf"] = st.ntpFailed;
  doc["ntpn"] = st.ntpAccepted;
  doc["ntpx"] = st.ntpRejected;
  doc["ntpl"] = st.ntpSlow;
  doc["ntprs"] = st.ntpRestarts;
  doc["ntpd"] = st.ntpDelayUs;
  doc["ntps"] = st.ntpSysErrUs;
  doc["ntpe"] = st.ntpResidUs;
  doc["tset"] = st.clockSets;
  doc["ntph"] = st.ntpStepsHeld;
  doc["ntpc"] = st.ntpChecks;
  doc["ntpp"] = st.ntpSwitches;
  doc["ntpsv"] = st.ntpPrimary;
  doc["ntpw"] = st.ntpNetSuspect;
  doc["pgr"] = pingRetries;
  doc["pgx"] = pingDrops;
  doc["mqo"] = mqttDropOther;
  doc["mqw"] = mqttDropWifi;
  doc["mqf"] = mqttConnectFails;
  doc["mqr"] = mqttRefused;
  doc["heap"] = ESP.getFreeHeap();
  doc["hmin"] = heapMin;
  doc["qlen"] = sampleQueue.len;
  char payload[1024]; // 全項目が10桁でも約930バイト
  size_t len = serializeJson(doc, payload, sizeof(payload));
  mqttClient.publish(mqttStatusTopicStr.c_str(), 1, true, payload, len);
}
