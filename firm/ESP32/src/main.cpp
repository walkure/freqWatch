#include <Arduino.h>

#include <ESPmDNS.h>
#include <WiFi.h>
#include <Wire.h>
#include <math.h>
#include <sys/time.h>
#include "AQM1602LCD.h"

#include <const.h>

#include <MqttUplink.h>
#include <captures.h>
#include <constexpr.h>
#include <handlers.h>

// MQTTの送信が順調だと確かめられない状態(PUBACKが来ない・つながらない)がこれだけ続いたら再起動する
constexpr uint32_t UNHEALTHY_RESTART_MS = 10 * 60 * 1000;

// WiFiが切れたままのとき、WiFi.reconnect()を試す間隔(自動再接続だけでは戻らないことがあるため)
constexpr uint32_t WIFI_RECONNECT_INTERVAL_MS = 30 * 1000;

void setup()
{
  // Setup Serial
  Serial.begin(115200);

  Wire.begin(); // join i2c bus (address optional for master)
  AQMI2CLCD.setup();

  // WiFiのイベントを受けるため、WiFi.begin()より前に呼ぶ
  mqttUplinkSetup();

  // payloadのtはepoch秒なのでタイムゾーンは関係ない(ESP8266ファームに合わせてJSTにしておく)
  configTime(9 * 3600, 0, "ntp.jst.mfeed.ad.jp", "ntp.nict.jp", "time.google.com");

  Serial.println("Setting up WiFi");
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifi_ssid, wifi_passwd);
  while (WiFi.status() != WL_CONNECTED)
  { //  Wi-Fiアクセスポイントへの接続待ち
    delay(500);
  }

  MDNS.begin("freqdev");
  Serial.println(WiFi.localIP());
  AQMI2CLCD.setLocate(0, 0);
  AQMI2CLCD.print(WiFi.SSID());
  AQMI2CLCD.setLocate(0, 1);
  AQMI2CLCD.print(WiFi.localIP());

  // Setup MCPWM to input capture
  Serial.println("Setting up MCPWM init");
  setupCapture();

  // Webサーバーを起動
  handlerSetup();

  Serial.println("Setting up done");
}

// LCDの2行目(16文字)。通常はIPアドレス、MQTTが切れている間は送信待ちの件数
void showLinkState()
{
  char line[17];
  if (mqttUplinkConnected())
  {
    snprintf(line, sizeof(line), "%-16s", WiFi.localIP().toString().c_str());
  }
  else
  {
    snprintf(line, sizeof(line), "MQTT DOWN q=%-4u", (unsigned)mqttUplinkQueueLength());
  }
  AQMI2CLCD.setLocate(0, 1);
  AQMI2CLCD.print(line);
}

// 1秒ぶんの測定を締める。nowは今始まった実時刻の秒で、締めた区間は[now-1, now]
void closeSecond(time_t now)
{
  float simple, filtered;
  get_captured_freqs(&simple, &filtered);
  metricFreq = filtered;

  char fbuff[16];
  if (filtered > 0)
  {
    dtostrf(filtered, 6, 4, fbuff);
    // NTPに合う前の秒は実時刻が分からないので送らない(起動直後の数秒だけ)
    if (epochValid(now))
    {
      mqttUplinkPush((uint32_t)lroundf(filtered * 10000.0f), now);
    }
  }
  else
  {
    // 範囲内のパルスが1つも無かった。値を作らず、この秒は送らない
    strcpy(fbuff, "NO SIGNAL");
  }

  char line[17];
  snprintf(line, sizeof(line), "%-16s", filtered > 0 ? (String(fbuff) + "Hz").c_str() : fbuff);
  AQMI2CLCD.returnHome();
  AQMI2CLCD.print(line);
  showLinkState();

  Serial.printf("%ld %s q=%u%s\n", (long)now, fbuff, (unsigned)mqttUplinkQueueLength(),
                mqttUplinkConnected() ? "" : " (MQTT down)");
}

void loop()
{
  handleClient();
  mqttUplinkLoop();

  // 実時刻の秒が変わったら、その直前の1秒を締める(payloadのt=Nが区間[N-1, N]を指すように、
  // 区切りを実時刻の秒に揃える)
  static time_t lastSec = 0;
  time_t now = time(nullptr);
  if (now != lastSec)
  {
    bool contiguous = (lastSec != 0 && now == lastSec + 1);
    lastSec = now;
    if (contiguous)
    {
      closeSecond(now);
    }
    else
    {
      // 起動直後・NTPで時計が跳んだとき・loop()が1秒以上止まったときは、締める区間が1秒ちょうどに
      // ならないので捨てる(tの指す区間と中身をずらさない)
      float simple, filtered;
      get_captured_freqs(&simple, &filtered);
    }
  }

  static uint32_t lastWifiReconnectMs = 0;
  if (!WiFi.isConnected() && (uint32_t)(millis() - lastWifiReconnectMs) >= WIFI_RECONNECT_INTERVAL_MS)
  {
    lastWifiReconnectMs = millis();
    Serial.println("WiFi disconnected. reconnecting");
    WiFi.reconnect();
  }

  if ((uint32_t)(millis() - mqttUplinkLastHealthyMs()) >= UNHEALTHY_RESTART_MS)
  {
    // 再接続の処理で戻らないまま送れない状態が続いたら、再起動して復旧を試みる
    Serial.println("MQTT unhealthy for too long. restarting");
    ESP.restart();
  }
}
