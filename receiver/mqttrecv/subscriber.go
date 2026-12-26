package mqttrecv

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/walkure/freqWatch/databin"
)

// ReceiveCallback is called for each valid reading of a configured device:
// place is the place ID it is recorded as, device the topic segment it came
// from (a place can have several devices, see Places.Sources).
type ReceiveCallback func(place, device string, datum *databin.FreqDatum)

// AuxCallback is called for each message on a configured place's /status
// or /error topic (see "MQTT contract" in ../firm/ESP8266/CLAUDE.md; the
// ESP32 firmware sends its own set of fields). The same message can arrive
// more than once (QoS1 redelivery), an /error backlog can arrive after the
// newer events, and every (re)subscribe delivers the retained, possibly old,
// /status again: de-duplicating and ordering by Epoch is up to the callee.
type AuxCallback func(place, device string, msg *AuxMessage)

// AuxMessage is a decoded /status or /error payload: a flat JSON object with
// "t" (epoch seconds), for /error "type", and any other fields.
type AuxMessage struct {
	Epoch int64
	// Type is the "type" field (the error type on /error; empty if absent).
	Type string
	// Numbers holds the numeric fields other than "t", as the JSON number
	// text that was sent (so integers beyond 2^53 are not rounded).
	Numbers map[string]string
	// Strings holds the string fields other than "type". Fields of any
	// other JSON type (bool, null, object, array) are left out.
	Strings map[string]string
}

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
	// statusCallback and errorCallback, if set (OnStatus/OnError, before
	// Start), receive the /status and /error messages of configured places.
	statusCallback AuxCallback
	errorCallback  AuxCallback
	client         mqtt.Client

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

// OnStatus registers cb for /status messages. Call it before Start.
func (s *Subscriber) OnStatus(cb AuxCallback) {
	s.statusCallback = cb
}

// OnError registers cb for /error messages (every type, including
// "ch32v_boot"). Call it before Start.
func (s *Subscriber) OnError(cb AuxCallback) {
	s.errorCallback = cb
}

func (s *Subscriber) connectRetryInterval() time.Duration {
	if s.cfg.ConnectRetryInterval > 0 {
		return s.cfg.ConnectRetryInterval
	}
	return defaultConnectRetryInterval
}

// testHookBeforeSubscribe, if set (tests only), runs in onConnect before the
// subscribe, to widen the window in which the broker delivers the queued
// messages of a persistent session ahead of Subscribe. Atomic because the
// test resets it while a subscriber's onConnect may still be reading it.
var testHookBeforeSubscribe atomic.Pointer[func()]

