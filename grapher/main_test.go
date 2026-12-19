package main

import (
	"testing"
	"time"
)

func TestQueryStep(t *testing.T) {
	cases := []struct {
		period, step time.Duration
		maxPoints    int
		want         time.Duration
	}{
		{24 * time.Hour, 30 * time.Second, 11000, 30 * time.Second},     // 2881 points: as is
		{7 * 24 * time.Hour, 30 * time.Second, 11000, 55 * time.Second}, // 20161 points would be refused
		{30 * 24 * time.Hour, 5 * time.Minute, 11000, 5 * time.Minute},  // already coarse enough
		{100 * time.Second, time.Second, 11, 10 * time.Second},
		{100 * time.Second, time.Second, 0, 100 * time.Second}, // maxPoints below 2 counts as 2
	}
	for _, c := range cases {
		got := queryStep(c.period, c.step, c.maxPoints)
		if got != c.want {
			t.Errorf("queryStep(%v, %v, %d) = %v, want %v", c.period, c.step, c.maxPoints, got, c.want)
		}
		if mp := c.maxPoints; mp >= 2 && int(c.period/got)+1 > mp {
			t.Errorf("queryStep(%v, %v, %d) = %v gives %d points", c.period, c.step, mp, got, int(c.period/got)+1)
		}
	}
}
