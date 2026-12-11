package httpsv

import (
	"bytes"
	"fmt"
	"io"
	"net/http"
	"sync"

	"github.com/walkure/freqWatch/databin"
)

type openmetriucsHandler struct {
	mu sync.RWMutex
	db *databin.DataBin
}

func NewOpenMetricsHandler(db *databin.DataBin) *openmetriucsHandler {
	return &openmetriucsHandler{
		db: db,
	}
}

func (h *openmetriucsHandler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	// No data yet (e.g. right after startup, or every sensor down) is still a
	// healthy exporter: answer 200 with no samples rather than 404, which a
	// scraper records as the target being down (up=0).
	mode := getMode(r)
	flush := mode == "all" && r.URL.Query().Has("flush")

	// Render under the lock, write after releasing it. Update (the MQTT
	// callback) takes the write lock, so writing to a scraper that has
	// stopped reading while holding the lock would stall all ingestion
	// (/dump and /ws too), not just /metrics.
	var buf bytes.Buffer
	func() {
		if flush {
			// Serving and emptying the buffers must be one step, or two
			// concurrent flush scrapes would both serve the same samples.
			h.mu.Lock()
			defer h.mu.Unlock()
		} else {
			h.mu.RLock()
			defer h.mu.RUnlock()
		}
		switch mode {
		case "all":
			h.sendAllMetrics(&buf, flush)
		case "average":
			h.sendAverageMetrics(&buf)
		default:
			panic("unknown mode:" + mode)
		}
	}()

	w.Write(buf.Bytes())
}

func (h *openmetriucsHandler) sendAverageMetrics(w io.Writer) {
	places := h.db.ListRingBuffer()
	fmt.Fprintln(w, "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge")
	for _, place := range places {
		drb := h.db.LookupRingBuffer(place)
		if drb == nil {
			continue
		}
		sum := float64(0)
		count := 0
		drb.PeekFromNewer(func(it *databin.FreqDatum) bool {
			sum += it.Freq
			count++
			return false
		})
		if count == 0 {
			continue // emptied by a flush scrape; no average to report
		}
		fmt.Fprintf(w, "power_freq{place=\"%s\"} %.4f\n", place, sum/float64(count))
	}

}

func (h *openmetriucsHandler) sendAllMetrics(w io.Writer, flush bool) {
	places := h.db.ListRingBuffer()
	fmt.Fprintln(w, "# HELP power_freq The frequency of power line.\n# TYPE power_freq gauge")
	for _, place := range places {
		drb := h.db.LookupRingBuffer(place)
		if drb == nil {
			continue
		}

		// PeekFromOlder yields ascending Epoch order (Prometheus discards
		// samples fed newest-first, so this matters), but MQTT QoS1
		// at-least-once redelivery can still land the same Epoch twice.
		// Prometheus logs a warning for duplicate-timestamp samples, so
		// skip repeats of the immediately preceding Epoch here.
		hasLast := false
		var lastEpoch int64
		drb.PeekFromOlder(func(it *databin.FreqDatum) bool {
			if hasLast && it.Epoch == lastEpoch {
				return false
			}
			fmt.Fprintf(w, "power_freq{place=\"%s\"} %f %d\n", place, it.Freq, it.Epoch*1000)
			lastEpoch = it.Epoch
			hasLast = true
			return false
		})
		if flush {
			drb.Init(-1)
		}
	}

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
