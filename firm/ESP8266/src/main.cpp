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

#include "FreqLink.h"
#include "MqttUplink.h"

constexpr uint8_t I2C_SCL = 14;
constexpr uint8_t I2C_SDA = 5;

#ifdef ENABLE_AMBIENT
const extern uint16_t ambient_ch;
extern const char writeKey[];

AsyncAmbient ambient(ambient_ch,writeKey);
#endif

float metricsFreq;

// 実時刻(time(NULL))の秒が変わるたびにloop()から1回呼ぶ。nowはその新しい秒で、MQTTに載せる
// 観測時刻(t)としてそのまま使う。
//
// 【2026-11 観測時刻の割り当てを2回修正した経緯】
//  (1) 当初は1秒Tickerでload()を呼び、呼び出し間隔(us)を積算して秒を割り当てていた。loop()が
//      止められて(WireGuardの鍵交換などで数百ms)「長い間隔+短い間隔」の組になると、同じtが2回・
//      直前の1秒が欠落する現象が約2分おきに起きた(2時間で38回)。
//  (2) 次にTickerの発火回数でtを進めたが、ESP8266のTicker(os_timer)は発火が遅れるとその時点を
//      起点に次の1秒を数え直すため、遅れ(WiFi再接続の試行中に約0.5秒)の分だけtが実時刻から遅れ、
//      2秒を超えたところで実時刻に合わせ直す際に3秒分が飛んだ(WiFi切断中に約80秒おき)。
//  実時刻の秒をそのままtにすれば、呼ばれるタイミングが遅れても重複・欠落・ずれは起きない。
//  欠落が起きるのはloop()が1秒以上止められて秒の変わり目を2回とも見逃した時だけで、その秒は
//  実際に観測できていない。
// 【2026-11修正】以前はload()(実時刻の秒が変わるたびに1回)ごとにfreqLinkReadFixedPoint()(直近の
// 値)をそのまま積んでいた。CH32V003のフレームは約1Hzだが周期はESP8266の時計の秒と同期しておらず、
// 到着が秒の変わり目付近に来ると「1秒の間に0件」と「2件」が交互に起きる。0件の秒は直前の値を
// 新しいtで送り直し(実在しない観測値)、2件の秒は古い方を捨てていた(約2.8時間で各25件前後、
// NTP同期直後の境目でも同じ重複が出た)。
// 前回のload()以降に新しく届いたフレームだけを、1件につき1回だけ積むようにする:
//   0件で保留も無い : 積まない(重複させない)
//   前の秒が空いている: 古い順に空いている秒へ埋め戻し、最新をtにする
//   入りきらない分   : 保留(最大PENDING_MAX件)し、以後の0件の秒に古い順で使う
// ESP8266とCH32V003は別クロックなので、フレーム到着が秒の変わり目付近を行き来して「0件の秒」と
// 「2件の秒」が交互に起きるのは避けられない。保留が1件だけだと、0件の秒が来る前に次のフレームが
// 届いた時に捨てるしかなく、約10時間で9件を捨て・12秒が抜けていた(2026-11-16夜間試験)。
// 保留を数件持てば、後に来る0件の秒でほぼ吸収できる。代わりにtが最大PENDING_MAX秒遅れうる。
struct FramePushStats { uint32_t emptySec, backfilled, pendingUsed, dropped; };
FramePushStats s_framePush = {};
// 最後に積んだtの秒。NTP同期時はmqttUplinkResolveProvisional()と同じく実時刻へ付け替える
// (付け替えないと、同期直後の「前の秒が空き」判定が仮タイムスタンプ基準になり、付け替え済みの
// 最後の観測と同じtへ埋め戻してしまう)
time_t s_lastPushedSec = 0;

constexpr size_t PENDING_MAX = 3;

