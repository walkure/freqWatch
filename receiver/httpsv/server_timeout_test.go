package httpsv

import (
	"bufio"
	"io"
	"net"
	"net/http"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"
	"github.com/walkure/freqWatch/databin"
)

// blockingWriter is a ResponseWriter whose Write blocks until released,
// standing in for a scraper that connected and then stopped reading.
type blockingWriter struct {
	header  http.Header
	entered chan struct{}
	release chan struct{}
	once    sync.Once
}

func newBlockingWriter() *blockingWriter {
	return &blockingWriter{
		header:  http.Header{},
		entered: make(chan struct{}),
		release: make(chan struct{}),
	}
}

func (w *blockingWriter) Header() http.Header { return w.header }
func (w *blockingWriter) WriteHeader(int)     {}
func (w *blockingWriter) Write(p []byte) (int, error) {
	w.once.Do(func() { close(w.entered) })
	<-w.release
	return len(p), nil
}

// A /metrics response stuck on the network must not block ingestion:
// Update runs on the MQTT callback, and blocking it stops /dump, /ws and
// /metrics alike.
func Test_openmetrics_stalledScraperDoesNotBlockUpdate(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})

	w := newBlockingWriter()
	defer close(w.release)
	req, _ := http.NewRequest(http.MethodGet, "/metrics?flush", nil)
	go h.ServeHTTP(w, req)

	select {
	case <-w.entered:
	case <-time.After(5 * time.Second):
		t.Fatal("handler never wrote")
	}

	done := make(chan struct{})
	go func() {
		h.Update("kyoto", &databin.FreqDatum{Epoch: 2, Freq: 60})
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("Update blocked while a /metrics response was being written")
	}
}

// The datum pushed while the stalled response was being written was not
// part of that (flushed) response, so the next scrape must serve it.
func Test_openmetrics_updateDuringStalledFlushIsServedNext(t *testing.T) {
	h := NewOpenMetricsHandler(databin.NewDataBin(10))
	h.Update("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})

	w := newBlockingWriter()
	req, _ := http.NewRequest(http.MethodGet, "/metrics?flush", nil)
	served := make(chan struct{})
	go func() { h.ServeHTTP(w, req); close(served) }()
	<-w.entered

	updated := make(chan struct{})
	go func() {
		h.Update("kyoto", &databin.FreqDatum{Epoch: 2, Freq: 60})
		close(updated)
	}()
	select {
	case <-updated:
	case <-time.After(2 * time.Second):
		close(w.release)
		t.Fatal("Update blocked while a /metrics response was being written")
	}
	close(w.release)
	<-served

	body := scrapeBody(t, h, "/metrics?flush")
	if !strings.Contains(body, " 2000\n") || strings.Contains(body, " 1000\n") {
		t.Errorf("second scrape should hold only epoch 2:\n%s", body)
	}
}

func scrapeBody(t *testing.T, h http.Handler, target string) string {
	t.Helper()
	req, _ := http.NewRequest(http.MethodGet, target, nil)
	rec := &recorder{header: http.Header{}}
	h.ServeHTTP(rec, req)
	return rec.body.String()
}

type recorder struct {
	header http.Header
	body   strings.Builder
}

func (r *recorder) Header() http.Header         { return r.header }
func (r *recorder) WriteHeader(int)             {}
func (r *recorder) Write(p []byte) (int, error) { return r.body.Write(p) }

// startTimeoutServer serves h through newHTTPServer with short timeouts.
func startTimeoutServer(t *testing.T, h http.Handler) string {
	t.Helper()
	saved := serverTimeouts
	serverTimeouts.readHeader = 200 * time.Millisecond
	serverTimeouts.write = 300 * time.Millisecond
	serverTimeouts.idle = 300 * time.Millisecond
	t.Cleanup(func() { serverTimeouts = saved })

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	srv := newHTTPServer(h)
	go srv.Serve(ln)
	t.Cleanup(func() { srv.Close() })
	return ln.Addr().String()
}

// A client that never finishes its request headers must be dropped, not
// hold a connection (and a goroutine) forever.
func Test_server_dropsIncompleteHeaders(t *testing.T) {
	addr := startTimeoutServer(t, http.NotFoundHandler())

	c, err := net.Dial("tcp", addr)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if _, err := io.WriteString(c, "GET /dump?place=kyoto HTTP/1.1\r\nHost: x\r\n"); err != nil {
		t.Fatal(err)
	}
	c.SetReadDeadline(time.Now().Add(3 * time.Second))
	_, err = bufio.NewReader(c).ReadByte()
	if ne, ok := err.(net.Error); ok && ne.Timeout() {
		t.Fatal("server kept a connection with incomplete headers open")
	}
}

// The server-wide WriteTimeout must not cut /ws connections, which live far
// longer (gorilla clears the deadline on upgrade).
func Test_server_writeTimeoutSparesWebsocket(t *testing.T) {
	h := NewNotificationHandler()
	addr := startTimeoutServer(t, h)

	conn, _, err := websocket.DefaultDialer.Dial("ws://"+addr+"/", nil)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	waitClients(t, h, 1)

	time.Sleep(4 * serverTimeouts.write)
	h.Notify("kyoto", &databin.FreqDatum{Epoch: 1, Freq: 60})

	conn.SetReadDeadline(time.Now().Add(3 * time.Second))
	_, msg, err := conn.ReadMessage()
	if err != nil {
		t.Fatalf("websocket cut after the server write timeout: %v", err)
	}
	if !strings.Contains(string(msg), `"p":"kyoto"`) {
		t.Errorf("unexpected message %s", msg)
	}
}
