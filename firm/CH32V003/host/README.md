# host: CH32V003 → MQTT 送信スクリプト(Raspberry Pi 用)

CH32V003 が UART で送ってくる報告を USB-UART 変換経由で受け取り、このホストの時計で1秒ごとに区切った周波数を MQTT ブローカーへ publish します。
ESP8266(`../../ESP8266`)の代わりに、Raspberry Pi などの Linux 機で動かすためのものです。

送る内容(topic・payload・QoS・retain、status/error トピック)は ESP8266 と同じです。
このため、購読側(`../../../receiver`)は送信元が ESP8266 か Raspberry Pi かを区別しなくてかまいません。

CH32V003 の送る形式は2種類あり、どちらも受けられます(`../PROTOCOL.md`)。

- **累計報告(`R`行・`S`行、2026-11-25以降のファーム):** `t=N` の値は、このホストの時計で N−1〜N 秒の平均です(`windower.py`)。
- **1秒フレーム(旧形式):** ESP8266 の `pushNewFrames()` と同じ規則(`slotter.py`)で `t` を付けます。

ブローカーへ届く経路(WireGuard など)は、このスクリプトの外で用意しておきます。

## 動作の概要

- **1秒の区切り(累計報告):** 約100msごとの報告の時刻を、このホストの時計に対応づけます。各秒 N に一番近い報告のまわりで、ちょうど N の位置の周期数(小数つき)を求めて区切りにし、前の秒の区切りからの周期の数と時刻の差で周波数を出します(整数の割り算1回)。
  - 区切りの位置は、区切りの報告の前後2件ずつ(約±0.2秒)の報告に当てはめた直線から求めます。ACの波形の乱れでエッジが1つずれても、値への影響が約1/5になります(`../BRINGUP_LOG.md` 7.16節)。抜き差しで時刻がずれやすい区間の最初と最後の報告は使いません。
  - 2026-12-19 から、区切りを N の位置へ補間しています。それまでは区切りの報告の位置で区切っていたので、窓が [N−1, N] から最大±0.05秒(50Hzで±0.06秒)ずれていました(`../../ESP8266/DEVLOG.md` §13)。
  - 区切りの報告のあとに同じ区間の報告がもう3件届いてから値を決めるので、値はふだん秒の変わり目から約0.3秒遅れて出ます。
  - 信号が途切れた区間をまたぐ秒、ACの抜き差しで時刻がずれやすいエッジ(信号が戻った最初のパルス、切れる直前のパルス、前後と比べてずれたパルス)を区切りにする秒は出しません。断のたびに前後1〜2秒が欠けます。
  - 詳しくは `windower.py` の先頭と、`../PROTOCOL.md` の「1秒の区切り方」「抜き差し・瞬断への対策」にあります。
- **時刻の割り当て(旧形式):** 実時刻の秒が N に変わったとき、(N−1, N] の間に届いたフレームに `t=N` を付けます。
  - 到着が秒の変わり目付近にあると、0件の秒と2件の秒が出ます。その場合の埋め戻しと保留(最大3件、60秒続けて減らなければ捨てる)は ESP8266 と同じです。
  - 詳しくは `slotter.py` の先頭と、`../../ESP8266/DEVLOG.md` の §2 にあります。
- **NTP 同期の待ち合わせ:** RTC の無い Raspberry Pi は、起動直後の時計が正しくありません。
  - `timedatectl` の `NTPSynchronized=yes` になるまでは送りません。
  - それまでに届いた報告(またはフレーム)は、届いた時刻を単調増加の時計で記録して溜めておきます(報告は約1時間分、フレームは最大3600件)。同期したら実時刻に直してから `t` を付けます。
- **送信:**
  - サンプルは上限付きのキュー(既定3600件 ≈ 1時間)に溜めます。PUBACK が返ってきたものだけを消します。
  - 接続が切れたら、PUBACK 待ちの分を送り直します。このため、購読側に同じ `t` が2回届くことがあります。
  - 接続は `cleanSession=false`、QoS1、retain です。
