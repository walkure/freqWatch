package mqttrecv

import (
	"reflect"
	"strings"
	"testing"
)

func TestLoadPlaces(t *testing.T) {
	const valid = `
# comment
[[place]]
device  = "kyoto"
id      = "kyoto"
nominal = 60

[[place]]
device  = "pc817-1"
id      = "tokyo"
nominal = 50

[[place]]
devices = ["esp8266", "esp32", "rpi"]
id      = "osaka"
nominal = 60
`
	got, err := LoadPlaces(strings.NewReader(valid))
	if err != nil {
		t.Fatalf("LoadPlaces: %v", err)
	}
	want := Places{
		"kyoto":   {ID: "kyoto", Nominal: 60},
		"pc817-1": {ID: "tokyo", Nominal: 50},
		"esp8266": {ID: "osaka", Nominal: 60, Priority: 0},
		"esp32":   {ID: "osaka", Nominal: 60, Priority: 1},
		"rpi":     {ID: "osaka", Nominal: 60, Priority: 2},
	}
	if !reflect.DeepEqual(got, want) {
		t.Errorf("got %+v, want %+v", got, want)
	}
	wantSources := map[string][]string{
		"kyoto": {"kyoto"},
		"tokyo": {"pc817-1"},
		"osaka": {"esp8266", "esp32", "rpi"},
	}
	if src := got.Sources(); !reflect.DeepEqual(src, wantSources) {
		t.Errorf("Sources() = %v, want %v", src, wantSources)
	}
}

func TestLoadPlaces_errors(t *testing.T) {
	entry := func(device, id, nominal string) string {
		return "[[place]]\ndevice = " + device + "\nid = " + id + "\nnominal = " + nominal + "\n"
	}
	tests := []struct {
		name    string
		input   string
		wantErr string
	}{
		{"empty", ``, "no [[place]]"},
		{"broken toml", `[[place]`, ""},
		{"unknown key", entry(`"a"`, `"a"`, "50") + "nominl = 50\n", "unknown keys"},
		{"missing device", "[[place]]\nid = \"a\"\nnominal = 50\n", "device"},
		{"device with slash", entry(`"a/b"`, `"a"`, "50"), "device"},
		{"device with wildcard", entry(`"a+"`, `"a"`, "50"), "device"},
		{"missing id", "[[place]]\ndevice = \"a\"\nnominal = 50\n", "id"},
		{"id with space", entry(`"a"`, `"a b"`, "50"), "id"},
		{"id with quote", entry(`"a"`, `"a\""`, "50"), "id"},
		{"missing nominal", "[[place]]\ndevice = \"a\"\nid = \"a\"\n", "nominal"},
		{"nominal 55", entry(`"a"`, `"a"`, "55"), "nominal"},
		{"duplicate device", entry(`"a"`, `"x"`, "50") + entry(`"a"`, `"y"`, "50"), "listed twice"},
		{"duplicate id", entry(`"a"`, `"x"`, "50") + entry(`"b"`, `"x"`, "50"), "already used"},
		{"device and devices", "[[place]]\ndevice = \"a\"\ndevices = [\"b\"]\nid = \"x\"\nnominal = 50\n", "not both"},
		{"empty devices", "[[place]]\ndevices = []\nid = \"x\"\nnominal = 50\n", "must be given"},
		{"empty device in devices", "[[place]]\ndevices = [\"a\", \"\"]\nid = \"x\"\nnominal = 50\n", "device"},
		{"device twice in devices", "[[place]]\ndevices = [\"a\", \"a\"]\nid = \"x\"\nnominal = 50\n", "listed twice"},
		{"device in two places", entry(`"a"`, `"x"`, "50") + "[[place]]\ndevices = [\"b\", \"a\"]\nid = \"y\"\nnominal = 50\n", "listed twice"},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			_, err := LoadPlaces(strings.NewReader(tt.input))
			if err == nil {
				t.Fatal("LoadPlaces: want error, got nil")
			}
			if !strings.Contains(err.Error(), tt.wantErr) {
				t.Errorf("error %q does not contain %q", err, tt.wantErr)
			}
		})
	}
}
