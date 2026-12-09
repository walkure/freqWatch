# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What you must

You must use Japanese.

## What this is

`receiver` is the Go backend of freqWatch, a system that collects power-line frequency readings (Japan runs 60Hz in the west/Kyoto and 50Hz in the east/Tokyo) from remote sensor devices and serves them for real-time display and Prometheus/OpenMetrics scraping. This directory is a subproject of the larger `freq_recv` monorepo (git root one level up), which also contains the firmware (`../firm/ESP32`, `../firm/ESP8266`, `../firm/CH32V003`, `../firm/rp2040*`; the old `../firm/AVR` was removed in 2026-12 and is in git history) that runs on the sensor devices, and standalone graphing tools (`../grapher`, `../pygrapher`) — none of that firmware code is part of this Go module.

Module path: `github.com/walkure/freqWatch`.

## Commands

Run all commands from this directory (`receiver/`).

```
go build .              # build the freqWatch binary
go test ./...           # run all tests (includes e2e/, which spins up an embedded MQTT broker)
go test ./databin/...   # test a single package
go test ./mqttrecv/... -run Test_parsePayload   # run a single test
go vet ./...
node --test html/chartData.test.mjs   # frontend unit tests (Node 18+, no install step)
```

There is no separate lint/format tooling configured beyond `gofmt`/`go vet`. `-race` does not work in this dev environment (Windows/mingw gcc mismatch causes a 0xC0000139 crash) — not a code issue, just can't be used here.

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

Readings arrive over MQTT and fan out to three independent handlers; sensor data no longer arrives over HTTP. **MQTT delivery is not guaranteed monotonic or duplicate-free per place** (QoS1 is at-least-once, and a reconnecting sensor can replay buffered older samples after newer ones already seen) — every consumer of the data (databin/openmetrics, and the frontend) has to tolerate this rather than assume in-order, deduplicated input.

- **`databin/`** — in-memory storage. `DataBin` (databin.go) is a `map[string]*DataRingBuffer` keyed by sensor `place` name (e.g. `"kyoto"`, `"tokyo"`), created lazily per place. `Push(place, datum)` atomically gets-or-creates the ring buffer and appends in one call (holding the map lock the whole time), so `LookupRingBuffer`/`ListRingBuffer` never observe a place that was registered but not yet populated; prefer `Push` over the separate `GetRingBuffer`+`PushBack` for any new write path. `DataRingBuffer` (ringbuffer.go) is a fixed-size circular buffer of `*FreqDatum` (datum.go: `{Epoch int64, Freq float64}`), supporting iteration oldest-first or newest-first via callback (`PeekFromOlder`/`PeekFromNewer`, which return `true` from the callback to stop early; `PeekFromOlder` sorts by `Epoch`, `PeekFromNewer` is raw insertion/arrival order and is *not* chronological). All field access happens under the buffer's own lock (including inside `Init`) — don't read `head`/`tail`/`data` outside the lock even for a quick check. Two independent `DataBin` instances exist at runtime with different retention sizes — one for `/dump` (long history) and one for `/metrics` (short history for scraping).

- **`mqttrecv/`** — MQTT ingestion. `Subscriber` (subscriber.go) wraps an `eclipse/paho.mqtt.golang` client with `CleanSession=false`, `AutoReconnect`, and `ConnectRetry` (5s interval, matching the reconnect interval of the old, now removed, AVR-side Python publisher) so a broker that's briefly unreachable — e.g. the WireGuard tunnel not up yet at process start — never crashes the process; `Start()` kicks off the connection asynchronously and returns immediately so the HTTP endpoints aren't gated on MQTT connectivity. `onConnect` subscribes to `MQTT_TOPIC_PREFIX + "#"` at QoS 1 and retries the subscribe itself (5s interval) if it fails while the connection stays open (e.g. an ACL problem) — connection-level state changes are still visible via `SetConnectionLostHandler`. On each message it extracts `place` from the topic suffix (`placeFromTopic`; rejects topics with no place segment or extra nesting) and parses the JSON payload into a `databin.FreqDatum` (`parsePayload`; rejects out-of-range frequency — `50±5`/`60±5` Hz — or non-positive epoch), then invokes the `ReceiveCallback` passed to `NewSubscriber`. It passes every datum through unfiltered, including `t` going *backwards*: the ESP8266 resends up to 5 un-PUBACKed QoS1 samples from the oldest after a reconnect/PUBACK timeout (a subscriber can see ..., 104, 100, 101, ...), and every (re)subscribe also delivers the retained (old) sample. Each consumer handles that itself (see below) — don't add a drop filter here, because `/metrics` feeds long-term storage and must never lose a sample. This topic/payload/QoS contract (topic `power/freq/<place>`, payload `{"t":epoch,"f":freq}`, QoS1+retain on the publisher side) is shared with the firmware publishers — see `../firm/ESP8266/src/MqttUplink.cpp` and `../firm/CH32V003/host/freq_mqtt_sender.py`. **`../firm/ESP32` has not been migrated to MQTT yet** and still publishes over the old HTTP+MD5 scheme, so it currently cannot reach this receiver.

