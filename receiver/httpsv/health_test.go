package httpsv

import (
	"bytes"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/walkure/freqWatch/databin"
)

func healthOutput(h *deviceHealth) string {
	var buf bytes.Buffer
	h.write(&buf)
	return buf.String()
}

func Test_deviceHealth_initialZeros(t *testing.T) {
	out := healthOutput(newDeviceHealth([]string{"tokyo", "kyoto"}))
	for _, want := range []string{
		"# TYPE power_freq_last_epoch_seconds gauge\n",
		`power_freq_last_epoch_seconds{place="kyoto"} 0` + "\n",
		`power_freq_last_epoch_seconds{place="tokyo"} 0` + "\n",
		"# TYPE power_freq_ch32v_boots_total counter\n",
		`power_freq_ch32v_boots_total{place="kyoto"} 0` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="tokyo"} 0` + "\n",
	} {
		if !strings.Contains(out, want) {
			t.Errorf("missing %q in\n%s", want, out)
		}
	}
	// Places are sorted, so the output is stable.
	if strings.Index(out, `{place="kyoto"}`) > strings.Index(out, `{place="tokyo"}`) {
		t.Errorf("places not sorted:\n%s", out)
	}
}

func Test_deviceHealth_lastEpochOnlyMovesForward(t *testing.T) {
	h := newDeviceHealth([]string{"kyoto"})
	h.reading("kyoto", 1798000100)
	h.reading("kyoto", 1798000050) // backlog / redelivery arriving late
	out := healthOutput(h)
	if !strings.Contains(out, `power_freq_last_epoch_seconds{place="kyoto"} 1798000100`+"\n") {
		t.Errorf("last epoch went backwards:\n%s", out)
	}
}

func Test_deviceHealth_boots(t *testing.T) {
	h := newDeviceHealth([]string{"kyoto"})
	h.boot("kyoto", 1798000000, "por")
	h.boot("kyoto", 1798000000, "por") // QoS1 redelivery: counted once
	h.boot("kyoto", 1798000100, "iwdg")
	h.boot("kyoto", 1798000200, "pin+iwdg")
	h.boot("kyoto", 1798000300, "")
	h.boot("tokyo", 1798000400, "iwdg") // place not configured: added
	out := healthOutput(h)
	for _, want := range []string{
		`power_freq_ch32v_boots_total{place="kyoto"} 4` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="kyoto"} 2` + "\n",
		`power_freq_ch32v_boots_total{place="tokyo"} 1` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="tokyo"} 1` + "\n",
		`power_freq_last_epoch_seconds{place="tokyo"} 0` + "\n",
	} {
		if !strings.Contains(out, want) {
			t.Errorf("missing %q in\n%s", want, out)
		}
	}
}

func Test_deviceHealth_dedupForgetsOldest(t *testing.T) {
	h := newDeviceHealth([]string{"kyoto"})
	for i := int64(0); i <= bootDedupDepth; i++ {
		h.boot("kyoto", 1798000000+i, "por")
	}
	// The first epoch fell out of the window, so a redelivery of it counts
	// again; the newest ones are still remembered.
	h.boot("kyoto", 1798000000+bootDedupDepth, "por")
	h.boot("kyoto", 1798000000, "por")
	if out := healthOutput(h); !strings.Contains(out, `power_freq_ch32v_boots_total{place="kyoto"} 10`+"\n") {
		t.Errorf("unexpected count:\n%s", out)
	}
}

func Test_isWatchdogReset(t *testing.T) {
	for rst, want := range map[string]bool{
		"iwdg": true, "pin+iwdg": true, "iwdg+lpwr": true,
		"por": false, "": false, "none": false, "wwdg": false, "iwdgx": false,
	} {
		if got := isWatchdogReset(rst); got != want {
			t.Errorf("isWatchdogReset(%q) = %v, want %v", rst, got, want)
		}
	}
}

func Test_openmetrics_includesHealthInBothModes(t *testing.T) {
	for _, mode := range []string{"all", "average"} {
		t.Run(mode, func(t *testing.T) {
			h := NewOpenMetricsHandler(databin.NewDataBin(10))
			h.health = newDeviceHealth([]string{"kyoto"})
			h.health.boot("kyoto", 1798000000, "iwdg")

			res := httptest.NewRecorder()
			h.ServeHTTP(res, httptest.NewRequest("GET", "/metrics?mode="+mode, nil))
			out := res.Body.String()
			if !strings.HasPrefix(out, "# HELP power_freq The frequency of power line.\n") {
				t.Errorf("power_freq is no longer first:\n%s", out)
			}
			if !strings.Contains(out, `power_freq_ch32v_watchdog_boots_total{place="kyoto"} 1`+"\n") {
				t.Errorf("health metrics missing:\n%s", out)
			}
		})
	}
}
