package main

import (
	"math"
	"testing"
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
