package httpsv

import (
	"fmt"
	"io"
	"sort"
	"strings"
	"sync"

	"github.com/walkure/freqWatch/mqttrecv"
)

// deviceHealth tracks, per place, what monitoring needs to see on /metrics:
// the newest reading's t (a sensor that silently stops publishing leaves no
// other trace), the newest /status message, and the /error events by type,
// in particular how often the CH32V003 restarted ("ch32v_boot", and by its
// watchdog, rst=iwdg).
//
// Every configured place is written from startup, with 0 until its first
// event: a place that has sent nothing since the receiver started then
// already looks stale, and the counters start at 0 so that the first event
// counts as an increase (a counter series that appears at 1 does not). The
// same holds for the error types in knownErrorTypes.
type deviceHealth struct {
	mu         sync.Mutex
	lastEpoch  map[string]int64
	boots      map[string]uint64
	iwdgBoots  map[string]uint64
	status     map[string]*mqttrecv.AuxMessage
	errors     map[string]map[string]*errorState // place -> type
	sortedKeys []string
}

// errorState is one place's events of one /error type.
type errorState struct {
	count uint64
	// last is the event with the newest t (nil until the first one).
	last *mqttrecv.AuxMessage
	// seen holds the t of the last errorDedupDepth events counted, to drop
	// QoS1 redeliveries of the same event.
	seen []int64
}

const (
	// errorDedupDepth is how many recent event epochs per place and type
	// are remembered to drop redeliveries. The ESP8266 resends at most 5
	// unacknowledged messages, so this is plenty even while an error
	// repeats every second.
	errorDedupDepth = 64

	// Limits that keep a firmware bug (say, a varying string field or an
	// error type built from data) from flooding the scraper with series.
	maxErrorTypesPerPlace = 16
	maxAuxFields          = 128
	maxAuxStringLen       = 64
)

// knownErrorTypes are the /error types the firmware sends (see "MQTT
// contract" in ../firm/ESP8266/CLAUDE.md), written as 0 from startup.
var knownErrorTypes = []string{"ch32v_boot", "no_zerocross_signal", "tcxo_lock_failed"}

func newDeviceHealth(places []string) *deviceHealth {
	h := &deviceHealth{
		lastEpoch: make(map[string]int64),
		boots:     make(map[string]uint64),
		iwdgBoots: make(map[string]uint64),
		status:    make(map[string]*mqttrecv.AuxMessage),
		errors:    make(map[string]map[string]*errorState),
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
	h.errors[place] = make(map[string]*errorState)
	for _, typ := range knownErrorTypes {
		h.errors[place][typ] = &errorState{}
	}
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

// statusMessage keeps msg if it is the newest /status of the place. An older
// one (the retained copy delivered again on every resubscribe) is ignored.
// The whole message is replaced, so a field the firmware stopped sending
// disappears.
func (h *deviceHealth) statusMessage(place string, msg *mqttrecv.AuxMessage) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.addPlace(place)
	if cur := h.status[place]; cur != nil && msg.Epoch < cur.Epoch {
		return
	}
	h.status[place] = limitAux(msg)
}

// errorMessage records an /error event, counted once per (place, type, t).
func (h *deviceHealth) errorMessage(place string, msg *mqttrecv.AuxMessage) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.addPlace(place)
	byType := h.errors[place]
	st := byType[msg.Type]
	if st == nil {
		if len(byType) >= maxErrorTypesPerPlace {
			return
		}
		st = &errorState{}
		byType[msg.Type] = st
	}
	for _, e := range st.seen {
		if e == msg.Epoch {
			return
		}
	}
	st.seen = append(st.seen, msg.Epoch)
	if len(st.seen) > errorDedupDepth {
		st.seen = st.seen[len(st.seen)-errorDedupDepth:]
	}
	st.count++
	// A backlog can deliver older events after newer ones: they count, but
	// the values shown stay those of the newest.
	if st.last == nil || msg.Epoch >= st.last.Epoch {
		st.last = limitAux(msg)
	}

	if msg.Type == "ch32v_boot" {
		h.boots[place]++
		if isWatchdogReset(msg.Strings["rst"]) {
			h.iwdgBoots[place]++
		}
	}
}

// limitAux returns a copy of msg without the fields that would make bad
// series: empty strings (the firmware sends "" for "not known", e.g. rst
// before any BOOT line, and an empty label value is the same as no label),
// string values longer than maxAuxStringLen, and anything past maxAuxFields
// fields (by key order, so the choice is stable).
func limitAux(msg *mqttrecv.AuxMessage) *mqttrecv.AuxMessage {
	out := &mqttrecv.AuxMessage{
		Epoch:   msg.Epoch,
		Type:    msg.Type,
		Numbers: make(map[string]string),
		Strings: make(map[string]string),
	}
	n := 0
	for _, k := range sortedKeys(msg.Numbers) {
		if n >= maxAuxFields {
			break
		}
		out.Numbers[k] = msg.Numbers[k]
		n++
	}
	for _, k := range sortedKeys(msg.Strings) {
		if n >= maxAuxFields {
			break
		}
		if v := msg.Strings[k]; v != "" && len(v) <= maxAuxStringLen {
			out.Strings[k] = v
			n++
		}
	}
	return out
}