- **USB-UART が抜けた場合:** 1秒ごと(`serial.retry_sec`)に開き直します。挿し直せば、欠けるのはほぼ抜いていた間だけです。
- **何も届かなくなった場合:** 30秒(`serial.idle_reopen_sec`)何も届かなければ、ポートを開き直します。CH32V003 は信号が無くても約1秒ごとに `S` 行を送るので、長く何も来ないのは CH32V003 か USB-UART が止まったときです。開き直すと USB-UART が初期化し直されます。CH32V003 が止まった場合は、CH32V003 のウォッチドッグ(約4秒)で再起動します(`../BRINGUP_LOG.md` 7.18節)。
- **CH32V003 が再起動した場合:** `BOOT` 行を受け取ると、error トピックに `type: "ch32v_boot"` を送ります。送れるまで毎秒試します。
- **error トピック:** ESP8266 と同じ種類・項目を、同じ条件で送ります(`ch32v_boot`、`tcxo_lock_failed`、`no_zerocross_signal`)。中身の説明は [../../ESP8266/README.md](../../ESP8266/README.md) の「errorトピック」にあります。
- **status トピック:** ESP8266 と共通の項目(説明は [../../ESP8266/README.md](../../ESP8266/README.md) の「statusトピック」)に加えて、下の項目を送ります。ESP8266 の時刻(`tsrc`・`ntp…`)と ping(`pgr`・`pgx`)の項目はありません(時計はホストの NTP に任せています)。
  - `uovf`/`uerr`(UART のオーバーランとフレーミングエラー)は、Linux 側からは数えられないので常に0です。
  - `up` はスクリプトを起動してからの秒数です。

  | 項目 | 内容 |
  |---|---|
  | `sro` | 何も届かずにシリアルポートを開き直した回数(スクリプトを起動してからの累計)。増えたら CH32V003 か USB-UART が止まっていた |
  | `ej` | CH32V003 が立ち上がりエッジの「ずれ」と判定した周期の数(CH32V003 の再起動をまたいで足したもの) |
  | `emax` | 前回の status から、各周期の長さと直前7周期の中央値との差の最大(µs)。1分の最大なので静かな時間でも高めに張り付き、品質の差は見えにくい |
  | `eth` | ずれと判定するしきい値(µs)。CH32V003 が基板ごとに自動で決める |
  | `ejl` | ずれと判定した周期のうち、同じ周期の Low の幅も2%以上縮んでいた数(累計)。家電の起動などで振幅が下がる乱れならこちらも増える。系統の位相が本当に動いたときは増えない |
  | `elw` | 前回の status から、ずれと判定した周期の Low の幅と平均との差の最大(µs) |
  | `ehi` | 前回の status から、1秒の `emax` が 13.3µs 以上だった秒の数。周波数の誤差の目安(1秒の `emax` が 6.7µs 未満なら1秒あたり約0.00015Hz、13.3〜20µs なら約0.00034Hz。`../BRINGUP_LOG.md` 7.15節) |

  - `ej`〜`ehi` は、CH32V003 がばらつきを学習し終えて(起動後しばらくして)からだけ付きます。判定の仕方は `../PROTOCOL.md` の `S` 行の説明にあります。
  - `emax`・`eth`・`elw` は、CH32V003 が送るタイマーの刻み(1刻み≒0.67µs)を µs に直して小数1桁に丸めているので、`10.7` のような小数になります。

## ファイル

