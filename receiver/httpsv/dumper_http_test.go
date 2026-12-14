package httpsv

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	"github.com/walkure/freqWatch/databin"
)

func serveDump(t *testing.T, h http.Handler, place string) *httptest.ResponseRecorder {
	t.Helper()
	req := httptest.NewRequest(http.MethodGet, "/dump?place="+url.QueryEscape(place), nil)
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, req)
	return rec
}

// The frontend is served from a different origin and fetches /dump for
// every place it knows, including ones with no data yet; without the CORS
// header on the 404 the browser reports it as a CORS failure instead.
func Test_Dumper_notFoundHasCORS(t *testing.T) {
	h := NewDumperHandler(databin.NewDataBin(10))
	rec := serveDump(t, h, "tokyo")
	if rec.Code != http.StatusNotFound {
		t.Fatalf("status = %d, want 404", rec.Code)
	}
	if got := rec.Header().Get("Access-Control-Allow-Origin"); got != "*" {
		t.Errorf("Access-Control-Allow-Origin = %q, want *", got)
	}
}

// The 404 body echoes the place parameter; it must never be served as
// HTML, or ?place=<script>... becomes a reflected XSS on this origin.
func Test_Dumper_notFoundIsNotHTML(t *testing.T) {
	h := NewDumperHandler(databin.NewDataBin(10))
	rec := serveDump(t, h, "<script>alert(1)</script>")
	if rec.Code != http.StatusNotFound {
		t.Fatalf("status = %d, want 404", rec.Code)
	}
	ct := rec.Header().Get("Content-Type")
	if !strings.HasPrefix(ct, "text/plain") {
		t.Errorf("Content-Type = %q, want text/plain", ct)
	}
	if got := rec.Header().Get("X-Content-Type-Options"); got != "nosniff" {
		t.Errorf("X-Content-Type-Options = %q, want nosniff", got)
	}
}

func Test_Dumper_foundHeaders(t *testing.T) {
	db := databin.NewDataBin(10)
	h := NewDumperHandler(db)
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})
	rec := serveDump(t, h, "kyoto")
	if rec.Code != http.StatusOK {
		t.Fatalf("status = %d, want 200", rec.Code)
	}
	if got := rec.Header().Get("Access-Control-Allow-Origin"); got != "*" {
		t.Errorf("Access-Control-Allow-Origin = %q, want *", got)
	}
	if got := rec.Header().Get("Content-Type"); got != "application/json" {
		t.Errorf("Content-Type = %q, want application/json", got)
	}
	if got := rec.Body.String(); got != `[{"t":1,"f":60}]` {
		t.Errorf("body = %s", got)
	}
}

// A write landing while /dump is building its JSON must not leave the
// pre-write JSON cached: with no further write (a sensor that stopped) it
// would be served forever, missing the newest points.
func Test_Dumper_writeDuringBuildNotLostFromCache(t *testing.T) {
	h := NewDumperHandler(databin.NewDataBin(10))
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})

	testHookBeforeCacheStore = func() {
		testHookBeforeCacheStore = nil // once
		h.Update("kyoto", &databin.FreqDatum{Epoch: 2, Freq: 60})
	}
	t.Cleanup(func() { testHookBeforeCacheStore = nil })

	if got := serveDump(t, h, "kyoto").Body.String(); got != `[{"t":1,"f":60}]` {
		t.Fatalf("first /dump = %s", got)
	}
	want := `[{"t":2,"f":60},{"t":1,"f":60}]`
	if got := serveDump(t, h, "kyoto").Body.String(); got != want {
		t.Errorf("second /dump = %s, want %s", got, want)
	}
}
