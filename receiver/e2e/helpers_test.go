// Package e2e_test exercises the receiver end-to-end: a real MQTT publish
// against an embedded broker, through mqttrecv and httpsv, out via /dump,
// /metrics, and /ws. Each test owns its own broker and server on ephemeral
// loopback ports (no shared TestMain fixture, no external processes).
package e2e_test

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"testing"
	"time"

	paho "github.com/eclipse/paho.mqtt.golang"
	"github.com/gorilla/websocket"
	mqttserver "github.com/mochi-mqtt/server/v2"
	"github.com/mochi-mqtt/server/v2/hooks/auth"
	"github.com/mochi-mqtt/server/v2/listeners"

	"github.com/walkure/freqWatch/databin"
	"github.com/walkure/freqWatch/httpsv"
	"github.com/walkure/freqWatch/mqttrecv"
)

const topicPrefix = "power/freq/"

// testPlaces is the receiver's device -> place table in every e2e test. Most
// entries map a device to a place of the same name so tests can publish and
// read back with one name; "dev-renamed" checks that the table, not the
// topic, decides the place name; "dual-p"/"dual-s" are the primary and the
// fallback of one place.
var testPlaces = mqttrecv.Places{
	"dual-p":      {ID: "dual", Nominal: 60, Priority: 0},
	"dual-s":      {ID: "dual", Nominal: 60, Priority: 1},
	"tokyo":       {ID: "tokyo", Nominal: 50},
	"osaka":       {ID: "osaka", Nominal: 60},
	"stress":      {ID: "stress", Nominal: 50},
	"negfreq":     {ID: "negfreq", Nominal: 50},
	"negjson":     {ID: "negjson", Nominal: 60},
	"dev-renamed": {ID: "renamed", Nominal: 60},
}

// loopbackRetry is how soon a test MQTT client retries a failed connect. On
// the Windows dev machine a loopback connect to a listening port now and then
// fails after ~1 s (connectex "did not properly respond") while the test
// packages run in parallel; plain net.Dial reproduces it too, so it is the OS,
// not paho or mochi. Without a retry a test publisher fails outright, and the
// receiver's production retry interval (5 s) outlasts the tests' waits.
const loopbackRetry = 200 * time.Millisecond

// safeID turns a (sub)test name into something usable as an MQTT client ID
// / listener ID (subtest names contain "/", which both libraries dislike).
func safeID(t *testing.T) string {
	return strings.ReplaceAll(t.Name(), "/", "_")
}

// startTestBroker starts an embedded, allow-all MQTT broker on an ephemeral
// loopback port and returns its "tcp://host:port" broker URL.
//
// The broker gets a listener that is already bound (listeners.NewNet), so the
// port is ours from the start, with no gap between picking a free port and
// binding it in which another test package could take it.
func startTestBroker(t *testing.T) string {
	t.Helper()

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}

	server := mqttserver.New(&mqttserver.Options{
		Logger: slog.New(slog.NewTextHandler(io.Discard, nil)),
	})
	if err := server.AddHook(new(auth.AllowHook), nil); err != nil {
		t.Fatalf("AddHook: %v", err)
	}
	if err := server.AddListener(listeners.NewNet("e2e-"+safeID(t), ln)); err != nil {
		t.Fatalf("AddListener: %v", err)
	}

	serveErr := make(chan error, 1)
	go func() { serveErr <- server.Serve() }()

	t.Cleanup(func() {
		if err := server.Close(); err != nil {
			t.Logf("broker Close: %v", err)
		}
		select {
		case <-serveErr:
		case <-time.After(2 * time.Second):
			t.Error("mqtt broker Serve() did not return after Close()")
		}
	})

	// Connections made before Serve starts accepting wait in the listen
	// backlog, so there is nothing to wait for here.
	return "tcp://" + ln.Addr().String()
}

// startTestServer starts the receiver (httpsv.Server) wired to brokerURL on
// an ephemeral loopback port and returns its "http://host:port" base URL.
func startTestServer(t *testing.T, brokerURL string) string {
	t.Helper()
	_, base := newTestServer(t, brokerURL, "recv-"+safeID(t))
	return base
}

// newTestServer is startTestServer with the MQTT client ID given (a second
// server with the same ID takes over the first one's persistent session),
// also returning the Server.
func newTestServer(t *testing.T, brokerURL, clientID string) (*httpsv.Server, string) {
	t.Helper()

	cfg := httpsv.Config{
		Listener:    "127.0.0.1:0",
		MetricsPath: "/metrics",
		DumpBin:     databin.NewDataBin(600),
		MetricBin:   databin.NewDataBin(30),
		MQTT: mqttrecv.Config{
			Broker:      brokerURL,
			ClientID:    clientID,
			TopicPrefix: topicPrefix,
			Places:      testPlaces,
			// See loopbackRetry.
			ConnectRetryInterval: loopbackRetry,
		},
	}

	srv, err := httpsv.NewServer(cfg)
	if err != nil {
		t.Fatalf("NewServer: %v", err)
	}

	serveErr := make(chan error, 1)
	go func() { serveErr <- srv.Serve() }()

	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		if err := srv.Close(ctx); err != nil {
			t.Logf("server Close: %v", err)
		}
		select {
		case err := <-serveErr:
			if err != nil && !errors.Is(err, http.ErrServerClosed) {
				t.Errorf("Serve() returned: %v", err)
			}
		case <-time.After(2 * time.Second):
			t.Error("http server Serve() did not return after Close()")
		}
	})

	return srv, "http://" + srv.Addr()
}

