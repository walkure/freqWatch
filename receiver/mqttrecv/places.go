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
}

// Places maps a device ID (the topic segment after the prefix, i.e. what the
// firmware is configured with) to the Place its readings are recorded as.
// Topics whose device is not in the table are dropped, so the place names
// served by this receiver are decided here, not by the firmware.
type Places map[string]Place

type placesFile struct {
	Place []struct {
		Device  string  `toml:"device"`
		ID      string  `toml:"id"`
		Nominal float64 `toml:"nominal"`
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
	ids := make(map[string]string, len(file.Place))
	for i, p := range file.Place {
		n := i + 1
		if p.Device == "" || strings.ContainsAny(p.Device, "/+#") {
			return nil, fmt.Errorf("place #%d: device %q must be non-empty and contain none of / + #", n, p.Device)
		}
		if !placeIDPattern.MatchString(p.ID) {
			return nil, fmt.Errorf("place #%d (device %q): id %q must match %s", n, p.Device, p.ID, placeIDPattern)
		}
		if p.Nominal != 50 && p.Nominal != 60 {
			return nil, fmt.Errorf("place #%d (device %q): nominal must be 50 or 60, got %v", n, p.Device, p.Nominal)
		}
		if _, dup := places[p.Device]; dup {
			return nil, fmt.Errorf("place #%d: device %q is listed twice", n, p.Device)
		}
		// Two devices feeding one place would interleave two sensors'
		// readings into one series, which no consumer can tell apart.
		if other, dup := ids[p.ID]; dup {
			return nil, fmt.Errorf("place #%d: id %q is already used by device %q", n, p.ID, other)
		}
		places[p.Device] = Place{ID: p.ID, Nominal: p.Nominal}
		ids[p.ID] = p.Device
	}
	return places, nil
}
