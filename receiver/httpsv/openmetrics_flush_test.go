package httpsv

import (
	"errors"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

const metricsHeader = "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge\n"

func scrape(t *testing.T, h http.Handler, target string) string {
	t.Helper()
	res := httptest.NewRecorder()
	h.ServeHTTP(res, httptest.NewRequest("GET", target, nil))
	if res.Code != http.StatusOK {
		t.Fatalf("%s: status %d: %s", target, res.Code, res.Body.String())
	}
	return res.Body.String()
}

// failingWriter is a scraper connection that broke mid-response.
type failingWriter struct{ header http.Header }

func (w *failingWriter) Header() http.Header       { return w.header }
func (w *failingWriter) WriteHeader(int)           {}
func (w *failingWriter) Write([]byte) (int, error) { return 0, errors.New("connection reset") }

// If the response never reached the scraper, flush must not drop the
// samples: they would be lost from long-term storage.
func Test_openmetrics_flushKeepsDataWhenWriteFails(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})
	h.Update("kyoto", &databin.FreqDatum{Epoch: 2, Freq: 60})

	h.ServeHTTP(&failingWriter{header: http.Header{}}, httptest.NewRequest("GET", "/metrics?flush", nil))

	got := scrape(t, h, "/metrics?flush")
	want := metricsHeader +
		"power_freq{place=\"kyoto\"} 60.000000 1000\n" +
		"power_freq{place=\"kyoto\"} 60.000000 2000\n"
	if got != want {
		t.Errorf("after a failed flush scrape got\n%s\nwant\n%s", got, want)
	}
	if got := scrape(t, h, "/metrics?flush"); got != metricsHeader {
		t.Errorf("successful flush should empty the buffer, got\n%s", got)
	}
}

// The average must cover only recent samples: a sensor that stopped must
// not keep reporting its last average forever.
func Test_openmetrics_averageIgnoresStaleSamples(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.now = func() time.Time { return time.Unix(10_000, 0) }

	h.Update("kyoto", &databin.FreqDatum{Epoch: 10_000 - 601, Freq: 59.0}) // outside 10 min
	h.Update("kyoto", &databin.FreqDatum{Epoch: 10_000 - 10, Freq: 60.0})
	h.Update("kyoto", &databin.FreqDatum{Epoch: 10_000 - 5, Freq: 60.2})
	h.Update("tokyo", &databin.FreqDatum{Epoch: 10_000 - 3600, Freq: 50.0}) // stopped an hour ago

	got := scrape(t, h, "/metrics?mode=average")
	want := metricsHeader + "power_freq{place=\"kyoto\"} 60.1000\n"
	if got != want {
		t.Errorf("got\n%s\nwant\n%s", got, want)
	}
}

// A QoS1 redelivery must not count twice in the average.
func Test_openmetrics_averageCountsDuplicateOnce(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.now = func() time.Time { return time.Unix(10_000, 0) }

	h.Update("kyoto", &databin.FreqDatum{Epoch: 9_990, Freq: 60.0})
	h.Update("kyoto", &databin.FreqDatum{Epoch: 9_991, Freq: 60.3})
	h.Update("kyoto", &databin.FreqDatum{Epoch: 9_990, Freq: 60.0}) // redelivered

	got := scrape(t, h, "/metrics?mode=average")
	want := metricsHeader + "power_freq{place=\"kyoto\"} 60.1500\n"
	if got != want {
		t.Errorf("got\n%s\nwant\n%s", got, want)
	}
}

func Test_openmetrics_averageWindowParam(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.now = func() time.Time { return time.Unix(10_000, 0) }

	h.Update("kyoto", &databin.FreqDatum{Epoch: 9_990, Freq: 60.0})
	h.Update("kyoto", &databin.FreqDatum{Epoch: 9_998, Freq: 60.4})

	got := scrape(t, h, "/metrics?mode=average&window=5")
	want := metricsHeader + "power_freq{place=\"kyoto\"} 60.4000\n"
	if got != want {
		t.Errorf("got\n%s\nwant\n%s", got, want)
	}

	for _, bad := range []string{"0", "-1", "abc"} {
		res := httptest.NewRecorder()
		h.ServeHTTP(res, httptest.NewRequest("GET", "/metrics?mode=average&window="+bad, nil))
		if res.Code != http.StatusBadRequest {
			t.Errorf("window=%s: status %d, want 400", bad, res.Code)
		}
	}
}

// Two flush scrapes at once must not both serve the same samples.
func Test_openmetrics_concurrentFlushServesOnce(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})

	w := newBlockingWriter()
	first := make(chan struct{})
	go func() {
		h.ServeHTTP(w, httptest.NewRequest("GET", "/metrics?flush", nil))
		close(first)
	}()
	<-w.entered

	second := make(chan string)
	go func() { second <- scrape(t, h, "/metrics?flush") }()

	time.Sleep(100 * time.Millisecond)
	close(w.release)
	<-first
	if got := <-second; strings.Contains(got, " 1000\n") {
		t.Errorf("second concurrent flush served the same sample again:\n%s", got)
	}
}
