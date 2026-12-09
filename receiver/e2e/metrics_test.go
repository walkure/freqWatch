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
