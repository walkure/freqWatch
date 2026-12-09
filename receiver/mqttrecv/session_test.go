package mqttrecv

import (
	"encoding/json"
	"io"
	"log/slog"
	"net"
	"sync"
	"testing"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	mqttserver "github.com/mochi-mqtt/server/v2"
	"github.com/mochi-mqtt/server/v2/hooks/auth"
	"github.com/mochi-mqtt/server/v2/listeners"

	"github.com/walkure/freqWatch/databin"
)

func startBroker(t *testing.T) string {
	t.Helper()

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := ln.Addr().String()
	ln.Close()

	server := mqttserver.New(&mqttserver.Options{Logger: slog.New(slog.NewTextHandler(io.Discard, nil))})
	if err := server.AddHook(new(auth.AllowHook), nil); err != nil {
		t.Fatal(err)
	}
	if err := server.AddListener(listeners.NewTCP(listeners.Config{ID: "t", Address: addr})); err != nil {
		t.Fatal(err)
	}
	go server.Serve()
	t.Cleanup(func() { server.Close() })

	// Serve opens the listener asynchronously: wait until it accepts.
	deadline := time.Now().Add(5 * time.Second)
	for {
		conn, err := net.DialTimeout("tcp", addr, 200*time.Millisecond)
		if err == nil {
			conn.Close()
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("broker never started listening on %s: %v", addr, err)
		}
		time.Sleep(10 * time.Millisecond)
	}
	return "tcp://" + addr
}

// TestSubscriber_PersistentSessionBacklog: readings published while the
// receiver is down must all arrive when it reconnects with the same client ID.
// The broker sends a persistent session's queued QoS1 messages right after
// CONNACK, which can be before onConnect has subscribed again; the hook below
// forces that ordering. Without a handler for them at that point, paho drops
// them without a PUBACK (and on mosquitto, unacked messages filling
// max_inflight_messages then stall delivery to the client).
func TestSubscriber_PersistentSessionBacklog(t *testing.T) {
	broker := startBroker(t)

	var mu sync.Mutex
	seen := map[int64]bool{}
	cfg := Config{
		Broker:      broker,
		ClientID:    "recv-backlog",
		TopicPrefix: "power/freq/",
		Places:      Places{"dev": {ID: "place", Nominal: 50}},
	}
	callback := func(_ string, d *databin.FreqDatum) {
		mu.Lock()
		defer mu.Unlock()
		seen[d.Epoch] = true
	}
	waitSeen := func(timeout time.Duration, epochs ...int64) []int64 {
		deadline := time.Now().Add(timeout)
		for {
			mu.Lock()
			var missing []int64
			for _, e := range epochs {
				if !seen[e] {
					missing = append(missing, e)
				}
			}
			mu.Unlock()
			if len(missing) == 0 || time.Now().After(deadline) {
				return missing
			}
			time.Sleep(20 * time.Millisecond)
		}
	}

	pub := mqtt.NewClient(mqtt.NewClientOptions().AddBroker(broker).SetClientID("pub"))
	if tok := pub.Connect(); !tok.WaitTimeout(5*time.Second) || tok.Error() != nil {
		t.Fatalf("publisher connect: %v", tok.Error())
	}
	defer pub.Disconnect(250)
	publish := func(epoch int64) {
		b, _ := json.Marshal(databin.FreqDatum{Epoch: epoch, Freq: 50})
		if tok := pub.Publish("power/freq/dev", 1, false, b); !tok.WaitTimeout(5*time.Second) || tok.Error() != nil {
			t.Fatalf("publish: %v", tok.Error())
		}
	}

	// First run: subscribe once, so the broker holds a persistent session.
	first := NewSubscriber(cfg, callback)
	first.Start()
	const base = 1_700_000_000
	// Not retained, so a publish before the subscribe is lost: keep
	// publishing until one arrives.
	for i := int64(0); ; i++ {
		if i == 50 {
			t.Fatal("first subscriber never received anything")
		}
		publish(base - 1000 + i)
		if len(waitSeen(100*time.Millisecond, base-1000+i)) == 0 {
			break
		}
	}
	first.Disconnect()

	// While down: the broker queues these for the session.
	const n = 30
	var want []int64
	for i := int64(1); i <= n; i++ {
		publish(base + i)
		want = append(want, base+i)
	}

	// Second run, same client ID, subscribe delayed past the redelivery.
	testHookBeforeSubscribe = func() { time.Sleep(500 * time.Millisecond) }
	defer func() { testHookBeforeSubscribe = nil }()
	second := NewSubscriber(cfg, callback)
	second.Start()
	defer second.Disconnect()

	if missing := waitSeen(5*time.Second, want...); len(missing) > 0 {
		t.Fatalf("%d of %d backlog readings never arrived: %v", len(missing), n, missing)
	}
}
