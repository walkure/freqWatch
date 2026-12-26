package httpsv

import (
	"fmt"
	"reflect"
	"testing"

	"github.com/walkure/freqWatch/databin"
)

const t0 = int64(1798000000)

// freqOf gives each device a recognizable value: 60.1 for "p", 60.2 for "s",
// 60.3 for "s2".
var freqOf = map[string]float64{"p": 60.1, "s": 60.2, "s2": 60.3}

// feed pushes readings ("p" or "s" at t0+offset) and returns what was
// recorded, as "<device>@<offset>".
func feed(sel *sourceSelector, place string, readings ...any) []string {
	var got []string
	for i := 0; i < len(readings); i += 2 {
		dev := readings[i].(string)
		off := int64(readings[i+1].(int))
		for _, r := range sel.push(place, dev, &databin.FreqDatum{Epoch: t0 + off, Freq: freqOf[dev]}) {
			if r.datum.Freq != freqOf[r.device] {
				panic("device and datum mixed up")
			}
			got = append(got, fmt.Sprintf("%s@%d", r.device, r.datum.Epoch-t0))
		}
	}
	return got
}

func newPS() *sourceSelector {
	return newSourceSelector(map[string][]string{"kyoto": {"p", "s"}, "solo": {"x"}})
}

func check(t *testing.T, got []string, want ...string) {
	t.Helper()
	if len(got) == 0 && len(want) == 0 {
		return
	}
	if !reflect.DeepEqual(got, want) {
		t.Errorf("recorded %v, want %v", got, want)
	}
}

func Test_sourceSelector_singleDevicePassesThrough(t *testing.T) {
	sel := newPS()
	d := &databin.FreqDatum{Epoch: t0, Freq: 60}
	for i := 0; i < 2; i++ { // a redelivery too: unchanged behaviour
		got := sel.push("solo", "x", d)
		if len(got) != 1 || got[0].datum != d || got[0].device != "x" {
			t.Fatalf("push %d: %+v", i, got)
		}
	}
}

func Test_sourceSelector_unknownPlacePassesThrough(t *testing.T) {
	if got := newPS().push("other", "z", &databin.FreqDatum{Epoch: t0}); len(got) != 1 {
		t.Errorf("got %+v", got)
	}
}

// Both alive: only the primary is recorded, whichever arrives first.
func Test_sourceSelector_bothAlive(t *testing.T) {
	sel := newPS()
	check(t, feed(sel, "kyoto",
		"s", 0, "p", 0,
		"p", 1, "s", 1,
		"s", 2, "p", 2,
		"p", 2, // QoS1 redelivery
	), "p@0", "p@1", "p@2")
	for _, ps := range sel.places {
		for i, h := range ps.held {
			if len(h) != 0 {
				t.Errorf("priority %d still holds %d readings", i, len(h))
			}
		}
	}
}

// A short gap of the primary is not filled from the secondary.
func Test_sourceSelector_shortGapNotFilled(t *testing.T) {
	sel := newPS()
	var r []any
	for off := 0; off <= 20; off++ {
		if off < 5 || off > 5+failoverAfter-2 {
			r = append(r, "p", off)
		}
		r = append(r, "s", off)
	}
	got := feed(sel, "kyoto", r...)
	for _, g := range got {
		if g[0] == 's' {
			t.Fatalf("secondary used during a short gap: %v", got)
		}
	}
}

// The primary stops: after failoverAfter the secondary takes over, including
// the seconds since the primary's last reading.
func Test_sourceSelector_failoverBackfills(t *testing.T) {
	sel := newPS()
	check(t, feed(sel, "kyoto", "p", 0, "s", 0, "p", 1, "s", 1), "p@0", "p@1")
	var r []any
	for off := 2; off <= 1+failoverAfter; off++ {
		r = append(r, "s", off)
	}
	check(t, feed(sel, "kyoto", r...)) // still waiting
	var want []string
	for off := 2; off <= 2+failoverAfter; off++ {
		want = append(want, fmt.Sprintf("s@%d", off))
	}
	check(t, feed(sel, "kyoto", "s", 2+failoverAfter), want...)
	check(t, feed(sel, "kyoto", "s", 3+failoverAfter), fmt.Sprintf("s@%d", 3+failoverAfter))
}

