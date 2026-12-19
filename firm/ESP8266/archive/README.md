# 使い終わったメモ

調査や設計の途中で書いたメモのうち、もう今のファームには当てはまらないが、経緯として残しておくもの。中身は書いた当時のままで、今のコードと食い違う。今の動きは `../CLAUDE.md`、試したことの記録は `../DEVLOG.md` を見ること。

- [JITTER_INVESTIGATION.md](JITTER_INVESTIGATION.md): HTTP送信からWireGuard越しMQTTへ移った直後(2026-08)、周波数の値が細かく揺れた件の調査メモ。当時はESP8266がGPIOの割り込みで直接ゼロクロスを測っていた(`FreqCapture`、今は削除済み)。
- [WIREGUARD_DEFER_PATCH.md](WIREGUARD_DEFER_PATCH.md): 上の調査から、`esp_wireguard` の送受信のWiFiドライバに触る部分を `loop()` 側へ遅らせるパッチの設計案。実装していない。周波数の測定がCH32V003に移ったので、ESP8266の割り込みの遅れは周波数に効かなくなり、不要になった。
