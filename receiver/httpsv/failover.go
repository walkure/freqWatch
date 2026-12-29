package httpsv

import (
	"sort"
	"sync"

	"github.com/walkure/freqWatch/databin"
)

// failoverAfter is how long (seconds of t) every higher-priority device of a
// place must have been silent before a lower-priority device's readings are
// used. Short gaps of the primary (a late publish, a WiFi reconnect) are not
// filled from another sensor: two sensors differ slightly, and switching for
// a second or two would show up as spikes.
const failoverAfter = 10

// emittedWindow is how far back from the newest recorded t a place remembers
// which seconds it has already recorded, to drop a second device's copy of
// the same second (and QoS1 redeliveries). The ESP8266 backlog is at most
// 1200 s (300 s until 2026-12-29), so an hour is plenty.
const emittedWindow = 3600

// maxHeld bounds the readings a device may have waiting for a decision.
const maxHeld = 4096

// selected is a reading chosen to be recorded, and the device it came from.
type selected struct {
	device string
	datum  *databin.FreqDatum
}

// sourceSelector picks, for each place fed by more than one device, which
// device's readings are recorded: the highest-priority device that is not
// silent, so that one second is recorded once, from one device.
//
// Everything is decided on t, not on the receiver's clock, so a backlog
// delivered after an outage is handled the same way as live readings:
//
//   - The primary's readings are recorded as they come, except a second
//     already recorded (from another device or as a redelivery).
//   - A lower-priority device's reading for second t waits. It is dropped
//     once a higher-priority device has sent something at or after t (that
//     device was alive then), and recorded once every higher-priority device
//     has been silent for failoverAfter, counted from its newest t to the
//     newest t seen at the place. The readings that waited are then recorded
//     too, so the switch leaves no gap.
//   - When the primary comes back, its backlog for seconds already recorded
//     from the fallback is dropped (first recorded wins: the long-term store
//     must not get two values for one timestamp), and the fallback stays in
//     use until the primary is within failoverAfter of the newest t again.
//
// Places with one device are passed through untouched, duplicates included,
// as before multi-device places existed.
type sourceSelector struct {
	mu     sync.Mutex
	places map[string]*placeSources
}

type placeSources struct {
	prio       map[string]int
	lastT      []int64 // newest t per priority
	newest     int64   // newest t from any device
	held       [][]*databin.FreqDatum
	emitted    map[int64]bool
	maxEmitted int64
}

// newSourceSelector takes each place's devices in priority order
// (mqttrecv.Places.Sources).
func newSourceSelector(sources map[string][]string) *sourceSelector {
	s := &sourceSelector{places: make(map[string]*placeSources)}
	for place, devices := range sources {
		if len(devices) < 2 {
			continue
		}
		ps := &placeSources{
			prio:    make(map[string]int, len(devices)),
			lastT:   make([]int64, len(devices)),
			held:    make([][]*databin.FreqDatum, len(devices)),
			emitted: make(map[int64]bool),
		}
		for i, d := range devices {
			ps.prio[d] = i
		}
		s.places[place] = ps
	}
	return s
}

// push takes a reading from device at place and returns the readings to
// record now, oldest first (possibly none, possibly several that waited).
func (s *sourceSelector) push(place, device string, d *databin.FreqDatum) []selected {
	s.mu.Lock()
	defer s.mu.Unlock()
	ps := s.places[place]
	if ps == nil {
		return []selected{{device, d}}
	}
	p, ok := ps.prio[device]
	if !ok {
		return nil
	}
	if ps.newest == 0 {
		// The first reading of the place: count every device as alive
		// just before it, so that after a restart a fallback waits
		// failoverAfter for the primary instead of taking over at once.
		for i := range ps.lastT {
			ps.lastT[i] = d.Epoch - 1
		}
	}
	if d.Epoch > ps.lastT[p] {
		ps.lastT[p] = d.Epoch
	}
	if d.Epoch > ps.newest {
		ps.newest = d.Epoch
	}
	held := append(ps.held[p], d)
	if len(held) > maxHeld {
		held = held[len(held)-maxHeld:]
	}
	ps.held[p] = held

	devices := make([]string, len(ps.lastT))
	for dev, i := range ps.prio {
		devices[i] = dev
	}
	var out []selected
	for i := range ps.held {
		kept := ps.held[i][:0]
		for _, r := range ps.held[i] {
			switch ps.decide(i, r.Epoch) {
			case record:
				ps.markEmitted(r.Epoch)
				out = append(out, selected{devices[i], r})
			case wait:
				kept = append(kept, r)
			}
		}
		// Clear the tail so dropped readings can be collected.
		for j := len(kept); j < len(ps.held[i]); j++ {
			ps.held[i][j] = nil
		}
		ps.held[i] = kept
	}
	sort.SliceStable(out, func(a, b int) bool { return out[a].datum.Epoch < out[b].datum.Epoch })
	return out
}

type decision int

const (
	drop decision = iota
	wait
	record
)

// decide is what to do with a reading for second t from the device at
// priority p.
func (ps *placeSources) decide(p int, t int64) decision {
	if ps.emitted[t] {
		return drop
	}
	for h := 0; h < p; h++ {
		if t <= ps.lastT[h] {
			return drop // h was alive at or after t
		}
		if ps.newest-ps.lastT[h] <= failoverAfter {
			return wait // h may still send t
		}
	}
	return record
}

func (ps *placeSources) markEmitted(t int64) {
	ps.emitted[t] = true
	if t > ps.maxEmitted {
		ps.maxEmitted = t
	}
	if len(ps.emitted) > emittedWindow+600 {
		for e := range ps.emitted {
			if e < ps.maxEmitted-emittedWindow {
				delete(ps.emitted, e)
			}
		}
	}
}
