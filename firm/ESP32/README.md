# ESP32 Firmware

ESP32で周波数監視をするファームウェアです。測った周波数を1秒ごとに、WireGuardトンネル越しのMQTTでブローカーへ送ります。

## build

PlatformIO(`framework = espidf`、ESP-IDF 5.5.3)でビルドします。

```
pio run -e esp32dev
pio run -e esp32dev -t upload --upload-port COMx
pio device monitor -p COMx -b 115200
```

- パーティション表はアプリ1.5MB+コアダンプ64KB(`partitions_singleapp_large_coredump.csv`)です。`pio run -t upload`はパーティション表も書きます。esptoolで直接書くときも`0x8000`に`partitions.bin`を書いてください。
- sdkconfigを変えるときは`sdkconfig.defaults`に書きます。生成される`sdkconfig.esp32dev`はgitに入れていません(`sdkconfig.defaults`を変えたら消してから作り直してください)。
- mDNSはESP-IDFのコンポーネントマネージャーで取ります(`src/idf_component.yml`、版は`dependencies.lock`)。
- esptoolが`No module named 'intelhex'`で止まったら、PlatformIOのPython環境に入れてください(`~/.platformio/penv/Scripts/python -m pip install intelhex`)。
- Arduino版は`a144d4a`にあります。
- `EdgeWindower`・`EdgeFilter`(ESP-IDFに依存しない部分)のテストは`pio test -e native`でPC上で走ります。
- 試したこと・やめたことの記録は[DEVLOG.md](DEVLOG.md)にあります。

## config

`src/const.cpp-dist`をコピーして`src/const.cpp`を作り、WiFi・WireGuard・MQTTの設定を入れてください(`const.cpp`はgitignore対象です)。

- `device_id`: 機器ID。MQTTのtopicは`<mqtt_topic_prefix><device_id>`(例: `power/freq/kyoto-esp32`)、clientIdは`freq-esp32-<device_id>`になります。どのplaceとして記録するかはreceiver側の設定で決めます。
- WireGuardの鍵は、ESP8266など他の機器とは別のものにしてください。同じ鍵の機器が同時に動くと、ピアのendpointが入れ替わり続けて通信が不安定になります。
- 試験用の機器は`mqtt_topic_prefix`を`test/freq/`にすると、本番のreceiverには記録されません。

周波数パルスの入力はGPIO34(`captures.cpp`の`CAPTURE_GPIO`)、LCD(AQM1602)のI2CはSDA=21・SCL=22です。

## しくみ

- 測定(`captures.cpp`の割り込み、`main.cpp`の`app_main`、`EdgeWindower.cpp`)
  - MCPWMのキャプチャで立ち下がりを捉え、エッジ1本ごとに時刻を記録します。13ms未満の間隔のエッジ(ノイズのパルス)は捨て、30msより空いたら区間を変えます。
  - 実時刻の各秒Nについて、Nに一番近いエッジの前後12本(約±0.2秒)に直線を当てはめ、直線の上でちょうど秒Nの位置を1秒の区切りにします。直線から50µs以上離れたエッジは外して当て直します。区切りのエッジ1本のずれが値にそのまま出ないようにするためです(MEASUREMENT_NOTES.md)。
  - 秒Nの値は、区切りの後ろのエッジが揃う約0.22秒後に決まります。周波数は×10000の整数で扱います(浮動小数点を通さない)。
- 送信(`MqttUplink.cpp`の`uplink`タスク): WireGuardの(再)接続、ping監視、送信待ちキューの送信。MQTTの通信はesp-mqttのタスクが行い、切れたら自分でつなぎ直します。
- WireGuardのライブラリの呼び出しは`tcpip_api_call()`でlwIPのタスクに実行させます(lwIPのコアロックが無効なため)。WireGuardの受信・タイマーはlwIPのタスクで動くので、そのスタックを`sdkconfig.defaults`で6144バイトにしています。毎分0秒に、各タスクのスタックの残りの最小値をシリアルに出します。

## MQTT

