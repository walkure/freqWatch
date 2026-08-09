#include <Arduino.h>
#include <Wire.h>
#include <ESP8266WiFi.h>

#include <AsyncAmbient.h>

// https://github.com/khoih-prog/AsyncHTTPRequest_Generic#howto-fix-multiple-definitions-linker-error
// #define _ASYNC_HTTP_LOGLEVEL_ 5
#include <AsyncHTTPRequest_Generic.h>

#include <ESPAsyncWebServer.h>
#include <Ticker.h>
#include <AQMLCD.h>

#include <ArduinoJson.h>
#include <AsyncMqttClient.h>
#include <Pinger.h>
#include <esp_wireguard.h>

//volatile uint32_t _cap_value = 0;
volatile uint32_t _cap_sum_value = 0; 
volatile uint16_t _cap_sum_count = 0; 
volatile uint32_t _old_cap_value = 0;
volatile uint32_t _cap_noise_count = 0;

volatile bool _loading = false;

constexpr uint32_t cap_max = CPU_CLK_FREQ / (50-10);
constexpr uint32_t cap_min = CPU_CLK_FREQ / (60+10);
constexpr uint8_t I2C_SCL = 14;
constexpr uint8_t I2C_SDA = 5;

IRAM_ATTR void captureIntrHandler(){
  uint32_t ccount;
  asm volatile("rsr %0,ccount":"=a"(ccount));
  auto new_cap_value = ccount - _old_cap_value;
  _old_cap_value = ccount;
  
 if(_loading)
   return;

 if(new_cap_value > cap_max || new_cap_value < cap_min){
   _cap_noise_count++;
    return;
 }
    
  //_cap_value = new_cap_value;
  _cap_sum_value += new_cap_value;
  _cap_sum_count ++;
}

const extern uint16_t ambient_ch;
extern const char place[];
extern const char writeKey[];

AsyncAmbient ambient(ambient_ch,writeKey);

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

  mqttClientIdStr = String(F("freq-")) + FPSTR(place);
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
  if (WiFi.isConnected() && esp_wireguard_peer_is_up(&ctx) == ESP_OK) {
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

constexpr uint8_t FREQ_INPUT_PIN = 12;

float metricsFreq;
void load(){
//  noInterrupts();
  _loading = true;
  //auto cap_value = _cap_value; _cap_value = 0;
  auto cap_sum_value = _cap_sum_value ; _cap_sum_value = 0;
  auto cap_sum_count = _cap_sum_count ; _cap_sum_count = 0;
  _loading = false;
//  interrupts();

  //auto freq  = 80*1000*1000. / cap_value;

  auto afreq = 80*1000*1000. / ((float)cap_sum_value / cap_sum_count);
  metricsFreq = afreq;
  if(!isfinite(afreq)){
    Serial.println("NaN END");
    return;
  }
/* 
  Serial.print(String(freq,4));
  Serial.print(" ");
*/
  auto freqMetric = String(afreq,4);
  //Serial.println(freqMetric);
  auto now = time(NULL);
  if (now >= 100) { // NTPがまだ同期していなければ、おかしなepochを積まずスキップ
    sampleQueue.push({(float)afreq, now});
  }
  AQMI2CLCD.returnHome();
  AQMI2CLCD.print(freqMetric);

  static auto ambientCount = 0;
  if(ambientCount > 30){
    ambient.set(1,freqMetric.c_str());
    auto bresult = ambient.send();
    if(bresult){
      //Serial.println("Sent ambient");
    }else{
      Serial.println("Sent ambient. failed...");
    }
    ambientCount = 0;
    AQMI2CLCD.print(F("*"));
  }else{
    AQMI2CLCD.print(F(" "));
    ambientCount ++;
  }

}

void startServer();
extern const char wifiSSID[];
extern const char wifiPass[];

Ticker tickLoad;
bool onLoad = false;
void onLoadHandler() {
  onLoad = true;
}

void onWifiDisconnected(const WiFiEventStationModeDisconnected& event);
void onWifiGotIP(const WiFiEventStationModeGotIP& event);

void setup() {
  Serial.begin(76800);
  Serial.println(F("Waiting for power."));
  Wire.begin(I2C_SDA,I2C_SCL);
  AQMI2CLCD.setup();

  delay(5000);

  loadRuntimeConfig();

  mqttClient.onConnect(onMqttConnect);
  mqttClient.onDisconnect(onMqttDisconnect);
  mqttClient.setServer(mqttBrokerIP, mqttBrokerPort);
  mqttClient.setClientId(mqttClientIdStr.c_str());
  mqttClient.setCleanSession(false);
  if (mqttUsernameStr.length() > 0) {
    mqttClient.setCredentials(mqttUsernameStr.c_str(), mqttPasswordStr.c_str());
  }

  configTime(9*3600, 0, "ntp.jst.mfeed.ad.jp", "ntp.nict.jp", "time.google.com");

  mqPinger.OnEnd([](const PingerResponse &r){
    if (r.TotalSentRequests - r.TotalReceivedResponses > 2) {
      doTimeout = true;
    }
    return true;
  });

  Serial.println(F("WiFi setting up"));
  static auto disconnectedHandler = WiFi.onStationModeDisconnected(onWifiDisconnected);
  static auto gotIpEventHandler = WiFi.onStationModeGotIP(onWifiGotIP);
  static auto connectedHandler = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected& event){
    Serial.println(F("WiFi connected..."));
  });
  // WiFi Setup
  WiFi.persistent(false);
  WiFi.begin(FPSTR(wifiSSID), FPSTR(wifiPass));
}