func sortedKeys(m map[string]string) []string {
	keys := make([]string, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	return keys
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

// labelEscaper escapes a label value for the text exposition format.
var labelEscaper = strings.NewReplacer(`\`, `\\`, `"`, `\"`, "\n", `\n`)

// write appends the health metrics (no timestamps: they are the receiver's
// current view) after the power_freq samples. Each metric family is written
// as one block, as the exposition format requires.
func (h *deviceHealth) write(w io.Writer) {
	h.mu.Lock()
	defer h.mu.Unlock()
	esc := labelEscaper.Replace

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

	fmt.Fprintln(w, "# HELP power_freq_status_epoch_seconds t of the newest status message from the place (0 = none since the receiver started).\n# TYPE power_freq_status_epoch_seconds gauge")
	for _, p := range h.sortedKeys {
		var epoch int64
		if st := h.status[p]; st != nil {
			epoch = st.Epoch
		}
		fmt.Fprintf(w, "power_freq_status_epoch_seconds{place=\"%s\"} %d\n", p, epoch)
	}
	fmt.Fprintln(w, "# HELP power_freq_status Numeric fields of the newest status message, by key (meaning: the firmware's MQTT contract).\n# TYPE power_freq_status gauge")
	for _, p := range h.sortedKeys {
		if st := h.status[p]; st != nil {
			for _, k := range sortedKeys(st.Numbers) {
				fmt.Fprintf(w, "power_freq_status{place=\"%s\",key=\"%s\"} %s\n", p, esc(k), st.Numbers[k])
			}
		}
	}
	fmt.Fprintln(w, "# HELP power_freq_status_info String fields of the newest status message, as labels (always 1).\n# TYPE power_freq_status_info gauge")
	for _, p := range h.sortedKeys {
		if st := h.status[p]; st != nil {
			for _, k := range sortedKeys(st.Strings) {
				fmt.Fprintf(w, "power_freq_status_info{place=\"%s\",key=\"%s\",value=\"%s\"} 1\n", p, esc(k), esc(st.Strings[k]))
			}
		}
	}

	fmt.Fprintln(w, "# HELP power_freq_error_events_total Events on the error topic by type since the receiver started (an error repeats about once a second while it lasts).\n# TYPE power_freq_error_events_total counter")
	h.eachError(func(p, typ string, st *errorState) {
		fmt.Fprintf(w, "power_freq_error_events_total{place=\"%s\",type=\"%s\"} %d\n", p, esc(typ), st.count)
	})
	fmt.Fprintln(w, "# HELP power_freq_error_last_epoch_seconds t of the newest event of the type (0 = none since the receiver started).\n# TYPE power_freq_error_last_epoch_seconds gauge")
	h.eachError(func(p, typ string, st *errorState) {
		var epoch int64
		if st.last != nil {
			epoch = st.last.Epoch
		}
		fmt.Fprintf(w, "power_freq_error_last_epoch_seconds{place=\"%s\",type=\"%s\"} %d\n", p, esc(typ), epoch)
	})
	fmt.Fprintln(w, "# HELP power_freq_error Numeric fields of the newest event of the type, by key.\n# TYPE power_freq_error gauge")
	h.eachError(func(p, typ string, st *errorState) {
		if st.last != nil {
			for _, k := range sortedKeys(st.last.Numbers) {
				fmt.Fprintf(w, "power_freq_error{place=\"%s\",type=\"%s\",key=\"%s\"} %s\n", p, esc(typ), esc(k), st.last.Numbers[k])
			}
		}
	})
	fmt.Fprintln(w, "# HELP power_freq_error_info String fields of the newest event of the type, as labels (always 1).\n# TYPE power_freq_error_info gauge")
	h.eachError(func(p, typ string, st *errorState) {
		if st.last != nil {
			for _, k := range sortedKeys(st.last.Strings) {
				fmt.Fprintf(w, "power_freq_error_info{place=\"%s\",type=\"%s\",key=\"%s\",value=\"%s\"} 1\n", p, esc(typ), esc(k), esc(st.last.Strings[k]))
			}
		}
	})
}

// eachError calls f for every place and error type, sorted. h.mu must be held.
func (h *deviceHealth) eachError(f func(place, typ string, st *errorState)) {
	for _, p := range h.sortedKeys {
		byType := h.errors[p]
		types := make([]string, 0, len(byType))
		for typ := range byType {
			types = append(types, typ)
		}
		sort.Strings(types)
		for _, typ := range types {
			f(p, typ, byType[typ])
		}
	}
}
