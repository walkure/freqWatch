package mqttrecv

import (
	"encoding/json"
	"fmt"
	"log"
	"strings"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/walkure/freqWatch/databin"
)

type ReceiveCallback func(place string, datum *databin.FreqDatum)

const (
	ceilFreq  = 60 + 5
	floorFreq = 50 - 5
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
	// TopicPrefix is prepended to a place name to build the publish topic,
	// e.g. "power/freq/" for topic "power/freq/kyoto". The subscriber
	// subscribes to TopicPrefix+"#".
	TopicPrefix string
}

type Subscriber struct {
	cfg      Config
	callback ReceiveCallback
	client   mqtt.Client
}

func NewSubscriber(cfg Config, callback ReceiveCallback) *Subscriber {
	return &Subscriber{
		cfg:      cfg,
		callback: callback,
	}
}

// Start connects to the broker and subscribes to cfg.TopicPrefix+"#" at QoS 1.
// The client auto-reconnects and re-subscribes on connection loss.
func (s *Subscriber) Start() error {
	opts := mqtt.NewClientOptions().
		AddBroker(s.cfg.Broker).
		SetClientID(s.cfg.ClientID).
		SetCleanSession(false).
		SetAutoReconnect(true).
		SetOnConnectHandler(s.onConnect).
		SetConnectionLostHandler(func(_ mqtt.Client, err error) {
			log.Printf("MQTT: connection lost: %v", err)
		})

	if s.cfg.Username != "" {
		opts.SetUsername(s.cfg.Username)
		opts.SetPassword(s.cfg.Password)
	}

	s.client = mqtt.NewClient(opts)

	token := s.client.Connect()
	token.Wait()
	return token.Error()
}

func (s *Subscriber) onConnect(c mqtt.Client) {
	topic := s.cfg.TopicPrefix + "#"
	log.Printf("MQTT: connected as %s, subscribing %s\n", s.cfg.ClientID, topic)

	if token := c.Subscribe(topic, 1, s.onMessage); token.Wait() && token.Error() != nil {
		log.Printf("MQTT: subscribe error: %v", token.Error())
	}
}

func (s *Subscriber) onMessage(_ mqtt.Client, msg mqtt.Message) {
	place, ok := placeFromTopic(s.cfg.TopicPrefix, msg.Topic())
	if !ok {
		log.Printf("MQTT: cannot extract place from topic %q\n", msg.Topic())
		return
	}

	datum, err := parsePayload(msg.Payload())
	if err != nil {
		log.Printf("MQTT: invalid payload on topic %q: %v\n", msg.Topic(), err)
		return
	}

	if s.callback != nil {
		s.callback(place, datum)
	}
}

func (s *Subscriber) Disconnect() {
	if s.client != nil {
		s.client.Disconnect(250)
	}
}

// placeFromTopic extracts the place name from a topic of the form
// prefix+"<place>". It rejects topics with no place segment or with
// nested levels beyond the place (e.g. "power/freq" or "power/freq/a/b").
func placeFromTopic(prefix, topic string) (string, bool) {
	if !strings.HasPrefix(topic, prefix) {
		return "", false
	}
	place := strings.TrimPrefix(topic, prefix)
	if place == "" || strings.Contains(place, "/") {
		return "", false
	}
	return place, true
}

func parsePayload(payload []byte) (*databin.FreqDatum, error) {
	var datum databin.FreqDatum
	if err := json.Unmarshal(payload, &datum); err != nil {
		return nil, err
	}

	if datum.Freq < floorFreq || datum.Freq > ceilFreq {
		return nil, fmt.Errorf("freq out of range: %f", datum.Freq)
	}
	if datum.Epoch <= 0 {
		return nil, fmt.Errorf("invalid epoch: %d", datum.Epoch)
	}

	return &datum, nil
}
