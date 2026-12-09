package e2e_test

import (
	"encoding/json"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

func TestE2E_Websocket_LivePush(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	ws := dialWS(t, base, "/ws")
	defer ws.Close()

	want := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 59.9}
	publishDatum(t, pub, "osaka", want)

	ws.SetReadDeadline(time.Now().Add(5 * time.Second))
	_, msg, err := ws.ReadMessage()
	if err != nil {
		t.Fatalf("ws read: %v", err)
	}

	var got struct {
		databin.FreqDatum
		Clients int    `json:"c"`
		Place   string `json:"p"`
	}
	if err := json.Unmarshal(msg, &got); err != nil {
		t.Fatalf("unmarshal: %v", err)
	}
	if got.Place != "osaka" || got.FreqDatum != want || got.Clients != 1 {
		t.Errorf("got %+v, want place=osaka clients=1 datum=%+v", got, want)
	}
}

// TestE2E_Websocket_DisconnectDuringNotify_NoPanic is a regression guard for
// the panic fixed in 77a6461: Notify() could send to a client channel that a
// concurrent disconnect-cleanup had just closed. That panic is unrecovered
// (Notify runs on the MQTT callback goroutine, not under net/http's request
// recovery) and crashes the whole test binary — so this test completing at
// all is its primary pass condition, not just the final assertion below.
func TestE2E_Websocket_DisconnectDuringNotify_NoPanic(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	survivor := dialWS(t, base, "/ws")
	defer survivor.Close()

	// Connect and abruptly close several clients without reading, to
	// trigger the per-connection writeLoop's cleanup concurrently with Notify()'s sends.
	for i := 0; i < 5; i++ {
		doomed := dialWS(t, base, "/ws")
		doomed.Close()
	}

	for i := 0; i < 20; i++ {
		publishDatum(t, pub, "stress", databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.0})
	}

	survivor.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, _, err := survivor.ReadMessage(); err != nil {
		t.Fatalf("survivor ws read: %v", err)
	}
}