void pushNewFrames(time_t now) {
  static uint32_t lastSeenFrames = 0;
  static uint32_t pending[PENDING_MAX];
  static size_t   pendingCount = 0;

  // 候補 = 保留(古い順) + 新着フレーム(古い順)
  uint32_t cand[PENDING_MAX + 8];
  size_t   nc = 0;
  for (size_t i = 0; i < pendingCount; i++) {
    cand[nc++] = pending[i];
  }
  const size_t fromPending = pendingCount;
  pendingCount = 0;

  uint32_t fc = freqLinkFrameCount();
  for (uint32_t seq = lastSeenFrames; seq < fc; seq++) {
    uint32_t v;
    if (nc < sizeof(cand) / sizeof(cand[0]) && freqLinkFrameBySeq(seq, &v)) {
      cand[nc++] = v;
    } else {
      s_framePush.dropped++; // 履歴から消えた(load()が8秒以上止まった)等
    }
  }
  lastSeenFrames = fc;

  if (nc == 0) {
    s_framePush.emptySec++;
    return;
  }

  size_t use = 0;
  if (s_lastPushedSec < now) {
    // 前のload()以降に空いている秒(最大でnow-1-s_lastPushedSec個)へ古い順に埋め戻し、最後の1件をnowにする。
    // 起動直後(setup()中に数件届く)やload()が一時的に遅れた場合も、空いている秒の数までは取りこぼさない
    time_t freeBefore = now - 1 - s_lastPushedSec;
    if (freeBefore > (time_t)(nc - 1)) {
      freeBefore = (time_t)(nc - 1);
    }
    use = (size_t)freeBefore + 1;
    for (size_t i = 0; i < use; i++) {
      mqttUplinkPush(cand[i], now - (time_t)(use - 1 - i));
    }
    s_framePush.backfilled += use - 1;
    s_framePush.pendingUsed += use < fromPending ? use : fromPending;
    s_lastPushedSec = now;
  }
  // else: この秒は既に使用済み(NTP同期の瞬間に、同期前最後の観測が同期後最初のload()と同じか次の実時刻の
  // 秒に入った場合)。全部保留して次の秒以降に回す

  // 残りを保留する。PENDING_MAXを超える分は古いものから捨てる(tの遅れがPENDING_MAX秒を超えないように)
  size_t rest = nc - use;
  size_t skip = rest > PENDING_MAX ? rest - PENDING_MAX : 0;
  s_framePush.dropped += skip;
  for (size_t i = use + skip; i < nc; i++) {
    pending[pendingCount++] = cand[i];
  }
}

