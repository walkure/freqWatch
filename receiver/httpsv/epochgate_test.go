package httpsv

import "testing"

func Test_epochGate(t *testing.T) {
	g := newEpochGate()
	steps := []struct {
		place string
		epoch int64
		want  bool
	}{
		{"placea", 100, true},
		{"placea", 101, true},
		{"placea", 104, true},
		{"placea", 104, false}, // plain duplicate
		{"placea", 100, false}, // inflight resend after reconnect
		{"placea", 103, false},
		{"placeb", 50, true}, // places are independent
		{"placea", 105, true},
		{"placea", 106, true},
		{"placea", 106 - epochRewindResetSec, false}, // within the rewind window
		{"placea", 105 - epochRewindResetSec, true},  // clock stepped back > 1h: rebaseline
		{"placea", 106 - epochRewindResetSec, true},
	}
	for i, s := range steps {
		if got := g.accept(s.place, s.epoch); got != s.want {
			t.Errorf("step %d accept(%q, %d) = %v, want %v", i, s.place, s.epoch, got, s.want)
		}
	}
}
