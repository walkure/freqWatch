# ESP32 Firmware

ESP32で周波数監視をするファームウェアです。測った周波数を1秒ごとに、WireGuardトンネル越しのMQTTでブローカーへ送ります。

## build

PlatformIO(`framework = espidf`、ESP-IDF 5.5.3)でビルドします。

```
pio run -e esp32dev
pio run -e esp32dev -t upload --upload-port COMx
pio device monitor -p COMx -b 115200
```

- sdkconfigを変えるときは`sdkconfig.defaults`に書きます。生成される`sdkconfig.esp32dev`はgitに入れていません(`sdkconfig.defaults`を変えたら消してから作り直してください)。
- mDNSはESP-IDFのコンポーネントマネージャーで取ります(`src/idf_component.yml`、版は`dependencies.lock`)。
- esptoolが`No module named 'intelhex'`で止まったら、PlatformIOのPython環境に入れてください(`~/.platformio/penv/Scripts/python -m pip install intelhex`)。
- Arduino版は`6676593`にあります。

## config

`src/const.cpp-dist`をコピーして`src/const.cpp`を作り、WiFi・WireGuard・MQTTの設定を入れてください(`const.cpp`はgitignore対象です)。

- `device_id`: 機器ID。MQTTのtopicは`<mqtt_topic_prefix><device_id>`(例: `power/freq/kyoto-esp32`)、clientIdは`freq-esp32-<device_id>`になります。どのplaceとして記録するかはreceiver側の設定で決めます。
- WireGuardの鍵は、ESP8266など他の機器とは別のものにしてください。同じ鍵の機器が同時に動くと、ピアのendpointが入れ替わり続けて通信が不安定になります。
- 試験用の機器は`mqtt_topic_prefix`を`test/freq/`にすると、本番のreceiverには記録されません。

周波数パルスの入力はGPIO34(`captures.cpp`の`CAPTURE_GPIO`)、LCD(AQM1602)のI2CはSDA=21・SCL=22です。

## しくみ

- 測定(`main.cpp`の`app_main`): MCPWMのキャプチャで立ち下がりの間隔を数え、実時刻の秒が変わるたびに直前の1秒を締めます。公称周波数±6Hzに入る間隔だけを使い、周波数×10000の整数で扱います(浮動小数点を通さない)。
- 送信(`MqttUplink.cpp`の`uplink`タスク): WireGuardの(再)接続、ping監視、送信待ちキューの送信。MQTTの通信はesp-mqttのタスクが行い、切れたら自分でつなぎ直します。
- WireGuardのライブラリの呼び出しは`tcpip_api_call()`でlwIPのタスクに実行させます(lwIPのコアロックが無効なため)。WireGuardの受信・タイマーはlwIPのタスクで動くので、そのスタックを`sdkconfig.defaults`で6144バイトにしています。毎分0秒に、各タスクのスタックの残りの最小値をシリアルに出します。

## MQTT

topic・payloadはESP8266ファームと同じ契約です(`../ESP8266/CLAUDE.md`の「MQTT contract」)。

- payload: JSON `{"t": <epoch秒>, "f": <周波数、小数4桁>}`。`t=N`は実時刻の区間[N-1, N]の測定値です。
- QoS1・retain=true・cleanSession=false。
- 範囲内のパルスが無かった秒、NTPで時刻が合う前の秒、1秒ちょうどにならなかった区間(時計が跳んだときなど)は送りません。
- 切断中の測定値は最大300件(約5分)まで溜めておき、つながり直したら元の`t`のまま送ります。
- ブローカーへのping(毎分7秒・37秒)が続けて失敗したら、WireGuardのハンドシェイクをやり直し、MQTTをつなぎ直させます。送信が10分間うまくいかなければ再起動します。

ESP8266ファームと違い、status/errorのサブトピックは送りません。

`/metrics`(Prometheus形式)は今までどおり端末から直接返します。

## LCDライブラリについて

オリジナルは[キャラクタLCD表示用ライブラリ](http://www.inoshita.jp/freo/view/396)にあります。ESP-IDFのI2Cドライバで動くように書き換えています。

## 回路図例

![esp32_schematics](https://user-images.githubusercontent.com/1270667/155331256-906107e5-818b-4b90-8b88-3d23f6a1c457.png)
