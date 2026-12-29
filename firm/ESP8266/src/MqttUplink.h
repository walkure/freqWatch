#pragma once

#include <Arduino.h>

// WireGuardトンネル越しのMQTT publishによる測定値送信を担うモジュール。
// 観測(CH32V003から受信したフレームをpush)と送信を分離しており、切断中も観測は継続、
// 再接続後にloop()側でまとめて送信する。

// time()がNTP同期済みの正しいepochを返しているか。以前は「time(NULL) >= 100」で判定していたが、
// NTPに到達できないまま(例: ESP8266がAP停止中に再起動した)だと時計は起動時の0から数えるだけなので、
// 起動100秒後には条件を満たしてしまい、t=100,101,...という1970年のタイムスタンプで観測値を
// MQTTへ送ってしまった(2026-11-15 AP停止試験で実際に113件発生)。2023-11以降の値だけを正しいとみなす。
constexpr time_t MIN_VALID_EPOCH = 1700000000;
inline bool epochValid(time_t t) {
  return t >= MIN_VALID_EPOCH;
}

// setup()から一度だけ呼ぶ。ランタイム設定の読み込みとMQTTクライアントの初期設定を行う
void mqttUplinkSetup();

// onWifiGotIP()から呼ぶ。WireGuard/MQTT接続処理をloop()側に依頼するフラグを立てる
void mqttUplinkOnWifiGotIP();

// onWifiDisconnected()から呼ぶ
void mqttUplinkOnWifiDisconnected();

// loop()から毎回無条件に呼ぶ。WireGuard/MQTT再接続・死活監視・送信キューのdrainを行う
void mqttUplinkLoop();

// 測定した値をキューに積む(load()から呼ぶ)。freqX10000はCH32V003側のPROTOCOL.md契約と同じ
// 固定小数点表現(周波数を10000倍した整数)。floatを経由すると2進浮動小数点では4桁の10進小数を
// 正確に表現できず、JSON出力時に本来無い桁の表現誤差がそのまま文字列化されてしまうため、
// あえてfloatへ変換せず整数のまま持ち運ぶ(publish直前のJSON組み立て時に固定小数点のまま
// 文字列化する、MqttUplink.cppのdrainSampleQueue()参照)。
void mqttUplinkPush(uint32_t freqX10000, time_t ts);

// NTP同期前(epochValid()がfalse)の観測も、仮タイムスタンプ(同期前の時計の秒=起動からの経過秒)の
// ままmqttUplinkPush()で積んでおき、同期を検知した最初のload()でこれを呼んで実時刻に付け替える。
// offsetUsは「同期後の時刻[us] - micros64()」、nowは同期後最初の観測の秒。仮タイムスタンプの件は
// 付け替えが済むまで送信しない。ESP8266がAP停止中に再起動した場合などに、時刻が取れるまでの観測を
// 失わずに済む(キュー容量の約20分まで。2026-12-29までは約5分)。
void mqttUplinkResolveProvisional(int64_t offsetUs, time_t now);

// 仮タイムスタンプ(起動からの経過秒)を実時刻の秒へ変換する。四捨五入する理由は
// mqttUplinkResolveProvisional()の実装を参照。main.cppの最後に積んだ秒の付け替えにも同じ変換を使うこと
inline time_t provisionalToRealSec(time_t provisional, int64_t offsetUs) {
  int64_t realUs = (int64_t)provisional * 1000000LL + offsetUs;
  return (time_t)((realUs + 500000LL) / 1000000LL);
}

// 送信待ちキューに溜まっている周波数データの件数(診断用)
size_t mqttUplinkQueueLength();

// MQTTブローカに接続中か(LCDの状態表示用)
bool mqttUplinkConnected();

// CH32V003がエラー行(ERR tcxo_lock_failed / ERR no_zerocross_signal、../CH32V003/PROTOCOL.md参照)を
// 送ってきた時にload()から呼ぶ。周波数データとは別のトピック("<mqttTopicStr>/error"、例:
// power/freq/<place>/error)にQoS1・retainなしでpublishする。detailはエラー種別ごとの付随値
// (tcxo_lock_failedならclk=の値)。
void mqttUplinkPushError(const char *errorType, uint32_t detail);

// ERR no_zerocross_signalを受けた時にload()から呼ぶ。mqttUplinkPushError()と同じerrorトピックに、
// type="no_zerocross_signal"・detail=0に加えてCH32V003の診断値(sc/th/oc/lco/hp)を載せる。
// hasDiag=falseなら診断値は載せない(診断値の無い行を受けた場合)。
void mqttUplinkPushNoSignalError(bool hasDiag, uint32_t sc, uint32_t th, uint32_t oc, uint32_t lco, uint32_t hp);

// CH32V003のBOOT行を(ESP8266の起動後に)新たに受けた時にload()から呼ぶ。errorトピックに
// type="ch32v_boot"・detail=clk、加えてicf/targetを載せる。1回きりのイベントなので、
// 未接続で取りこぼしてもstatusトピックのbootの累計で後から分かる。
// rstはBOOT行のrst=(リセット原因、例"por")。空文字列なら載せない(rst=を送らない古いCH32V003ファーム)。
// seenAtはBOOT行を受けたと分かった時刻(payloadのt)。MQTT未接続等で送れなければfalseを返すので、
// 呼び出し側は送れるまで再試行すること(1回きりのイベントで、ESP8266側の再送キューにも積まないため)。
bool mqttUplinkPushCh32vBoot(time_t seenAt, uint32_t clockHz, uint32_t icf, uint32_t targetSamples, const char *rst);

