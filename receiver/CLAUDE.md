# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What you must

You must use Japanese.

## What this is

`receiver` is the Go backend of freqWatch, a system that collects power-line frequency readings (Japan runs 60Hz in the west/Kyoto and 50Hz in the east/Tokyo) from remote sensor devices and serves them for real-time display and Prometheus/OpenMetrics scraping. This directory is a subproject of the larger `freq_recv` monorepo (git root one level up), which also contains the firmware (`../firm/ESP32`, `../firm/ESP8266`, `../firm/AVR`, `../firm/rp2040*`) that runs on the sensor devices, and standalone graphing tools (`../grapher`, `../pygrapher`) — none of that firmware code is part of this Go module.

Module path: `github.com/walkure/freqWatch`.

## Commands

Run all commands from this directory (`receiver/`).

```
go build .              # build the freqWatch binary
go test ./...           # run all tests
go test ./databin/...   # test a single package
go test ./mqttrecv/... -run Test_parsePayload   # run a single test
go vet ./...
```

There is no separate lint/format tooling configured beyond `gofmt`/`go vet`.

## Runtime configuration

`httpsv.StartHttpServer()` (in `httpsv/server.go`) reads all configuration from environment variables — there is no config file:

- `MQTT_BROKER` — mandatory; broker connection URL (e.g. `tcp://10.x.x.x:1883`). The process calls `log.Fatal` and exits if unset. The broker is only reachable through a pre-established WireGuard tunnel — this program does not set up the tunnel itself.
- `MQTT_CLIENT_ID` (default `freq-go-receiver`), `MQTT_USERNAME`/`MQTT_PASSWORD` (optional)
- `MQTT_TOPIC_PREFIX` (default `power/freq/`) — subscribes to `<prefix>#` at QoS 1; the topic segment after the prefix is used as the sensor `place` name
- `PORT` (default `8080`), `LISTEN` (default `""`, i.e. all interfaces)
- `METRICS_PATH` (default `/metrics`) — OpenMetrics exporter endpoint
- `DUMP_BUFFER` (default `600` = 60s × 10min) — ring buffer size backing `/dump`
- `METRIC_BUFFER` (default `30`) — ring buffer size backing `/metrics`

See `../README.md` for nginx reverse-proxy and systemd unit examples, and for the OpenMetrics scrape-param details (`flush`, `mode=average`) described below.

## Architecture

Readings arrive over MQTT and fan out to three independent handlers; sensor data no longer arrives over HTTP.

- **`databin/`** — in-memory storage. `DataBin` (databin.go) is a `map[string]*DataRingBuffer` keyed by sensor `place` name (e.g. `"kyoto"`, `"tokyo"`), created lazily per place on first write. `DataRingBuffer` (ringbuffer.go) is a fixed-size circular buffer of `*FreqDatum` (datum.go: `{Epoch int64, Freq float64}`), supporting iteration oldest-first or newest-first via callback (`PeekFromOlder`/`PeekFromNewer`, which return `true` from the callback to stop early). Two independent `DataBin` instances exist at runtime with different retention sizes — one for `/dump` (long history) and one for `/metrics` (short history for scraping).

- **`mqttrecv/`** — MQTT ingestion. `Subscriber` (subscriber.go) wraps an `eclipse/paho.mqtt.golang` client with `CleanSession=false`, `AutoReconnect`, and `ConnectRetry` (5s interval, matching the AVR-side Python publisher's reconnect interval) so a broker that's briefly unreachable — e.g. the WireGuard tunnel not up yet at process start — never crashes the process; `Start()` kicks off the connection asynchronously and returns immediately so the HTTP endpoints aren't gated on MQTT connectivity. `onConnect` subscribes to `MQTT_TOPIC_PREFIX + "#"` at QoS 1 and retries the subscribe itself (5s interval) if it fails while the connection stays open (e.g. an ACL problem) — connection-level state changes are still visible via `SetConnectionLostHandler`. On each message it extracts `place` from the topic suffix (`placeFromTopic`; rejects topics with no place segment or extra nesting) and parses the JSON payload into a `databin.FreqDatum` (`parsePayload`; rejects out-of-range frequency — `50±5`/`60±5` Hz — or non-positive epoch), then invokes the `ReceiveCallback` passed to `NewSubscriber`. This topic/payload/QoS contract (topic `power/freq/<place>`, payload `{"t":epoch,"f":freq}`, QoS1+retain on the publisher side) is shared with the firmware publishers — see `../firm/ESP8266/src/MqttUplink.cpp` and `../firm/AVR/utils/freq_sender.py`. **`../firm/ESP32` has not been migrated to MQTT yet** and still publishes over the old HTTP+MD5 scheme, so it currently cannot reach this receiver.

- **`httpsv/`** — HTTP layer, wired together in `server.go`, which also constructs and starts the `mqttrecv.Subscriber` (`startMqttSubscriber`) and passes it a callback that fans each incoming reading out to:
  - `dumperHandler` (dumper.go) — serves `/dump?place=<name>`, returning cached JSON of a place's ring buffer; cache is invalidated on every write.
  - `notificatorHandler` (notificator.go) — serves `/ws`, a gorilla/websocket endpoint that live-pushes each new reading (plus current connected-client count) to all connected browser clients. Runs one reader + one writer goroutine per connection, using ping/pong to detect dead peers.
  - `openmetriucsHandler` [sic] (openmetrics.go) — serves `/metrics` in OpenMetrics text format, either `mode=all` (every buffered sample, optionally `flush`-ing the buffer after — used to avoid Prometheus re-ingesting old samples) or `mode=average` (mean over the buffer).

- **`html/index.html`** — static frontend served separately (not by this Go binary — see the nginx example in `../README.md`); connects to `/ws` for live updates and Chart.js for the streaming graph, and links out to Ambient for long-term history.

## Notes for changes

- `DataRingBuffer` is not safe to resize in place except via `Init(-1)` (reuse current length) — see the `flush` path in `openmetrics.go`.
- The `/dump` JSON cache in `dumperHandler` is per-place and must be invalidated (`InvalidateJsonCache`) whenever that place's buffer is written — `Update` already does this; keep that pairing intact if the write path changes.
- The MQTT topic/payload/QoS contract in `mqttrecv` must stay in sync with the firmware publishers; don't change it unilaterally on the receiver side.
