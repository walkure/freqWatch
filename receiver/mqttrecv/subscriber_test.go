package mqttrecv

import (
	"fmt"
	"reflect"
	"testing"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	"github.com/walkure/freqWatch/databin"
)

func Test_deviceFromTopic(t *testing.T) {
	tests := []struct {
		name       string
		prefix     string
		topic      string
		wantDevice string
		wantOk     bool
	}{
		{"simple place", "power/freq/", "power/freq/kyoto", "kyoto", true},
		{"different prefix", "power/freq/", "other/kyoto", "", false},
		{"no device segment", "power/freq/", "power/freq", "", false},
		{"no device segment trailing slash", "power/freq/", "power/freq/", "", false},
		{"nested device", "power/freq/", "power/freq/kyoto/extra", "", false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			device, ok := deviceFromTopic(tt.prefix, tt.topic)
			if ok != tt.wantOk {
				t.Errorf("deviceFromTopic() ok = %v, want %v", ok, tt.wantOk)
			}
			if device != tt.wantDevice {
				t.Errorf("deviceFromTopic() device = %v, want %v", device, tt.wantDevice)
			}
		})
	}
}

func Test_isAuxiliaryTopic(t *testing.T) {
	tests := []struct {
		name   string
		prefix string
		topic  string
		want   bool
	}{
		{"status", "power/freq/", "power/freq/placea/status", true},
		{"error", "power/freq/", "power/freq/placea/error", true},
		{"frequency topic", "power/freq/", "power/freq/placea", false},
		{"unknown subtopic", "power/freq/", "power/freq/placea/other", false},
		{"no device", "power/freq/", "power/freq//status", false},
		{"device named status", "power/freq/", "power/freq/status", false},
		{"too deep", "power/freq/", "power/freq/a/b/status", false},
		{"different prefix", "power/freq/", "other/placea/status", false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			if got := isAuxiliaryTopic(tt.prefix, tt.topic); got != tt.want {
				t.Errorf("isAuxiliaryTopic(%q) = %v, want %v", tt.topic, got, tt.want)
			}
		})
	}
}

func Test_parsePayload(t *testing.T) {
	tests := []struct {
		name     string
		payload  string
		nominal  float64
		wantErr  bool
		wantFreq float64
		wantTs   int64
	}{
		{"valid 50Hz", `{"t":1723200000,"f":50.124}`, 50, false, 50.124, 1723200000},
		{"valid 60Hz", `{"t":1723200000,"f":59.987}`, 60, false, 59.987, 1723200000},
		{"edge low 50Hz", `{"t":1723200000,"f":45}`, 50, false, 45, 1723200000},
		{"edge high 60Hz", `{"t":1723200000,"f":65}`, 60, false, 65, 1723200000},
		{"invalid json", `not json`, 50, true, 0, 0},
		{"freq too low 50Hz", `{"t":1723200000,"f":44.124}`, 50, true, 0, 0},
		{"freq too high 60Hz", `{"t":1723200000,"f":65.124}`, 60, true, 0, 0},
		{"60Hz reading at 50Hz place", `{"t":1723200000,"f":60.001}`, 50, true, 0, 0},
		{"50Hz reading at 60Hz place", `{"t":1723200000,"f":50.001}`, 60, true, 0, 0},
		{"zero epoch", `{"t":0,"f":50.124}`, 50, true, 0, 0},
		{"negative epoch", `{"t":-1,"f":50.124}`, 50, true, 0, 0},
		{"before 2020", `{"t":1577836799,"f":50.124}`, 50, true, 0, 0},
		{"2020-01-01", `{"t":1577836800,"f":50.124}`, 50, false, 50.124, 1577836800},
		{"seconds since boot (no clock)", `{"t":3600,"f":50.124}`, 50, true, 0, 0},
		{"milliseconds", `{"t":1723200000000,"f":50.124}`, 50, true, 0, 0},
		{"just within future margin", `{"t":1723200300,"f":50.124}`, 50, false, 50.124, 1723200300},
		{"beyond future margin", `{"t":1723200301,"f":50.124}`, 50, true, 0, 0},
		{"long backlog is kept", `{"t":1722600000,"f":50.124}`, 50, false, 50.124, 1722600000},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			datum, err := parsePayload([]byte(tt.payload), tt.nominal, time.Unix(1723200000, 0))
			if (err != nil) != tt.wantErr {
				t.Fatalf("parsePayload() error = %v, wantErr %v", err, tt.wantErr)
			}
			if tt.wantErr {
				return
			}
			if datum.Freq != tt.wantFreq {
				t.Errorf("parsePayload() freq = %v, want %v", datum.Freq, tt.wantFreq)
			}
			if datum.Epoch != tt.wantTs {
				t.Errorf("parsePayload() epoch = %v, want %v", datum.Epoch, tt.wantTs)
			}
		})
	}
}

