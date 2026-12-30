# freqWatch

周波数観測情報を受信してリアルタイムに表示する試みです。

## build

receiverディレクトリに移動して ``` go build ```

## configuration

環境変数から取ってきます。未設定(空)なら既定値を使い、値が不正なとき(`PORT=81l9`、`DUMP_BUFFER=1200x`、`/`で始まらない`METRICS_PATH`など)は既定値に戻さずエラーを出して起動を止めます。

- PORT: HTTPを受けるポート (default=`8080`)
- LISTEN: HTTPを受けるホストアドレス (default=`""` INADDR_ANY相当)
- METRICS_PATH: OpenMetrics Exporterのパス (default=`/metrics`)
- DUMP_BUFFER: 初回表示時に送るデータポイント数(default=60*10)
- METRIC_BUFFER: OpenMetrics Exporterで処理するデータポイント数(placeごと。default=60*60)。`flush`を使うときは、スクレイプ間隔の間に届く数より十分大きくしてください。障害明けにはESP8266が溜めていた最大1200件(約20分)をつなぎ直して数秒のうちに送ってくるほか、スクレイプする側が止まっている間の分も溜まります。溢れた分は古いものから上書きされ、保存されずに消えます
- SHUTDOWN_DRAIN: 終了(SIGINT/SIGTERM)のときに、MQTTを切ってから`/metrics`の`flush`スクレイプが残りを持っていくのを待つ秒数 (default=`30`、`0`で待たない)。MQTTを先に切るので、待っている間に届く分はブローカーのセッションに溜まり、次の起動で受け取ります。これで再起動しても長期保存に欠けが出ません。`flush`でスクレイプしていないと毎回この秒数だけ待ちます。systemdの`TimeoutStopSec`(既定90秒)より十分短くしてください
- MQTT_BROKER: 周波数情報を受け取るMQTTブローカーの接続先 (例:`tcp://10.x.x.x:1883`。WireGuardトンネル越しにしか到達できない前提) (必須)
- MQTT_CLIENT_ID: MQTT接続時のclientId (default=`freq-go-receiver`)
- MQTT_USERNAME / MQTT_PASSWORD: MQTT接続の認証情報(ブローカーが要求する場合のみ)
- MQTT_TOPIC_PREFIX: 購読するトピックのプレフィックス (default=`power/freq/`。`<prefix>#`を購読し、`<prefix>`以降を機器IDとして扱う)
- PLACES_FILE: 機器ID→placeの対応表(TOML)のパス (必須)。書式は`receiver/places.example.toml`を参照

place名(`/dump?place=`・`/metrics`のplaceラベル・`/ws`の`p`)はファームが送るトピック末尾をそのまま使わず、`PLACES_FILE`の表で機器IDから引きます。表に無い機器のデータは捨てます。周波数は表に書いた公称値(50/60Hz)の±5Hzを外れると捨てます。時刻`t`が2020-01-01より前、またはreceiverの時計より5分以上先の値も捨てます(ミリ秒で送られた値や時計の狂った機器の値。過去方向は、receiver停止中にブローカーに溜まった分を受け取るため、それ以外の制限を設けていません)。place名は`receiver/html/freqWatch.js`の`place_id`と揃えてください。

購読を始めるたび(起動・再接続)に、ブローカーはtopicごとのretainされた最後の1件を送ってきます。止まったままの機器の何日も前の値が、そのたびに記録されないよう、retainで届いた値は`t`が古ければ捨ててログに1行出します(周波数とerrorは10秒、statusは3分より古いもの)。receiverが止まっていた間の値は、永続セッションの溜まり分(retainではない)として届くので、これで欠けることはありません。

1つのplaceを複数の機器で測っている場合は、`devices = ["kyoto", "kyoto-esp32"]`のように優先順に並べると、プライマリ(先頭)の値が止まったときだけ次の機器の値を使います。

