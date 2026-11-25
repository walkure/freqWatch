# host: CH32V003 → MQTT 送信スクリプト(Raspberry Pi 用)

CH32V003 が UART で送ってくる周波数フレームを USB-UART 変換経由で受け取り、MQTT ブローカーへ publish します。
ESP8266(`../../ESP8266`)の代わりに、Raspberry Pi などの Linux 機で動かすためのものです。

送る内容(topic・payload・QoS・retain、status/error トピック)は ESP8266 と同じです。
各フレームに付ける観測時刻 `t` も、ESP8266 の `pushNewFrames()` と同じ規則(`slotter.py`)で決めます。
このため、購読側(`../../../receiver`)は送信元が ESP8266 か Raspberry Pi かを区別しなくてかまいません。

ブローカーへ届く経路(WireGuard など)は、このスクリプトの外で用意しておきます。

## 動作の概要

- **時刻の割り当て:** 実時刻の秒が N に変わったとき、(N−1, N] の間に届いたフレームに `t=N` を付けます。
  - 到着が秒の変わり目付近にあると、0件の秒と2件の秒が出ます。その場合の埋め戻しと保留(最大3件、60秒続けて減らなければ捨てる)は ESP8266 と同じです。
  - 詳しくは `slotter.py` の先頭と、`../../ESP8266/DEVLOG.md` の §2 にあります。
- **NTP 同期の待ち合わせ:** RTC の無い Raspberry Pi は、起動直後の時計が正しくありません。
  - `timedatectl` の `NTPSynchronized=yes` になるまでは送りません。
  - それまでに届いたフレームは、届いた時刻を単調増加の時計で記録して溜めておきます(最大3600件)。同期したら実時刻に直してから `t` を付けます。
- **送信:**
  - サンプルは上限付きのキュー(既定3600件 ≈ 1時間)に溜めます。PUBACK が返ってきたものだけを消します。
  - 接続が切れたら、PUBACK 待ちの分を送り直します。このため、購読側に同じ `t` が2回届くことがあります。
  - 接続は `cleanSession=false`、QoS1、retain です。
- **USB-UART が抜けた場合:** 1秒ごと(`serial.retry_sec`)に開き直します。挿し直せば、欠けるのはほぼ抜いていた間だけです。
- **CH32V003 が再起動した場合:** `BOOT` 行を受け取ると、error トピックに `type: "ch32v_boot"` を送ります。送れるまで毎秒試します。
- **status トピック:** ESP8266 と同じ項目を送ります。
  - `uovf`/`uerr`(UART のオーバーランとフレーミングエラー)は、Linux 側からは数えられないので常に0です。
  - `up` はスクリプトを起動してからの秒数です。

## ファイル

| ファイル | 内容 |
|---|---|
| `freq_mqtt_sender.py` | 本体(シリアル受信、時刻の割り当て、MQTT送信) |
| `freqlink.py` | UART の行の解釈(ESP8266 の `FreqLinkParser` と同じ規則) |
| `slotter.py` | フレームへの `t` の割り当て(ESP8266 の `pushNewFrames()` と同じ規則) |
| `test_freqlink.py`, `test_slotter.py` | 単体テスト |
| `config.example.toml` | 設定の雛形 |
| `requirements.txt` | 必要な Python パッケージ |
| `freq-mqtt-sender.service` | systemd ユニットの例 |

## 配線

CH32V003 の UART 出力を USB-UART 変換の RXD につなぎます。CH32V003 の電源は Raspberry Pi の 3.3V から取ります。

| CH32V003 (J4M6) | 接続先 |
|---|---|
| Pin 8(PD5, USART1 TX) | USB-UART 変換の RXD |
| Pin 2(VSS) | GND(Raspberry Pi と USB-UART 変換の両方) |
| Pin 4(VDD) | Raspberry Pi の 3.3V(物理ピン1または17) |

- USB-UART 変換の信号レベルは 3.3V にします。5V のものは使えません。
- CH32V003 は受信をしないので、USB-UART 変換の TXD は何にもつなぎません。
- UART の設定は 74880bps、8N1 です(`../PROTOCOL.md`)。
- J4M6 は Pin 8 が書き込み用の SWIO と兼用です。書き込むときは USB-UART 変換から外します(`../README.md` の「書き込み」)。

## 準備(Raspberry Pi OS Bookworm 以降)

Python 3.11 以上が必要です(設定ファイルの読み込みに `tomllib` を使うため)。

paho-mqtt は 2.x が必要です。Bookworm の apt パッケージ(`python3-paho-mqtt`)は 1.6 系なので使えません。venv に pip で入れます。

