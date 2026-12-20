#include <Arduino.h>
#include <Wire.h>
#include <ESP8266WiFi.h>

#include <ESPAsyncWebServer.h>
#include <Ticker.h>
#include <AQMLCD.h>

#include "FreqLink.h"
#include "MqttUplink.h"
#include "NtpClock.h"
#include "UartTap.h"

constexpr uint8_t I2C_SCL = 14;
constexpr uint8_t I2C_SDA = 5;

float metricsFreq;
bool metricsWifiUp = false;
int32_t metricsWifiRssi = 0;
int32_t metricsWifiChannel = 0;
int metricsWifiPhyMode = 0; // WiFiPhyMode_t: 1=11b, 2=11g, 3=11n
String metricsWifiBssid;

// 【観測時刻tの決め方】(2026-11-25〜。経緯はDEVLOG.md §2・§8)
// CH32V003は約100msごとに「区間の番号・周期の累計・そのエッジのTCXO時刻」を送ってくる(R行)。
// FreqWindower(FreqLink経由)がそれをESP8266の時計に対応づけ、ESP8266の時計の秒Nに一番近い報告を区切りにして、
// 前の秒の区切りからの周波数をt=Nの値にする。1秒にちょうど1件で、tと値の区間([N-1, N])がそろう。
// 以前はCH32V003が自分の1秒ごとに周波数を送り、ESP8266が届いた秒で振り分けていた(pushNewFrames())。
// 両者の秒の位相が合わないため、1秒に0件・2件の秒を保留・埋め戻しで吸収する必要があり、秒の変わり目付近で
// 欠けや1秒の遅れが出ていた。NTP同期前の分を実時刻に直すときも、起動の約25%でtが1秒ずれていた。
//
// NTP同期前は起動からの秒(micros64()の秒、仮の秒)で区切り、仮タイムスタンプのままMQTTの送信キューに積む。
// 同期したら、送信キューの仮タイムスタンプ(mqttUplinkResolveProvisional())と区切りの続き(freqLinkRebase())を
// 同じoffsetUsで実時刻へ移す。仮の秒の区切りはちょうど1秒おきなので、四捨五入で付け替えてもtは欠けも重複もしない
// (test/test_freq_windowerのtest_presync_rebase_is_continuous)。

void pushSample(int64_t t, uint32_t freqX10000, void *) {
  mqttUplinkPush(freqX10000, (time_t)t);
}

// loop()から毎回呼ぶ。NTP同期を初めて検知したら仮の秒を実時刻へ移し、決められる秒の値を送信キューへ積む。
// 同期した後は、1秒の区切りにTCXOの当てはめの時刻(NtpClock、CH32V003のTCXOで進む)を使う。
// システムの時計(gettimeofday())はESP8266の水晶で進む(合わせ直すまでに数msずれる)。以前はlwIPのSNTPで
// 合わせたシステムの時計で区切っていて、窓がPC817基板より平均41ms遅れていた(DEVLOG.md 12節)。
// 当てはめがまだ無い間、またはシステムの時計と CLOCK_SANITY_US 以上違う間はシステムの時計のまま。
constexpr int64_t CLOCK_SANITY_US = 1000000;
bool    clockFromNtp = false; // 今の区切りがTCXOの当てはめの時刻か(status・シリアル用)
int64_t clockDiffUs = 0;      // TCXOの当てはめの時刻 − システムの時計