- 上位の機器の値が10秒途切れたら、次の機器に切り替えます。途切れていた10秒間も、次の機器の値でさかのぼって埋めます。それより短い途切れは埋めません(機器ごとの値の差で、グラフにひげが出るため)。
- 上位の機器が戻ったら、まだ記録していない秒から上位の機器に戻します。戻った機器がブローカー越しに送ってくる溜まり分のうち、下位の機器で記録済みの秒は捨てます。1つの秒に記録する値はいつも1つで、`/metrics`・`/dump`・`/ws`とも同じです。
- 判定は値の時刻`t`だけで行います。receiverを再起動した直後は、下位の機器の値が先に届いても、プライマリを10秒待ちます。
- 今どの機器の値を使っているかは、`/metrics`の`power_freq_source_active`で分かります。
- 下位の機器は、ふだんは送っていなくてかまいません。プライマリが送っている間は、下位の機器がいなくても何も言いません。
- プライマリが10秒(receiverの時計で)何も送ってこなくなると、ログに`ERROR`を出し、`power_freq_primary_down`を1にします。そのとき送ってきている下位の機器があればその機器に切り替えたことを、どれも送ってきていなければそのことをログに出し、後者では`power_freq_no_source`も1にします。プライマリが戻ればログに出し、どちらも0に戻ります。機器が1台のplaceでは、止まると両方が1になります。

周波数情報の受信はMQTT subscribeのみに対応しています(旧HTTP+MD5署名方式の`/frecv`エンドポイントは廃止)。送信側(ファーム)がまだHTTP方式のままの場合は先にMQTT publishへ移行してください。トピック/ペイロードの契約はESP8266ファーム(`firm/ESP8266/src/MqttUplink.cpp`)・CH32V003のPython送信(`firm/CH32V003/host/freq_mqtt_sender.py`)と共通で、トピック`power/freq/<place>`にJSON `{"t":<epoch秒>,"f":<周波数>}`をQoS1・retain=trueでpublishする形式です。

### nginx

