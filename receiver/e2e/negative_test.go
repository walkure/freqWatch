package e2e_test

import (
	"net/http"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

func TestE2E_InvalidPayload_NotStored(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	t.Run("out_of_range_freq", func(t *testing.T) {
		publishRaw(t, pub, topicPrefix+"negfreq", []byte(`{"t":1723200000,"f":999.9}`))
		// In the old shared 45-65 Hz range, but not within 5 Hz of this
		// place's nominal 50 Hz.
		publishRaw(t, pub, topicPrefix+"negfreq", []byte(`{"t":1723200001,"f":60.0}`))
		sentinel := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.5}
		publishDatum(t, pub, "negfreq", sentinel)

		got := pollDump(t, base, "negfreq")
		assertOnlyDatum(t, got, sentinel)
	})

	t.Run("malformed_json", func(t *testing.T) {
		publishRaw(t, pub, topicPrefix+"negjson", []byte(`not json`))
		sentinel := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 60.1}
		publishDatum(t, pub, "negjson", sentinel)

		got := pollDump(t, base, "negjson")
		assertOnlyDatum(t, got, sentinel)
	})

	t.Run("unknown_device", func(t *testing.T) {
		// Not in the place table: dropped rather than becoming a new place.
		// Nothing else can follow it as a sentinel, so wait a bounded window.
		publishDatum(t, pub, "unlisted", databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.0})
		time.Sleep(300 * time.Millisecond)

		assertDumpNotFound(t, base, "unlisted")
	})

	t.Run("wrong_topic_prefix", func(t *testing.T) {
		// A topic outside the configured prefix can never map to a place,
		// so there is no valid sentinel to chase it with — just confirm it
		// hasn't appeared within a short, bounded window.
		publishRaw(t, pub, "other/prefix/somewhere", []byte(`{"t":1723200000,"f":50.0}`))
		time.Sleep(300 * time.Millisecond)

		assertDumpNotFound(t, base, "somewhere")
	})
}

func TestE2E_PlaceTable_RenamesDevice(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	want := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 60.02}
	publishDatum(t, pub, "dev-renamed", want)

	got := pollDump(t, base, "renamed")
	assertOnlyDatum(t, got, want)

	assertDumpNotFound(t, base, "dev-renamed")
}

func assertDumpNotFound(t *testing.T, base, place string) {
	t.Helper()

	resp, err := http.Get(base + "/dump?place=" + place)
	if err != nil {
		t.Fatalf("get: %v", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusNotFound {
		t.Errorf("expected 404 for /dump?place=%s, got %d", place, resp.StatusCode)
	}
}