topic・payloadはESP8266ファームと同じ契約です(`../ESP8266/CLAUDE.md`の「MQTT contract」)。

- payload: JSON `{"t": <epoch秒>, "f": <周波数、小数4桁>}`。`t=N`は実時刻の区間[N-1, N]の測定値です。
- QoS1・retain=true・cleanSession=false。
- 区切りが作れなかった秒(信号断の前後、区切りのエッジが周期の数と合わないほどずれた秒)と、NTPで時刻が合う前の秒は送りません。値を作って埋めることはしません。再起動(パニック・`esp_restart()`)をまたいで引き継いだ時刻は、再起動の間を誤差約1%のRC発振器で数えたものなので捨て、電源を入れたときと同じく最初の時刻合わせまで送りません。
- 切断中の測定値は最大300件(約5分)まで溜めておき、つながり直したら元の`t`のまま送ります。
- ブローカーへのping(毎分7秒・37秒の+0.3秒から4発)が続けて失敗したら、WireGuardのハンドシェイクをやり直し、MQTTをつなぎ直させます。送信が10分間うまくいかなければ再起動します。
- 電波を出すのは、なるべく各秒の+0.25〜0.7秒に寄せます。区切りの当てはめに使うエッジ(秒の変わり目の前後0.2秒)が、送信の電流で動かないようにするためです(DEVLOG.mdの8節)。

### status・error

ESP8266ファームと同じサブトピックに送ります。ただし中身の形はESP32独自です。ESP8266の[README](../ESP8266/README.md)の表をそのまま当てはめないでください。

- ESP32にはCH32V003もUARTも無いので、`ch32v_boot`・`tcxo_lock_failed`や、`frames`・`lerr`・`boot`・`pvd`・`lw*`・`tsrc`などは送りません。
- 同じ名前の項目は、ESP8266と同じ意味にしています。ESP8266と意味が違うものには、ESP8266に無い名前を付けました(`esprst`・`nosigs`・`ntpsyn`・`ntpofs`・`ntppend`)。
  - `rej`は、どちらも入力の雑音として捨てたものの数です。ESP8266ではCH32V003が捨てたパルス、ESP32では13ms未満の間隔で来たエッジです。
- `no_zerocross_signal`の`detail`は常に0で、ESP8266の`sc`・`th`などの判定値は付きません。

- error: `<topic>/error`、QoS1・retain=false。最後のエッジから1.5秒以上空いている間、毎秒`{"t", "type": "no_zerocross_signal", "detail": 0}`を送ります。
  - Wi-Fiが切れてつなぎ直したら、1回`{"t", "type": "wifi_disconnect", "detail": 切れた理由, "at": 切れた時刻, "n": 切れた回数}`を送ります。`detail`はESP-IDFの`wifi_err_reason_t`の番号(8: 自分から切った、200: ビーコンが届かない、など)、`at`はepoch秒(時刻が合う前なら0)です。送る前に次が切れたら、新しい方だけを送ります(`no_zerocross_signal`とも同じ枠を使うので、重なると片方が落ちます。`wdisn`で数は分かります)。