void load(time_t now){
  auto afreq = freqLinkRead();
  time_t pushEpoch = now;

  // NTP同期を初めて検知したら、それまで仮タイムスタンプ(起動からの経過秒)で積んでいた観測を
  // 実時刻に付け替える(MqttUplink.hのmqttUplinkResolveProvisional()参照)。下のpushより前に行うこと
  static bool timeWasValid = false;
  if (!timeWasValid && epochValid(now)) {
    timeWasValid = true;
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    int64_t offsetUs = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec - (int64_t)micros64();
    mqttUplinkResolveProvisional(offsetUs, now);
    if (s_lastPushedSec > 0) {
      s_lastPushedSec = provisionalToRealSec(s_lastPushedSec, offsetUs);
    }
  }

  // 毎秒の状態をシリアルに出す(ベンチでの確認用。本番の状態はMQTTのstatusトピックで見る)
  Serial.print(F("t="));
  Serial.print((uint32_t)pushEpoch);
  Serial.print(F(" rawT="));
  Serial.print((uint32_t)now);
  Serial.print(F(" frames="));
  Serial.print(freqLinkFrameCount());
  Serial.print(F(" lerr="));
  Serial.print(freqLinkErrorCount());
  Serial.print(F(" tcxoErr="));
  Serial.print(freqLinkTcxoErrorCount());
  Serial.print(F(" noSigErr="));
  Serial.print(freqLinkNoSignalErrorCount());
  Serial.print(F(" boot="));
  Serial.print(freqLinkBootCount());
  Serial.print(F(" rej="));
  Serial.print(freqLinkLastRejectedCount());
  Serial.print(F(" pvd="));
  Serial.print(freqLinkPvdLowTotal());
  Serial.print(F(" fEmpty="));
  Serial.print(s_framePush.emptySec);
  Serial.print(F(" fBack="));
  Serial.print(s_framePush.backfilled);
  Serial.print(F(" fPend="));
  Serial.print(s_framePush.pendingUsed);
  Serial.print(F(" fDrop="));
  Serial.print(s_framePush.dropped);
  Serial.print(F(" uOvf="));
  Serial.print(freqLinkUartOverrunCount());
  Serial.print(F(" uErr="));
  Serial.print(freqLinkUartRxErrorCount());
  Serial.print(F(" heap="));
  Serial.print(ESP.getFreeHeap());
  Serial.print(F(" q="));
  Serial.print(mqttUplinkQueueLength());
  Serial.print(F(" f="));
  Serial.println(afreq, 4);
  metricsFreq = afreq;

  // CH32V003の状態は本番ではMQTT経由でしか見えないので、BOOT行の受信と累計カウンタを送る。
  // 周波数がNaNの間(=CH32V003が異常な時ほど)も送りたいので、下のNaN時のreturnより前に置く。
  if (epochValid(now)) {
    // 送れるまで毎秒再試行する(CH32V003の再起動はESP8266のWiFi接続中=MQTT未接続の時に起きやすく、
    // 1回きりのpublishだと取りこぼしていた。2026-11-15実機で確認)
    static uint32_t lastBootSent = 0;
    static time_t   bootSeenAt = 0;
    auto bootCount = freqLinkBootCount();
    if (bootCount != lastBootSent) {
      if (bootSeenAt == 0) {
        bootSeenAt = now;
      }
      if (mqttUplinkPushCh32vBoot(bootSeenAt, freqLinkLastBootClockHz(), freqLinkLastBootIcf(),
                                  freqLinkLastBootTargetSamples(), freqLinkLastBootRst())) {
        lastBootSent = bootCount;
        bootSeenAt = 0;
      }
    }

    constexpr uint32_t STATUS_INTERVAL_TICKS = 60;
    static uint32_t statusTicks = STATUS_INTERVAL_TICKS; // NTP同期後の最初のtickで1回送る
    if (++statusTicks >= STATUS_INTERVAL_TICKS) {
      statusTicks = 0;
      MqttUplinkStatus st;
      st.uptimeSec      = millis() / 1000;
      st.frames         = freqLinkFrameCount();
      st.lineErrors     = freqLinkErrorCount();
      st.uartOverruns   = freqLinkUartOverrunCount();
      st.uartRxErrors   = freqLinkUartRxErrorCount();
      st.rejectedTotal  = freqLinkRejectedTotal();
      st.tcxoErrors     = freqLinkTcxoErrorCount();
      st.noSignalErrors = freqLinkNoSignalErrorCount();
      st.ch32vBoots     = bootCount;
      st.bootClk        = freqLinkLastBootClockHz();
      st.bootIcf        = freqLinkLastBootIcf();
      st.bootTarget     = freqLinkLastBootTargetSamples();
      st.bootRst        = freqLinkLastBootRst();
      st.pvdLow         = freqLinkPvdLowTotal();
      mqttUplinkPushStatus(st);
    }
  }

  if(!isfinite(afreq)){
    if (freqLinkTcxoErrorActive()) {
      // 単に通信が止まっているのではなく、CH32V003自身がTCXOロック失敗を検知して
      // 観測を停止していると分かっている状態。原因を明示して区別できるようにする。
      Serial.print(F("CH32V TCXO ERROR clk="));
      Serial.println(freqLinkTcxoErrorClockHz());
      if (epochValid(now)) {
        mqttUplinkPushError("tcxo_lock_failed", freqLinkTcxoErrorClockHz());
      }
    } else if (freqLinkNoSignalErrorActive()) {
      // TCXOは正常だが、フォトカプラ故障・配線断・AC側停電等でゼロクロスパルス自体が
      // CH32V003に来ていないと分かっている状態。
      auto diag = freqLinkLastNoSignalDiag();
      Serial.print(F("CH32V NO SIGNAL ERROR sc="));
      Serial.print(diag.sinceCapture);
      Serial.print(F(" th="));
      Serial.print(diag.threshold);
      Serial.print(F(" valid="));
      Serial.println(diag.valid);
      if (epochValid(now)) {
        mqttUplinkPushNoSignalError(diag.valid, diag.sinceCapture, diag.threshold,
                                    diag.overflowCount, diag.lastCaptureOverflowCount, diag.havePrev);
      }
    } else {
      Serial.println("NaN END");
    }
    return;
  }

  auto freqMetric = String(afreq,4);
  // NTP同期前も仮タイムスタンプ(起動からの経過秒)のまま積み、同期後に実時刻へ付け替えてから送る
  // (上のmqttUplinkResolveProvisional()参照)。
  // CH32V003本来の固定小数点精度(小数点4桁)のまま送る。floatのafreqはLCD表示等の
  // 用途向けで、MQTT送信にはfloatを経由しない固定小数点値を使う(FreqLink.h参照)
  pushNewFrames(pushEpoch);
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

void onWifiDisconnected(const WiFiEventStationModeDisconnected& event);
void onWifiGotIP(const WiFiEventStationModeGotIP& event);

// WiFiの送信レートを11g 6Mbpsに固定する(送信出力は変えない)。
// 【2026-11】APが消えた瞬間、ESP8266は約10msの間ACKの返らない送信を集中して行い、既定のレート制御では
// 11bの1Mbpsまで落ちる。1Mbpsは同じフレームでも送信時間が長く、その間PAの電流(数百mA)が流れ続けるので、
// 本番電源(小型トランス→C1 2200µF→LDO)ではC1が約2.2Vまで落ち、3.3Vが約2.1VになってCH32V003
// (たまにESP8266も)がリセットした(オシロ実測)。6Mbps固定でAP再起動10回ともリセット0、3.3Vの最低値は
// 約2.8〜2.9V(CH32V003のPOR下限2.3〜2.66Vに対し余裕あり)。通常の通信・再接続・バックログ送信も問題無し。
// 電源側(トランス容量不足)が根本原因で、落ち込み自体は残る(PVDは記録される)。
// wifi_set_user_rate_limit()は使わない: API Guide v1.5.4に「Limit the initial rate of sending data
// from ESP8266. The rate of retransmission is not limited by this API.」とあり、再送には効かない。
void applyWifiRateFloor() {
  int r = wifi_set_user_fixed_rate(FIXED_RATE_MASK_STA, PHY_RATE_6);
  uint8 mask = 0, rate = 0;
  wifi_get_user_fixed_rate(&mask, &rate);
  Serial.printf_P(PSTR("WiFi fixed rate: ret=%d mask=0x%02x rate=0x%02x\n"), r, mask, rate);
}

// LCD(8桁×2行)の接続状態表示。loop()から1秒に1回呼ぶ(I2CはWiFiイベントハンドラから触らないこと。
// onWifiGotIP()のコメント参照)。表示が変わった時だけ書き込む。
//  1行目8桁目: '*' = MQTT接続中(送信できる), '?' = WiFiは繋がっているがMQTT未接続(WireGuard/ブローカ待ち),
//              '-' = WiFi未接続。1〜7桁目はload()が書く周波数("59.9649")。
//  2行目: WiFi接続中はIPアドレスの末尾8文字、未接続なら"NoWiFi"。
void updateLcdLinkStatus() {
  static char lastMark = 0;
  static String lastLine2;

  bool wifiUp = WiFi.isConnected();
  String line2;
  if (wifiUp) {
    line2 = WiFi.localIP().toString();
    if (line2.length() > 8) line2 = line2.substring(line2.length() - 8);
  } else {
    line2 = F("NoWiFi");
  }
  while (line2.length() < 8) line2 += ' ';  // 前の表示の残りを消す
  if (line2 != lastLine2) {
    AQMI2CLCD.setLocate(0,1);
    AQMI2CLCD.print(line2);
    lastLine2 = line2;
  }

#ifndef ENABLE_AMBIENT  // Ambient有効時は8桁目を送信マークに使う(load()参照)
  char mark = !wifiUp ? '-' : (mqttUplinkConnected() ? '*' : '?');
  if (mark != lastMark) {
    AQMI2CLCD.setLocate(7,0);
    AQMI2CLCD.print(mark);
    lastMark = mark;
  }
#endif
}

void setup() {
  // CH32V003からの受信用。既定の256バイトだと、loop()が数百ms〜数秒止められた時に溢れる
  // (1行最大約90バイト、通常は約1秒に1行)。Serial.begin()より前に設定すること
  Serial.setRxBufferSize(1024);
  Serial.begin(FREQLINK_BAUD);
  Serial.println(F("Waiting for power."));
  Wire.begin(I2C_SDA,I2C_SCL);
  AQMI2CLCD.setup();

  delay(5000);

  mqttUplinkSetup();

  // 観測(CH32V003からの受信と1秒ごとのload())はWiFiの接続状態と無関係に続ける。
  // 【2026-11修正】以前はWiFi切断時に1秒Tickerを止めfreqLinkEnd()していたため、WiFiが切れている間は
  // 観測自体が行われず、MQTTの送信キューにも何も溜まらなかった(実機で約250秒欠落)。NTPで一度
  // 合わせた時刻はWiFiが切れても内部時計で進むので、切れていた間の値も正しい時刻でキューに入る。
  freqLinkBegin();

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
  applyWifiRateFloor();
}


void loop() {
  mqttUplinkLoop();
  freqLinkLoop();

  // 実時刻の秒が変わったらload()を1回呼ぶ(load()のコメント参照)。NTPの補正で時刻が戻った場合は、
  // 同じ秒を2回送らないよう、戻った先の秒に追いつくまで待つ。
  static time_t lastLoadSec = 0;
  time_t nowSec = time(NULL);
  if (nowSec > lastLoadSec || lastLoadSec - nowSec > 3600) {
    lastLoadSec = nowSec;
    load(nowSec);
    updateLcdLinkStatus();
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

  mqttUplinkOnWifiDisconnected();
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

  // LCD(I2C)への表示はloop()側で行う。WiFiのイベントハンドラの中でI2Cを操作すると、loop()の
  // load()が行っているLCD表示のI2C通信と重なり、例外(Exception 9)で再起動する
  // 【2026-11 実機で確認】観測をWiFiと無関係に続けるようにしてload()がWiFi再接続時にも動くようになった
  // ことで顕在化し、再接続のたびに再起動を繰り返した)。表示はloop()のupdateLcdLinkStatus()が行う。

  server.on("/metrics", HTTP_GET, handleMetrics);
  server.onNotFound(handleNotFound);
  server.begin();

  mqttUplinkOnWifiGotIP();
}
