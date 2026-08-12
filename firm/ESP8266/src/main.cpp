#include <Arduino.h>
#include <Wire.h>
#include <ESP8266WiFi.h>

#define ENABLE_AMBIENT
#undef ENABLE_AMBIENT // Ambientサーバ(ambidata.io)障害中のため無効化。復旧したらこの#undef行を削除する

#ifdef ENABLE_AMBIENT
#include <AsyncAmbient.h>

// https://github.com/khoih-prog/AsyncHTTPRequest_Generic#howto-fix-multiple-definitions-linker-error
// #define _ASYNC_HTTP_LOGLEVEL_ 5
#include <AsyncHTTPRequest_Generic.h>
#endif

#include <ESPAsyncWebServer.h>
#include <Ticker.h>
#include <AQMLCD.h>

#include "FreqCapture.h"
#include "MqttUplink.h"

// TEMP: 診断用。wireguardif.cで定義したパケット送受信カウンタ・所要時間。検証後に削除すること
extern "C" volatile uint32_t g_wg_output_count;
extern "C" volatile uint32_t g_wg_input_count;
extern "C" volatile uint32_t g_wg_tx_total_max_cycles;
extern "C" volatile uint32_t g_wg_tx_alloc_max_cycles;
extern "C" volatile uint32_t g_wg_tx_encrypt_max_cycles;
extern "C" volatile uint32_t g_wg_rx_total_max_cycles;
extern "C" volatile uint32_t g_wg_rx_decrypt_max_cycles;
extern "C" volatile uint32_t g_wg_tx_deferred_send_max_cycles;

constexpr uint8_t I2C_SCL = 14;
constexpr uint8_t I2C_SDA = 5;

#ifdef ENABLE_AMBIENT
const extern uint16_t ambient_ch;
extern const char writeKey[];

AsyncAmbient ambient(ambient_ch,writeKey);
#endif

