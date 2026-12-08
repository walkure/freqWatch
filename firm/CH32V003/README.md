# CH32V003 Firmware(電源周波数センサー)

商用電源の周波数を測る、freq_recvの計測の中心になるファームウェアです。
CH32V003(RISC-V)が、TCXO(温度補償水晶発振器)を基準にゼロクロスパルスのエッジの時刻を測り、約100msごとに「周期の累計」と「そのエッジの時刻」をUARTで送ります。周波数の計算と1秒の区切りは、受け手(ESP8266やPython送信)が自分の時計で行います。

```
AC → ゼロクロス検出(フォトカプラ) → CH32V003(このファーム) → UART → ESP8266 → WireGuard/MQTT → receiver
```

- 時間の計測はこのファームが行います。受け手は、送られた周期の数と時刻の差から、整数の割り算1回で周波数を出します。
- 受け手はESP8266([../ESP8266](../ESP8266))か、Raspberry Piなどで動かすPython送信([host/](host/README.md))です。どちらも自分の秒で区切った値に時刻を付けて、MQTTで送ります。
- ESP8266も新しい形式に対応し、2026-12-05から本番で動いています([PROTOCOL.md](PROTOCOL.md)「移行の順」)。
- 記録とグラフ化はGo側の[../../receiver](../../receiver)が行います。

## 計測のしくみ

- **基準クロック:** 12MHzのTCXO(ECS-TXO-3225-120-TR、±2.5ppm)をCH32V003のクロック入力(PA1)に直接入れ、PLLを通さずにシステムクロックとして使います。周波数の精度は、このTCXOの精度で決まります。
- **周期の測定:** ゼロクロスパルスの立ち上がりエッジを、TIM2の入力キャプチャで記録します(1.5MHzでカウント、60Hzの1周期は約25,000カウント)。
- **累計報告:** 有効なエッジが途切れずに続いている間を1つの区間とし、区間の最初のエッジからの周期の数を数えます。6周期(60Hzで100ms)ごとに、区間の番号・周期の数・そのエッジの時刻を送ります。
  - 受け手は同じ区間の2つの報告から、周期の数の差÷時刻の差で周波数を出します(レシプロカル計測)。CH32V003は割り算をしません。
  - 起動したとき、信号が途切れたとき、有効なパルスの間隔が30msを超えたとき(パルスが欠けたとき)は、区間を張り直して番号を1増やします。受け手は区間をまたいで計算しません。
  - ACを抜き差ししたときに時刻がずれやすいエッジ(信号が戻った最初のパルス、切れる直前のパルス)は、受け手が1秒の区切りに使わないようにしています([PROTOCOL.md](PROTOCOL.md)「抜き差し・瞬断への対策」)。
- **ノイズの除去:**
  - 入力キャプチャのデジタルフィルタは最長の窓(約25.6µs)にしています。
  - 直前の有効なエッジから13ms未満で来たエッジはノイズとして捨て、その累計を状態行で報告します。50Hzの半周期(10ms)の少し後に出る余計なパルスも捨てられるよう、10msから広げました([PROTOCOL.md](PROTOCOL.md)「50Hzでの4.9日の記録」)。
- **TCXOが起動しない場合:** 内蔵の発振器(精度が数%)で測った値を送らないよう、周波数は測らずにエラー行だけを送り続けます。

## 出力(UART)

- 74880bps、8N1、送信のみ。ESP8266はハードウェアUART0で受けるので、ESP8266のROMブートローダと同じ速度にしています。
- 次の行を送ります。

  | 行 | いつ送るか |
  |---|---|
  | `R <区間の番号> <周期の数> <時刻> <チェックサム>` | 6周期ごと(60Hzで約100ms)。例: `R 3 120 4294967295 5F` |
  | `S rej=… pvd=… rovr=… nosig=… <チェックサム>` | 約1秒ごと。棄却したパルスの累計、電源電圧が2.9Vを下回った回数、送れなかった報告の数、ゼロクロスパルスが5秒以上来ていないか。来ていないときは判定に使った値も付けます。パルスが来ていれば、入力がLowだった幅の集計(`lwn`/`lws`/`lwmin`/`lwmax`、フォトカプラの劣化の見張り用)も付けます |
  | `BOOT clk=… icf=… target=0 rst=… tick=… rep=…` | 起動したとき1回。`rst=`はリセットの原因(`por`=電源投入/電圧低下、`pin`=リセットピン など)、`tick=`は時刻の単位(Hz) |
  | `ERR tcxo_lock_failed clk=…` | TCXOが起動しなかったとき、1秒ごと(周波数は測らない) |

正確な仕様(チェックサムの計算、各値の意味、受け手での1秒の区切り方)は[PROTOCOL.md](PROTOCOL.md)にあります。
ESP8266はこれらの行をMQTTのstatus/errorトピックに転送するので、組み込んだ後もCH32V003の状態をリモートで確認できます([../ESP8266/CLAUDE.md](../ESP8266/CLAUDE.md)の「MQTT契約」)。

## ハードウェア