// fakeMessage is the minimum of mqtt.Message that onMessage reads.
type fakeMessage struct {
	mqtt.Message
	topic   string
	payload []byte
}

func (m fakeMessage) Topic() string   { return m.topic }
func (m fakeMessage) Payload() []byte { return m.payload }

func Test_onMessage_placeTable(t *testing.T) {
	type got struct {
		place string
		datum databin.FreqDatum
	}
	var received []got
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places: Places{
			"esp-a":  {ID: "kyoto", Nominal: 60},
			"pc817b": {ID: "tokyo", Nominal: 50},
		},
	}, func(place string, datum *databin.FreqDatum) {
		received = append(received, got{place, *datum})
	})

	for _, m := range []struct{ topic, payload string }{
		{"power/freq/esp-a", `{"t":1723200100,"f":60.01}`},   // -> kyoto
		{"power/freq/pc817b", `{"t":1723200101,"f":49.99}`},  // -> tokyo
		{"power/freq/kyoto", `{"t":1723200102,"f":60.02}`},   // place ID, not a device: dropped
		{"power/freq/unknown", `{"t":1723200103,"f":60.03}`}, // not in table: dropped
		{"power/freq/esp-a", `{"t":1723200104,"f":50.0}`},    // out of 60Hz range: dropped
		{"power/freq/esp-a/status", `{"up":1}`},              // auxiliary: dropped
		{"test/freq/esp-a", `{"t":1723200105,"f":60.05}`},    // other prefix: dropped
	} {
		s.onMessage(nil, fakeMessage{topic: m.topic, payload: []byte(m.payload)})
	}

	want := []got{
		{"kyoto", databin.FreqDatum{Epoch: 1723200100, Freq: 60.01}},
		{"tokyo", databin.FreqDatum{Epoch: 1723200101, Freq: 49.99}},
	}
	if !reflect.DeepEqual(received, want) {
		t.Errorf("received %+v, want %+v", received, want)
	}
}

func Test_onMessage_ch32vBoot(t *testing.T) {
	type boot struct {
		place string
		epoch int64
		rst   string
	}
	var boots []boot
	var readings int
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places:      Places{"esp-a": {ID: "kyoto", Nominal: 60}},
	}, func(string, *databin.FreqDatum) { readings++ })
	s.OnCh32vBoot(func(place string, epoch int64, rst string) {
		boots = append(boots, boot{place, epoch, rst})
	})

	now := time.Now().Unix()
	for _, m := range []struct{ topic, payload string }{
		{"power/freq/esp-a/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","detail":12000000,"icf":15,"target":0,"rst":"iwdg"}`, now)},
		{"power/freq/esp-a/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","detail":12000000,"icf":15,"target":0}`, now+1)}, // no rst
		{"power/freq/esp-a/error", fmt.Sprintf(`{"t":%d,"type":"no_zerocross_signal","detail":0}`, now)},                     // other type: ignored
		{"power/freq/esp-a/error", `{"t":3600,"type":"ch32v_boot","rst":"por"}`},                                             // clock not set: dropped
		{"power/freq/esp-a/error", `not json`},                                                     // dropped
		{"power/freq/other/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","rst":"por"}`, now)},   // not in table
		{"power/freq/esp-a/x/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","rst":"por"}`, now)}, // nested: not an error topic
		{"power/freq/esp-a/status", `{"t":1,"up":1}`},                                              // status: ignored
	} {
		s.onMessage(nil, fakeMessage{topic: m.topic, payload: []byte(m.payload)})
	}

	want := []boot{{"kyoto", now, "iwdg"}, {"kyoto", now + 1, ""}}
	if !reflect.DeepEqual(boots, want) {
		t.Errorf("boots %+v, want %+v", boots, want)
	}
	if readings != 0 {
		t.Errorf("%d error/status messages were passed on as readings", readings)
	}
}

func Test_onMessage_ch32vBootWithoutCallback(t *testing.T) {
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places:      Places{"esp-a": {ID: "kyoto", Nominal: 60}},
	}, nil)
	// Must not panic with no boot callback registered.
	s.onMessage(nil, fakeMessage{topic: "power/freq/esp-a/error", payload: []byte(`{"t":1723200000,"type":"ch32v_boot"}`)})
}
