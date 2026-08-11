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

constexpr uint8_t I2C_SCL = 14;
constexpr uint8_t I2C_SDA = 5;

#ifdef ENABLE_AMBIENT
const extern uint16_t ambient_ch;
extern const char writeKey[];

AsyncAmbient ambient(ambient_ch,writeKey);
#endif

float metricsFreq;
void load(){
  auto afreq = freqCaptureRead();
  metricsFreq = afreq;
  if(!isfinite(afreq)){
    Serial.println("NaN END");
    return;
  }

  auto freqMetric = String(afreq,4);
  auto now = time(NULL);
  if (now >= 100) { // NTPがまだ同期していなければ、おかしなepochを積まずスキップ
    mqttUplinkPush((float)afreq, now);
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