本番はCH32V003J4M6(SOP8)、開発用にはCH32V003F4P6(TSSOP20)を使います。ソースコードは共通です。

J4M6を載せた基板は2種類あります。ファームは同じで、書き込み方(下の「書き込み」)と入力回路が違います。

| 基板 | 送り先 | 入力回路 | CH32V003の3.3V |
|---|---|---|---|
| ESP8266基板 | 同じ基板のESP8266(MQTT) | トランスで降圧、TLP521(ランクGB)、プルアップ10kΩ | ESP8266と共通(大きなコンデンサ付き)。運用中はACから。書き込み時はWCH-LinkEの3.3V出力からも動かせる |
| PC817基板 | Raspberry PiのPython送信(`host/`) | 抵抗で降圧(33kΩ×3+470Ω×2、逆向きに10D1)、PC817(ランクC)、プルアップ10kΩ。2026-12に0.22µFのコンデンサ降圧から変更([BRINGUP_LOG.md](BRINGUP_LOG.md) 6節) | 送り先のUART接続から(作業机ではCH340のUSBシリアル。抜けるとCH32V003が`rst=por`で再起動する) |

J4M6のピン:

| Pin | 信号 | 用途 |
|---|---|---|
| 1 | PA1(OSCI) | TCXO 12MHzの出力を直結 |
| 2 | VSS | GND |
| 3 | PA2(OSCO) | 未接続 |
| 4 | VDD | 3.3V |
| 5 | PC1 | 未使用 |
| 6 | PC2 | ゼロクロスパルス入力(TIM2 CH2) |
| 7 | PC4 | 未使用 |
| 8 | PD5(USART1 TX) / PD1(SWIO) | UART出力 → ESP8266のRXD |

- **ゼロクロス入力:** オープンコレクタのフォトトランジスタと外付けのプルアップ抵抗でつなぎます。内部プルアップは使いません。
- **Pin8の兼用:** J4M6ではUARTの出力ピンが書き込み用のSWIOと同じピンです。ファームが動いている間はSWDで接続できないので、電源を入れ直した直後の2秒の間に書きます(下の「書き込み」)。F4P6ではこの2つが別ピンなので、この制約はありません。
- **電源(ESP8266基板):** 3.3VはESP8266と共通です。ESP8266がWiFiで送信すると3.3Vが落ち込むことがあり、深く落ちるとCH32V003がリセットされるので、状態行の`pvd`と`BOOT rst=por`で電圧低下を監視しています(電源まわりの調査は[../ESP8266/DEVLOG.md](../ESP8266/DEVLOG.md) §5)。

F4P6のピン配置と、ピンを決めた経緯は[SETUP.md](SETUP.md)の2節にあります。

## ビルド

