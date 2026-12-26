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

func Test_auxiliaryTopicDevice(t *testing.T) {
	tests := []struct {
		name       string
		prefix     string
		topic      string
		wantDevice string
		wantSuffix string
		want       bool
	}{
		{"status", "power/freq/", "power/freq/placea/status", "placea", "/status", true},
		{"error", "power/freq/", "power/freq/placea/error", "placea", "/error", true},
		{"frequency topic", "power/freq/", "power/freq/placea", "", "", false},
		{"unknown subtopic", "power/freq/", "power/freq/placea/other", "", "", false},
		{"no device", "power/freq/", "power/freq//status", "", "", false},
		{"device named status", "power/freq/", "power/freq/status", "", "", false},
		{"too deep", "power/freq/", "power/freq/a/b/status", "", "", false},
		{"different prefix", "power/freq/", "other/placea/status", "", "", false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			device, suffix, ok := auxiliaryTopicDevice(tt.prefix, tt.topic)
			if ok != tt.want || device != tt.wantDevice || suffix != tt.wantSuffix {
				t.Errorf("auxiliaryTopicDevice(%q) = %q, %q, %v; want %q, %q, %v",
					tt.topic, device, suffix, ok, tt.wantDevice, tt.wantSuffix, tt.want)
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
	topic    string
	payload  []byte
	retained bool
}

func (m fakeMessage) Topic() string   { return m.topic }
func (m fakeMessage) Payload() []byte { return m.payload }
func (m fakeMessage) Retained() bool  { return m.retained }

func Test_onMessage_placeTable(t *testing.T) {
	type got struct {
		place  string
		device string
		datum  databin.FreqDatum
	}
	var received []got
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places: Places{
			"esp-a":  {ID: "kyoto", Nominal: 60},
			"pc817b": {ID: "tokyo", Nominal: 50},
		},
	}, func(place, device string, datum *databin.FreqDatum) {
		received = append(received, got{place, device, *datum})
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
		{"kyoto", "esp-a", databin.FreqDatum{Epoch: 1723200100, Freq: 60.01}},
		{"tokyo", "pc817b", databin.FreqDatum{Epoch: 1723200101, Freq: 49.99}},
	}
	if !reflect.DeepEqual(received, want) {
		t.Errorf("received %+v, want %+v", received, want)
	}
}

func Test_onMessage_auxiliary(t *testing.T) {
	type got struct {
		topic string // "status" or "error"
		place string
		msg   AuxMessage
	}
	var gots []got
	var readings int
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places:      Places{"esp-a": {ID: "kyoto", Nominal: 60}},
	}, func(string, string, *databin.FreqDatum) { readings++ })
	s.OnStatus(func(place, device string, msg *AuxMessage) {
		gots = append(gots, got{"status", place + "/" + device, *msg})
	})
	s.OnError(func(place, device string, msg *AuxMessage) {
		gots = append(gots, got{"error", place + "/" + device, *msg})
	})

	now := time.Now().Unix()
	for _, m := range []struct{ topic, payload string }{
		{"power/freq/esp-a/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","detail":12000000,"icf":15,"target":0,"rst":"iwdg"}`, now)},
		{"power/freq/esp-a/error", fmt.Sprintf(`{"t":%d,"type":"no_zerocross_signal","detail":0,"sc":3,"th":2}`, now+1)},
		{"power/freq/esp-a/status", fmt.Sprintf(`{"t":%d,"up":120,"rst":"por","tdif":-35,"big":18446744073709551615,"ok":true,"o":{"a":1},"n":null}`, now)},
		{"power/freq/esp-a/error", `{"t":3600,"type":"ch32v_boot","rst":"por"}`},                   // clock not set: dropped
		{"power/freq/esp-a/status", fmt.Sprintf(`{"t":%d,"up":1}`, now+3600)},                      // far future: dropped
		{"power/freq/esp-a/status", `{"t":"x","up":1}`},                                            // t not a number: dropped
		{"power/freq/esp-a/status", `{"t":1798000000.5,"up":1}`},                                   // t not an integer: dropped
		{"power/freq/esp-a/status", `{"up":1}`},                                                    // no t: dropped
		{"power/freq/esp-a/error", `not json`},                                                     // dropped
		{"power/freq/other/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","rst":"por"}`, now)},   // not in table
		{"power/freq/other/status", fmt.Sprintf(`{"t":%d,"up":1}`, now)},                           // not in table
		{"power/freq/esp-a/x/error", fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","rst":"por"}`, now)}, // nested: not an error topic
	} {
		s.onMessage(nil, fakeMessage{topic: m.topic, payload: []byte(m.payload)})
	}

	want := []got{
		{"error", "kyoto/esp-a", AuxMessage{Epoch: now, Type: "ch32v_boot",
			Numbers: map[string]string{"detail": "12000000", "icf": "15", "target": "0"},
			Strings: map[string]string{"rst": "iwdg"}}},
		{"error", "kyoto/esp-a", AuxMessage{Epoch: now + 1, Type: "no_zerocross_signal",
			Numbers: map[string]string{"detail": "0", "sc": "3", "th": "2"},
			Strings: map[string]string{}}},
		{"status", "kyoto/esp-a", AuxMessage{Epoch: now,
			Numbers: map[string]string{"up": "120", "tdif": "-35", "big": "18446744073709551615"},
			Strings: map[string]string{"rst": "por"}}},
	}
	if !reflect.DeepEqual(gots, want) {
		t.Errorf("got\n%+v\nwant\n%+v", gots, want)
	}
	if readings != 0 {
		t.Errorf("%d error/status messages were passed on as readings", readings)
	}
}

