package httpsv

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"strconv"
	"sync"
	"time"

	"github.com/walkure/freqWatch/databin"
)

type openmetriucsHandler struct {
	mu  sync.RWMutex
	db  *databin.DataBin
	now func() time.Time
	// flushMu serializes flush scrapes from render to drop, so two at once
	// never serve the same samples. Update does not take it.
	flushMu sync.Mutex
	// health, if set, is written after the power_freq samples in both
	// modes (it has its own lock).
	health *deviceHealth
}

// defaultAverageWindow is the mode=average window unless ?window=<seconds>
// says otherwise; it fits in the default METRIC_BUFFER (3600 samples).
const defaultAverageWindow = 10 * time.Minute

func NewOpenMetricsHandler(db *databin.DataBin) *openmetriucsHandler {
	return &openmetriucsHandler{
		db:  db,
		now: time.Now,
	}
}

func (h *openmetriucsHandler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	// No data yet (e.g. right after startup, or every sensor down) is still a
	// healthy exporter: answer 200 with no samples rather than 404, which a
	// scraper records as the target being down (up=0).
	//
	// Responses are rendered into a buffer under h.mu and written after
	// releasing it: Update (the MQTT callback) takes the write lock, so
	// writing to a scraper that has stopped reading while holding it would
	// stall all ingestion (/dump and /ws too), not just /metrics.
	var buf bytes.Buffer

	switch mode := getMode(r); mode {
	case "average":
		window, err := averageWindow(r)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		h.mu.RLock()
		h.sendAverageMetrics(&buf, window)
		h.mu.RUnlock()
		h.writeHealth(&buf)
		w.Write(buf.Bytes())

	case "all":
		flush := r.URL.Query().Has("flush")
		if flush {
			h.flushMu.Lock()
			defer h.flushMu.Unlock()
		}
		h.mu.RLock()
		served := h.sendAllMetrics(&buf)
		h.mu.RUnlock()
		h.writeHealth(&buf)

		err := writeAndFlush(w, buf.Bytes())
		if !flush {
			return
		}
		if err != nil {
			// The scraper may not have the samples: keep them for the next
			// scrape rather than lose them from long-term storage.
			log.Printf("/metrics: write failed, not flushing: %v\n", err)
			return
		}
		// Drop exactly what was served; anything pushed meanwhile stays.
		for place, n := range served {
			if drb := h.db.LookupRingBuffer(place); drb != nil {
				drb.DropThrough(n)
			}
		}

	default:
		panic("unknown mode:" + mode)
	}
}

func (h *openmetriucsHandler) writeHealth(w io.Writer) {
	if h.health != nil {
		h.health.write(w)
	}
}

// writeAndFlush writes body and pushes it out of net/http's buffer, so a
// broken connection shows up as an error here (a small body would otherwise
// sit in the buffer and fail only after the handler returned). A nil error
// still only means the kernel accepted the bytes.
func writeAndFlush(w http.ResponseWriter, body []byte) error {
	if _, err := w.Write(body); err != nil {
		return err
	}
	if err := http.NewResponseController(w).Flush(); err != nil && !errors.Is(err, http.ErrNotSupported) {
		return err
	}
	return nil
}

// averageWindow reads ?window=<seconds> (a positive integer), defaulting to
// defaultAverageWindow.
func averageWindow(r *http.Request) (time.Duration, error) {
	val := r.URL.Query().Get("window")
	if val == "" {
		return defaultAverageWindow, nil
	}
	sec, err := strconv.Atoi(val)
	if err != nil || sec <= 0 {
		return 0, fmt.Errorf("window must be a positive number of seconds, got %q", val)
	}
	return time.Duration(sec) * time.Second, nil
}

// sendAverageMetrics writes, per place, the mean of the samples whose Epoch
// lies within window before now, each Epoch counted once (QoS1 can redeliver
// one). A place with no such sample is left out, so its series goes stale
// once its sensor stops, rather than repeating the last average forever.
func (h *openmetriucsHandler) sendAverageMetrics(w io.Writer, window time.Duration) {
	since := h.now().Add(-window).Unix()
	fmt.Fprintln(w, "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge")
	for _, place := range h.db.ListRingBuffer() {
		drb := h.db.LookupRingBuffer(place)
		if drb == nil {
			continue
		}
		data, _ := drb.SnapshotOlder()
		sum := float64(0)
		count := 0
		hasLast := false
		var lastEpoch int64
		for _, it := range data {
			if it.Epoch <= since || (hasLast && it.Epoch == lastEpoch) {
				continue
			}
			sum += it.Freq
			count++
			lastEpoch = it.Epoch
			hasLast = true
		}
		if count == 0 {
			continue
		}
		fmt.Fprintf(w, "power_freq{place=\"%s\"} %.4f\n", place, sum/float64(count))
	}
}

// sendAllMetrics writes every buffered sample and returns, per place, the
// push count the output covers (for DropThrough after a flush scrape).
func (h *openmetriucsHandler) sendAllMetrics(w io.Writer) map[string]uint64 {
	served := make(map[string]uint64)
	fmt.Fprintln(w, "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge")
	for _, place := range h.db.ListRingBuffer() {
		drb := h.db.LookupRingBuffer(place)
		if drb == nil {
			continue
		}
		data, pushed := drb.SnapshotOlder()
		served[place] = pushed

		// Ascending Epoch order (Prometheus discards samples fed
		// newest-first, so this matters), but MQTT QoS1 at-least-once
		// redelivery can still land the same Epoch twice. Prometheus logs
		// a warning for duplicate-timestamp samples, so skip repeats of
		// the immediately preceding Epoch here.
		hasLast := false
		var lastEpoch int64
		for _, it := range data {
			if hasLast && it.Epoch == lastEpoch {
				continue
			}
			fmt.Fprintf(w, "power_freq{place=\"%s\"} %f %d\n", place, it.Freq, it.Epoch*1000)
			lastEpoch = it.Epoch
			hasLast = true
		}
	}
	return served
}

func getMode(r *http.Request) string {
	mode := r.FormValue("mode")

	if mode == "average" {
		return "average"
	}

	return "all"

}

func (h *openmetriucsHandler) Update(place string, datum *databin.FreqDatum) {
	h.mu.Lock()
	defer h.mu.Unlock()
	h.db.Push(place, datum)
}