[PlatformIO](https://platformio.org/)と、CH32V用のコミュニティ版プラットフォームを使います。

```sh
pio pkg install -g -p https://github.com/Community-PIO-CH32V/platform-ch32v.git   # 初回のみ

pio run                              # 本番のJ4M6向け(既定)
pio run -e genericCH32V003F4P6       # 開発ボードのF4P6向け
```

TCXO以外の発振器をつなぐ場合は、`platformio.ini`の`HSE_VALUE`を実際の周波数に変えてください。この値がずれると、周波数の値がそのぶん比例してずれ、UARTの速度もずれます。

デバッグ用のビルド(本番には書かない。`platformio.ini`):

| env | 中身 |
|---|---|
| `rejtrig` | ノイズとして棄却したエッジでPC4(Pin7)をHighにする(`REJECT_TRIG`)。オシロで棄却パルスを捉える用 |
| `inmirror` | PC2(Pin6)の入力値をPC4(Pin7)に写すだけ(`INPUT_MIRROR`)。計測もUARTも動かない。入力のしきい値の測定([BRINGUP_LOG.md](BRINGUP_LOG.md) 6.2節)と、ロジアナでの入力波形の記録(同6.3節)に使った |

## 書き込み

WCH-LinkEを使います(Windowsのドライバの入れ方は[SETUP.md](SETUP.md)の8節)。

J4M6では、UARTの出力ピンとSWIOが同じPin8です。ファームが動き出すとPin8をUARTとして駆動し続けるので、そのままではSWDでつながりません。
そこでファームは、**起動してから2秒(`SWIO_WINDOW_MS`)の間はUARTを有効にせず、Pin8をSWIOのままにしています**。**基板の電源を入れ直して、この2秒の間に書き込みを始める**のが基本の手順です。

- 2秒の窓を作ったのは、本番に近い基板(3.3VをESP8266と共有し、大きなコンデンサが付いている)では、下の`recover_swio`で消去できなかったからです(2026-11-25、[BRINGUP_LOG.md](BRINGUP_LOG.md) 5.3節)。WCH-LinkEが電源を切っている間もコンデンサが3.3Vを保ち、CH32V003がリセットされない。それでも`recover_swio`は「成功」と表示する(2026-12-05にも同じことが起きた)。
- その代わり、CH32V003が起動してから最初の報告が出るまでが2秒延びます。
- F4P6はUARTとSWIOが別ピンなので、`pio run -e genericCH32V003F4P6 -t upload`でそのまま書き込めます。

基板ごとの選び方:

| 基板・状態 | 方法 |
|---|---|
| ESP8266基板(ACを外し、WCH-LinkEの3.3V出力で動かす) | 下の「WCH-LinkEの3.3V出力からとっている場合」(2026-12-05に成功) |
| ESP8266基板(ACで動かしたまま) | 下の「ほかの電源で動かしている場合」。ACの抜き差しが要る |
| PC817基板 | CH32V003の電源がUART接続(USBシリアル)から来ているので、WCH-LinkEからは電源を切れない。USBシリアルを外してWCH-LinkEの3.3V出力だけで動かすか、ループを動かしておいてUSBシリアルを抜き差しする |
| どちらの基板でも、UARTを使わないデバッグ用ファーム(`inmirror`)が入っている間 | Pin8がSWIOのままなので、`pio run -e genericCH32V003J4M6 -t upload`でそのまま書ける(2026-12-05、PC817基板) |

### 基板の電源をWCH-LinkEの3.3V出力からとっている場合

WCH-LinkEに電源を入れ直させ、続けて`wlink`で直接書きます(2026-12-05、ESP8266基板に載せたまま成功)。

```sh
pio run -e genericCH32V003J4M6          # .pio/build/genericCH32V003J4M6/firmware.bin を作る
W=~/.platformio/packages/tool-wlink/wlink.exe
F=.pio/build/genericCH32V003J4M6/firmware.bin
$W set-power disable3v3; sleep 5; $W set-power enable3v3; $W --chip CH32V003 flash $F
```

- `sleep 5`は基板のコンデンサが抜けて、CH32V003がきちんとリセットされるのを待つ時間。`enable3v3`から`flash`の接続まではすぐ(1秒未満)なので、2秒の窓に間に合う。
- 書けたかを確かめるときは、もう一度電源を入れ直して2秒以内に読み出し、`firmware.bin`と比べる。読み出しでCPUが止まるので、最後にもう一度電源を入れ直して普通に起動させる。

  ```sh
  $W set-power disable3v3; sleep 5; $W set-power enable3v3; $W --chip CH32V003 dump 0x08000000 <firmware.binの大きさ> --out dump.bin
  cmp dump.bin $F
  $W set-power disable3v3; sleep 3; $W set-power enable3v3
  ```

### 基板をほかの電源(ACから作る3.3Vなど)で動かしている場合

WCH-LinkEからは電源を入れ直せないので、書き込みが成功するまで繰り返すループ(`pio run -e genericCH32V003J4M6 -t upload`を繰り返す)を先に動かしておき、それから手で基板の電源を入れ直します。2秒以内に手でコマンドを打つのは難しいため。

### 2秒の窓が無い古いファーム(2026-11-25より前)・CH32V003単体の場合: `recover_swio`

WCH-LinkEにターゲットの電源を切って入れ直させ、電源投入直後(ファームがPin8を設定し直す前)をつかまえてフラッシュを消去します。消去すればファームが動かないので、あとは普通に書き込めます。

```sh
pio run -t recover_swio   # wlink erase --method power-off: WCH-LinkEが電源を入れ直して消去する
pio run -t upload
```

- 確実に効くのは、CH32V003をWCH-LinkEからだけ給電し、大きなコンデンサが付いていない状態です([BRINGUP_LOG.md](BRINGUP_LOG.md) 1.8節)。基板に載せたままでは効かないことがある(上記)。「成功」と出ても、`wlink status`でつながるかを確かめること。

## 動作の確認

```sh
pio device monitor -b 74880
```

起動すると`BOOT`行が出て、その後は約100msごとに`R`行、約1秒ごとに`S`行が出ます。ゼロクロス入力が無ければ`S`行だけです。

## テスト

`R`行・`S`行を組み立てる部分(`src/FreqLinkFrame.c`)は、ハードウェアに依存しないのでPCでテストできます。受け手側(Python)のテストは[host/](host/README.md)にあります。

```sh
pio test -e native
```

計測そのもの(TIM2のキャプチャ、区間の張り直し)はテストがないので、実機で確認します。

## ファイル

| ファイル | 内容 |
|---|---|
| `src/main.c` | クロック設定、TIM2キャプチャ、区間と報告、UART送信、状態行 |
| `src/FreqLinkFrame.c` | `R`行・`S`行の組み立てとチェックサム |
| `extra_scripts/recover_swio.py` | `recover_swio`ターゲット(wlinkの呼び出し) |
| [PROTOCOL.md](PROTOCOL.md) | 受け手(ESP8266・Python送信)とのUARTの取り決め |
| [SETUP.md](SETUP.md) | チップ選定、ピン配置、クロック、開発環境の準備 |
| [BRINGUP_LOG.md](BRINGUP_LOG.md) | 実機での試行錯誤とバグの記録 |
| [host/](host/README.md) | Raspberry Pi などで UART を受けて MQTT へ送るスクリプト(ESP8266 の代わり) |