```sh
# 実行用のユーザー。シリアルを開くために dialout に入れる
sudo useradd -r -m -d /opt/freq-sender -G dialout freq

# このディレクトリ(host/)の中身を /opt/freq-sender にコピーしてから
sudo -u freq python3 -m venv /opt/freq-sender/venv
sudo -u freq /opt/freq-sender/venv/bin/pip install -r /opt/freq-sender/requirements.txt

sudo -u freq cp /opt/freq-sender/config.example.toml /opt/freq-sender/config.toml
sudo -u freq chmod 600 /opt/freq-sender/config.toml
sudoedit /opt/freq-sender/config.toml
```

時計は NTP で合わせておきます。Raspberry Pi OS では `systemd-timesyncd` が既定で動いています。`timedatectl` で `System clock synchronized: yes` になることを確かめます。

## 設定(`config.toml`)

`config.example.toml` に説明があります。主な項目は次のとおりです。

| 項目 | 内容 |
|---|---|
| `place` | 設置場所の名前。topic は `<topic_prefix><place>`(例: `power/freq/<place>`) |
| `serial.device` | USB-UART 変換のデバイス。抜き差しで番号が変わらないよう `/dev/serial/by-id/…` で指定する(`ls -l /dev/serial/by-id/` で調べる) |
| `serial.retry_sec` | シリアルが開けない・抜けたときに開き直す間隔(秒、既定1) |
| `mqtt.host`, `mqtt.port` | ブローカー(WireGuard の向こう側) |
| `mqtt.username`, `mqtt.password` | ブローカーの認証。不要なら空 |
| `mqtt.client_id` | 省略時は `freq-rpi-<place>`。ほかの機器と重ならないこと(重なるとブローカーが片方を切断し続ける) |
| `mqtt.topic_prefix` | 既定は `power/freq/`。試験時は `test/freq/` にすると本番の receiver に拾われない |
| `queue_max` | 通信断に備えて溜めるサンプル数の上限 |
| `require_ntp_sync` | NTP 同期を待つか。Raspberry Pi では必ず `true` |

`config.toml` にはブローカーのアドレスや認証情報が入ります。git の管理対象外にしてあります(`.gitignore`)。

## 実行

まず手で動かして確かめます。`-v` を付けると、毎秒の状態を表示します。

```sh
sudo -u freq /opt/freq-sender/venv/bin/python /opt/freq-sender/freq_mqtt_sender.py -c /opt/freq-sender/config.toml -v
```

ブローカー側で届いていることを確かめます。

```sh
mosquitto_sub -h <broker> -t 'power/freq/<place>/#' -t 'power/freq/<place>' -v
```

### systemd で常駐させる

```sh
sudo cp /opt/freq-sender/freq-mqtt-sender.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now freq-mqtt-sender
journalctl -u freq-mqtt-sender -f
```

ログには、60秒ごとに次のような状態の行が出ます。

```
t=1795493040 frames=3600 lerr=0 rej=0 boot=0 pvd=0 fEmpty=1 fBack=1 fPend=0 fDrop=0 fStuck=0 q=0 qDrop=0 mqtt=True
```

| 項目 | 内容 |
|---|---|
| `frames`, `lerr`, `rej`, `boot`, `pvd` | 受け取ったフレーム数、解釈できなかった行、CH32V003 の `rejected_count` 累計、BOOT 行の数、PVD(電圧低下)の累計。status トピックと同じ |
| `fEmpty`, `fBack`, `fPend`, `fDrop`, `fStuck` | 時刻の割り当ての統計。ESP8266 のシリアル出力と同じ意味 |
| `q`, `qDrop` | 未送信(PUBACK 待ちを含む)のサンプル数と、キューがあふれて捨てた数 |
| `mqtt` | ブローカーにつながっているか |

## テスト

```sh
python3 -m unittest -v
```

`freqlink.py` のテストは、CH32V003(`../test`)と ESP8266(`../../ESP8266/test`)のテストと同じ値を使います。
`slotter.py` のテストは、ESP8266 の保留の処理を直したときのシミュレーションと同じ到着パターンです。

### 開発用のオプション

| オプション | 内容 |
|---|---|
| `--assume-synced` | NTP 同期を確かめない(`timedatectl` の無い環境用) |
| `--clock-offset 秒` | このホストの時計に足す秒数。時計が NTP からずれている PC で、ESP8266 と `t` を比べるときに使う |

## 確認したこと

2026-11-23/24 に、Windows PC で確かめました。1つの CH32V003 の出力を、このスクリプトと ESP8266 の両方で受けて比べています。
Raspberry Pi での確認はまだです。

- ESP8266 と同じ `t` と周波数が付くこと(約1時間、3696秒分すべて一致)。
- 同じ clientId で割り込んで3回切断させても、欠けも重複も出ないこと。
- CH32V003 を再起動しても、電源断の間のゴミを読み捨てて BOOT 行を読み、`ch32v_boot` を送ること。欠けは ESP8266 と同じ2秒だけ。
- USB-UART を抜き差ししても落ちずに開き直し、欠けは抜いていた間(約3秒)だけで、その後の `t` もずれないこと。