- status: `<topic>/status`、QoS1・retain=true。毎分23秒(とNTPで時刻が合った最初の秒)に送ります。
  - `t`、`up`(起動からの秒)、`esprst`(ESP32自身のリセットの理由: `poweron`・`sw`・`panic`・`task_wdt`・`brownout`など)、`rssi`(dBm)、`heap`・`heapmin`(空きヒープの今の値と最小値、バイト)
  - 入力: `edges`(採ったエッジ)、`rej`(13ms未満で捨てたエッジ)、`segs`(区間を始めた回数)、`eovf`(リングバッファが一杯で捨てたエッジ)、`nosigs`(信号が無かった秒)
  - 区切り: `wout`(出した秒)、`wnob`(区切りにできるエッジが無かった秒)、`wseg`(前の区切りと区間が違った秒)、`wtail`・`whead`(区切りのエッジが区間の最後・最初だった秒)、`wedge`(区切り間の長さが周期の数と合わなかった秒)、`wfitd`(当てはめで外したエッジ)、`wfitx`(外しきれず当てはめをあきらめた区切り)、`witpx`(補間した窓の長さが1秒から外れた秒)、`woffr`(時刻の対応づけをやり直した回数)、`wtrim`(溜めきれずに捨てたエッジ)、`wrst`(時計が飛んで区切り直した回数)
  - SNTP: `ntpsyn`(合わせた回数)、`ntpa`(最後に合わせてからの秒、まだなら−1)、`ntpofs`(最後に合わせたときの、サーバの時刻−自分の時計、µs。初回は約0)、`ntppend`(`adjtime()`でまだ合わせ終わっていない量、µs)、`ntpsv`(最後に返事をしたNTPサーバの番号。`ntp.jst.mfeed.ad.jp`・`ntp.nict.jp`・`time.google.com`の順に0・1・2、まだなら−1)、`ntpip`(そのサーバのアドレス、まだなら空)
  - `mq`(送信待ちの件数)、`wcon`(Wi-FiでIPを取った回数)、`wdisn`・`wdisr`・`wdist`(つながっていたWi-Fiが切れた回数、最後に切れた理由(`wifi_err_reason_t`)、その時刻(epoch秒)。まだなら0。つなぎ直しの試行の失敗は数えない)、`stit`・`smqtt`・`supl`・`smain`(lwIP・esp-mqtt・uplink・測定の各タスクのスタックの残りの最小値、バイト)
  - 回数の項目は起動からの累計です(再接続では0に戻りません)。増え方を見てください。

### 前の回のログ(bootlog)

UARTをつないでいなくても再起動の前の様子が分かるように、ESP_LOGの出力と毎分の短い記録(`M <t> up= q= wcon= wdisn= rssi= heap=`)を、リセットしても消えないRTCのメモリに4KBぶん残しています。起動して時刻が合ったら、前の回の分を`power/freq-bootlog/<機器ID>/0`〜`/7`にretain・QoS1で分けて送ります(各部分の1行目は`# part i/n boot=<起動のepoch秒> esprst=<この回のリセットの理由> sent=<送ったepoch秒>`。使わない番号は空にします)。受け手が購読する`power/freq/#`の外に置いたのは、受け手が知らないサブトピックをログに文句として出すためです。

- 残るのは、ファーム自身の再起動(`esp_restart()`、パニック、ウォッチドッグ)のときだけです。電源の入れ直しとENからのリセット(書き込み後の自動リセットを含む)では消え、何も送りません(retainの前の分が残ります)。
- パニックの表示はESP_LOGを通らないので残りません。代わりに、パニックのときESP-IDFがフラッシュの`coredump`パーティション(64KB)に書くコアダンプを次の起動で読み、`PANIC task=<タスク> pc=<PC> cause=<例外の番号> vaddr=<番地> elf=<elfのSHA256の先頭> bt=<バックトレース>`の1行を前の回のログの先頭に付けます(読んだらコアダンプは消します)。バックトレースは、そのときのビルドの`.pio/build/esp32dev/firmware.elf`で`xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf <アドレス>`にかけると関数と行が分かります。
- 中身はUARTのログと同じなので、Wi-Fiの接続先の名前などが含まれます。

測定値の性質(水晶の誤差、1秒ごとのノイズ、Arduino版の窓のずれ)と、他の基板と比べるときの注意は[MEASUREMENT_NOTES.md](MEASUREMENT_NOTES.md)にまとめています。

`/metrics`(Prometheus形式)は今までどおり端末から直接返します。

## LCDライブラリについて

オリジナルは[キャラクタLCD表示用ライブラリ](http://www.inoshita.jp/freo/view/396)にあります。ESP-IDFのI2Cドライバで動くように書き換えています。

## 回路図例

![esp32_schematics](https://user-images.githubusercontent.com/1270667/155331256-906107e5-818b-4b90-8b88-3d23f6a1c457.png)