https通信する場合はnginxのようなリバプロを表に置きます(Let's Encrypt使うとか考えるとそのほうが楽)。

周波数情報の受信はMQTT subscribe経由になった(上記参照)ので、以前あったセンサーからのHTTP受信用ポート80ブロック(`/frecv`へのプロキシ)は不要です。ブラウザ向けの`/dump`・`/ws`のみを公開し、`/metrics`は(Prometheus等ローカルからのスクレイピング専用として)公開プロキシからは弾く設定例。

```nginx
server{
        listen 443;
        listen [::]:443;
        location /freqWatch/ {
                root /var/www/;
        }

        # ほかのサイトのページがJSを直接読み込めるように(chartData.jsはモジュールなのでCORSが要る)。
        # no-cacheは更新時にHTMLとJSの食い違いを防ぐため
        location ~ ^/freqWatch/[^/]+\.js$ {
                root /var/www/;
                add_header Access-Control-Allow-Origin *;
                add_header Cache-Control no-cache;
        }

        location /freqWatch/d/ {
                if ( $uri = '/freqWatch/d/metrics' ){
                        return 404;
                }
                proxy_http_version 1.1;
                proxy_set_header Upgrade $http_upgrade;
                proxy_set_header Connection "Upgrade";
                proxy_set_header Host $host;
                proxy_pass http://127.0.0.1:8080/;
        }
}
```

### systemd

きょうびdaemonはsystemdで管理するので、Unit fileを雑に書く。


```systemd
[Unit]
Description=freq receiver
After=network-online.target wg-quick@wg0.service nginx.service

[Service]
User=nobody
ExecStart=/usr/local/bin/freq_recv
Environment=MQTT_BROKER=tcp://10.xx.xx.xx:1883
Environment=PLACES_FILE=/etc/freq_recv/places.toml
Restart=always
RestartSec=30s

[Install]
WantedBy=multi-user.target
```

`MQTT_BROKER`が指すブローカーはWireGuardトンネル越しにしか到達できない前提なので、`After=`にWireGuardのユニット(環境に合わせてユニット名は読み替え)を入れてトンネル確立後に起動するようにしています。

### Prometheus a.k.a OpenMetrics

`http://localhost:8080/metrics` で OpenMetrics Exporterが動いています。
中長期のデータはPrometheusのようなもので取っておくほうが楽です。

実際にスクレイピングさせると`Error on ingesting out-of-order samples` というwarnログがもりもり流れるので、
取得済みデータを再度取得しないようにクエリパラメタ`flush`をつけてください。Prometheusの場合は以下の設定を`promethues.yml`の`scrape_configs`内`job`に追加します。

```yaml
    params:
      flush: [true]
```

`flush`は、応答を最後まで書き出せたときだけ、返した分だけを消します。書き出し中に届いた分や、書き出しに失敗したときの分は次のスクレイプで返します(ただし、書き出しの成否はreceiver側で分かる範囲に限ります)。

1秒単位のデータは情報量が多すぎるのでまとめる、というときはクエリパラメタ`mode=average`をつけると平均値を返すようになります(こちらには`flush`はありません)。

```yaml
    params:
      mode: ['average']
```

このとき、平均は時刻`t`が現在から10分以内のデータで取ります(同じ`t`の重複は1回と数えます)。区間はクエリパラメタ`window`(秒)で変えられます(例: `window: ['60']`)。区間内にデータの無いplaceは出力しないので、センサーが止まると古い平均を出し続けずに系列が途切れます。区間は`METRIC_BUFFER`に入っている分を超えられないので、長くするときは`METRIC_BUFFER`も合わせて大きくしてください。

#### 機器の監視用の値

どちらのモードでも、周波数の後に機器の状態を出します。機器ごとに`place`(place名)と`device`(機器ID)のラベルが付きます(下の表では`device`を省いています)。`PLACES_FILE`にある機器は、まだ何も届いていなくても0で出ます。値はreceiverを起動してからのもので、時刻は付けません。

| 名前 | 種類 | 内容 |
|---|---|---|
| `power_freq_last_epoch_seconds{place}` | gauge | 機器から受け取った値のうち一番新しい`t`。溜まり分や重複が後から届いても戻りません。複数の機器があるplaceでは、使っていない機器の値も数えます |
| `power_freq_source_active{place}` | gauge | そのplaceで、一番新しく記録した値を送ってきた機器なら1、ほかの機器は0。どの機器も送ってきていない間(`power_freq_no_source`が1)は全部0 |
| `power_freq_primary_down{place}` | gauge | placeのプライマリ(機器が1台ならその機器)が10秒何も送ってきていなければ1。`device`ラベルは付きません |
| `power_freq_no_source{place}` | gauge | placeのどの機器も10秒何も送ってきていなければ1(何も記録できていない)。`device`ラベルは付きません |
| `power_freq_ch32v_boots_total{place}` | counter | errorトピックの`ch32v_boot`(CH32V003が起動し直した)の回数。同じ`t`の重複は1回と数えます |
| `power_freq_ch32v_watchdog_boots_total{place}` | counter | そのうち`rst`に`iwdg`を含むもの(CH32V003がウォッチドッグで起動し直した) |
| `power_freq_status_epoch_seconds{place}` | gauge | 受け取ったstatusのうち一番新しいものの`t` |
| `power_freq_status{place,key}` | gauge | その一番新しいstatusの数値の項目。`key`が項目名(`up`・`pvd`・`lwd`など) |
| `power_freq_status_info{place,key,value}` | gauge | 同じく文字列の項目(`rst`など)。値は`value`ラベルに入り、数値は常に1 |
| `power_freq_error_events_total{place,type}` | counter | errorトピックの種類ごとの回数。同じ`t`の重複は1回と数えます。エラーが続く間は約1秒に1回届くので、続いた秒数の目安になります |
| `power_freq_error_last_epoch_seconds{place,type}` | gauge | その種類の一番新しいイベントの`t` |
| `power_freq_error{place,type,key}` | gauge | その種類の一番新しいイベントの数値の項目(`no_zerocross_signal`の判定値`sc`・`th`など) |
| `power_freq_error_info{place,type,key,value}` | gauge | 同じく文字列の項目(`ch32v_boot`の`rst`など)。数値は常に1 |

センサーが止まっても、エラーも再起動も出さずに値が来なくなるだけのことがあるので(USB-UARTが止まったときなど)、止まったことは`power_freq_primary_down`と`power_freq_no_source`で見ます(receiverのログにも`ERROR`が出ます)。`power_freq_last_epoch_seconds`は機器ごとなので、ふだんいない下位の機器でも0のままになり、アラートには向きません。receiverにはログ以外に知らせる仕組みは無いので、スクレイプする側で決めます。vmalert・Prometheusのルールの例:

```yaml
groups:
  - name: freqwatch
    rules:
      - alert: FreqPrimaryDown
        expr: power_freq_primary_down == 1
        for: 1m
      - alert: FreqNoSource
        expr: power_freq_no_source == 1
        for: 1m
      - alert: FreqCh32vWatchdogReset
        expr: increase(power_freq_ch32v_watchdog_boots_total[15m]) > 0
      - alert: FreqCh32vRestarted
        expr: increase(power_freq_ch32v_boots_total[15m]) > 0
      - alert: FreqNoZeroCross
        expr: increase(power_freq_error_events_total{type="no_zerocross_signal"}[5m]) > 0
```

statusとerrorの項目はファームが送ったものをそのまま出すので、送る機器によって違います。意味は次にあります。

- ESP8266: `firm/ESP8266/README.md`の「errorトピック」「statusトピック」
- CH32V003のPython送信: 同じ表に加え、Pythonだけの項目(`sro`・`ej`・`emax`・`ehi`など)は`firm/CH32V003/host/README.md`
- ESP32: `firm/ESP32/README.md`

文字列の項目が空(`BOOT`行をまだ見ていないときの`rst`など)なら、`power_freq_status_info`には出しません。statusは一番新しいものだけを出し、retainで後から届く古いstatusでは戻りません。新しいstatusに無くなった項目は消えます。statusの値の多くは送信側の起動からの累計なので、増え方は`increase()`などで見てください。`power_freq_status_epoch_seconds`が古いままなら、表示されている値も古いものです。

receiverが止まっている間の`ch32v_boot`などのerrorは、再起動後にブローカーの溜まり分として届いて数えられます。receiver自体が止まったことは、スクレイプ側の`up`で見てください。


### MQTTブローカーの操作

ブローカー(mosquitto)が動いているホストで、`mosquitto-clients`の`mosquitto_sub`/`mosquitto_pub`を使います。以下の`<device>`はファームのトピック末尾(`PLACES_FILE`の`device`)です。

いま何が届いているかを見る(`-W`は待つ秒数。retainedがあれば購読直後に届く):

```sh
mosquitto_sub -h localhost -t 'power/freq/#' -v -W 10
```

retainedを消す(retain付きで空のpayloadをpublishする):

```sh
mosquitto_pub -h localhost -t 'power/freq/<device>' -r -n
```

- トピックは1つずつ正確に指定します。`#`などのワイルドカードでは消せません。`/status`のretainedも残っていれば同じように消します(`/error`はretainなし)
- 購読中のクライアントにも空メッセージが1回届きます。receiverはJSONとして読めないのでログに1行出して捨てます
- 消したあとも、機器がそのトピックにまたpublishすればretainedは戻ります
- 消せたかは上の`mosquitto_sub`をそのトピックだけで実行し、何も届かずにタイムアウトすれば確認できます

receiverは固定の`MQTT_CLIENT_ID`・clean session無しで購読するので、止めている間もブローカーにセッションが残り、QoS1のメッセージがたまり続けます。試験用に別のclientIdで繋いだ場合は、終わったら同じclientIdでclean sessionで繋ぎ直してセッションを消しておきます(`mosquitto_sub`は既定でclean session):

```sh
mosquitto_sub -h localhost -i <試験で使ったclientId> -t 'none' -W 1
```

本番の`MQTT_CLIENT_ID`ではこれをしないこと(切り替え・再起動の間にたまった分を受け取れなくなる)。