void emitSeconds() {
  static bool synced = false;
  int64_t offsetUs = 0;
  int64_t realNowUs;
  int64_t  minOff;
  uint32_t mapEpoch;
  if (freqLinkMapping(&minOff, &mapEpoch)) {
    ntpClockObserveMapping(mapEpoch, minOff, (int64_t)micros64());
  }
  if (epochValid(time(NULL))) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    realNowUs = (int64_t)tv.tv_sec * 1000000LL + tv.tv_usec;
    const int64_t mono = (int64_t)micros64();
    offsetUs = realNowUs - mono;
    if (!synced) {
      synced = true;
      mqttUplinkResolveProvisional(offsetUs, (time_t)(realNowUs / 1000000LL));
      freqLinkRebase(offsetUs);
    }
    int64_t theta;
    clockFromNtp = false;
    if (ntpClockMonoToReal(mono, &theta)) {
      clockDiffUs = theta - offsetUs;
      if (clockDiffUs > -CLOCK_SANITY_US && clockDiffUs < CLOCK_SANITY_US) {
        clockFromNtp = true;
        offsetUs = theta;
        realNowUs = mono + theta;
      }
    }
  } else {
    realNowUs = (int64_t)micros64();
  }
  freqLinkEmitSeconds(offsetUs, realNowUs, pushSample, nullptr);
}

