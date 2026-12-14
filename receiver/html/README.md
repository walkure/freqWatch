# html/

freqWatchの静的フロントエンド(`index.html`)。Goのバイナリとは別に配信する(nginxの設定例は`../README.md`参照)。ビルド/バンドルはせず、素の`<script>`タグのみでnpm/package.jsonは無い。

## chartData.js

`chartData.js`は`index.html`が使うDOM非依存のチャート/データロジック(`upsertDataPoint`, `isNewestReading`, `mergeDumpData`, `reconnectDelayMs`)を切り出したもの。ESモジュールなので、ページ側(`<script type="module" src="chartData.js">`。同ページの通常の`<script>`から呼べるよう`window`にも公開している)とNodeのテストファイルの両方から、同じファイルを`import`できる(ロジックの二重管理を避けている)。

このロジックが必要な理由は、receiverへのMQTT配信が場所ごとに単調増加・重複なしとは限らないため。QoS1は「at-least-once」(同じデータが再配信されうる)であり、再接続後にセンサー側でバッファに溜まっていた古いタイムスタンプが、既に表示済みの新しいタイムスタンプの後に届くこともある。`index.html`の`dataLoader`とWebSocketハンドラは、チャートのdataset配列に直接pushせず、必ずこの2つの関数を経由するようにしている。

`reconnectDelayMs`はWebSocketが切れたときの再接続待ち時間を返す。1秒から倍々に伸ばして30秒で頭打ちにし、その半分〜全体の範囲でランダムにばらつかせる(receiverの再起動などで全ブラウザが同時に切れても、一斉に戻ってこないようにするため)。`index.html`は待ち回数を、データを1件受信した時点で0に戻す(接続直後ではなく受信時なのは、受け付けてすぐ切るサーバー相手に速い再試行へ戻らないため)。

`mergeDumpData`は`/dump`の結果を既存のdataset配列へ時刻順・時刻の重複なしでマージする(既に表示している時刻は既存の点を残す)。`index.html`はページ読み込み時に加え、WebSocketが切れて再接続できたとき(`onopen`)にも`/dump`を読み直し、切れていた間の空白を埋める。素朴に追記するとWebSocketで受け取り済みの点と重複するので、必ずこの関数を通すこと。再接続時の読み直しは既存の表示を消さず、取得に失敗しても空白が残るだけ。

## テスト

```
node --test html/chartData.test.mjs html/index.test.mjs
```

追加インストール不要。Node組み込みのテストランナーを使う(Node 18以降。v22.11.0で動作確認済み)。`chartData.test.mjs`は`chartData.js`の関数を、`index.test.mjs`は`index.html`の最初の(属性なしの)`<script>`をNodeの`vm`で動かし、DOM・WebSocket・fetchを差し替えて配線部分(再接続と`/dump`の読み直し、データの無いplaceの表示、placeごとのエラー表示)を確かめる。ページの処理はその`<script>`に置いておくこと。Chart.jsでの実際の描画は自動化しておらず、ブラウザでの手動確認が必要。

手動確認時の注意: `<script type="module">`は`file://`で直接開くとCORSでブロックされる。`html/`ディレクトリ自体を何らかのHTTPサーバ(例: `python -m http.server`)で配信して開くこと。このページはもともと`fetch`/WebSocketを使うためHTTPが前提であり、新たな制約ではない(なお`index.html`内の`targetHost`が指すのはデータ取得元のreceiverであって、receiver自体はこの`html/`を配信していない点に注意)。
