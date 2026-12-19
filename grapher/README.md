# Grapher

Prometheus(やVictoriaMetrics)からメトリクスを取ってきて、電源周波数変動グラフを描きます。

## build

```:shell
go build .
```

## configuration

起動時引数と設定ファイルがあります。

### 起動時引数

- `-promURL` Prometheus server URL (default `http://localhost:9090/`)
- `-graphConfig` グラフ設定ファイルの場所 (default "graph.json")
- `-graphPath` 吐き出すグラフファイルの場所 (default "graph.png")
- `-graphTimePeriod` グラフに描く期間 (default `24h`)。X軸の目盛り間隔は期間に合わせて10分〜1週間から選びます。
- `-sampleDuration` メトリクスを取る間隔 (default `30s`)。点の間がこの1.5倍より空いたところ(10分中央値が無い区間)は線を切ります。
- `-maxPoints` 1系列あたりに取る点数の上限 (default `11000`)。`graphTimePeriod ÷ sampleDuration` がこれを超えるときは、上限に収まるまで`sampleDuration`を秒単位で自動的に広げます(広げたときはログに出します)。Prometheusは11000点を超えるクエリを受け付けません(VictoriaMetricsの既定の上限は30000点)。
- `-queryTimeout` メトリクスを取るクエリの制限時間 (default `10s`)。半年など長い期間を描くと、DBのキャッシュが冷えているときに10秒を超えることがあります。

### グラフ設定ファイル

例を貼って説明します。

```:json
{
    "tokyo": {
        "legend": "50Hz:TEPCO",
        "origin": 50,
        "color": "#DAB300"
    },
    "kyoto": {
        "legend": "60Hz:KEPCO",
        "origin": 60,
        "color": "#235BC8"
    }
}
```

設定のキーになっている`tokyo`とか`kyoto`は、Prometheusのメトリクスラベル`place`に設定されている値を想定しています。`/firm`ディレクトリにあるファームの中で`place`を設定していて、これをそのままPrometheusに書いています。

- `legend`はグラフの値につく説明です。
- `origin`はグラフに描く変動の基準です。地域によって`50`/`60`を設定することになります。
- `color`はグラフの線をカラーコードで表現します。

## systemd設定例

```systemd.service:ini
[Unit]
Description=freqgraph generator

[Service]
Type=oneshot
ExecStart=/usr/local/bin/freq-grapher -promURL=http://localhost:8428 -graphConfig=/usr/local/etc/freqgraph.json -graphPath=/var/www/freqWatch/freqgraph.png

[Install]
WantedBy=multi-user.target
```

```systemd.timer:ini
[Unit]
Description=freqgraph timer

[Timer]
OnCalendar=*-*-* *:03,13,23,33,43,53:00
Persistent=true

[Install]
WantedBy=timers.target
```
