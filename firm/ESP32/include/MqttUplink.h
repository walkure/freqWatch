#pragma once

#include <stddef.h>
#include <stdint.h>
#include <time.h>

// WireGuardトンネル越しのMQTT publishで測定値を送るモジュール。topic/payloadの契約はESP8266ファームと
// 同じ(../ESP8266/CLAUDE.mdの「MQTT contract」)。測定(mqttUplinkPush())と送信を分けてあり、
// 切断中も測定値を積んでおき、つながったら送信タスクがまとめて送る。
//
// 送信タスク(uplink)がWireGuardの(再)接続・ping監視・キューの送信を受け持つ。MQTTの通信自体は
// esp-mqttのタスクが行う(切れたら自動でつなぎ直す)。測定のタスクは通信に待たされない。
//
// 電波を出すのは、なるべく実時刻の各秒の+0.25〜0.7秒に寄せる。1秒の区切りは秒の変わり目の前後0.2秒の
// エッジに直線を当てはめて決めるので、その間に送信の電流で入力のエッジが動かないようにするため
// (DEVLOG.mdの「送信のタイミング」)。

// time()がNTP同期済みの正しいepochを返しているか(2023-11以降の値だけを正しいとみなす)
constexpr time_t MIN_VALID_EPOCH = 1700000000;
inline bool epochValid(time_t t) {
  return t >= MIN_VALID_EPOCH;
}

// wifiStart()の後に一度だけ呼ぶ。送信タスクを始める
void mqttUplinkStart();

// 1秒ぶんの測定値をキューに積む。tsはその1秒[ts-1, ts]の終わりの実時刻(epoch秒)。
// freqX10000は周波数を10000倍した整数(payloadの"f"は小数4桁で出す)
void mqttUplinkPush(uint32_t freqX10000, time_t ts);

// MQTTブローカーに接続中か(LCD表示用)
bool mqttUplinkConnected();

// statusトピック(retain=true)に送るJSONを渡す。送るまでに次が来たら新しい方だけを送る
void mqttUplinkPushStatus(const char *json);

// errorトピック(retain=false)に送るJSONを渡す。キューに積まず、送るまでに次が来たら新しい方だけを送る
// (エラーの状態が続く間は毎秒呼ばれるので、取りこぼしても次の秒に送られる。ESP8266と同じ)
void mqttUplinkPushError(const char *json);

// 前の回のログ(BootLog)を、power/freq-bootlog/<機器ID>/0〜7にretainで分けて送る。1回だけ呼ぶ。
// dataは送り終わるまで書き換えない。headerは各部分の1行目に付ける(起動の時刻・リセットの理由など)
void mqttUplinkPushBootlog(const char *header, const char *data, size_t len);

// 送信待ちの件数(LCD表示用)
size_t mqttUplinkQueueLength();

// 送信が順調だと最後に確かめられた(PUBACKを受けた、またはMQTT接続中で送るものが無い)時刻からの経過ミリ秒
uint32_t mqttUplinkUnhealthyMs();