// newTestPublisher connects a plain MQTT client to brokerURL, standing in
// for a firmware sender.
func newTestPublisher(t *testing.T, brokerURL string) paho.Client {
	t.Helper()

	opts := paho.NewClientOptions().AddBroker(brokerURL).SetClientID("pub-" + safeID(t)).
		SetConnectRetry(true).SetConnectRetryInterval(loopbackRetry)
	c := paho.NewClient(opts)
	tok := c.Connect()
	if !tok.WaitTimeout(10 * time.Second) {
		t.Fatal("publisher connect timed out")
	}
	if err := tok.Error(); err != nil {
		t.Fatalf("publisher connect: %v", err)
	}
	t.Cleanup(func() { c.Disconnect(250) })
	return c
}

// publishDatum publishes datum to power/freq/<device> at QoS 1, matching the
// freq_recv MQTT contract.
func publishDatum(t *testing.T, c paho.Client, device string, datum databin.FreqDatum) {
	t.Helper()

	b, err := json.Marshal(datum)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	publishRaw(t, c, topicPrefix+device, b)
}

// publishRaw publishes an arbitrary payload to topic at QoS 1 with retain,
// matching the freq_recv MQTT contract, for negative test cases (malformed
// JSON, out-of-prefix topics, etc). retain matters here beyond contract
// fidelity: mqttrecv.Subscriber.Start() subscribes asynchronously (by
// design — see subscriber.go — so the HTTP server isn't gated on MQTT
// connectivity), so a test's publish can otherwise race ahead of the
// subscribe and be lost with no redelivery.
func publishRaw(t *testing.T, c paho.Client, topic string, payload []byte) {
	t.Helper()

	tok := c.Publish(topic, 1, true, payload)
	if !tok.WaitTimeout(5 * time.Second) {
		t.Fatal("publish timed out")
	}
	if err := tok.Error(); err != nil {
		t.Fatalf("publish: %v", err)
	}
}

// dialWS connects a websocket client to baseURL+path, mirroring the
// connectWSClient helper in httpsv/notificator_test.go.
func dialWS(t *testing.T, baseURL, path string) *websocket.Conn {
	t.Helper()

	wsURL := strings.Replace(baseURL, "http://", "ws://", 1) + path
	ws, _, err := websocket.DefaultDialer.Dial(wsURL, nil)
	if err != nil {
		t.Fatalf("ws dial: %v", err)
	}
	return ws
}

// waitFor polls cond every 20ms until it returns true or timeout elapses,
// avoiding a fixed sleep for asynchronous MQTT -> HTTP propagation.
func waitFor(t *testing.T, timeout time.Duration, cond func() bool) bool {
	t.Helper()

	deadline := time.Now().Add(timeout)
	for {
		if cond() {
			return true
		}
		if time.Now().After(deadline) {
			return false
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// pollDump polls GET base+"/dump?place=place" until it returns 200, then
// decodes and returns the JSON array body.
func pollDump(t *testing.T, base, place string) []databin.FreqDatum {
	t.Helper()

	var body []byte
	ok := waitFor(t, 5*time.Second, func() bool {
		resp, err := http.Get(fmt.Sprintf("%s/dump?place=%s", base, place))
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
		body = b
		return true
	})
	if !ok {
		t.Fatalf("timed out waiting for /dump?place=%s", place)
	}

	var got []databin.FreqDatum
	if err := json.Unmarshal(body, &got); err != nil {
		t.Fatalf("unmarshal dump body %q: %v", body, err)
	}
	return got
}

// assertOnlyDatum checks that every entry in got equals want and that there
// is at least one. It deliberately does not require exactly one: MQTT QoS 1
// is "at least once", and a retained publish racing a subscribe (see
// publishRaw) can legitimately be delivered to mqttrecv twice, producing two
// identical ring-buffer entries. Any entry that differs from want (wrong or
// leaked-invalid data) still fails the test.
func assertOnlyDatum(t *testing.T, got []databin.FreqDatum, want databin.FreqDatum) {
	t.Helper()

	if len(got) == 0 {
		t.Fatalf("got no data, want at least one %+v", want)
	}
	for _, d := range got {
		if d != want {
			t.Errorf("got %+v, want only copies of %+v", got, want)
			return
		}
	}
}
