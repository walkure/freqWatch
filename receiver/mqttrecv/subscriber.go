package mqttrecv

import (
	"encoding/json"
	"fmt"
	"log"
	"strings"
	"sync"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/walkure/freqWatch/databin"
)

type ReceiveCallback func(place string, datum *databin.FreqDatum)

// BootCallback is called for each "ch32v_boot" event on a place's /error
// topic: the CH32V003 sensor MCU restarted. epoch is when the sender first
// saw the BOOT line, rst its reset cause as sent (e.g. "por", "iwdg",
// "pin+iwdg"; empty if the BOOT line had none). The same event can arrive
// more than once (QoS1 redelivery); de-duplicating is up to the callee.
type BootCallback func(place string, epoch int64, rst string)

const (
	// defaultConnectRetryInterval matches the 5 s reconnect interval of the
	// (now removed) AVR-side Python publisher, so recovery behaviour is
	// consistent across the freq_recv MQTT clients.
	defaultConnectRetryInterval = 5 * time.Second

	subscribeRetryInterval = 5 * time.Second
)

// Config holds the MQTT broker connection details.
// The broker is expected to be reachable only through a pre-established
// WireGuard tunnel (see the "freq_recv MQTT契約" memory) — this package
// does not set up the tunnel itself.
type Config struct {
	// Broker is the connection URL, e.g. "tcp://10.x.x.x:1883".
	Broker   string
	ClientID string
	Username string
	Password string
	// TopicPrefix is prepended to a device ID to build the publish topic,
	// e.g. "power/freq/" for topic "power/freq/kyoto". The subscriber
	// subscribes to TopicPrefix+"#".
	TopicPrefix string
	// Places maps each device ID to the place its readings are recorded
	// as. Readings from devices not listed here are dropped.
	Places Places
	// ConnectRetryInterval is the wait between attempts of the initial
	// connection; zero means defaultConnectRetryInterval (5 s). Tests
	// shorten it so one failed loopback connect doesn't cost 5 s.
	ConnectRetryInterval time.Duration
}

type Subscriber struct {
	cfg      Config
	callback ReceiveCallback
	// bootCallback, if set (OnCh32vBoot, before Start), receives
	// "ch32v_boot" events from the /error topics.
	bootCallback BootCallback
	client       mqtt.Client

	// unknownMu guards unknownSeen, the devices already logged as not in
	// cfg.Places, so an unlisted sensor publishing every second logs once.
	unknownMu   sync.Mutex
	unknownSeen map[string]bool
}

func NewSubscriber(cfg Config, callback ReceiveCallback) *Subscriber {
	return &Subscriber{
		cfg:         cfg,
		callback:    callback,
		unknownSeen: make(map[string]bool),
	}
}

// Start connects to the broker and subscribes to cfg.TopicPrefix+"#" at QoS 1.
// The client retries the initial connection and auto-reconnects/re-subscribes
// on later connection loss, so Start does not wait for the connection to
// succeed before returning — the broker (reachable only via WireGuard) may
// not be up yet when this process starts, and that must not block the HTTP
// endpoints (/dump, /metrics, /ws) from serving.
func (s *Subscriber) Start() error {
	opts := mqtt.NewClientOptions().
		AddBroker(s.cfg.Broker).
		SetClientID(s.cfg.ClientID).
		SetCleanSession(false).
		SetAutoReconnect(true).
		SetConnectRetry(true).
		SetConnectRetryInterval(s.connectRetryInterval()).
		// With CleanSession=false the broker sends the session's queued
		// QoS1 messages right after CONNACK, possibly before onConnect has
		// subscribed (which is what registers the per-subscription
		// handler). paho drops a message with no handler and never
		// PUBACKs it, so the whole backlog after an outage could be lost,
		// and on mosquitto the unacked messages filling
		// max_inflight_messages stall delivery until the next reconnect.
		// A default handler catches those. Do not remove it.
		SetDefaultPublishHandler(s.onMessage).
		SetOnConnectHandler(s.onConnect).
		SetConnectionLostHandler(func(_ mqtt.Client, err error) {
			log.Printf("MQTT: connection lost: %v\n", err)
		})

	if s.cfg.Username != "" {
		opts.SetUsername(s.cfg.Username)
		opts.SetPassword(s.cfg.Password)
	} else if s.cfg.Password != "" {
		// MQTT (3.1.1) has no username-less password auth; the client library
		// silently drops the password in this case, so warn instead of
		// pretending MQTT_PASSWORD had any effect.
		log.Println("MQTT: MQTT_PASSWORD is set without MQTT_USERNAME; password will be ignored")
	}

	s.client = mqtt.NewClient(opts)
	s.client.Connect()
	return nil
}

