#pragma once
#include <stdint.h>

// 値は src/const.cpp(gitignore対象、src/const.cpp-distをひな形にする)で定義する

extern const char *wifi_ssid;
extern const char *wifi_passwd;

// 機器ID。MQTTのtopic末尾とclientIdに使う(receiver側の設定で機器ID→placeを対応付ける)
extern const char *device_id;

// --- WireGuard ---
extern const char *wg_private_key;
extern const char *wg_preshared_key; // 空文字列なら事前共有鍵を使わない
extern const char *wg_peer_public_key;
extern const char *wg_endpoint_host;
extern const uint16_t wg_endpoint_port;
extern const char *wg_local_address;
extern const char *wg_netmask;

// --- MQTT(ブローカーにはWireGuardトンネル内のアドレスで接続する) ---
extern const char *mqtt_broker_tunnel_ip;
extern const uint16_t mqtt_broker_port;
extern const char *mqtt_username; // 空文字列ならMQTTの認証なし
extern const char *mqtt_password;
extern const char *mqtt_topic_prefix; // 本番は"power/freq/"