// onConnect is invoked by the client on its own goroutine for every
// (re)connect, so it is safe to block here while retrying the subscribe.
func (s *Subscriber) onConnect(c mqtt.Client) {
	topic := s.cfg.TopicPrefix + "#"
	log.Printf("MQTT: connected as %s, subscribing %s\n", s.cfg.ClientID, topic)

	if hook := testHookBeforeSubscribe.Load(); hook != nil {
		(*hook)()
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
	if device, suffix, ok := auxiliaryTopicDevice(s.cfg.TopicPrefix, msg.Topic()); ok {
		switch suffix {
		case "/status":
			s.onAux(device, msg, s.statusCallback, staleRetainedStatus)
		case "/error":
			s.onAux(device, msg, s.errorCallback, staleRetainedReading)
		}
		return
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

	now := time.Now()
	datum, err := parsePayload(msg.Payload(), place.Nominal, now)
	if err != nil {
		log.Printf("MQTT: invalid payload on topic %q: %v\n", msg.Topic(), err)
		return
	}
	if staleRetained(msg, datum.Epoch, now, staleRetainedReading) {
		return
	}

	if s.callback != nil {
		s.callback(place.ID, device, datum)
	}
}

// onAux decodes a /status or /error message of a configured place and hands
// it to cb. Unknown devices are dropped silently: their readings are already
// logged once by logUnknownDevice.
func (s *Subscriber) onAux(device string, msg mqtt.Message, cb AuxCallback, staleAfter time.Duration) {
	if cb == nil {
		return
	}
	place, ok := s.cfg.Places[device]
	if !ok {
		return
	}
	now := time.Now()
	aux, err := parseAuxPayload(msg.Payload(), now)
	if err != nil {
		log.Printf("MQTT: invalid payload on topic %q: %v\n", msg.Topic(), err)
		return
	}
	if staleRetained(msg, aux.Epoch, now, staleAfter) {
		return
	}
	cb(place.ID, device, aux)
}

// A retained message is delivered again on every (re)subscribe, and it is
// the publisher's last message, however old: a sensor that stopped days ago
// would have its last reading recorded (and stored long-term) once per
// receiver start or reconnect, and its last status shown as current. Such a
// message is dropped when its t is older than these. They never carry
// anything else: the persistent session delivers every message published
// while the receiver was away as an ordinary (not retained) message, and a
// live publisher's retained message is a second or so old.
const (
	// staleRetainedReading is for readings (sent every second) and errors
	// (not retained by the firmware at all). It equals httpsv's
	// failoverAfter: older than that, the device counts as silent anyway.
	staleRetainedReading = 10 * time.Second
	// staleRetainedStatus is for /status, sent once a minute.
	staleRetainedStatus = 3 * time.Minute
)

// staleRetained reports (and logs) whether msg is a retained copy whose t is
// more than staleAfter before now.
func staleRetained(msg mqtt.Message, epoch int64, now time.Time, staleAfter time.Duration) bool {
	if !msg.Retained() {
		return false
	}
	age := now.Sub(time.Unix(epoch, 0))
	if age <= staleAfter {
		return false
	}
	log.Printf("MQTT: dropping retained message on topic %q: t=%d is %s old\n", msg.Topic(), epoch, age.Truncate(time.Second))
	return true
}

// parseAuxPayload decodes a /status or /error payload, applying the same
// bounds on t as parsePayload.
func parseAuxPayload(payload []byte, now time.Time) (*AuxMessage, error) {
	dec := json.NewDecoder(bytes.NewReader(payload))
	dec.UseNumber()
	var fields map[string]any
	if err := dec.Decode(&fields); err != nil {
		return nil, err
	}
	tNum, ok := fields["t"].(json.Number)
	if !ok {
		return nil, fmt.Errorf("no numeric t")
	}
	epoch, err := tNum.Int64()
	if err != nil {
		return nil, fmt.Errorf("t is not an integer: %v", err)
	}
	if epoch < minEpoch {
		return nil, fmt.Errorf("epoch too old: %d", epoch)
	}
	if limit := now.Add(maxFutureSkew).Unix(); epoch > limit {
		return nil, fmt.Errorf("epoch %d is more than %s ahead of now", epoch, maxFutureSkew)
	}

	aux := &AuxMessage{
		Epoch:   epoch,
		Numbers: make(map[string]string),
		Strings: make(map[string]string),
	}
	for k, v := range fields {
		switch v := v.(type) {
		case json.Number:
			if k != "t" {
				aux.Numbers[k] = v.String()
			}
		case string:
			if k == "type" {
				aux.Type = v
			} else {
				aux.Strings[k] = v
			}
		}
	}
	return aux, nil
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

// auxiliaryTopicSuffixes are the per-place subtopics the firmware publishes
// next to the frequency topic (see "MQTT contract" in
// ../firm/ESP8266/CLAUDE.md): "/status" (retained, every 60 s) and "/error"
// (error/boot events, ~1 Hz while an error persists). They arrive because we
// subscribe to <prefix>#; a new subtopic must be added here (and handled in
// onMessage), or every message on it is logged as an unparseable topic.
var auxiliaryTopicSuffixes = []string{"/status", "/error"}

// auxiliaryTopicDevice reports whether topic is exactly
// <prefix><device><suffix> for one of auxiliaryTopicSuffixes and a
// non-empty, un-nested device, and returns the device and suffix.
func auxiliaryTopicDevice(prefix, topic string) (device, suffix string, ok bool) {
	for _, suffix := range auxiliaryTopicSuffixes {
		if !strings.HasSuffix(topic, suffix) {
			continue
		}
		if device, ok := deviceFromTopic(prefix, strings.TrimSuffix(topic, suffix)); ok {
			return device, suffix, true
		}
	}
	return "", "", false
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
