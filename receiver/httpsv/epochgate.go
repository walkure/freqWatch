package httpsv

import "sync"

// epochRewindResetSec: a datum whose Epoch is more than this far behind the
// last accepted one for its place is accepted (and becomes the new baseline)
// instead of being dropped. Mirrors the ESP8266's own rule in loop()
// (firm/ESP8266/src/main.cpp), which only lets t go backwards when the device
// clock was stepped back by more than an hour; without this, such a step
// would freeze the live stream until real time caught up again.
const epochRewindResetSec = 3600

// epochGate passes, per place, only data whose Epoch is newer than the last
// accepted one. It guards the /ws live stream only, whose frontend assumes t
// increases: the ESP8266 resends up to 5 un-PUBACKed QoS1 samples from the
// oldest after a reconnect/PUBACK timeout (so a subscriber can see ..., 104,
// 100, 101, ...), and every (re)subscribe also delivers the retained (old)
// sample. Those are copies of data already streamed, so the live view loses
// nothing. Do NOT put this in front of /metrics: that feeds long-term storage
// and must never drop a sample — it handles ordering/duplicates itself (see
// sendAllMetrics).
type epochGate struct {
	mu   sync.Mutex
	last map[string]int64
}

func newEpochGate() *epochGate {
	return &epochGate{last: make(map[string]int64)}
}

func (g *epochGate) accept(place string, epoch int64) bool {
	g.mu.Lock()
	defer g.mu.Unlock()

	last, ok := g.last[place]
	if ok && epoch <= last && last-epoch <= epochRewindResetSec {
		return false
	}
	g.last[place] = epoch
	return true
}
