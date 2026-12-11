# ESP32 Firmware

ESP32で周波数監視をするファームウェアです。測った周波数を1秒ごとに、WireGuardトンネル越しのMQTTでブローカーへ送ります。

## build

PlatformIO でビルドできるはず。

## config

`src/const.cpp-dist`をコピーして`src/const.cpp`を作り、WiFi・WireGuard・MQTTの設定を入れてください(`const.cpp`はgitignore対象です)。

- `device_id`: 機器ID。MQTTのtopicは`<mqtt_topic_prefix><device_id>`(例: `power/freq/kyoto-esp32`)、clientIdは`freq-esp32-<device_id>`になります。どのplaceとして記録するかはreceiver側の設定で決めます。
- WireGuardの鍵は、ESP8266など他の機器とは別のものにしてください。同じ鍵の機器が同時に動くと、ピアのendpointが入れ替わり続けて通信が不安定になります。
- 試験用の機器は`mqtt_topic_prefix`を`test/freq/`にすると、本番のreceiverには記録されません。

周波数パルスの入力は無邪気にGPIO34(`mcpwm_gpio_init()`の引数)にしていますが、変えても行けるはず。

## MQTT

topic・payloadはESP8266ファームと同じ契約です(`../ESP8266/CLAUDE.md`の「MQTT contract」)。

- payload: JSON `{"t": <epoch秒>, "f": <周波数、小数4桁>}`。`t=N`は実時刻の区間[N-1, N]の測定値です。
- QoS1・retain=true・cleanSession=false。
- 範囲内のパルスが無かった秒と、NTPで時刻が合う前の秒は送りません。
- 切断中の測定値は最大300件(約5分)まで溜めておき、つながり直したら元の`t`のまま送ります。
- ブローカーへのpingが続けて失敗したら、MQTTを切ってWireGuardのハンドシェイクをやり直します。送信が10分間うまくいかなければ再起動します。

ESP8266ファームと違い、status/errorのサブトピックは送りません。

`/metrics`(Prometheus形式)は今までどおり端末から直接返します。

## LCDライブラリについて

オリジナルは[キャラクタLCD表示用ライブラリ](http://www.inoshita.jp/freo/view/396)にあります。

## 回路図例

![esp32_schematics](https://user-images.githubusercontent.com/1270667/155331256-906107e5-818b-4b90-8b88-3d23f6a1c457.png)