// 実時刻(time(NULL))の秒が変わるたびにloop()から1回呼ぶ。LCD・/metrics・状態の送信を行う
// (周波数の送信キューへの積み込みはemitSeconds())。
void load(time_t now){
  auto afreq = freqLinkRead();

  // 毎秒の状態をシリアルに出す(ベンチでの確認用。本番の状態はMQTTのstatusトピックで見る)
  // wOut=値を出した秒、wNoB=区切りにできる報告が無かった秒、wSeg=区間が変わって出さなかった秒、
  // wTail/wHead=区切りの報告が区間の最後・最初だったので出さなかった秒、
  // wEdge=区切りから区切りまでの長さが周期数と合わなかった(パルスがずれた・数え損ねた)ので出さなかった秒、
  // wFitX=区切りの当てはめで残差が大きく、区切りの報告のtsをそのまま使った回数、
  // wItpX=補間した1秒の窓の長さが1秒から外れ(時刻の対応づけが飛んだ)、区切りの報告の位置で区切った秒、
  // wOffR=時刻の対応づけをやり直した回数、wTrim=溜めきれずに捨てた報告(../CH32V003/PROTOCOL.md)
  const FreqWindowStats &ws = freqLinkWindowStats();
  Serial.print(F("t="));
  Serial.print((uint32_t)now);
  Serial.print(F(" reports="));
  Serial.print(freqLinkReportCount());
  Serial.print(F(" lerr="));
  Serial.print(freqLinkErrorCount());
  Serial.print(F(" tcxoErr="));
  Serial.print(freqLinkTcxoErrorCount());
  Serial.print(F(" noSigErr="));
  Serial.print(freqLinkNoSignalErrorCount());
  Serial.print(F(" boot="));
  Serial.print(freqLinkBootCount());
  Serial.print(F(" rej="));
  Serial.print(freqLinkRejectedTotal());
  Serial.print(F(" pvd="));
  Serial.print(freqLinkPvdLowTotal());
  Serial.print(F(" rovr="));
  Serial.print(freqLinkLastReportOverrun());
  Serial.print(F(" wOut="));
  Serial.print(ws.emitted);
  Serial.print(F(" wNoB="));
  Serial.print(ws.noBoundary);
  Serial.print(F(" wSeg="));
  Serial.print(ws.segBreak);
  Serial.print(F(" wTail="));
  Serial.print(ws.tailDrop);
  Serial.print(F(" wHead="));
  Serial.print(ws.segHead);
  Serial.print(F(" wEdge="));
  Serial.print(ws.badEdge);
  Serial.print(F(" wFitX="));
  Serial.print(ws.fitFallback);
  Serial.print(F(" wItpX="));
  Serial.print(ws.interpFallback);
  Serial.print(F(" wOffR="));
  Serial.print(ws.offsetReset);
  Serial.print(F(" wTrim="));
  Serial.print(ws.trimmed);
  Serial.print(F(" uOvf="));
  Serial.print(freqLinkUartOverrunCount());
  Serial.print(F(" uErr="));
  Serial.print(freqLinkUartRxErrorCount());
  Serial.print(F(" heap="));
  Serial.print(ESP.getFreeHeap());
  Serial.print(F(" q="));
  Serial.print(mqttUplinkQueueLength());
  // tsrc=1なら1秒の区切りはTCXOの当てはめの時刻、tdif=その時刻−システムの時計[µs]、ntpN/ntpX/ntpL=使った/外れて捨てた/往復が長くて使わなかった測定、ntpD=往復[µs]
  NtpClockStats ns = ntpClockStats();
  Serial.print(F(" tsrc="));
  Serial.print(clockFromNtp ? 1 : 0);
  Serial.print(F(" tdif="));
  Serial.print((int32_t)clockDiffUs);
  Serial.print(F(" ntpN="));
  Serial.print(ns.accepted);
  Serial.print(F(" ntpX="));
  Serial.print(ns.rejected);
  Serial.print(F(" ntpL="));
  Serial.print(ns.slow);
  Serial.print(F(" ntpD="));
  Serial.print(ns.lastDelayUs);
  Serial.print(F(" f="));
  Serial.println(afreq, 4);
  metricsFreq = afreq;
  // /metricsのWiFiの値。WiFiの関数はWebサーバのコールバック(lwIPの文脈)ではなくここ(loop())で読み、
  // コールバックは控えを返すだけにする
  metricsWifiUp = WiFi.isConnected();
  if (metricsWifiUp) {
    metricsWifiRssi = WiFi.RSSI();
    metricsWifiChannel = WiFi.channel();
    metricsWifiPhyMode = (int)WiFi.getPhyMode();
    metricsWifiBssid = WiFi.BSSIDstr();
  }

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

    // statusは実時刻の毎分STATUS_PHASE_SEC秒に送る(NTP同期後の最初のtickでも1回送る)。pingの死活監視
    // (MqttUplink.cpp、毎分7秒・37秒)と14〜16秒ずらし、電流を引く通信が同じ秒に重ならないようにする。
    // 以前は同期後の最初のtickを起点に60tickごとで、起動ごとに秒が変わっていた(DEVLOG.md 10.3節)。
    // 枠の番号で判定するので、loop()が止まってその秒を飛ばしても、その分の1回は次のtickで送る。
    constexpr int64_t STATUS_INTERVAL_SEC = 60;
    constexpr int64_t STATUS_PHASE_SEC = 23;
    static int64_t lastStatusSlot = -1;
    int64_t statusSlot = ((int64_t)now - STATUS_PHASE_SEC) / STATUS_INTERVAL_SEC;
    if (statusSlot != lastStatusSlot) {
      lastStatusSlot = statusSlot;
      MqttUplinkStatus st;
      st.uptimeSec      = millis() / 1000;
      st.frames         = freqLinkReportCount();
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
      // Lowの幅: ティックをµsに直し、周期に対する割合も付ける(周期は今の周波数から。NaNなら0)
      FreqLinkLowWidth lw = freqLinkTakeLowWidth();
      uint32_t tickHz = freqLinkTickHz();
      st.lowWidthN = lw.n;
      st.lowWidthAvgUs = st.lowWidthMinUs = st.lowWidthMaxUs = st.lowWidthDutyX10000 = 0;
      if (lw.n > 0 && tickHz > 0) {
        double avgTicks = (double)lw.sum / lw.n;
        st.lowWidthAvgUs = (uint32_t)(avgTicks * 1e6 / tickHz + 0.5);
        st.lowWidthMinUs = (uint32_t)((uint64_t)lw.min * 1000000u / tickHz);
        st.lowWidthMaxUs = (uint32_t)((uint64_t)lw.max * 1000000u / tickHz);
        if (isfinite(afreq)) {
          st.lowWidthDutyX10000 = (uint32_t)(avgTicks / tickHz * afreq * 10000.0 + 0.5);
        }
      }
      st.lowWidthExcluded = freqLinkLowWidthExcludedTotal();
      NtpClockStats ns = ntpClockStats();
      st.clockFromNtp = clockFromNtp;
      st.clockDiffUs = (int32_t)clockDiffUs;
      st.clockRatePpb = ns.rateppb;
      st.ntpBursts = ns.bursts;
      st.ntpFailed = ns.failed;
      st.ntpAccepted = ns.accepted;
      st.ntpRejected = ns.rejected;
      st.ntpSlow = ns.slow;
      st.ntpRestarts = ns.restarts;
      st.ntpDelayUs = ns.lastDelayUs;
      st.ntpSysErrUs = ns.lastSysErrUs;
      st.clockSets = ns.clockSets;
      st.ntpStepsHeld = ns.stepsHeld;
      st.ntpChecks = ns.checks;
      st.ntpSwitches = ns.primarySwitches;
      st.ntpPrimary = ns.primary;
      st.ntpNetSuspect = ns.netSuspect;
      st.ntpResidUs = ns.lastResidUs;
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
  AQMI2CLCD.returnHome();
  AQMI2CLCD.print(freqMetric);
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

  char mark = !wifiUp ? '-' : (mqttUplinkConnected() ? '*' : '?');
  if (mark != lastMark) {
    AQMI2CLCD.setLocate(7,0);
    AQMI2CLCD.print(mark);
    lastMark = mark;
  }
}

void setup() {
  // CH32V003からの受信用。既定の256バイトだと、loop()が数百ms〜数秒止められた時に溢れる。
  // R行(最大約40バイト)が毎秒約10行、S行が毎秒約1行で毎秒約350バイトなので、2048バイトで約6秒分。
  // Serial.begin()より前に設定すること
  Serial.setRxBufferSize(2048);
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

  // CH32V003から受けた行をLAN内のTCP(UART_TAP_PORT)でも見られるようにする(観測用、UartTap.h)
  uartTapBegin();
  freqLinkSetLineTap(uartTapLine);

  // 時刻は自前のNTPで合わせる(NtpClock.h。lwIPのSNTP・configTime()は往復の遅れを補正せず、WiFiの省電力で
  // 受信が待たされた分だけ合わせるたびに十数〜数十ms遅れたので使わない。DEVLOG.md 12節)。
  // configTime()でしていたタイムゾーンの設定も無くなるが、localtime()を使う所は無い。
  ntpClockBegin();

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
  emitSeconds();
  ntpClockLoop(WiFi.isConnected());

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
  // 周波数がNaNの間はpower_freqの行だけ省く(以前はNaNの間は応答そのものを返していなかった)
  String message;
  if (isfinite(metricsFreq)) {
    message = F("# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge\npower_freq ");
    message.concat(String(metricsFreq,4));
    message.concat(F("\n"));
  }
  // WiFiの接続状態。電源の落ち込み(通信の電流)と電波の条件の関係を見るため(DEVLOG.md 10.3節)
  if (metricsWifiUp) {
    message.concat(F("# HELP wifi_rssi_dbm RSSI of the associated AP.\n# TYPE wifi_rssi_dbm gauge\nwifi_rssi_dbm "));
    message.concat(metricsWifiRssi);
    message.concat(F("\n# HELP wifi_channel WiFi channel.\n# TYPE wifi_channel gauge\nwifi_channel "));
    message.concat(metricsWifiChannel);
    message.concat(F("\n# HELP wifi_info Associated AP (BSSID) and PHY mode (1=11b, 2=11g, 3=11n).\n# TYPE wifi_info gauge\nwifi_info{bssid=\""));
    message.concat(metricsWifiBssid);
    message.concat(F("\",phy=\""));
    message.concat(metricsWifiPhyMode);
    message.concat(F("\"} 1\n"));
  }
  request->send(200, "text/plain", message);
}

AsyncWebServer server(80);

void onWifiDisconnected(const WiFiEventStationModeDisconnected& event){
  Serial.print(F("Disconnected from WIFI access point. reason:"));
  Serial.println(event.reason);

  mqttUplinkOnWifiDisconnected();
  server.end();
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