// OnCh32vBoot registers cb for "ch32v_boot" events. Call it before Start.
func (s *Subscriber) OnCh32vBoot(cb BootCallback) {
	s.bootCallback = cb
}

func (s *Subscriber) connectRetryInterval() time.Duration {
	if s.cfg.ConnectRetryInterval > 0 {
		return s.cfg.ConnectRetryInterval
	}
	return defaultConnectRetryInterval
}

// testHookBeforeSubscribe, if set (tests only), runs in onConnect before the
// subscribe, to widen the window in which the broker delivers the queued
// messages of a persistent session ahead of Subscribe.
var testHookBeforeSubscribe func()

// onConnect is invoked by the client on its own goroutine for every
// (re)connect, so it is safe to block here while retrying the subscribe.
func (s *Subscriber) onConnect(c mqtt.Client) {
	topic := s.cfg.TopicPrefix + "#"
	log.Printf("MQTT: connected as %s, subscribing %s\n", s.cfg.ClientID, topic)

	if testHookBeforeSubscribe != nil {
		testHookBeforeSubscribe()
	}

	for {
		token := c.Subscribe(topic, 1, s.onMessage)
		token.Wait()
		if err := token.Error(); err != nil {
			log.Printf("MQTT: subscribe error: %v, retrying in %s\n", err, subscribeRetryInterval)
		} else {
			return
		}

		if !c.IsConnectionOpen() {
			// Connection dropped; a future reconnect re-invokes onConnect.
			return
		}
		time.Sleep(subscribeRetryInterval)
	}
}

func (s *Subscriber) onMessage(_ mqtt.Client, msg mqtt.Message) {
	if device, ok := errorTopicDevice(s.cfg.TopicPrefix, msg.Topic()); ok {
		s.onError(device, msg)
		return
	}
	if isAuxiliaryTopic(s.cfg.TopicPrefix, msg.Topic()) {
		return // status: not a frequency reading; not consumed (yet)
	}

	device, ok := deviceFromTopic(s.cfg.TopicPrefix, msg.Topic())
	if !ok {
		log.Printf("MQTT: cannot extract device from topic %q\n", msg.Topic())
		return
	}

	place, ok := s.cfg.Places[device]
	if !ok {
		s.logUnknownDevice(device, msg.Topic())
		return
	}

	datum, err := parsePayload(msg.Payload(), place.Nominal, time.Now())
	if err != nil {
		log.Printf("MQTT: invalid payload on topic %q: %v\n", msg.Topic(), err)
		return
	}

	if s.callback != nil {
		s.callback(place.ID, datum)
	}
}

// onError handles <prefix><device>/error. Only "ch32v_boot" is consumed (for
// /metrics); the other types (tcxo_lock_failed, no_zerocross_signal) repeat
// about once a second while the condition lasts and are ignored for now.
// Unknown devices are dropped silently: their readings are already logged
// once by logUnknownDevice.
func (s *Subscriber) onError(device string, msg mqtt.Message) {
	if s.bootCallback == nil {
		return
	}
	place, ok := s.cfg.Places[device]
	if !ok {
		return
	}
	ev, err := parseErrorPayload(msg.Payload(), time.Now())
	if err != nil {
		log.Printf("MQTT: invalid payload on topic %q: %v\n", msg.Topic(), err)
		return
	}
	if ev.Type != "ch32v_boot" {
		return
	}
	s.bootCallback(place.ID, ev.Epoch, ev.Rst)
}

// errorEvent is the part of an /error payload the receiver reads; see "MQTT
// contract" in ../firm/ESP8266/CLAUDE.md for the rest.
type errorEvent struct {
	Epoch int64  `json:"t"`
	Type  string `json:"type"`
	Rst   string `json:"rst"`
}