void loop() {
  if (doWifiReconnect) {
    doWifiReconnect = false;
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
  }

  if (doTimeout) {
    doTimeout = false;
    mqttClient.disconnect(true);           // force=true — 理由は下記
    esp_wireguard_force_handshake(&ctx);
  }

  if (doPing) {
    doPing = false;
    mqPinger.Ping(mqttBrokerIP, 4, 200);   // タイムアウト(ms)の引数を忘れずに(Pinger::Pingにデフォルト値はない)
  }

  if (onLoad) {
    onLoad = false;
    load();
  }

  drainSampleQueue();
}

void handleNotFound(AsyncWebServerRequest *request) {
  request->send(404, "text/plain", "Not found");
}

void handleMetrics(AsyncWebServerRequest *request) {
  if(!isfinite(metricsFreq)){
    return;
  }
  auto message = String(F("# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge\npower_freq "));
  message.concat(String(metricsFreq,4));
  message.concat(F("\n"));
  request->send(200, "text/plain", message);
}

AsyncWebServer server(80);

void onWifiDisconnected(const WiFiEventStationModeDisconnected& event){
  Serial.print(F("Disconnected from WIFI access point. reason:"));
  Serial.println(event.reason);

  tickLoad.detach();
  pingTicker.detach();
  detachInterrupt(FREQ_INPUT_PIN);
  server.end();
  ambient.abort();
  Serial.println(F("Reconnecting..."));

  WiFi.begin(FPSTR(wifiSSID), FPSTR(wifiPass));
}

void onWifiGotIP(const WiFiEventStationModeGotIP& event){
  Serial.print(F("Got IP Address:"));
  Serial.println(WiFi.localIP());

  AQMI2CLCD.setLocate(0,0);
  AQMI2CLCD.print(WiFi.SSID());
  AQMI2CLCD.setLocate(0,1);
  auto ip = WiFi.localIP().toString();
  AQMI2CLCD.print(ip.substring(ip.length()-8));

  tickLoad.attach(1, onLoadHandler);
  pingTicker.attach(PING_INTERVAL_SEC, [](){ doPing = true; });

  pinMode(FREQ_INPUT_PIN, INPUT_PULLUP);
  attachInterrupt(FREQ_INPUT_PIN, captureIntrHandler, FALLING );

  server.on("/metrics", HTTP_GET, handleMetrics);
  server.onNotFound(handleNotFound);
  server.begin();

  doWifiReconnect = true;
}
