package httpsv

import (
	"fmt"
	"io"
	"log"
	"sort"
	"strings"
	"time"
)

// silentAfter is how long a device may send nothing (its newest t against the
// receiver's clock) before it counts as down. Same as failoverAfter, so the
// error for a down primary comes when the fallback is taken.
const silentAfter = failoverAfter * time.Second

// placeState is what a place is recording from, judged on the receiver's
// clock (sourceSelector works on t only, which cannot tell that nothing at
// all arrives any more).
type placeState struct {
	// primaryDown: the primary has sent nothing for silentAfter.
	primaryDown bool
	// using is the highest-priority device that is not silent ("" if none).
	using string
	// silentFor is how long the primary has been silent, counted from
	// the receiver's start if it has sent nothing newer (sinceStart).
	silentFor  time.Duration
	sinceStart bool
}

// silence describes silentFor for the log.
func (s placeState) silence() string {
	if s.sinceStart {
		return fmt.Sprintf("since the receiver started %s ago", s.silentFor)
	}
	return fmt.Sprintf("for %s", s.silentFor)
}

func (s placeState) noSource() bool { return s.using == "" }

// placeStates judges every configured place at now. h.mu must be held.
//
// A fallback device is normally absent, and that is fine: only the primary
// being down, and then no fallback sending either, are reported. Until
// silentAfter has passed since the receiver started, every device counts as
// heard at startup, so a restart does not report everything as down before
// the first readings (or the broker's backlog) arrive.
func (h *deviceHealth) placeStates(now time.Time) map[string]placeState {
	out := make(map[string]placeState, len(h.order))
	for place, devices := range h.order {
		if len(devices) == 0 {
			continue
		}
		var st placeState
		for i, d := range devices {
			last := time.Unix(h.lastEpoch[source{place, d}], 0)
			beforeStart := last.Before(h.start)
			if beforeStart {
				last = h.start
			}
			silent := now.Sub(last) > silentAfter
			if i == 0 {
				st.primaryDown = silent
				st.silentFor = now.Sub(last).Truncate(time.Second)
				st.sinceStart = beforeStart
			}
			if !silent && st.using == "" {
				st.using = d
			}
		}
		out[place] = st
	}
	return out
}

// checkSources logs every change of a place's state: the primary going down
// (and which fallback is used, or that none is sending), a switch between
// fallbacks, and the primary coming back. Called every second by NewServer.
func (h *deviceHealth) checkSources(now time.Time) {
	h.mu.Lock()
	defer h.mu.Unlock()
	states := h.placeStates(now)
	places := make([]string, 0, len(states))
	for p := range states {
		places = append(places, p)
	}
	sort.Strings(places)
	for _, place := range places {
		st := states[place]
		prev, seen := h.prevStates[place]
		h.prevStates[place] = st
		if !seen {
			prev = placeState{using: h.order[place][0]}
		}
		if prev.primaryDown == st.primaryDown && prev.using == st.using {
			continue
		}
		devices := h.order[place]
		primary := devices[0]
		switch {
		case !st.primaryDown:
			log.Printf("place %s: primary device %s is sending again\n", place, primary)
		case len(devices) == 1 && st.noSource():
			log.Printf("ERROR place %s: device %s has sent nothing %s; nothing is being recorded\n", place, primary, st.silence())
		case st.noSource():
			log.Printf("ERROR place %s: primary device %s has sent nothing %s, and no fallback (%s) is sending either; nothing is being recorded\n",
				place, primary, st.silence(), strings.Join(devices[1:], ", "))
		case !prev.primaryDown:
			log.Printf("ERROR place %s: primary device %s has sent nothing %s; using fallback %s\n", place, primary, st.silence(), st.using)
		default:
			log.Printf("ERROR place %s: primary device %s still silent; now using fallback %s\n", place, primary, st.using)
		}
	}
}

// writeSourceStates writes the per-place state metrics. h.mu must be held.
func (h *deviceHealth) writeSourceStates(w io.Writer, now time.Time) {
	states := h.placeStates(now)
	places := make([]string, 0, len(states))
	for p := range states {
		places = append(places, p)
	}
	sort.Strings(places)
	fmt.Fprintln(w, "# HELP power_freq_primary_down 1 while the place's primary device has sent nothing for 10 s (by its newest t against the receiver's clock).\n# TYPE power_freq_primary_down gauge")
	for _, p := range places {
		fmt.Fprintf(w, "power_freq_primary_down{place=\"%s\"} %d\n", labelEscaper.Replace(p), b2i(states[p].primaryDown))
	}
	fmt.Fprintln(w, "# HELP power_freq_no_source 1 while no device of the place has sent anything for 10 s: nothing is being recorded.\n# TYPE power_freq_no_source gauge")
	for _, p := range places {
		fmt.Fprintf(w, "power_freq_no_source{place=\"%s\"} %d\n", labelEscaper.Replace(p), b2i(states[p].noSource()))
	}
}

func b2i(b bool) int {
	if b {
		return 1
	}
	return 0
}