| ファイル | 内容 |
|---|---|
| `freq_mqtt_sender.py` | 本体(シリアル受信、時刻の割り当て、MQTT送信) |
| `freqlink.py` | UART の行の解釈 |
| `windower.py` | 累計報告から、このホストの秒ごとの周波数を作る |
| `slotter.py` | 旧形式のフレームへの `t` の割り当て(ESP8266 の `pushNewFrames()` と同じ規則) |
| `test_freqlink.py`, `test_windower.py`, `test_slotter.py` | 単体テスト |
| `config.example.toml` | 設定の雛形 |
| `requirements.txt` | 必要な Python パッケージ |
| `freq-mqtt-sender.service` | systemd ユニットの例 |
| `run.sh` | 試験用に systemd を使わず常駐させるスクリプト(下の「試験用に動かす」) |
| `run39.py` | Python 3.9・3.10 で `tomllib` の代わりに `tomli` を使わせて動かす(`run.sh` が自動で使う) |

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
それより古い Python(Bullseye の 3.9 など)では、`requirements.txt` で入る `tomli` を使い、`run39.py` を通して動かします(`./venv/bin/python run39.py freq_mqtt_sender.py …`、テストは `./venv/bin/python run39.py -m unittest`)。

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

周波数の値は CH32V003 の TCXO だけで決まりますが、どの 1 秒の値か(`t`)はこのホストの時計で区切ります。時計がずれていると、周波数が速く変わるときに「変化の速さ×ずれ」だけ値がずれて見えます。2026-12-05 に NTP の合っていない Windows PC(約 0.46 秒進み)で動かしたときは、ESP8266 との差の標準偏差が 0.0013 Hz、NTP 同期した Linux へ移すと 0.0003 Hz になりました(`../BRINGUP_LOG.md` 7.3 節)。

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

### 試験用に動かす(`run.sh`)

試験の設置先では、systemd のユニットを入れずに `run.sh` で動かしています。このディレクトリに `venv` と `config.toml` を置いて、`nohup ./run.sh &` で始めます。落ちたら3秒後に起動し直し、`sender.log`・`run.log`・`raw.log`(`--raw-log-clock real`)を同じディレクトリに残します。止めるときは `run.sh` と `freq_mqtt_sender.py` の両方を止めます。`raw.log` は 60Hz で1日あたり約 45MB 増えます。

### systemd で常駐させる

```sh
sudo cp /opt/freq-sender/freq-mqtt-sender.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now freq-mqtt-sender
journalctl -u freq-mqtt-sender -f
```

ログには、60秒ごとに次のような状態の行が出ます(累計報告の場合。旧形式では `reports`〜`wOffR` の代わりに `frames` と `fEmpty`〜`fStuck` が出ます)。

```text
t=1795616940 reports=3798 wOut=368 wNoB=17 wSeg=3 wTail=6 wEdge=0 wHead=4 wOffR=0 wBnd=0 wBndS=0 wFitX=0 lerr=0 rej=15 nosig=7 boot=0 pvd=0 q=2 qDrop=0 mqtt=True
```

| 項目 | 内容 |
|---|---|
| `reports` | 受け取った `R` 行の数 |
| `wOut` | 値を出した秒 |
| `wNoB`, `wSeg` | 出さなかった秒: 区切りにできる報告が無かった(信号断)、区切りの区間が前の区切りと違った |
| `wTail`, `wHead`, `wEdge` | 出さなかった秒: 区切りの報告が区間の最後、区間の最初、区切りから区切りまでの長さが周期数と合わなかった(`../PROTOCOL.md`「抜き差し・瞬断への対策」) |
| `wBnd`, `wBndS` | 区切りの報告が前後の報告と比べてずれていた数と、そのずれた区切りを端に持つ秒の数。既定では数えるだけで値は出す。`--drop-shifted-boundary` を付けると `wBndS` の秒は出さない(`../PROTOCOL.md`「区切りの前後比較」) |
| `wFitX` | 区切りの当てはめに使う報告のどれかが直線から300tick(200µs)以上離れていたので、当てはめをやめて区切りの報告の時刻をそのまま使った区切りの数。ノイズのパルスで報告がずれたときに増える(`windower.py` の `FIT_RESID_MAX_TICKS`) |
| `wItpX` | 補間した窓の長さが1秒から20ms以上外れたので、その秒は区切りの報告の位置で区切った値を出した数(時計の対応づけが飛んだとき。`windower.py` の `WINDOW_LEN_DEV_MAX_US`) |
| `wOffR` | 報告の時刻とこのホストの時計の対応づけをやり直した回数(CH32V003 の再起動や長い断) |
| `lerr`, `rej`, `nosig`, `boot`, `pvd` | 解釈できなかった行、ノイズとして棄却したパルスの累計、無信号を受けた回数、BOOT 行の数、PVD(電圧低下)の累計。status トピックと同じ |
| `frames`, `fEmpty`, `fBack`, `fPend`, `fDrop`, `fStuck` | 旧形式: 受け取ったフレーム数と時刻の割り当ての統計。ESP8266 のシリアル出力と同じ意味 |
| `q`, `qDrop` | 未送信(PUBACK 待ちを含む)のサンプル数と、キューがあふれて捨てた数 |
| `mqtt` | ブローカーにつながっているか |

