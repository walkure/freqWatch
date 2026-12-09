package httpsv

import (
	"net"
	"net/http/httptest"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/gorilla/websocket"
	"github.com/walkure/freqWatch/databin"
)

// connGoroutines counts goroutines running the per-connection reader/writer.
func connGoroutines() int {
	buf := make([]byte, 1<<22)
	buf = buf[:runtime.Stack(buf, true)]
	n := 0
	for _, g := range strings.Split(string(buf), "\n\n") {
		if strings.Contains(g, "httpsv.(*wsClient)") {
			n++
		}
	}
	return n
}

// connStacks returns the stacks of the per-connection goroutines.
func connStacks() string {
	buf := make([]byte, 1<<22)
	buf = buf[:runtime.Stack(buf, true)]
	var out []string
	for _, g := range strings.Split(string(buf), "\n\n") {
		if strings.Contains(g, "httpsv.(*wsClient)") {
			out = append(out, g)
		}
	}
	return strings.Join(out, "\n\n")
}

// waitNoConnGoroutines fails unless every per-connection goroutine and
// registration is gone within a few seconds.
func waitNoConnGoroutines(t *testing.T, h *notificatorHandler) {
	t.Helper()

	// Generous: after a flood the server may still be reading the pings
	// queued in its receive buffer before it sees the disconnect.
	deadline := time.Now().Add(10 * time.Second)
	for {
		h.mu.RLock()
		clients := len(h.clients)
		h.mu.RUnlock()
		g := connGoroutines()
		if g == 0 && clients == 0 {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("after all clients left: %d connection goroutines and %d registered clients remain:\n%s", g, clients, connStacks())
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// A client that floods "ping" and never reads the "pong"s, then leaves: the
// connection must be torn down completely. The old reader handed each ping
// to the writer over a 1-slot channel and blocked there once the writer had
// stopped on a write timeout, so it never read again and leaked for good.
func Test_notificator_pingFloodNoReaderLeak(t *testing.T) {
	h := NewNotificationHandler()
	hsv := httptest.NewServer(h)
	defer hsv.Close()

	// A tiny receive buffer makes the server's pong writes back up within a
	// few KB instead of whatever the OS auto-tunes to. The flood is kept
	// short and to 2 clients: a long one starves the other test packages
	// that go test runs in parallel.
	dialer := websocket.Dialer{
		NetDial: func(network, addr string) (net.Conn, error) {
			conn, err := net.Dial(network, addr)
			if err == nil {
				conn.(*net.TCPConn).SetReadBuffer(1024)
			}
			return conn, err
		},
	}
	wsURL := strings.Replace(hsv.URL, "http://", "ws://", 1) + "/"

	var wg sync.WaitGroup
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			wsc, _, err := dialer.Dial(wsURL, nil)
			if err != nil {
				t.Errorf("dial: %v", err)
				return
			}
			defer wsc.Close()
			deadline := time.Now().Add(2 * time.Second)
			for time.Now().Before(deadline) {
				wsc.SetWriteDeadline(time.Now().Add(time.Second))
				if err := wsc.WriteMessage(websocket.TextMessage, []byte(`"ping"`)); err != nil {
					return // server gave up on us: fine too
				}
			}
		}()
	}
	wg.Wait()

	waitNoConnGoroutines(t, h)
}

// Many clients connecting, receiving and leaving (cleanly or not) while
// Notify runs must leave nothing behind.
func Test_notificator_churnNoLeak(t *testing.T) {
	h := NewNotificationHandler()
	hsv := httptest.NewServer(h)
	defer hsv.Close()

	stop := make(chan struct{})
	var notifier sync.WaitGroup
	notifier.Add(1)
	go func() {
		defer notifier.Done()
		for i := int64(1); ; i++ {
			select {
			case <-stop:
				return
			default:
			}
			h.Notify("p", &databin.FreqDatum{Epoch: i, Freq: 50})
			time.Sleep(time.Millisecond)
		}
	}()

	var wg sync.WaitGroup
	for i := 0; i < 50; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			wsc := connectWSClient(t, hsv, "/")
			wsc.SetReadDeadline(time.Now().Add(2 * time.Second))
			wsc.ReadMessage()
			if i%2 == 0 {
				wsc.WriteControl(websocket.CloseMessage,
					websocket.FormatCloseMessage(websocket.CloseNormalClosure, ""), time.Now().Add(time.Second))
			}
			wsc.Close()
		}(i)
	}
	wg.Wait()
	close(stop)
	notifier.Wait()

	waitNoConnGoroutines(t, h)
}

// Readings that arrive back to back (e.g. two places in the same second, or
// a post-outage backlog) must all reach a client that keeps reading.
func Test_notificator_burstDelivered(t *testing.T) {
	h := NewNotificationHandler()
	hsv := httptest.NewServer(h)
	defer hsv.Close()

	wsc := connectWSClient(t, hsv, "/")
	defer wsc.Close()
	waitClients(t, h, 1)

	const n = 20
	for i := int64(1); i <= n; i++ {
		h.Notify("p", &databin.FreqDatum{Epoch: i, Freq: 50})
	}
	for i := int64(1); i <= n; i++ {
		if got := recvWSNotifyData(t, wsc); got.Epoch != i {
			t.Fatalf("message %d: got epoch %d", i, got.Epoch)
		}
	}
}

// Close must disconnect every client with a close frame, leave nothing
// behind, and refuse later connections.
func Test_notificator_close(t *testing.T) {
	h := NewNotificationHandler()
	hsv := httptest.NewServer(h)
	defer hsv.Close()

	var clients []*websocket.Conn
	for i := 0; i < 5; i++ {
		wsc := connectWSClient(t, hsv, "/")
		defer wsc.Close()
		clients = append(clients, wsc)
	}
	waitClients(t, h, len(clients))

	h.Close()

	for i, wsc := range clients {
		wsc.SetReadDeadline(time.Now().Add(2 * time.Second))
		_, _, err := wsc.ReadMessage()
		if !websocket.IsCloseError(err, websocket.CloseGoingAway) {
			t.Errorf("client %d: want close frame 1001, got %v", i, err)
		}
	}
	waitNoConnGoroutines(t, h)

	late := connectWSClient(t, hsv, "/")
	defer late.Close()
	late.SetReadDeadline(time.Now().Add(2 * time.Second))
	if _, _, err := late.ReadMessage(); !websocket.IsCloseError(err, websocket.CloseGoingAway) {
		t.Errorf("connection after Close: want close frame 1001, got %v", err)
	}
}
