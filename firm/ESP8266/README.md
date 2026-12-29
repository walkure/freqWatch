# ESP8266 Firmware

電源周波数センサーの通信担当のファームウェアです。コアが同じESP8285でも動きます。

周波数の計測そのものは、TCXO駆動のCH32V003([../CH32V003](../CH32V003))が行います。ESP8266の役目は次のとおりです。

- CH32V003からUARTで約100msごとに届く報告(周期の累計とそのエッジの時刻)を受け取り、ESP8266の時計の1秒ごとに区切って周波数を出す(形式と区切り方は[../CH32V003/PROTOCOL.md](../CH32V003/PROTOCOL.md))
- 受け取った周波数を、WireGuardトンネル越しにMQTTブローカーへpublishする(購読して記録するのはGo側の[../../receiver](../../receiver))
  - 切断中もデータを最大約20分ぶん溜めておき、再接続後に観測時刻のまま送る
  - CH32V003の状態(再起動・エラー・電源電圧低下の回数など)も別トピックで送る
- 周波数と接続状態をキャラクタLCD(8桁×2行)に表示する
- `/metrics`(Prometheus形式)で直近の周波数を返す

トピックやペイロードの仕様、設計上の注意点は[CLAUDE.md](CLAUDE.md)、これまでの試行錯誤の記録は[DEVLOG.md](DEVLOG.md)にあります。

## errorトピック

CH32V003に起きたことを、`<接頭辞><place>/error`(本番は`power/freq/<place>/error`)に送ります。CH32V003のPython送信([../CH32V003/host](../CH32V003/host))も同じ形で送ります。

- QoS1、retainなし。後から購読しても過去のerrorは届きません。
- 周波数と違ってキューに溜めません。つながっていない間に起きたものは送られません(`ch32v_boot`だけは、送れるまで毎秒試します)。
- 時刻が合う(NTP同期)までは送りません。
- payloadはJSONで、どの種類にも次の3つがあります。

| 項目 | 内容 |
|---|---|
| `t` | 時刻(epoch秒) |
| `type` | 種類(下の表) |
| `detail` | 種類ごとの数値(下の表) |

| `type` | 送るとき | `detail` | ほかの項目 |
|---|---|---|---|
| `ch32v_boot` | CH32V003の`BOOT`行を受け取ったとき、1回 | CH32V003のクロック(Hz) | `icf`、`target`、`rst` |
| `tcxo_lock_failed` | 周波数が出ていない間に`ERR tcxo_lock_failed`が届いていれば、約1秒ごと | CH32V003が代わりに動いているクロック(HSI、Hz) | なし |
| `no_zerocross_signal` | 周波数が出ていない間に、CH32V003が信号が無いと知らせていれば(`S`行の`nosig=1`)、約1秒ごと | 常に0 | `sc`、`th`、`oc`、`lco`、`hp` |

- `ch32v_boot`は、CH32V003が起動し直したことの知らせです。
  - `t`は、ESP8266(Pythonではホスト)が`BOOT`行に気づいた時刻です。送った時刻ではありません。
  - `rst`はCH32V003のリセットの原因です。`por`(電源投入・電源断)、`pin`(NRST)、`iwdg`(ウォッチドッグ)などを`+`でつなぎます(例: `pin+iwdg`)。`BOOT`行に無ければ項目ごと省きます。
  - `icf`は入力フィルタの設定、`target`は旧形式の名残で常に0です。
  - ESP8266(Pythonではホスト)より先にCH32V003が起動していた場合、その起動は見えないので送りません。
- `tcxo_lock_failed`と`no_zerocross_signal`は、周波数が3秒以上出ていない間だけ送ります。周波数が出ている間に、乱れた行が1つ届いた程度では送りません。それはstatusの`tcxo`・`nosig`の回数にだけ出ます。
  - `tcxo_lock_failed`では、CH32V003は周波数を測りません。基板の故障です。
  - `no_zerocross_signal`の`sc`などは、本当に信号が来ていないのか判定の誤りなのかを見分けるための、CH32V003の判定値です。単位はCH32V003のタイマーのオーバーフロー回数(1回約43.7ms)です。`S`行に判定値が無かったときは省きます。
    - `sc`: 最後の有効なエッジからの経過
    - `th`: 無信号と判定する閾値(約5秒)
    - `oc`: 判定した時点のオーバーフロー回数の累計
    - `lco`: 最後の有効なエッジのときの累計
    - `hp`: 起動後に有効なエッジが1回でもあれば1
  - 意味の詳しいところは[../CH32V003/PROTOCOL.md](../CH32V003/PROTOCOL.md)にあります。

例:

```json
{"t":1798182838,"type":"ch32v_boot","detail":12000000,"icf":15,"target":0,"rst":"por"}
{"t":1798182900,"type":"no_zerocross_signal","detail":0,"sc":120,"th":114,"oc":5000,"lco":4880,"hp":1}
```

## statusトピック

機器の状態を、`<接頭辞><place>/status`(本番は`power/freq/<place>/status`)に送ります。

