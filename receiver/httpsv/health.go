package httpsv

import (
	"fmt"
	"io"
	"sort"
	"strings"
	"sync"
)

// deviceHealth tracks, per place, what an alert needs to see on /metrics:
// the newest reading's t (a sensor that silently stops publishing leaves no
// other trace) and how often its CH32V003 restarted, from the "ch32v_boot"
// events on the /error topics (in particular by its watchdog, rst=iwdg).
//
// Every configured place is written from startup, with 0 until its first
// event: a place that has sent nothing since the receiver started then
// already looks stale, and the boot counters start at 0 so that the first
// boot counts as an increase (a counter series that appears at 1 does not).
type deviceHealth struct {
	mu         sync.Mutex
	lastEpoch  map[string]int64
	boots      map[string]uint64
	iwdgBoots  map[string]uint64
	seenBoots  map[string][]int64
	sortedKeys []string
}

// bootDedupDepth is how many recent boot epochs per place are remembered to
// drop QoS1 redeliveries of the same event.
const bootDedupDepth = 8

func newDeviceHealth(places []string) *deviceHealth {
	h := &deviceHealth{
		lastEpoch: make(map[string]int64),
		boots:     make(map[string]uint64),
		iwdgBoots: make(map[string]uint64),
		seenBoots: make(map[string][]int64),
	}
	for _, p := range places {
		h.addPlace(p)
	}
	return h
}

// addPlace must be called with h.mu held, or before h is shared.
func (h *deviceHealth) addPlace(place string) {
	if _, ok := h.lastEpoch[place]; ok {
		return
	}
	h.lastEpoch[place] = 0
	h.boots[place] = 0
	h.iwdgBoots[place] = 0
	h.sortedKeys = append(h.sortedKeys, place)
	sort.Strings(h.sortedKeys)
}

// reading records a reading's t. Only a newer t moves it: a backlog or a
// redelivered copy arriving later must not make the place look stale.
func (h *deviceHealth) reading(place string, epoch int64) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.addPlace(place)
	if epoch > h.lastEpoch[place] {
		h.lastEpoch[place] = epoch
	}
}

// boot records a ch32v_boot event, once per (place, epoch).
func (h *deviceHealth) boot(place string, epoch int64, rst string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.addPlace(place)
	seen := h.seenBoots[place]
	for _, e := range seen {
		if e == epoch {
			return
		}
	}
	seen = append(seen, epoch)
	if len(seen) > bootDedupDepth {
		seen = seen[len(seen)-bootDedupDepth:]
	}
	h.seenBoots[place] = seen

	h.boots[place]++
	if isWatchdogReset(rst) {
		h.iwdgBoots[place]++
	}
}

// isWatchdogReset reports whether rst ('+'-joined reset flags, see
// ../firm/CH32V003/PROTOCOL.md) includes the independent watchdog.
func isWatchdogReset(rst string) bool {
	for _, f := range strings.Split(rst, "+") {
		if f == "iwdg" {
			return true
		}
	}
	return false
}

// write appends the health metrics (no timestamps: they are the receiver's
// current view) after the power_freq samples.
func (h *deviceHealth) write(w io.Writer) {
	h.mu.Lock()
	defer h.mu.Unlock()
	fmt.Fprintln(w, "# HELP power_freq_last_epoch_seconds t of the newest reading received from the place (0 = none since the receiver started).\n# TYPE power_freq_last_epoch_seconds gauge")
	for _, p := range h.sortedKeys {
		fmt.Fprintf(w, "power_freq_last_epoch_seconds{place=\"%s\"} %d\n", p, h.lastEpoch[p])
	}
	fmt.Fprintln(w, "# HELP power_freq_ch32v_boots_total CH32V003 restarts reported on the error topic since the receiver started.\n# TYPE power_freq_ch32v_boots_total counter")
	for _, p := range h.sortedKeys {
		fmt.Fprintf(w, "power_freq_ch32v_boots_total{place=\"%s\"} %d\n", p, h.boots[p])
	}
	fmt.Fprintln(w, "# HELP power_freq_ch32v_watchdog_boots_total CH32V003 restarts by its watchdog (rst includes iwdg) since the receiver started.\n# TYPE power_freq_ch32v_watchdog_boots_total counter")
	for _, p := range h.sortedKeys {
		fmt.Fprintf(w, "power_freq_ch32v_watchdog_boots_total{place=\"%s\"} %d\n", p, h.iwdgBoots[p])
	}
}
