#pragma once

#include <Arduino.h>
#include <time.h>

// WireGuardトンネル越しのMQTT publishで測定値を送るモジュール。ESP8266ファーム
// (../ESP8266/src/MqttUplink.cpp)の移植で、topic/payloadの契約も同じ
// (../ESP8266/CLAUDE.mdの「MQTT contract」)。観測(mqttUplinkPush())と送信を分けてあり、
// 切断中も観測を積んでおき、つながったらmqttUplinkLoop()がまとめて送る。
//
// ESP32ではWiFiのイベント・AsyncTCP(MQTTのコールバック)・lwIP・pingがそれぞれ別のタスクで動く。
// それらのコールバックではフラグを立てるだけにして、実際の処理はloop()のタスクで行う。

// time()がNTP同期済みの正しいepochを返しているか(2023-11以降の値だけを正しいとみなす)
constexpr time_t MIN_VALID_EPOCH = 1700000000;
inline bool epochValid(time_t t) {
  return t >= MIN_VALID_EPOCH;
}

// setup()から一度だけ呼ぶ(WiFi.begin()より前)
void mqttUplinkSetup();

// loop()から毎回呼ぶ。WireGuard/MQTTの(再)接続・ping監視・送信キューのdrainを行う
void mqttUplinkLoop();

// 1秒ぶんの測定値をキューに積む。tsはその1秒[ts-1, ts]の終わりの実時刻(epoch秒)。
// freqX10000は周波数を10000倍した整数(payloadの"f"は小数4桁で出す)
void mqttUplinkPush(uint32_t freqX10000, time_t ts);

// MQTTブローカーに接続中か(LCD表示用)
bool mqttUplinkConnected();

// 送信待ちの件数(LCD表示用)
size_t mqttUplinkQueueLength();

// 最後に送信が順調だと確かめられた(PUBACKを受けた、またはMQTT接続中で送るものが無い)時刻のmillis()
uint32_t mqttUplinkLastHealthyMs();