- QoS1、retainあり。後から購読しても一番新しい1つが届きます(`t`で古さを確かめてください)。
- ESP8266は毎分23秒に1回、NTP同期の直後にも1回送ります。CH32V003のPython送信は、時刻が合った直後に1回、その後60秒(`status_interval`)ごとに送ります(送れなかったときは毎秒試し直します)。
- 回数の項目は、ことわりの無いかぎり、送信側(ESP8266、またはPythonのスクリプト)を起動してからの累計です。WiFiやMQTTがつなぎ直しても0に戻りません。増え方を見てください。
- 時間の単位はµsです。

### ESP8266とPythonの両方にある項目

| 項目 | 内容 |
|---|---|
| `t` | 送った時刻(epoch秒) |
| `up` | 送信側を起動してからの秒数 |
| `frames` | CH32V003から受け取った報告(`R`行)の数 |
| `lerr` | 読めなかった行の数(UARTの乱れ) |
| `uovf`・`uerr` | UARTの取りこぼし(オーバーラン)・フレーミングエラーの数。Pythonでは数えられないので常に0 |
| `rej` | CH32V003が雑音として捨てたパルスの数(CH32V003の再起動をまたいで足したもの)。増えるのは入力が乱れているとき |
| `tcxo` | `ERR tcxo_lock_failed`を受け取った回数 |
| `nosig` | CH32V003が信号が無いと知らせてきた回数 |
| `boot` | CH32V003の`BOOT`行を受け取った回数(CH32V003が起動し直した回数) |
| `clk`・`icf`・`target`・`rst` | 最後の`BOOT`行の値(クロックHz、入力フィルタ、常に0、リセットの原因)。`BOOT`行を見ていなければ0と空文字列 |
| `pvd` | CH32V003の電源が2.9Vを下回った回数(CH32V003の再起動をまたいで足したもの)。増えるのは共用の3.3Vが落ち込んでいるとき |
| `lwn` | 前のstatusから今回までに、入力がLowだった幅(フォトカプラのLEDが点いていた時間)を測れた周期の数。0なら次の4つは付かない |
| `lw`・`lwmin`・`lwmax` | その幅の平均・最小・最大(µs) |
| `lwd` | 平均の幅÷周期×10000(周波数が分からなければ0)。年単位でフォトカプラが弱ると下がっていくので、その早めの知らせになる。周波数の計算には使わない |
| `lwx` | 幅を測れなかった周期の数 |

### ESP8266だけにある項目

時刻(`NtpClock`)の項目。仕組みは[CLAUDE.md](CLAUDE.md)と[DEVLOG.md](DEVLOG.md)の12節・14節にあります。

| 項目 | 内容 |
|---|---|
| `tsrc` | 1秒の区切りにCH32V003のTCXOに当てはめた時計を使っていれば1、ESP8266のシステム時計なら0 |
| `tdif` | 当てはめた時計−システム時計(µs)。システム時計が最後に合わせてからどれだけずれたか |
| `trate` | TCXOに対する実時間の進み方(ppb) |
| `ntpb`・`ntpf` | NTPの問い合わせ(4回ひとまとめ)の回数・そのうち使える返事が無かった回数 |
| `ntpn`・`ntpx`・`ntpl`・`ntprs` | 当てはめに使っている測定の数・はずれ値として捨てた数・往復が長くて使わなかった数・当てはめをやり直した回数 |
| `ntpd` | 最後の問い合わせの一番よい測定の往復時間(µs) |
| `ntps` | システム時計−その測定(µs) |
| `ntpe` | その測定の、当てはめからのずれ(µs) |
| `tset` | システム時計を合わせた回数 |
| `ntph` | 確かめられないなどの理由で時計を合わせなかった回数。ふだんは0 |
| `ntpc` | ほかのNTPサーバーと突き合わせた回数 |
| `ntpp`・`ntpsv` | 当てはめに使うサーバーを替えた回数・今使っているサーバー(0がNICT。0以外ならNICTが食い違ったか答えなかった) |
| `ntpw` | どのサーバーもほとんど答えなかった回数(回線を疑う) |

接続の項目。

| 項目 | 内容 |
|---|---|
| `pgr` | ブローカーへのpingの1回目が失敗して、5秒後に打ち直した回数 |
| `pgx` | 打ち直しも失敗して、MQTTを切ってつなぎ直した回数 |
| `mqo` | つながっていたMQTTが、pingの見張りでもWiFiの切断でもなく切れた回数(受信タイムアウト・ブローカーからの応答切れ・ブローカー側から閉じた) |
| `mqw` | つながっていたMQTTが、WiFiの切断・WireGuardのつなぎ直しの後に切れた回数 |
| `mqf` | MQTTの接続を始めたが、つながらずに終わった回数 |
| `heap`・`hmin` | 今の空きヒープ・起動してからの最小値(バイト) |
| `qlen` | 送れずに溜まっている値の数(最大1200) |
| `mqr` | ブローカーが接続を断ったなど、MQTTのライブラリが理由を返した回数。ふだんは0 |

Pythonだけにある項目は[../CH32V003/host/README.md](../CH32V003/host/README.md)にあります。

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
