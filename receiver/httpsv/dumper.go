package httpsv

import (
	"fmt"
	"net/http"
	"strings"
	"sync"

	"github.com/walkure/freqWatch/databin"
)

type dumperHandler struct {
	db        *databin.DataBin
	mu        sync.RWMutex
	jsonCache map[string]string
}

func NewDumperHandler(db *databin.DataBin) *dumperHandler {
	return &dumperHandler{
		jsonCache: make(map[string]string),
		db:        db,
	}
}

func (h *dumperHandler) InvalidateJsonCache(place string) {
	h.mu.Lock()
	defer h.mu.Unlock()
	delete(h.jsonCache, place)
}

func (h *dumperHandler) generateJSON(place string) string {

	if jsonBody := func(place string) string {
		h.mu.RLock()
		defer h.mu.RUnlock()
		if cache, ok := h.jsonCache[place]; ok {
			return cache
		}
		return ""
	}(place); jsonBody != "" {
		return jsonBody
	}

	dbr := h.db.LookupRingBuffer(place)
	if dbr == nil {
		return ""
	}

	jsonData := make([]string, 0, 600)
	dbr.PeekFromNewer(func(d *databin.FreqDatum) bool {
		jsonData = append(jsonData, d.ToJSON())
		return false
	})

	jsonBody := fmt.Sprintf("[%s]", strings.Join(jsonData, ","))

	h.mu.Lock()
	defer h.mu.Unlock()
	h.jsonCache[place] = jsonBody

	return jsonBody
}

func (h *dumperHandler) ServeHTTP(w http.ResponseWriter, r *http.Request) {

	place := r.FormValue("place")

	// The frontend is served from another origin: every response, the 404
	// for a place with no data included, needs the CORS header, or the
	// browser reports a CORS failure instead of the 404.
	w.Header().Set("Access-Control-Allow-Origin", "*")
	w.Header().Set("X-Content-Type-Options", "nosniff")

	js := h.generateJSON(place)
	if js == "" {
		// The body echoes the request; an explicit text/plain (plus nosniff)
		// keeps ?place=<script>... from being sniffed and served as HTML.
		w.Header().Set("Content-Type", "text/plain; charset=utf-8")
		w.WriteHeader(http.StatusNotFound)
		fmt.Fprintf(w, "%s not found.", place)
		return
	}

	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Content-Length", fmt.Sprint(len(js)))
	fmt.Fprint(w, js)
}

func (h *dumperHandler) Update(place string, datum *databin.FreqDatum) {
	h.db.Push(place, datum)
	h.InvalidateJsonCache(place)
}
