package httpsv

import (
	"bytes"
	"fmt"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/walkure/freqWatch/databin"
	"github.com/walkure/freqWatch/mqttrecv"
)

// sameIDs is a place table where each place has one device of the same name.
func sameIDs(places ...string) map[string][]string {
	m := make(map[string][]string, len(places))
	for _, p := range places {
		m[p] = []string{p}
	}
	return m
}

func boot(h *deviceHealth, place string, epoch int64, rst string) {
	h.errorMessage(place, place, &mqttrecv.AuxMessage{Epoch: epoch, Type: "ch32v_boot",
		Numbers: map[string]string{}, Strings: map[string]string{"rst": rst}})
}

func aux(epoch int64, typ string, numbers, strs map[string]string) *mqttrecv.AuxMessage {
	if numbers == nil {
		numbers = map[string]string{}
	}
	if strs == nil {
		strs = map[string]string{}
	}
	return &mqttrecv.AuxMessage{Epoch: epoch, Type: typ, Numbers: numbers, Strings: strs}
}

func assertContains(t *testing.T, out string, wants ...string) {
	t.Helper()
	for _, want := range wants {
		if !strings.Contains(out, want+"\n") {
			t.Errorf("missing %q in\n%s", want, out)
		}
	}
}

func assertNotContains(t *testing.T, out string, unwanted ...string) {
	t.Helper()
	for _, u := range unwanted {
		if strings.Contains(out, u) {
			t.Errorf("unexpected %q in\n%s", u, out)
		}
	}
}

func healthOutput(h *deviceHealth) string {
	var buf bytes.Buffer
	h.write(&buf)
	return buf.String()
}

func Test_deviceHealth_initialZeros(t *testing.T) {
	out := healthOutput(newDeviceHealth(sameIDs("tokyo", "kyoto")))
	for _, want := range []string{
		"# TYPE power_freq_last_epoch_seconds gauge\n",
		`power_freq_last_epoch_seconds{place="kyoto",device="kyoto"} 0` + "\n",
		`power_freq_last_epoch_seconds{place="tokyo",device="tokyo"} 0` + "\n",
		"# TYPE power_freq_ch32v_boots_total counter\n",
		`power_freq_ch32v_boots_total{place="kyoto",device="kyoto"} 0` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="tokyo",device="tokyo"} 0` + "\n",
	} {
		if !strings.Contains(out, want) {
			t.Errorf("missing %q in\n%s", want, out)
		}
	}
	// Places are sorted, so the output is stable.
	if strings.Index(out, `{place="kyoto",device="kyoto"}`) > strings.Index(out, `{place="tokyo",device="tokyo"}`) {
		t.Errorf("places not sorted:\n%s", out)
	}
}

func Test_deviceHealth_lastEpochOnlyMovesForward(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	h.reading("kyoto", "kyoto", 1798000100)
	h.reading("kyoto", "kyoto", 1798000050) // backlog / redelivery arriving late
	out := healthOutput(h)
	if !strings.Contains(out, `power_freq_last_epoch_seconds{place="kyoto",device="kyoto"} 1798000100`+"\n") {
		t.Errorf("last epoch went backwards:\n%s", out)
	}
}

func Test_deviceHealth_boots(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	boot(h, "kyoto", 1798000000, "por")
	boot(h, "kyoto", 1798000000, "por") // QoS1 redelivery: counted once
	boot(h, "kyoto", 1798000100, "iwdg")
	boot(h, "kyoto", 1798000200, "pin+iwdg")
	boot(h, "kyoto", 1798000300, "")
	boot(h, "tokyo", 1798000400, "iwdg") // place not configured: added
	out := healthOutput(h)
	for _, want := range []string{
		`power_freq_ch32v_boots_total{place="kyoto",device="kyoto"} 4` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="kyoto",device="kyoto"} 2` + "\n",
		`power_freq_ch32v_boots_total{place="tokyo",device="tokyo"} 1` + "\n",
		`power_freq_ch32v_watchdog_boots_total{place="tokyo",device="tokyo"} 1` + "\n",
		`power_freq_last_epoch_seconds{place="tokyo",device="tokyo"} 0` + "\n",
	} {
		if !strings.Contains(out, want) {
			t.Errorf("missing %q in\n%s", want, out)
		}
	}
}