// statusトピック("<mqttTopicStr>/status")に載せる値。いずれもESP8266起動以降の累計(bootClk等を除く)。
struct MqttUplinkStatus {
  uint32_t uptimeSec;      // up:     ESP8266起動からの秒数(millis()基準、約49.7日で0に戻る)
  uint32_t frames;         // frames: 受理した周波数フレーム数
  uint32_t lineErrors;     // lerr:   行として解釈できなかった数
  uint32_t uartOverruns;   // uovf:   UART受信オーバーラン
  uint32_t uartRxErrors;   // uerr:   UARTフレーミングエラー等
  uint32_t rejectedTotal;  // rej:    CH32V003がノイズとして棄却したパルス数の累計
  uint32_t tcxoErrors;     // tcxo:   ERR tcxo_lock_failed行の受信数
  uint32_t noSignalErrors; // nosig:  ERR no_zerocross_signal行の受信数
  uint32_t ch32vBoots;     // boot:   BOOT行の受信数(ESP8266が受信を始める前のCH32V003起動は数えられない)
  uint32_t bootClk;        // clk/icf/target: 直近のBOOT行の値(未受信なら0)
  uint32_t bootIcf;
  uint32_t bootTarget;
  const char *bootRst;     // rst:    直近のBOOT行のリセット原因(未受信・rst=無しなら空文字列)
  uint32_t pvdLow;         // pvd:    CH32V003が報告した電源電圧低下(VDD<2.9V)の累計
  // 入力がLowだった幅(PC817のLEDが点いている時間、前回のstatusから今回まで)。lwn=0なら幅の3項目は送らない
  uint32_t lowWidthN;      // lwn:    幅を測れた周期の数
  uint32_t lowWidthAvgUs;  // lw:     平均[µs]
  uint32_t lowWidthMinUs;  // lwmin:  最小[µs]
  uint32_t lowWidthMaxUs;  // lwmax:  最大[µs]
  uint32_t lowWidthDutyX10000; // lwd: 平均÷周期×10000(周波数によらず比べるための割合)。周波数不明なら0
  uint32_t lowWidthExcluded;   // lwx:  幅を測れなかった周期の累計(ESP8266起動以降)
  // 1秒の区切りに使う時刻(NtpClock.h、DEVLOG.md 12節)
  bool     clockFromNtp;   // tsrc:  1ならTCXOの当てはめの時刻、0ならシステムの時計(当てはめがまだ無い)
  int32_t  clockDiffUs;    // tdif:  TCXOの当てはめの時刻 − システムの時計[µs](合わせ直すまでの水晶のずれ)
  int32_t  clockRatePpb;   // trate: TCXOに対する実時刻の進みの差[ppb]
  uint32_t ntpBursts;      // ntpb:  問い合わせた回数(4回で1回)
  uint32_t ntpFailed;      // ntpf:  応答が1つも使えなかった回数
  uint32_t ntpAccepted;    // ntpn:  当てはめに使った測定
  uint32_t ntpRejected;    // ntpx:  当てはめから外れて捨てた測定
  uint32_t ntpSlow;        // ntpl:  往復が直近の最短より長くて使わなかった測定
  uint32_t ntpRestarts;    // ntprs: 続けて外れたので始め直した回数
  int32_t  ntpDelayUs;     // ntpd:  最後に測った測定の往復の遅れ[µs]
  int32_t  ntpSysErrUs;    // ntps:  そのときのシステムの時計 − 測った実時刻[µs](前に合わせてから水晶でずれた分)
  int32_t  ntpResidUs;     // ntpe:  最後に使った測定の、使う前の当てはめからの外れ[µs]
  uint32_t clockSets;      // tset:  システムの時計をsettimeofday()で合わせた回数
  uint32_t ntpStepsHeld;   // ntph:  時計を合わせるのを見送った回数(合意が無い等。NtpClock.h)
  uint32_t ntpChecks;      // ntpc:  ほかの源で確かめた回数
  uint32_t ntpSwitches;    // ntpp:  当てはめに使う源を替えた回数
  uint32_t ntpPrimary;     // ntpsv: 今当てはめに使っている源(0=NICT)
  uint32_t ntpNetSuspect;  // ntpw:  NTPがどの源からもほとんど返らず、回線が怪しいとみた回数
};

// 定期的に(load()から1分おきに)呼ぶ。QoS1・retain=trueでpublishする(購読開始直後でも
// 最新の状態が分かるように)。未接続なら何もしない(次の周期で最新値を送る)。
// 構造体の値に加えて、MqttUplink.cpp自身が数えているpingの累計を載せる:
// pgr = 1回目のpingが失敗して打ち直した回数、pgx = 打ち直しも失敗してMQTTを切った回数。
// MQTTの切断の累計も載せる(MqttUplink.cppのmqttDropOtherなど): mqo = ping・WiFi以外で切れた、
// mqw = WiFiの切断・WireGuardのつなぎ直しの後に切れた、mqf = つながらずに終わった、mqr = 理由が0以外。
// heap = 今の空きヒープ、hmin = 起動してからの空きヒープの最小値、qlen = 待ち行列に溜まっている数。
void mqttUplinkPushStatus(const MqttUplinkStatus &st);