- **`httpsv/`** — HTTP layer. `Config`/`NewServer`/`Server` (server.go) are the testable core: `NewServer(cfg)` builds the handlers, starts an `mqttrecv.Subscriber`, and binds `cfg.Listener` on its own `http.NewServeMux` (never the global `http.DefaultServeMux`, so multiple `Server`s can coexist in one process — see `e2e/`); `Server.Serve()` blocks serving, `Server.Close(ctx)` disconnects MQTT and shuts the HTTP server down gracefully. `StartHttpServer()` is the production entrypoint: `configFromEnv()`/`mqttConfigFromEnv()` read and validate all the `*_ENV` vars listed above (fail-fast via `log.Fatal`/`log.Fatalf`, same as before), then call `NewServer` and block on `Serve()`. The shared callback fans each incoming reading out to:
  - `dumperHandler` (dumper.go) — serves `/dump?place=<name>`, returning cached JSON of a place's ring buffer (via `PeekFromNewer`, i.e. arrival order, not sorted by `Epoch`); cache is invalidated on every write.
  - `notificatorHandler` (notificator.go) — serves `/ws`, a gorilla/websocket endpoint that live-pushes each new reading (plus current connected-client count) to all connected browser clients. Only readings whose `Epoch` is newer than the last one pushed for that place are pushed (`epochGate` in epochgate.go, applied in `NewServer`'s callback), so the stream is strictly increasing in `t` per place; the dropped ones are always redelivered/retained copies. A step back of more than 1 h is accepted as a new baseline, mirroring the ESP8266's clock-step rule in `loop()`. Runs one reader + one writer goroutine per connection, using ping/pong to detect dead peers. `Notify()` copies client channels under a read lock and sends *outside* the lock — don't reintroduce closing a client's channel from the cleanup path (it used to, and a client disconnecting while `Notify()` held a stale reference caused a send-on-closed-channel panic that crashed the whole process, since this runs on the MQTT callback goroutine with no `net/http` recovery; fixed in `77a6461`).
  - `openmetriucsHandler` [sic] (openmetrics.go) — serves `/metrics` in OpenMetrics text format, either `mode=all` (every buffered sample in ascending-`Epoch` order via `PeekFromOlder` — Prometheus silently drops samples fed newest-first, so this ordering matters; consecutive duplicate `Epoch`s for the same place are skipped, since a QoS1-redelivered reading would otherwise emit two samples at the same timestamp and Prometheus logs a warning for that; with `flush`, a redelivery that arrives after a scrape is served again in the next one with an older timestamp — Prometheus rejects it as out-of-order, which is harmless because it is a copy of an already-ingested sample; optionally `flush`-ing the buffer after, to avoid re-serving the same samples across separate scrapes — VictoriaMetrics tolerates both of these differently/more leniently than Prometheus, but this is written for Prometheus) or `mode=average` (mean over the buffer; no explicit per-sample timestamp in the output, so ordering/duplication don't apply there, though a redelivered duplicate does currently skew the average slightly by being counted twice).

- **`html/`** — static frontend served separately (not by this Go binary — see the nginx example in `../README.md`). `index.html` connects to `/ws` for live updates and Chart.js for the streaming graph, and links out to Ambient for long-term history. `chartData.js` (ES module, also exposes `window.upsertDataPoint`/`window.isNewestReading` for the classic `<script>` in `index.html`) holds the DOM-free logic that sorts/de-duplicates incoming points by `Epoch` and gates the "current value" display against stale/out-of-order redeliveries — see `html/README.md` for how to run its Node-based unit tests (`html/chartData.test.mjs`).

## Notes for changes

- `DataRingBuffer` is not safe to resize in place except via `Init(-1)` (reuse current length) — see the `flush` path in `openmetrics.go`.
- The `/dump` JSON cache in `dumperHandler` is per-place and must be invalidated (`InvalidateJsonCache`) whenever that place's buffer is written — `Update` already does this; keep that pairing intact if the write path changes.
- The MQTT topic/payload/QoS contract in `mqttrecv` must stay in sync with the firmware publishers; don't change it unilaterally on the receiver side.
- **Don't change the subscriber's session settings** — fixed `MQTT_CLIENT_ID`, `CleanSession=false`, QoS1 subscribe are load-bearing, not defaults that happen to be there. After any outage the ESP8266 publishes its whole backlog (up to 300 samples) within a second or two of reconnecting. If the broker itself was frozen or restarted, every subscriber is dropped at the same moment and reconnects about a second later, so a clean-session subscriber misses that entire backlog. Verified on hardware 2026-11-15 with a 90 s `kill -STOP` of mosquitto: clean-session `mosquitto_sub` lost 57–64 s of samples; `mosquitto_sub -c -q 1 -i <fixed id>` lost none (1 QoS1 duplicate). Also don't run two receiver instances with the same `MQTT_CLIENT_ID` — the broker kicks one, and the persistent session is shared. Details: `../firm/ESP8266/CLAUDE.md` "MQTT contract".
- The ESP8266 also publishes `power/freq/<place>/status` (retained, every 60 s: UART link health and counters) and `power/freq/<place>/error` (CH32V003 error/boot events, ~1 Hz while an error persists) — payloads in `../firm/ESP8266/CLAUDE.md` "MQTT contract". The receiver subscribes to `<prefix>#`, so it receives these; `onMessage` drops them silently via `isAuxiliaryTopic` (exact `<prefix><place>/status` or `/error`), before `placeFromTopic`, which still rejects (and logs) any other nested topic. They are not consumed yet. To start consuming one, branch on it in `onMessage` rather than loosening `placeFromTopic`, and add any new firmware subtopic to `auxiliaryTopicSuffixes`, or it will be logged as `cannot extract place from topic` every time it arrives.
- Don't assume MQTT-sourced data is ordered or deduplicated anywhere in this codebase (receiver or frontend) — see the note at the top of Architecture. When adding a new consumer of `FreqDatum` data, check whether it needs the same treatment as `openmetrics.go`/`chartData.js` already got.
