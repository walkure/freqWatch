package main

import (
	"math"
	"strings"
	"testing"
	"time"
)

func TestYTicksNarrowRangeEnds(t *testing.T) {
	// Before the fix, a range under 0.005 rounded the step to 0 and looped forever.
	for _, r := range [][2]float64{{0.0101, 0.0102}, {-0.001, 0.001}, {0.02, 0.02 + 1e-12}} {
		ticks := yTicks(r[0], r[1])
		if len(ticks) > 16 {
			t.Errorf("range %v: %d ticks", r, len(ticks))
		}
	}
}

func TestYTicksRoundValues(t *testing.T) {
	ticks := yTicks(-0.123, 0.087)
	want := []string{"-0.1200", "-0.1000", "-0.0800", "-0.0600", "-0.0400", "-0.0200", "+0.0000", "+0.0200", "+0.0400", "+0.0600", "+0.0800"}
	if len(ticks) != len(want) {
		t.Fatalf("got %d ticks %v, want %v", len(ticks), ticks, want)
	}
	for i, tk := range ticks {
		if tk.Label != want[i] {
			t.Errorf("tick %d: got %q, want %q", i, tk.Label, want[i])
		}
	}
}

func TestYTicksBadRange(t *testing.T) {
	if got := yTicks(math.NaN(), 1); len(got) != 0 {
		t.Errorf("NaN min: got %v", got)
	}
	if got := yTicks(0, math.Inf(1)); len(got) != 0 {
		t.Errorf("Inf max: got %v", got)
	}
}

func TestNiceStep(t *testing.T) {
	cases := map[float64]float64{
		0:       minYTickStep,
		0.00003: minYTickStep,
		0.0021:  0.002,
		0.021:   0.02,
		0.03:    0.05,
		0.0142:  0.01,
		0.06:    0.05,
		3:       5,
	}
	for raw, want := range cases {
		if got := niceStep(raw); math.Abs(got-want) > want*1e-9 {
			t.Errorf("niceStep(%v) = %v, want %v", raw, got, want)
		}
	}
}

var testJST = time.FixedZone("JST", 9*60*60)

func tickTimes(t *testing.T, from, to time.Time) []string {
	t.Helper()
	ticks := xTicks(testJST)(float64(from.Unix()), float64(to.Unix()))
	got := make([]string, len(ticks))
	for i, tk := range ticks {
		got[i] = strings.ReplaceAll(tk.Label, "\n", " ")
	}
	return got
}

func TestXTicksDayAlignsToEvenHours(t *testing.T) {
	// A 24-hour graph made at 13:37 used to start ticks at 13:00, then 15:00...
	end := time.Date(2026, 12, 19, 13, 37, 0, 0, testJST)
	got := tickTimes(t, end.Add(-24*time.Hour), end)
	if len(got) != 12 {
		t.Fatalf("got %d ticks: %v", len(got), got)
	}
	if got[0] != "2026-12-18 14:00 +0900" || got[11] != "2026-12-19 12:00 +0900" {
		t.Errorf("got %v", got)
	}
}

func TestXTicksCountStaysSmall(t *testing.T) {
	end := time.Date(2026, 12, 19, 13, 37, 0, 0, testJST)
	for _, span := range []time.Duration{time.Minute, time.Hour, 6 * time.Hour, 3 * 24 * time.Hour, 7 * 24 * time.Hour, 30 * 24 * time.Hour, 400 * 24 * time.Hour} {
		got := tickTimes(t, end.Add(-span), end)
		if len(got) > maxXTicks+1 {
			t.Errorf("span %v: %d ticks", span, len(got))
		}
		if span >= time.Hour && len(got) < 2 {
			t.Errorf("span %v: only %d ticks", span, len(got))
		}
	}
}

func TestXTicksWeekAtMidnight(t *testing.T) {
	end := time.Date(2026, 12, 19, 13, 37, 0, 0, testJST)
	got := tickTimes(t, end.Add(-7*24*time.Hour), end)
	want := []string{"2026-12-13 00:00 +0900", "2026-12-14 00:00 +0900", "2026-12-15 00:00 +0900", "2026-12-16 00:00 +0900", "2026-12-17 00:00 +0900", "2026-12-18 00:00 +0900", "2026-12-19 00:00 +0900"}
	if strings.Join(got, ",") != strings.Join(want, ",") {
		t.Errorf("got %v, want %v", got, want)
	}
}

func TestXTickStep(t *testing.T) {
	cases := map[time.Duration]time.Duration{
		time.Hour:           10 * time.Minute,
		24 * time.Hour:      2 * time.Hour,
		7 * 24 * time.Hour:  24 * time.Hour,
		84 * 24 * time.Hour: 7 * 24 * time.Hour,
		91 * 24 * time.Hour: 14 * 24 * time.Hour,
	}
	for span, want := range cases {
		if got := xTickStep(span); got != want {
			t.Errorf("xTickStep(%v) = %v, want %v", span, got, want)
		}
	}
}