float metricsFreq;
void load(){
  // TEMP: 診断用。load()自体が実際どのくらいの間隔で呼ばれているか(1Hz Tickerが遅延していないか)を計測する。検証後に削除すること
  static uint32_t lastLoadUs = 0;
  auto nowUs = micros();
  auto tickIntervalUs = lastLoadUs ? (nowUs - lastLoadUs) : 1000000UL;
  lastLoadUs = nowUs;

  auto afreq = freqCaptureRead();
  auto now = time(NULL);

  // Tickerが遅延すると「長いtick+直後の短いtick」のペアが発生し、time(NULL)をそのまま使うと
  // 同じepoch秒に2回pushしてしまうことがある(グラフ上で同一X座標に2点乗りV字スパイクに見える)。
  // レシプロカル計測と同じ考え方で、実際に経過したus(tickIntervalUs)を積算し端数を繰り越す
  // 仮想秒時計を持つことで、長短tickのペアもそれぞれ正しく別の秒へ割り当てる
  // (例: 長tick=1,325,202us + 短tick=674,802us ≒ ちょうど2,000,004us=2秒ぶんとして扱われる)
  static time_t clockEpoch = 0;
  static uint32_t clockCarryUs = 0;
  time_t pushEpoch;
  if (clockEpoch == 0 || now - clockEpoch > 5) { // 初回、または通信断からの復帰等で大きくズレたら実時刻へ再同期
    pushEpoch = now;
    clockCarryUs = 0;
  } else {
    // tickIntervalUsの実測値には数十us程度の誤差が乗るため、1秒境界ちょうどを厳密なfloorで
    // 判定すると「あと少しで1秒」なケースを繰り上げ損ねて重複が発生する(実例: 1,151,453us+848,536us=
    // 1,999,989usで2,000,000usに11us届かず、2つ目のtickが同じ秒のまま扱われてしまった)。
    // 境界付近に5msのマージンを設けて丸める
    constexpr uint32_t ROUND_MARGIN_US = 5000;
    uint32_t totalUs = clockCarryUs + tickIntervalUs;
    uint32_t advanceSec = (totalUs + ROUND_MARGIN_US) / 1000000UL;
    uint32_t consumedUs = advanceSec * 1000000UL;
    clockCarryUs = (totalUs > consumedUs) ? (totalUs - consumedUs) : 0;
    pushEpoch = clockEpoch + advanceSec;
  }
  clockEpoch = pushEpoch;

  // TEMP: 診断用。棄却パルス数・有効サンプル数・瞬時周波数の最小最大・WG送信回数をtick毎に出す。検証後に削除すること
  noInterrupts();
  auto wgOutputCount = g_wg_output_count; g_wg_output_count = 0;
  auto wgInputCount = g_wg_input_count; g_wg_input_count = 0;
  auto wgTxTotalUs = g_wg_tx_total_max_cycles / 80; g_wg_tx_total_max_cycles = 0;
  auto wgTxAllocUs = g_wg_tx_alloc_max_cycles / 80; g_wg_tx_alloc_max_cycles = 0;
  auto wgTxEncryptUs = g_wg_tx_encrypt_max_cycles / 80; g_wg_tx_encrypt_max_cycles = 0;
  auto wgRxTotalUs = g_wg_rx_total_max_cycles / 80; g_wg_rx_total_max_cycles = 0;
  auto wgRxDecryptUs = g_wg_rx_decrypt_max_cycles / 80; g_wg_rx_decrypt_max_cycles = 0;
  auto wgTxSendUs = g_wg_tx_deferred_send_max_cycles / 80; g_wg_tx_deferred_send_max_cycles = 0;
  interrupts();
  Serial.print(F("t="));
  Serial.print((uint32_t)pushEpoch);
  Serial.print(F(" rawT="));
  Serial.print((uint32_t)now);
  Serial.print(F(" tick="));
  Serial.print(tickIntervalUs);
  Serial.print(F("us cap="));
  Serial.print(freqCaptureLastSampleCount());
  Serial.print(F(" noise="));
  Serial.print(freqCaptureLastNoiseCount());
  Serial.print(F(" min="));
  Serial.print(freqCaptureLastMinInstFreq(), 4);
  Serial.print(F(" max="));
  Serial.print(freqCaptureLastMaxInstFreq(), 4);
  Serial.print(F(" wgOut="));
  Serial.print(wgOutputCount);
  Serial.print(F(" wgIn="));
  Serial.print(wgInputCount);
  Serial.print(F(" txTot="));
  Serial.print(wgTxTotalUs);
  Serial.print(F("us txAlloc="));
  Serial.print(wgTxAllocUs);
  Serial.print(F("us txEnc="));
  Serial.print(wgTxEncryptUs);
  Serial.print(F("us rxTot="));
  Serial.print(wgRxTotalUs);
  Serial.print(F("us rxDec="));
  Serial.print(wgRxDecryptUs);
  Serial.print(F("us txSend="));
  Serial.print(wgTxSendUs);
  Serial.print(F("us f="));
  Serial.println(afreq, 4);
  metricsFreq = afreq;
  if(!isfinite(afreq)){
    Serial.println("NaN END");
    return;
  }

  auto freqMetric = String(afreq,4);
  if (now >= 100) { // NTPがまだ同期していなければ、おかしなepochを積まずスキップ
    mqttUplinkPush((float)afreq, pushEpoch);
  }
  AQMI2CLCD.returnHome();
  AQMI2CLCD.print(freqMetric);

#ifdef ENABLE_AMBIENT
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
#endif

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

  mqttUplinkSetup();

  configTime(9*3600, 0, "ntp.jst.mfeed.ad.jp", "ntp.nict.jp", "time.google.com");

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
  mqttUplinkLoop();

  if (onLoad) {
    onLoad = false;
    load();
  }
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
  mqttUplinkOnWifiDisconnected();
  freqCaptureEnd();
  server.end();
#ifdef ENABLE_AMBIENT
  ambient.abort();
#endif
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
  freqCaptureBegin();

  server.on("/metrics", HTTP_GET, handleMetrics);
  server.onNotFound(handleNotFound);
  server.begin();

  mqttUplinkOnWifiGotIP();
}
