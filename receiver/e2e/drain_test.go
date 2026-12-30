package e2e_test

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

// TestE2E_Drain_NoLoss restarts the receiver the way StartHttpServer does on
// SIGTERM (Drain, then Close) and checks that no reading is lost: what was
// buffered goes to the flush scrape that Drain waits for, and what arrives
// after that, before the process is gone, waits in the broker's persistent
// session for the next start (same client ID) instead of being taken by a
// server that will never serve it.
func TestE2E_Drain_NoLoss(t *testing.T) {
	broker := startTestBroker(t)
	clientID := "recv-" + safeID(t)
	srvA, baseA := newTestServer(t, broker, clientID)
	pub := newTestPublisher(t, broker)

	now := time.Now().Unix()
	buffered := databin.FreqDatum{Epoch: now - 2, Freq: 50.011}
	late := databin.FreqDatum{Epoch: now - 1, Freq: 50.022}

	// Retained, so it reaches the server even if its subscribe is not
	// done yet (see publishRaw).
	publishDatum(t, pub, "tokyo", buffered)
	waitForMetrics(t, baseA, metricLine("tokyo", buffered))

	drained := make(chan error, 1)
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		drained <- srvA.Drain(ctx)
	}()

	// Drain waits for a flush scrape, however long that takes.
	select {
	case err := <-drained:
		t.Fatalf("Drain returned before any scrape: %v", err)
	case <-time.After(500 * time.Millisecond):
	}

	scraped := scrapeMetrics(t, baseA+"/metrics?mode=all&flush")
	select {
	case err := <-drained:
		if err != nil {
			t.Fatalf("Drain: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("Drain did not return after the flush scrape")
	}
	if !strings.Contains(scraped, metricLine("tokyo", buffered)+"\n") {
		t.Fatalf("the flush scrape during Drain lacks the buffered reading; body=%q", scraped)
	}

	// After the last scrape, before the process ends. Not retained: only
	// the persistent session can carry it to the next start.
	b, _ := json.Marshal(late)
	tok := pub.Publish(topicPrefix+"tokyo", 1, false, b)
	if !tok.WaitTimeout(5*time.Second) || tok.Error() != nil {
		t.Fatalf("publish: %v", tok.Error())
	}
	time.Sleep(300 * time.Millisecond) // time for a still-subscribed server to take it
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	if err := srvA.Close(ctx); err != nil {
		t.Logf("Close: %v", err)
	}

	_, baseB := newTestServer(t, broker, clientID)
	waitForMetrics(t, baseB, metricLine("tokyo", late))
}

// TestE2E_Drain_GivesUp checks that Drain returns once its context ends when
// nothing scrapes, leaving the samples buffered.
func TestE2E_Drain_GivesUp(t *testing.T) {
	broker := startTestBroker(t)
	srv, base := newTestServer(t, broker, "recv-"+safeID(t))
	pub := newTestPublisher(t, broker)

	datum := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.033}
	publishDatum(t, pub, "tokyo", datum)
	waitForMetrics(t, base, metricLine("tokyo", datum))

	ctx, cancel := context.WithTimeout(context.Background(), 300*time.Millisecond)
	defer cancel()
	if err := srv.Drain(ctx); err == nil {
		t.Fatal("Drain returned nil with nothing scraping")
	}
	// At least 1: the retained publish can arrive twice (live and as the
	// retained copy on subscribe), which the receiver keeps as it is.
	if n := srv.MetricsPending(); n < 1 {
		t.Fatalf("MetricsPending() = %d after giving up, want the reading still buffered", n)
	}
}

// metricLine is the /metrics?mode=all line for datum (see sendAllMetrics).
func metricLine(place string, datum databin.FreqDatum) string {
	return fmt.Sprintf("power_freq{place=\"%s\"} %f %d", place, datum.Freq, datum.Epoch*1000)
}

func scrapeMetrics(t *testing.T, url string) string {
	t.Helper()
	resp, err := http.Get(url)
	if err != nil {
		t.Fatalf("GET %s: %v", url, err)
	}
	defer resp.Body.Close()
	b, err := io.ReadAll(resp.Body)
	if err != nil {
		t.Fatalf("read %s: %v", url, err)
	}
	return string(b)
}