## テスト

```sh
python3 -m unittest -v
```

`freqlink.py` のテストは、CH32V003(`../test`)と ESP8266(`../../ESP8266/test`)のテストと同じ値を使います。
`windower.py` のテストは、報告を作って、毎秒ちょうど1件出ること、信号断・ずれたエッジ・処理の停止・`ts` の一周・再起動を扱えること、区切りの前後比較(`wBnd`)がキャプチャの刻みの揺れや周波数の変化では反応せず、区切りのずれだけを数えること、区切りの当てはめでずれた区切りの影響が薄まること、周波数が変わっていくときも窓がちょうど [N−1, N] になること(60Hz・50Hz)、時計の対応づけが飛んだ秒は区切りの報告の位置で区切ることを確かめます。
`slotter.py` のテストは、ESP8266 の保留の処理を直したときのシミュレーションと同じ到着パターンです。

### 開発用のオプション

| オプション | 内容 |
|---|---|
| `--assume-synced` | NTP 同期を確かめない(`timedatectl` の無い環境用) |
| `--clock-offset 秒` | このホストの時計に足す秒数。時計が NTP からずれている PC で、ESP8266 と `t` を比べるときに使う |
| `--raw-log ファイル` | CH32V003 から受け取った行を、届いた時刻(単調増加の時計)と一緒に書き出す。区切りの調査用。後から `windower.py` に通し直して、判定やしきい値を変えた結果を確かめられる |
| `--raw-log-clock real` | `--raw-log` に書く時刻を実時刻(エポック秒)にする。ESP8266 の UartTap の記録や MQTT の記録と突き合わせるとき用 |
| `--drop-shifted-boundary` | 区切りの前後比較(`wBnd`)でずれていた区切りを端に持つ秒を送らない。既定は数えるだけ |

## 確認したこと

2026-11-23/24 に、Windows PC で確かめました。1つの CH32V003 の出力を、このスクリプトと ESP8266 の両方で受けて比べています。
Raspberry Pi での確認はまだです。

- ESP8266 と同じ `t` と周波数が付くこと(約1時間、3696秒分すべて一致)。
- 同じ clientId で割り込んで3回切断させても、欠けも重複も出ないこと。
- CH32V003 を再起動しても、電源断の間のゴミを読み捨てて BOOT 行を読み、`ch32v_boot` を送ること。欠けは ESP8266 と同じ2秒だけ。
- USB-UART を抜き差ししても落ちずに開き直し、欠けは抜いていた間(約3秒)だけで、その後の `t` もずれないこと。

2026-11-25 に、累計報告のファームを書き込んだ CH32V003 で確かめました(Windows PC、ESP8266 側は旧形式の別の CH32V003)。

- 毎秒ちょうど1件出て、欠けも重複も無いこと。
- ESP8266 の値と区間をそろえて比べると、差の標準偏差が 0.0007Hz であること。
- ゼロクロス入力を1秒未満〜11秒抜き差しして(約25回)、断の前後で外れた値が出ないこと。対策を入れる前は −0.163Hz・+0.034Hz・+0.008Hz の外れが出た。