// parseErrorPayload decodes an /error payload, applying the same bounds on t
// as parsePayload.
func parseErrorPayload(payload []byte, now time.Time) (*errorEvent, error) {
	var ev errorEvent
	if err := json.Unmarshal(payload, &ev); err != nil {
		return nil, err
	}
	if ev.Epoch < minEpoch {
		return nil, fmt.Errorf("epoch too old: %d", ev.Epoch)
	}
	if limit := now.Add(maxFutureSkew).Unix(); ev.Epoch > limit {
		return nil, fmt.Errorf("epoch %d is more than %s ahead of now", ev.Epoch, maxFutureSkew)
	}
	return &ev, nil
}

func (s *Subscriber) logUnknownDevice(device, topic string) {
	s.unknownMu.Lock()
	defer s.unknownMu.Unlock()
	if s.unknownSeen[device] {
		return
	}
	s.unknownSeen[device] = true
	log.Printf("MQTT: device %q (topic %q) is not in the place table; dropping its readings\n", device, topic)
}

func (s *Subscriber) Disconnect() {
	if s.client != nil {
		s.client.Disconnect(250)
	}
}

// auxiliaryTopicSuffixes are the per-place subtopics the ESP8266 firmware
// publishes next to the frequency topic (see "MQTT contract" in
// ../firm/ESP8266/CLAUDE.md): "/status" (retained, every 60 s) and "/error"
// (CH32V003 error/boot events, ~1 Hz while an error persists). They arrive
// because we subscribe to <prefix>#, and without this check every one of
// them would be logged as an unparseable topic.
var auxiliaryTopicSuffixes = []string{"/status", "/error"}

// isAuxiliaryTopic reports whether topic is exactly <prefix><device><suffix>
// for one of auxiliaryTopicSuffixes and a non-empty, un-nested device.
func isAuxiliaryTopic(prefix, topic string) bool {
	for _, suffix := range auxiliaryTopicSuffixes {
		if !strings.HasSuffix(topic, suffix) {
			continue
		}
		if _, ok := deviceFromTopic(prefix, strings.TrimSuffix(topic, suffix)); ok {
			return true
		}
	}
	return false
}

// errorTopicDevice returns the device of a topic <prefix><device>/error.
func errorTopicDevice(prefix, topic string) (string, bool) {
	if !strings.HasSuffix(topic, "/error") {
		return "", false
	}
	return deviceFromTopic(prefix, strings.TrimSuffix(topic, "/error"))
}

// deviceFromTopic extracts the device ID from a topic of the form
// prefix+"<device>". It rejects topics with no device segment or with
// nested levels beyond the device (e.g. "power/freq" or "power/freq/a/b").
func deviceFromTopic(prefix, topic string) (string, bool) {
	if !strings.HasPrefix(topic, prefix) {
		return "", false
	}
	device := strings.TrimPrefix(topic, prefix)
	if device == "" || strings.Contains(device, "/") {
		return "", false
	}
	return device, true
}

// minEpoch and maxFutureSkew bound a reading's t. The publishers only send
// NTP-synced time, so anything outside is a bug (seconds since boot, t in
// milliseconds, a clock gone wrong): it would be rejected by Prometheus /
// VictoriaMetrics as too far in the future, or, on /ws, stall the live
// stream until the 1 h rewind rule in epochGate lets real readings through
// again. There is deliberately no "too old" bound relative to now: the
// persistent session can deliver hours or days of genuine backlog after the
// receiver was down.
const (
	minEpoch      = 1577836800 // 2020-01-01T00:00:00Z
	maxFutureSkew = 5 * time.Minute
)

// parsePayload decodes {"t":epoch,"f":freq} and rejects a frequency more than
// freqTolerance away from nominal, or an epoch before minEpoch or more than
// maxFutureSkew after now.
func parsePayload(payload []byte, nominal float64, now time.Time) (*databin.FreqDatum, error) {
	var datum databin.FreqDatum
	if err := json.Unmarshal(payload, &datum); err != nil {
		return nil, err
	}

	if datum.Freq < nominal-freqTolerance || datum.Freq > nominal+freqTolerance {
		return nil, fmt.Errorf("freq out of range: %f", datum.Freq)
	}
	if datum.Epoch < minEpoch {
		return nil, fmt.Errorf("epoch too old: %d", datum.Epoch)
	}
	if limit := now.Add(maxFutureSkew).Unix(); datum.Epoch > limit {
		return nil, fmt.Errorf("epoch %d is more than %s ahead of now", datum.Epoch, maxFutureSkew)
	}

	return &datum, nil
}