func Test_deviceHealth_dedupForgetsOldest(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	for i := int64(0); i <= errorDedupDepth; i++ {
		boot(h, "kyoto", 1798000000+i, "por")
	}
	// The first epoch fell out of the window, so a redelivery of it counts
	// again; the newest ones are still remembered.
	boot(h, "kyoto", 1798000000+errorDedupDepth, "por")
	boot(h, "kyoto", 1798000000, "por")
	if out := healthOutput(h); !strings.Contains(out, fmt.Sprintf(`power_freq_ch32v_boots_total{place="kyoto",device="kyoto"} %d`+"\n", errorDedupDepth+2)) {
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
			h.health = newDeviceHealth(sameIDs("kyoto"))
			boot(h.health, "kyoto", 1798000000, "iwdg")

			res := httptest.NewRecorder()
			h.ServeHTTP(res, httptest.NewRequest("GET", "/metrics?mode="+mode, nil))
			out := res.Body.String()
			if !strings.HasPrefix(out, "# HELP power_freq The frequency of power line.\n") {
				t.Errorf("power_freq is no longer first:\n%s", out)
			}
			if !strings.Contains(out, `power_freq_ch32v_watchdog_boots_total{place="kyoto",device="kyoto"} 1`+"\n") {
				t.Errorf("health metrics missing:\n%s", out)
			}
		})
	}
}

func Test_deviceHealth_initialStatusAndErrors(t *testing.T) {
	out := healthOutput(newDeviceHealth(sameIDs("kyoto")))
	assertContains(t, out,
		`power_freq_status_epoch_seconds{place="kyoto",device="kyoto"} 0`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="ch32v_boot"} 0`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="no_zerocross_signal"} 0`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="tcxo_lock_failed"} 0`,
		`power_freq_error_last_epoch_seconds{place="kyoto",device="kyoto",type="tcxo_lock_failed"} 0`,
	)
	// No status received: no field series.
	assertNotContains(t, out, `power_freq_status{`, `power_freq_status_info{`, `power_freq_error{`, `power_freq_error_info{`)
}

func Test_deviceHealth_status(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	h.statusMessage("kyoto", "kyoto", aux(1798000060, "", map[string]string{"up": "60", "pvd": "1", "old": "7"}, map[string]string{"rst": "por"}))
	h.statusMessage("kyoto", "kyoto", aux(1798000120, "", map[string]string{"up": "120", "pvd": "2", "tdif": "-35"}, map[string]string{"rst": "por+pin"}))
	// The retained copy of the older status, delivered again on resubscribe.
	h.statusMessage("kyoto", "kyoto", aux(1798000060, "", map[string]string{"up": "60", "pvd": "1", "old": "7"}, map[string]string{"rst": "por"}))
	out := healthOutput(h)
	assertContains(t, out,
		`power_freq_status_epoch_seconds{place="kyoto",device="kyoto"} 1798000120`,
		`power_freq_status{place="kyoto",device="kyoto",key="pvd"} 2`,
		`power_freq_status{place="kyoto",device="kyoto",key="tdif"} -35`,
		`power_freq_status{place="kyoto",device="kyoto",key="up"} 120`,
		`power_freq_status_info{place="kyoto",device="kyoto",key="rst",value="por+pin"} 1`,
	)
	// The newest message replaces the whole set: a field no longer sent goes.
	assertNotContains(t, out, `key="old"`, `value="por"}`)
}

func Test_deviceHealth_errors(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	ns := func(e int64, sc string) *mqttrecv.AuxMessage {
		return aux(e, "no_zerocross_signal", map[string]string{"detail": "0", "sc": sc}, nil)
	}
	h.errorMessage("kyoto", "kyoto", ns(1798000002, "5"))
	h.errorMessage("kyoto", "kyoto", ns(1798000003, "6"))
	h.errorMessage("kyoto", "kyoto", ns(1798000003, "6")) // QoS1 redelivery: once
	h.errorMessage("kyoto", "kyoto", ns(1798000001, "4")) // older, arriving late: counted, not shown
	boot(h, "kyoto", 1798000010, "iwdg")
	h.errorMessage("kyoto", "kyoto", aux(1798000011, "new_kind", nil, nil)) // a type added to the firmware later
	out := healthOutput(h)
	assertContains(t, out,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="no_zerocross_signal"} 3`,
		`power_freq_error_last_epoch_seconds{place="kyoto",device="kyoto",type="no_zerocross_signal"} 1798000003`,
		`power_freq_error{place="kyoto",device="kyoto",type="no_zerocross_signal",key="sc"} 6`,
		`power_freq_error{place="kyoto",device="kyoto",type="no_zerocross_signal",key="detail"} 0`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="ch32v_boot"} 1`,
		`power_freq_error_info{place="kyoto",device="kyoto",type="ch32v_boot",key="rst",value="iwdg"} 1`,
		`power_freq_ch32v_boots_total{place="kyoto",device="kyoto"} 1`,
		`power_freq_ch32v_watchdog_boots_total{place="kyoto",device="kyoto"} 1`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="new_kind"} 1`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="tcxo_lock_failed"} 0`,
	)
}

func Test_deviceHealth_limits(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	for i := 0; i < maxErrorTypesPerDevice+5; i++ {
		h.errorMessage("kyoto", "kyoto", aux(1798000000, fmt.Sprintf("t%02d", i), nil, nil))
	}
	numbers := map[string]string{}
	for i := 0; i < maxAuxFields+5; i++ {
		numbers[fmt.Sprintf("k%03d", i)] = "1"
	}
	h.statusMessage("kyoto", "kyoto", aux(1798000000, "", numbers, map[string]string{
		"long": strings.Repeat("x", maxAuxStringLen+1),
		"ok":   strings.Repeat("x", maxAuxStringLen),
	}))
	out := healthOutput(h)
	if n := strings.Count(out, "power_freq_error_events_total{"); n != maxErrorTypesPerDevice {
		t.Errorf("%d error types, want at most %d", n, maxErrorTypesPerDevice)
	}
	if n := strings.Count(out, "power_freq_status{"); n != maxAuxFields {
		t.Errorf("%d status fields, want at most %d", n, maxAuxFields)
	}
	assertNotContains(t, out, `key="long"`)
}

func Test_deviceHealth_stringFields(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	h.statusMessage("kyoto", "kyoto", aux(1798000000, "", nil, map[string]string{
		"rst":  "", // before any BOOT line: "not known"
		"long": strings.Repeat("x", maxAuxStringLen+1),
		"ok":   strings.Repeat("x", maxAuxStringLen),
	}))
	out := healthOutput(h)
	assertContains(t, out, `power_freq_status_info{place="kyoto",device="kyoto",key="ok",value="`+strings.Repeat("x", maxAuxStringLen)+`"} 1`)
	assertNotContains(t, out, `key="rst"`, `key="long"`)
}

func Test_deviceHealth_escapesLabels(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto"))
	h.statusMessage("kyoto", "kyoto", aux(1798000000, "", map[string]string{`a"b`: "1"}, map[string]string{"s": "x\\y\"z\nw"}))
	h.errorMessage("kyoto", "kyoto", aux(1798000000, `q"t`, nil, nil))
	out := healthOutput(h)
	assertContains(t, out,
		`power_freq_status{place="kyoto",device="kyoto",key="a\"b"} 1`,
		`power_freq_status_info{place="kyoto",device="kyoto",key="s",value="x\\y\"z\nw"} 1`,
		`power_freq_error_events_total{place="kyoto",device="kyoto",type="q\"t"} 1`,
	)
}

