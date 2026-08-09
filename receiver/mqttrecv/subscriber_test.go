package mqttrecv

import "testing"

func Test_placeFromTopic(t *testing.T) {
	tests := []struct {
		name      string
		prefix    string
		topic     string
		wantPlace string
		wantOk    bool
	}{
		{"simple place", "power/freq/", "power/freq/kyoto", "kyoto", true},
		{"different prefix", "power/freq/", "other/kyoto", "", false},
		{"no place segment", "power/freq/", "power/freq", "", false},
		{"no place segment trailing slash", "power/freq/", "power/freq/", "", false},
		{"nested place", "power/freq/", "power/freq/kyoto/extra", "", false},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			place, ok := placeFromTopic(tt.prefix, tt.topic)
			if ok != tt.wantOk {
				t.Errorf("placeFromTopic() ok = %v, want %v", ok, tt.wantOk)
			}
			if place != tt.wantPlace {
				t.Errorf("placeFromTopic() place = %v, want %v", place, tt.wantPlace)
			}
		})
	}
}

func Test_parsePayload(t *testing.T) {
	tests := []struct {
		name     string
		payload  string
		wantErr  bool
		wantFreq float64
		wantTs   int64
	}{
		{"valid", `{"t":1723200000,"f":50.124}`, false, 50.124, 1723200000},
		{"invalid json", `not json`, true, 0, 0},
		{"freq too low", `{"t":1723200000,"f":44.124}`, true, 0, 0},
		{"freq too high", `{"t":1723200000,"f":65.124}`, true, 0, 0},
		{"zero epoch", `{"t":0,"f":50.124}`, true, 0, 0},
		{"negative epoch", `{"t":-1,"f":50.124}`, true, 0, 0},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			datum, err := parsePayload([]byte(tt.payload))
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
