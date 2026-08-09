# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this directory.

## What this is

`firm/ESP8266` is the ESP8266 (esp_wroom_02 / esp8285) firmware for freqWatch's sensor device. It watches GPIO12 for the zero-cross pulses of a power-line frequency sensor, computes the frequency once per second, and publishes it over MQTT (via a WireGuard tunnel) for the Go backend (`../../receiver`) to consume. It also serves `/metrics` (Prometheus/OpenMetrics text) directly from the device and forwards periodic readings to Ambient (a third-party dashboard, `lib/AsyncAmbient`) — both of those two paths are legacy/unrelated to the MQTT path and are treated as out of scope for MQTT-related changes. This directory is a subproject of the larger `freq_recv` monorepo (git root two levels up); see `../../receiver/CLAUDE.md` for the Go side.

## Build / flash / monitor

This is a PlatformIO project. On this machine the CLI isn't on `PATH`; find it via `~/.platformio/penv/Scripts/pio.exe` (Windows) if a bare `pio` fails.

```
pio run -e esp8266                              # esp_wroom_02 — the only real-hardware-verified target
pio run -e esp8285                               # compile-check only, never flashed/verified on real hardware
pio run -e esp8266 -t upload --upload-port COMx  # flash
pio device monitor -p COMx -b 74880 --filter esp8266_exception_decoder --filter time
```

`esp8266` and `esp8285` are the only two environments; there is no `platform_packages` core pin — both build against whatever Arduino core the `espressif8266` platform bundles by default ("vanilla"). **Do not add a `platform_packages` pin without checking first**: on at least one dev machine, `platform_packages` pointing at a specific `esp8266/Arduino` git revision picked up a *different, locally-modified* PlatformIO package cache (a `liblwip2` someone had custom-built for an unrelated experiment, cached under the same git-URL+revision hash) that hard-requires an `lwip_hook_ip4_route_src` symbol at link time. That is not a property of stock upstream esp8266/Arduino — it was cache pollution specific to that machine. If a `platform_packages` line ever reappears here and causes a link error mentioning `lwip_hook_ip4_route_src`, the fix is to drop the pin, not to implement the hook.

## Architecture

Three application-level modules in `src/`, each independent of the other two except through the narrow interfaces below (`main.cpp` is the only file that calls into more than one):

- **`FreqCapture.h`/`.cpp`** — GPIO12 FALLING-edge ISR (`captureIntrHandler`, IRAM_ATTR) accumulates cycle-count sums; `freqCaptureRead()` drains the accumulator and returns the frequency (or NaN if no samples). All ISR state is file-local (anonymous namespace); the only public surface is `freqCaptureBegin()` / `freqCaptureEnd()` (attach/detach the interrupt + pin mode) and `freqCaptureRead()`.
- **`MqttUplink.h`/`.cpp`** — WireGuard tunnel + `AsyncMqttClient` + ICMP ping watchdog (`bluemurder/ESP8266-ping`) + a fixed-size ring buffer (`SampleQueue`, 300 entries ≈ 5 min at 1 Hz) that decouples *observation* from *transmission*: `mqttUplinkPush(freq, ts)` always succeeds and queues; `mqttUplinkLoop()` (called unconditionally every `loop()`) drains whatever it can whenever a connection exists, publishing QoS1+retain and preserving the original observation timestamp (not the send time). See "MQTT contract" below for the wire format. All WiFi-event-driven work is flag-only (`mqttUplinkOnWifiGotIP()` / `mqttUplinkOnWifiDisconnected()` just set flags/attach a ticker) — the actual blocking WireGuard connect/handshake-wait happens inside `mqttUplinkLoop()`, which only runs from the main `loop()`, never from a `WiFiEventHandler` callback. **This is load-bearing, not a style choice**: doing WireGuard/MQTT connect work directly inside a `WiFiEventStationModeGotIP`/`Disconnected` callback has caused real Soft WDT crashes in the sibling reference project (`AsyncWGmqtt`, a separate repository, not part of this repo) because `delay()` doesn't yield safely from inside that callback context.
- **`main.cpp`** — wiring only: `setup()`/`loop()`, WiFi event handlers, the `/metrics` `AsyncWebServer` handler, `AQMI2CLCD` display updates, and the ~31-tick periodic Ambient send. `load()` (the 1 Hz tick handler) is the one place that touches all three subsystems: reads `freqCaptureRead()`, updates the LCD, conditionally calls `mqttUplinkPush()` (skipped until NTP has produced a sane epoch, i.e. `time(NULL) >= 100`), and periodically sends to Ambient.

`lib/AsyncAmbient` and `lib/AQMLCD` are self-contained device/protocol libraries, out of scope for MQTT work. `lib/AsyncSender` (the old MD5-signed HTTP GET sender this device used before the MQTT migration) has been deleted — if you need to see how it worked, it's in git history before commit `6fc2ffc`.

## Config

`src/config.cpp` is gitignored and holds real secrets (WiFi credentials, WireGuard private key, MQTT credentials); `src/config-cpp.dist` is the committed template — keep both in sync when adding/removing a config field. All string config is `PROGMEM extern const char x[]`; anything handed to a library that holds the pointer past the current call (esp_wireguard, AsyncMqttClient) must first be copied into a stable RAM `String` (see `loadRuntimeConfig()` in `MqttUplink.cpp`) — those libraries call plain `strlen`/`memcpy`-family functions on it internally, which are not PROGMEM-safe on ESP8266 (unaligned flash reads can hard-fault). Don't try to "fix" this by making the libraries PROGMEM-aware; it was evaluated and rejected — see `mqttClientIdStr`/`mqttTopicStr` for the pattern to follow (build once in `loadRuntimeConfig()`, hand out `.c_str()`).

## MQTT contract (topic/payload the Go/Python side must match)

- topic: `power/freq/<place>` (e.g. `power/freq/kyoto`); a subscriber wanting all devices uses `power/freq/#`.
- payload: JSON `{"t": <epoch seconds>, "f": <frequency>}` — `t` is the original observation time, not the publish time.
- QoS1, retain=true, `cleanSession=false`. clientId is `"freq-esp8266-" + place` (other platforms use their own prefix, e.g. AVR uses `freq-avr-<place>` — clientIds must not collide, the broker will kick whichever client loses the race).
- Broker is only reachable over the WireGuard tunnel; there's no public endpoint.

## Testing

There's no unit test suite — this is validated on real hardware. The last full pass (2026-08-09) exercised: clean build of both envs, `/metrics` still correct, WiFi disconnect/reconnect, WireGuard-peer-only restart (tunnel bounces, WiFi stays up), broker-unresponsive-but-tunnel-healthy (`kill -STOP` on the broker process — must be a real freeze, not a normal service stop, or you just get a clean TCP RST and never exercise the MQTT-level keepalive/ping-timeout path that `walkure/async-mqtt-client` specifically fixes), ring-buffer accumulate-then-burst-drain with original timestamps preserved, and retain (`mosquitto_sub -t "power/freq/#" -v --retained-only` returns the last value instantly with no live publish needed). If you change anything in `MqttUplink.cpp`, re-running at least the broker-unresponsive and WiFi-disconnect cases on real hardware is the bar, not just a clean build.
