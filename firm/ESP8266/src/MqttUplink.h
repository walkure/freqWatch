#pragma once

#include <Arduino.h>

// WireGuardトンネル越しのMQTT publishによる測定値送信を担うモジュール。
// 観測(freqCaptureRead()の結果をpush)と送信を分離しており、切断中も観測は継続、
// 再接続後にloop()側でまとめて送信する。

// setup()から一度だけ呼ぶ。ランタイム設定の読み込みとMQTTクライアントの初期設定を行う
void mqttUplinkSetup();

// onWifiGotIP()から呼ぶ。WireGuard/MQTT接続処理をloop()側に依頼するフラグを立てる
void mqttUplinkOnWifiGotIP();

// onWifiDisconnected()から呼ぶ
void mqttUplinkOnWifiDisconnected();

// loop()から毎回無条件に呼ぶ。WireGuard/MQTT再接続・死活監視・送信キューのdrainを行う
void mqttUplinkLoop();

// 測定した値をキューに積む(load()から呼ぶ)
void mqttUplinkPush(float freq, time_t ts);