// The primary comes back with its backlog: seconds already recorded from the
// secondary stay, the secondary is used until the primary catches up, then
// the primary again. Every second is recorded exactly once.
func Test_sourceSelector_primaryReturnsWithBacklog(t *testing.T) {
	sel := newPS()
	feed(sel, "kyoto", "p", 0)
	var got []string
	for off := 1; off <= 40; off++ {
		got = append(got, feed(sel, "kyoto", "s", off)...)
	}
	// Primary reconnects at 41 and sends its backlog 1..41 in a burst,
	// while the secondary keeps publishing live.
	for off := 1; off <= 41; off++ {
		got = append(got, feed(sel, "kyoto", "p", off)...)
		if off%10 == 0 {
			got = append(got, feed(sel, "kyoto", "s", 41)...)
		}
	}
	got = append(got, feed(sel, "kyoto", "s", 41, "p", 42, "s", 42)...)

	seen := map[string]bool{}
	for _, g := range got {
		var dev string
		var off int
		fmt.Sscanf(g, "%1s@%d", &dev, &off)
		key := fmt.Sprint(off)
		if seen[key] {
			t.Fatalf("second %d recorded twice: %v", off, got)
		}
		seen[key] = true
	}
	for off := 1; off <= 42; off++ {
		if !seen[fmt.Sprint(off)] {
			t.Fatalf("second %d never recorded: %v", off, got)
		}
	}
	if last := got[len(got)-1]; last != "p@42" {
		t.Errorf("did not switch back to the primary: %v", got)
	}
	for _, g := range got {
		if g == "p@5" {
			t.Errorf("primary backlog overwrote a second recorded from the secondary: %v", got)
		}
	}
}

// After a restart, a secondary that is heard first waits for the primary.
func Test_sourceSelector_startupWaitsForPrimary(t *testing.T) {
	sel := newPS()
	check(t, feed(sel, "kyoto", "s", 0, "s", 1, "s", 2, "p", 1, "p", 2, "s", 3, "p", 3), "p@1", "p@2", "p@3")
}

// A primary that never shows up: the secondary is used after failoverAfter,
// from the first second it sent.
func Test_sourceSelector_noPrimaryAtAll(t *testing.T) {
	sel := newPS()
	var r []any
	for off := 0; off <= failoverAfter; off++ {
		r = append(r, "s", off)
	}
	var want []string
	for off := 0; off <= failoverAfter; off++ {
		want = append(want, fmt.Sprintf("s@%d", off))
	}
	// Nothing until the primary has been silent for more than
	// failoverAfter, then everything from the first second.
	check(t, feed(sel, "kyoto", r[:len(r)-2]...))
	check(t, feed(sel, "kyoto", r[len(r)-2:]...), want...)
}

// Three devices: the third is used only while both above it are silent, and
// the second wins over the third as soon as it is back.
func Test_sourceSelector_threeDevices(t *testing.T) {
	sel := newSourceSelector(map[string][]string{"k": {"p", "s", "s2"}})
	feed(sel, "k", "p", 0, "s", 0)
	var got []string
	for off := 1; off <= 21+failoverAfter; off++ {
		if off <= 20 {
			got = append(got, feed(sel, "k", "s", off)...)
		}
		got = append(got, feed(sel, "k", "s2", off)...)
	}
	for _, g := range got {
		var dev string
		var off int
		fmt.Sscanf(g, "%2s@%d", &dev, &off)
		if g[:2] == "s2" && off <= 20 {
			t.Fatalf("third device used while the second was alive: %v", got)
		}
		if g[:2] == "s@" && off > 20 {
			t.Fatalf("second device after it stopped?: %v", got)
		}
	}
	if got[len(got)-1] != fmt.Sprintf("s2@%d", 21+failoverAfter) {
		t.Errorf("third device not used once both stopped: %v", got)
	}
}

// emitted is pruned, so memory stays bounded on a long run.
func Test_sourceSelector_emittedIsBounded(t *testing.T) {
	sel := newPS()
	for off := 0; off < 3*emittedWindow; off++ {
		feed(sel, "kyoto", "p", off)
	}
	if n := len(sel.places["kyoto"].emitted); n > emittedWindow+601 {
		t.Errorf("emitted holds %d entries", n)
	}
}