func Test_onMessage_auxiliaryWithoutCallback(t *testing.T) {
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places:      Places{"esp-a": {ID: "kyoto", Nominal: 60}},
	}, nil)
	// Must not panic with no callbacks registered.
	s.onMessage(nil, fakeMessage{topic: "power/freq/esp-a/error", payload: []byte(`{"t":1723200000,"type":"ch32v_boot"}`)})
	s.onMessage(nil, fakeMessage{topic: "power/freq/esp-a/status", payload: []byte(`{"t":1723200000,"up":1}`)})
}

// A retained message older than its limit is dropped; a fresh retained one,
// and any non-retained one however old (the persistent session's backlog),
// is passed on.
func Test_onMessage_staleRetained(t *testing.T) {
	type got struct {
		kind  string
		epoch int64
	}
	var gots []got
	s := NewSubscriber(Config{
		TopicPrefix: "power/freq/",
		Places:      Places{"esp-a": {ID: "kyoto", Nominal: 60}},
	}, func(_, _ string, d *databin.FreqDatum) { gots = append(gots, got{"reading", d.Epoch}) })
	s.OnStatus(func(_, _ string, m *AuxMessage) { gots = append(gots, got{"status", m.Epoch}) })
	s.OnError(func(_, _ string, m *AuxMessage) { gots = append(gots, got{"error", m.Epoch}) })

	now := time.Now().Unix()
	for _, m := range []struct {
		topic    string
		epoch    int64
		retained bool
		kind     string
	}{
		{"power/freq/esp-a", now - 86400, true, "reading"},        // days-old retained: dropped
		{"power/freq/esp-a", now - 30, true, "reading"},           // dropped
		{"power/freq/esp-a", now - 2, true, "reading"},            // fresh retained: kept
		{"power/freq/esp-a", now - 86400, false, "reading"},       // backlog: kept
		{"power/freq/esp-a/status", now - 86400, true, "status"},  // dropped
		{"power/freq/esp-a/status", now - 120, true, "status"},    // within 3 min: kept
		{"power/freq/esp-a/status", now - 86400, false, "status"}, // kept
		{"power/freq/esp-a/error", now - 30, true, "error"},       // dropped
		{"power/freq/esp-a/error", now - 30, false, "error"},      // kept
	} {
		var payload string
		switch m.kind {
		case "reading":
			payload = fmt.Sprintf(`{"t":%d,"f":60.01}`, m.epoch)
		case "status":
			payload = fmt.Sprintf(`{"t":%d,"up":1}`, m.epoch)
		case "error":
			payload = fmt.Sprintf(`{"t":%d,"type":"no_zerocross_signal","detail":0}`, m.epoch)
		}
		s.onMessage(nil, fakeMessage{topic: m.topic, payload: []byte(payload), retained: m.retained})
	}
	want := []got{
		{"reading", now - 2}, {"reading", now - 86400},
		{"status", now - 120}, {"status", now - 86400},
		{"error", now - 30},
	}
	if !reflect.DeepEqual(gots, want) {
		t.Errorf("got %v, want %v", gots, want)
	}
}
