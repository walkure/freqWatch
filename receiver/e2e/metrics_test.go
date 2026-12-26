package e2e_test

import (
	"fmt"
	"io"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

func TestE2E_Metrics_AllMode(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	datum := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.123}
	publishDatum(t, pub, "tokyo", datum)

	// Matches the exact format openmetrics.go's sendAllMetrics writes:
	// fmt.Fprintf(w, "power_freq{place=\"%s\"} %f %d\n", place, freq, epoch*1000)
	want := fmt.Sprintf("power_freq{place=\"tokyo\"} %f %d", datum.Freq, datum.Epoch*1000)

	var body string
	ok := waitFor(t, 5*time.Second, func() bool {
		resp, err := http.Get(base + "/metrics?mode=all")
		if err != nil {
			return false
		}
		defer resp.Body.Close()
		if resp.StatusCode != http.StatusOK {
			return false
		}
		b, err := io.ReadAll(resp.Body)
		if err != nil {
			return false
		}
		body = string(b)
		return strings.Contains(body, want)
	})
	if !ok {
		t.Fatalf("timed out waiting for metrics line %q; last body=%q", want, body)
	}
}

// /error events (ch32v_boot and others), a /status message and a reading on
// the device's frequency topic show up as the health metrics, under the
// place's ID.
func TestE2E_Metrics_Health(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	now := time.Now().Unix()
	// publishRaw retains, and the broker keeps only the last retained message
	// per topic: if the receiver subscribes after two /error messages, it
	// gets only the second. So the second one is sent only once the first
	// has been seen (the receiver is subscribed by then).
	publishRaw(t, pub, topicPrefix+"dev-renamed/error",
		[]byte(fmt.Sprintf(`{"t":%d,"type":"ch32v_boot","detail":12000000,"icf":15,"target":0,"rst":"iwdg"}`, now)))
	publishRaw(t, pub, topicPrefix+"dev-renamed/status",
		[]byte(fmt.Sprintf(`{"t":%d,"up":120,"pvd":2,"rst":"por"}`, now)))
	publishDatum(t, pub, "dev-renamed", databin.FreqDatum{Epoch: now, Freq: 60.001})

	waitForMetrics(t, base,
		`power_freq_ch32v_boots_total{place="renamed",device="dev-renamed"} 1`,
		`power_freq_ch32v_watchdog_boots_total{place="renamed",device="dev-renamed"} 1`,
		`power_freq_error_info{place="renamed",device="dev-renamed",type="ch32v_boot",key="rst",value="iwdg"} 1`,
		fmt.Sprintf(`power_freq_last_epoch_seconds{place="renamed",device="dev-renamed"} %d`, now),
		fmt.Sprintf(`power_freq_status_epoch_seconds{place="renamed",device="dev-renamed"} %d`, now),
		`power_freq_status{place="renamed",device="dev-renamed",key="pvd"} 2`,
		`power_freq_status_info{place="renamed",device="dev-renamed",key="rst",value="por"} 1`,
		`power_freq_source_active{place="renamed",device="dev-renamed"} 1`,
		// configured places with nothing received yet are listed too
		`power_freq_last_epoch_seconds{place="osaka",device="osaka"} 0`,
	)

	publishRaw(t, pub, topicPrefix+"dev-renamed/error",
		[]byte(fmt.Sprintf(`{"t":%d,"type":"no_zerocross_signal","detail":0,"sc":3,"th":2}`, now+1)))
	waitForMetrics(t, base,
		`power_freq_error_events_total{place="renamed",device="dev-renamed",type="no_zerocross_signal"} 1`,
		`power_freq_error{place="renamed",device="dev-renamed",type="no_zerocross_signal",key="sc"} 3`,
		`power_freq_ch32v_boots_total{place="renamed",device="dev-renamed"} 1`,
	)
}

// waitForMetrics polls /metrics until every line in wants is present.
func waitForMetrics(t *testing.T, base string, wants ...string) {
	t.Helper()
	var body string
	ok := waitFor(t, 5*time.Second, func() bool {
		resp, err := http.Get(base + "/metrics?mode=all")
		if err != nil {
			return false
		}
		defer resp.Body.Close()
		b, err := io.ReadAll(resp.Body)
		if err != nil {
			return false
		}
		body = string(b)
		for _, w := range wants {
			if !strings.Contains(body, w+"\n") {
				return false
			}
		}
		return true
	})
	if !ok {
		t.Fatalf("timed out waiting for %q; last body=%q", wants, body)
	}
}
