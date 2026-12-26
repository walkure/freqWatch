package mqttrecv

import (
	"errors"
	"fmt"
	"io"
	"os"
	"regexp"
	"strings"

	"github.com/BurntSushi/toml"
)

// freqTolerance is how far (Hz) a reading may stray from its place's nominal
// frequency before parsePayload rejects it.
const freqTolerance = 5

// Place is what a sensor device's readings are recorded as.
type Place struct {
	// ID is the place name used everywhere downstream: /dump?place=,
	// the place label of /metrics, and "p" on /ws. It must match the
	// place_id in html/index.html.
	ID string
	// Nominal is the mains frequency at the place, 50 or 60 (Hz).
	Nominal float64
	// Priority orders the devices of one place: 0 is the primary, 1 the
	// first fallback, and so on (the order of `devices` in the file).
	Priority int
}

// Places maps a device ID (the topic segment after the prefix, i.e. what the
// firmware is configured with) to the Place its readings are recorded as.
// Topics whose device is not in the table are dropped, so the place names
// served by this receiver are decided here, not by the firmware.
type Places map[string]Place

// Sources returns, for every place ID, its devices in priority order
// (primary first).
func (p Places) Sources() map[string][]string {
	out := make(map[string][]string)
	for device, place := range p {
		devs := out[place.ID]
		for len(devs) <= place.Priority {
			devs = append(devs, "")
		}
		devs[place.Priority] = device
		out[place.ID] = devs
	}
	return out
}

type placesFile struct {
	Place []struct {
		Device  string   `toml:"device"`
		Devices []string `toml:"devices"`
		ID      string   `toml:"id"`
		Nominal float64  `toml:"nominal"`
	} `toml:"place"`
}

// placeIDPattern keeps IDs safe to put in a URL query and an OpenMetrics
// label value without escaping.
var placeIDPattern = regexp.MustCompile(`^[A-Za-z0-9_-]+$`)

// LoadPlacesFile reads a place table from the TOML file at path.
func LoadPlacesFile(path string) (Places, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()

	places, err := LoadPlaces(f)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	return places, nil
}

// LoadPlaces parses and validates a place table:
//
//	[[place]]
//	device  = "kyoto"  # topic segment after the prefix
//	id      = "kyoto"  # place name served by this receiver
//	nominal = 60       # 50 or 60
//
// or, for a place fed by more than one device, primary first (the others are
// used only while the ones before them are silent; see httpsv/failover.go):
//
//	devices = ["kyoto", "kyoto-esp32"]
func LoadPlaces(r io.Reader) (Places, error) {
	var file placesFile
	md, err := toml.NewDecoder(r).Decode(&file)
	if err != nil {
		return nil, err
	}
	if undecoded := md.Undecoded(); len(undecoded) > 0 {
		keys := make([]string, len(undecoded))
		for i, k := range undecoded {
			keys[i] = k.String()
		}
		return nil, fmt.Errorf("unknown keys: %s", strings.Join(keys, ", "))
	}

	if len(file.Place) == 0 {
		return nil, errors.New("no [[place]] entries")
	}

	places := make(Places, len(file.Place))
	ids := make(map[string]int, len(file.Place))
	for i, p := range file.Place {
		n := i + 1
		devices := p.Devices
		switch {
		case p.Device != "" && len(p.Devices) > 0:
			return nil, fmt.Errorf("place #%d: give either device or devices, not both", n)
		case p.Device != "":
			devices = []string{p.Device}
		case len(p.Devices) == 0:
			return nil, fmt.Errorf("place #%d: device (or devices) must be given", n)
		}
		for _, d := range devices {
			if d == "" || strings.ContainsAny(d, "/+#") {
				return nil, fmt.Errorf("place #%d: device %q must be non-empty and contain none of / + #", n, d)
			}
		}
		if !placeIDPattern.MatchString(p.ID) {
			return nil, fmt.Errorf("place #%d: id %q must match %s", n, p.ID, placeIDPattern)
		}
		if p.Nominal != 50 && p.Nominal != 60 {
			return nil, fmt.Errorf("place #%d (id %q): nominal must be 50 or 60, got %v", n, p.ID, p.Nominal)
		}
		// One entry per place: devices of separate entries with the same
		// id would have no defined priority between them.
		if other, dup := ids[p.ID]; dup {
			return nil, fmt.Errorf("place #%d: id %q is already used by place #%d (list all its devices in one devices = [...])", n, p.ID, other)
		}
		for prio, d := range devices {
			if _, dup := places[d]; dup {
				return nil, fmt.Errorf("place #%d: device %q is listed twice", n, d)
			}
			places[d] = Place{ID: p.ID, Nominal: p.Nominal, Priority: prio}
		}
		ids[p.ID] = n
	}
	return places, nil
}
