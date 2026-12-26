package httpsv

import (
	"bytes"
	"log"
	"strings"
	"testing"
	"time"
)

// captureLog redirects the standard logger for the test.
func captureLog(t *testing.T) *bytes.Buffer {
	t.Helper()
	var buf bytes.Buffer
	prevOut, prevFlags := log.Writer(), log.Flags()
	log.SetOutput(&buf)
	log.SetFlags(0)
	t.Cleanup(func() { log.SetOutput(prevOut); log.SetFlags(prevFlags) })
	return &buf
}

func newStateHealth(start time.Time) *deviceHealth {
	h := newDeviceHealth(map[string][]string{"kyoto": {"p", "s"}, "solo": {"x"}})
	h.start = start
	return h
}

func at(start time.Time, sec int) time.Time { return start.Add(time.Duration(sec) * time.Second) }

// takeLog returns what was logged since the last call.
func takeLog(buf *bytes.Buffer) string {
	s := buf.String()
	buf.Reset()
	return s
}

func stateMetrics(h *deviceHealth, now time.Time) string {
	h.now = func() time.Time { return now }
	return healthOutput(h)
}

// The fallback is normally absent: nothing is said about it while the
// primary sends, and nothing at all right after startup.
func Test_sourceStates_fallbackAbsentIsQuiet(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	for sec := 0; sec <= 60; sec++ {
		if sec >= 3 { // first readings 3 s after startup
			h.reading("kyoto", "p", start.Unix()+int64(sec))
			h.reading("solo", "x", start.Unix()+int64(sec))
		}
		h.checkSources(at(start, sec))
	}
	if got := takeLog(buf); got != "" {
		t.Errorf("logged while the primary was sending:\n%s", got)
	}
	assertContains(t, stateMetrics(h, at(start, 60)),
		`power_freq_primary_down{place="kyoto"} 0`,
		`power_freq_no_source{place="kyoto"} 0`,
		`power_freq_primary_down{place="solo"} 0`,
	)
}

func Test_sourceStates_primaryDownFallbackAbsent(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	h.reading("kyoto", "p", t0+5)
	for sec := 5; sec <= 15; sec++ {
		h.reading("solo", "x", t0+int64(sec)+30) // keep solo quiet in the log
		h.checkSources(at(start, sec))
	}
	if got := takeLog(buf); got != "" {
		t.Fatalf("logged within %s of the last reading:\n%s", silentAfter, got)
	}
	h.checkSources(at(start, 16))
	got := takeLog(buf)
	if !strings.Contains(got, "ERROR place kyoto: primary device p has sent nothing for 11s, and no fallback (s) is sending either") {
		t.Errorf("log:\n%s", got)
	}
	for sec := 17; sec <= 30; sec++ {
		h.checkSources(at(start, sec))
	}
	if got := takeLog(buf); got != "" {
		t.Errorf("repeated while the state did not change:\n%s", got)
	}
	assertContains(t, stateMetrics(h, at(start, 30)),
		`power_freq_primary_down{place="kyoto"} 1`,
		`power_freq_no_source{place="kyoto"} 1`,
	)
}

func Test_sourceStates_primaryDownFallbackUsedThenBack(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	for sec := 0; sec <= 40; sec++ {
		if sec <= 5 || sec >= 30 {
			h.reading("kyoto", "p", t0+int64(sec))
		}
		if sec >= 10 {
			h.reading("kyoto", "s", t0+int64(sec))
		}
		h.reading("solo", "x", t0+int64(sec))
		h.checkSources(at(start, sec))
		if sec == 20 {
			assertContains(t, stateMetrics(h, at(start, 20)),
				`power_freq_primary_down{place="kyoto"} 1`,
				`power_freq_no_source{place="kyoto"} 0`,
			)
		}
	}
	got := takeLog(buf)
	want := []string{
		"ERROR place kyoto: primary device p has sent nothing for 11s; using fallback s",
		"place kyoto: primary device p is sending again",
	}
	for _, w := range want {
		if !strings.Contains(got, w) {
			t.Errorf("missing %q in log:\n%s", w, got)
		}
	}
	if n := strings.Count(got, "\n"); n != len(want) {
		t.Errorf("%d log lines, want %d:\n%s", n, len(want), got)
	}
	assertContains(t, stateMetrics(h, at(start, 40)),
		`power_freq_primary_down{place="kyoto"} 0`,
		`power_freq_no_source{place="kyoto"} 0`,
	)
}

// The fallback that was in use stops too.
func Test_sourceStates_fallbackStopsWhileUsed(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	h.reading("kyoto", "p", t0)
	for sec := 0; sec <= 40; sec++ {
		if sec <= 20 {
			h.reading("kyoto", "s", t0+int64(sec))
		}
		h.checkSources(at(start, sec))
	}
	got := takeLog(buf)
	for _, w := range []string{
		"using fallback s",
		"ERROR place kyoto: primary device p has sent nothing for 31s, and no fallback (s) is sending either",
	} {
		if !strings.Contains(got, w) {
			t.Errorf("missing %q in log:\n%s", w, got)
		}
	}
}

func Test_sourceStates_singleDevice(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	h.reading("kyoto", "p", t0+100) // keep kyoto quiet in the log
	h.checkSources(at(start, 11))
	got := takeLog(buf)
	if !strings.Contains(got, "ERROR place solo: device x has sent nothing since the receiver started 11s ago; nothing is being recorded") {
		t.Errorf("log:\n%s", got)
	}
	assertContains(t, stateMetrics(h, at(start, 11)),
		`power_freq_primary_down{place="solo"} 1`,
		`power_freq_no_source{place="solo"} 1`,
	)
}

// A device that had sent something before the receiver started (a retained
// copy) and nothing since: the log says since when, and the place shows no
// active device while nothing is sending.
func Test_sourceStates_staleBeforeStart(t *testing.T) {
	buf := captureLog(t)
	start := time.Unix(t0, 0)
	h := newStateHealth(start)
	h.reading("solo", "x", t0-86400) // retained, a day old
	h.recorded("solo", "x", t0-86400)
	h.reading("kyoto", "p", t0+100)
	h.recorded("kyoto", "p", t0+100)
	h.checkSources(at(start, 11))
	if got := takeLog(buf); !strings.Contains(got, "device x has sent nothing since the receiver started 11s ago") {
		t.Errorf("log:\n%s", got)
	}
	assertContains(t, stateMetrics(h, at(start, 11)),
		`power_freq_source_active{place="solo",device="x"} 0`,
		`power_freq_source_active{place="kyoto",device="p"} 1`,
	)
}
