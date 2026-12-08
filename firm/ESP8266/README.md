# ESP8266 Firmware

電源周波数センサーの通信担当のファームウェアです。コアが同じESP8285でも動きます。

周波数の計測そのものは、TCXO駆動のCH32V003([../CH32V003](../CH32V003))が行います。ESP8266の役目は次のとおりです。

- CH32V003からUARTで約100msごとに届く報告(周期の累計とそのエッジの時刻)を受け取り、ESP8266の時計の1秒ごとに区切って周波数を出す(形式と区切り方は[../CH32V003/PROTOCOL.md](../CH32V003/PROTOCOL.md))
- 受け取った周波数を、WireGuardトンネル越しにMQTTブローカーへpublishする(購読して記録するのはGo側の[../../receiver](../../receiver))
  - 切断中もデータを最大約5分ぶん溜めておき、再接続後に観測時刻のまま送る
  - CH32V003の状態(再起動・エラー・電源電圧低下の回数など)も別トピックで送る
- 周波数と接続状態をキャラクタLCD(8桁×2行)に表示する
- `/metrics`(Prometheus形式)で直近の周波数を返す

トピックやペイロードの仕様、設計上の注意点は[CLAUDE.md](CLAUDE.md)、これまでの試行錯誤の記録は[DEVLOG.md](DEVLOG.md)にあります。

## build

[PlatformIO](https://platformio.org/) でビルドできます。

## config

`src/config-cpp.dist`をコピーして`src/config.cpp`を作り、WiFiのSSID、WireGuardの鍵、MQTTの接続情報などを入れてください。`config.cpp`はgitの管理対象外です。

## 配線

- CH32V003のTX → ESP8266のRXD(UART0、74880bps)
- LCD(I2C): SDA=GPIO5、SCL=GPIO14

ESP8266へ書き込むときは、CH32V003のTX線をRXDから外してください。

## LCDライブラリについて

オリジナルは[キャラクタLCD表示用ライブラリ](http://www.inoshita.jp/freo/view/396)にあります。

## 回路図例

以前の構成(ESP8266のGPIO12にゼロクロスのパルスを直接入れて、ESP8266自身が周波数を測っていた頃)の回路図です。

![schematic.png](https://user-images.githubusercontent.com/1270667/169705496-27c31516-46e5-45e6-a244-8673f12e2baf.png)

## 使用ライブラリ

- [ESPAsyncTCP](https://github.com/walkure/ESPAsyncTCP)(フォーク、下記参照)
- [ESP Async WebServer](https://github.com/me-no-dev/ESPAsyncWebServer)
- [async-mqtt-client](https://github.com/walkure/async-mqtt-client)(フォーク)
- [esp_wireguard](https://github.com/walkure/esp_wireguard)(フォーク、内容はCLAUDE.md参照)
- [ArduinoJson](https://arduinojson.org/)
- [ESP8266-ping](https://github.com/bluemurder/ESP8266-ping)

### ライブラリのバグについて

#### ESPAsyncTCP

オリジナルには、正常に送信完了できなかった場合の処理にバグがあって、いちど正常に送信できないと挙動が怪しくなる。長期間運用するには辛いので、オリジナルの使用はおすすめできない。

- <https://github.com/serek4/ESPAsyncTCP>
- <https://github.com/walkure/ESPAsyncTCP>