// Each metric family must be one contiguous block after its # TYPE line, and
// each name declared once; Prometheus rejects the whole scrape otherwise.
func Test_deviceHealth_familiesAreContiguous(t *testing.T) {
	h := newDeviceHealth(sameIDs("kyoto", "tokyo"))
	for _, p := range []string{"tokyo", "kyoto"} {
		h.reading(p, p, 1798000000)
		h.statusMessage(p, p, aux(1798000000, "", map[string]string{"up": "1", "pvd": "0"}, map[string]string{"rst": "por"}))
		h.errorMessage(p, p, aux(1798000000, "no_zerocross_signal", map[string]string{"sc": "1"}, nil))
		boot(h, p, 1798000000, "por")
	}
	declared := map[string]bool{}
	current := ""
	for _, line := range strings.Split(strings.TrimSuffix(healthOutput(h), "\n"), "\n") {
		if strings.HasPrefix(line, "# TYPE ") {
			current = strings.Fields(line)[2]
			if declared[current] {
				t.Errorf("%s declared twice", current)
			}
			declared[current] = true
			continue
		}
		if strings.HasPrefix(line, "#") {
			continue
		}
		name := line[:strings.IndexAny(line, "{ ")]
		if name != current {
			t.Errorf("sample %q outside its family block (current %s)", line, current)
		}
	}
}
