package httpsv

import (
	"log"
	"net/http"
	"sync"
	"time"

	"github.com/gorilla/websocket"
	"github.com/walkure/freqWatch/databin"
)

var upgrader = websocket.Upgrader{
	CheckOrigin: func(r *http.Request) bool {
		return true
	},
}

const (
	// Time allowed to write a message to the peer.
	writeWait = 1 * time.Second

	// Time allowed to read the next pong message from the peer.
	pongWait = 60 * time.Second

	// Send pings to peer with this period. Must be less than pongWait.
	pingPeriod = (pongWait * 9) / 10

	// sendBuffer is how many readings may wait for one client's writer.
	// Readings arrive in bursts, not one per second: every place publishes
	// at about the same moment each second, and a sensor coming back from
	// an outage sends its backlog at once. A client that falls further
	// behind than this misses the excess (Notify never blocks on a client).
	sendBuffer = 64

	// maxClientMessage is the largest message a client may send: the
	// application-level "ping" (6 bytes with its JSON quotes).
	maxClientMessage = 6
)

type notifyData struct {
	databin.FreqDatum
	Clients int    `json:"c"`
	Place   string `json:"p"`
}

// wsClient is one /ws connection. It runs two goroutines: readLoop (the only
// reader) and writeLoop (the only writer besides the concurrency-safe
// WriteControl/Close). Neither ever blocks on the other, so whichever ends
// first, both end and nothing leaks:
//   - readLoop ends on any read error and closes readDone; writeLoop sees
//     that and returns.
//   - writeLoop ends on a write error (or readDone, or shutdown), and on
//     return unregisters the client and closes the connection, which makes
//     readLoop's read fail.
//
// send is never closed (closing it raced with Notify once and crashed the
// process, see 77a6461), so Notify can always do a non-blocking send to any
// client it has a reference to, even one that is going away.
type wsClient struct {
	conn     *websocket.Conn
	send     chan *notifyData
	pong     chan struct{} // capacity 1: pending pongs coalesce into one
	readDone chan struct{}
}

type notificatorHandler struct {
	mu      sync.RWMutex
	clients map[*wsClient]struct{}
	closed  bool
}

func NewNotificationHandler() *notificatorHandler {
	return &notificatorHandler{
		clients: make(map[*wsClient]struct{}),
	}
}

func (h *notificatorHandler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	conn, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Print(err)
		// http error wrote in Upgrade()
		return
	}

	c := &wsClient{
		conn:     conn,
		send:     make(chan *notifyData, sendBuffer),
		pong:     make(chan struct{}, 1),
		readDone: make(chan struct{}),
	}

	h.mu.Lock()
	if h.closed {
		h.mu.Unlock()
		closeConn(conn, websocket.CloseGoingAway, "server shutting down")
		return
	}
	h.clients[c] = struct{}{}
	h.mu.Unlock()

	go c.readLoop()
	go c.writeLoop(h)
}

func (h *notificatorHandler) unregister(c *wsClient) {
	h.mu.Lock()
	defer h.mu.Unlock()
	delete(h.clients, c)
}

// readLoop handles everything the client sends: control frames (pong, close)
// inside ReadMessage, and the application-level "ping", answered with "pong"
// by writeLoop.
func (c *wsClient) readLoop() {
	defer close(c.readDone)

	c.conn.SetReadLimit(maxClientMessage)
	c.conn.SetReadDeadline(time.Now().Add(pongWait))
	c.conn.SetPongHandler(func(string) error {
		c.conn.SetReadDeadline(time.Now().Add(pongWait))
		return nil
	})

	for {
		_, message, err := c.conn.ReadMessage()
		if err != nil {
			if websocket.IsUnexpectedCloseError(err, websocket.CloseGoingAway, websocket.CloseAbnormalClosure) {
				log.Printf("ws: %v", err)
			}
			return
		}
		if string(message) == `"ping"` {
			select {
			case c.pong <- struct{}{}:
			default: // a pong is already pending; one answer is enough
			}
		}
	}
}

func (c *wsClient) writeLoop(h *notificatorHandler) {
	pinger := time.NewTicker(pingPeriod)
	defer func() {
		pinger.Stop()
		h.unregister(c)
		c.conn.Close()
	}()

	for {
		var err error
		select {
		case <-c.readDone:
			return
		case <-pinger.C:
			err = c.conn.WriteControl(websocket.PingMessage, []byte("ping"), time.Now().Add(writeWait))
		case msg := <-c.send:
			c.conn.SetWriteDeadline(time.Now().Add(writeWait))
			err = c.conn.WriteJSON(msg)
		case <-c.pong:
			c.conn.SetWriteDeadline(time.Now().Add(writeWait))
			err = c.conn.WriteMessage(websocket.TextMessage, []byte(`"pong"`))
		}
		if err != nil {
			return
		}
	}
}

// Notify sends a reading to every connected client without blocking: a
// client whose buffer is full misses it.
func (h *notificatorHandler) Notify(place string, datum *databin.FreqDatum) {
	h.mu.RLock()
	msg := &notifyData{
		FreqDatum: *datum,
		Place:     place,
		Clients:   len(h.clients),
	}
	clients := make([]*wsClient, 0, len(h.clients))
	for c := range h.clients {
		clients = append(clients, c)
	}
	h.mu.RUnlock()

	for _, c := range clients {
		select {
		case c.send <- msg:
		default:
		}
	}
}

// Close sends every connected client a close frame and disconnects it, and
// refuses connections from then on. Browsers then reconnect to whatever
// serves /ws next instead of waiting for a read timeout. Their goroutines
// end by themselves once the connection is closed.
func (h *notificatorHandler) Close() {
	h.mu.Lock()
	h.closed = true
	clients := make([]*wsClient, 0, len(h.clients))
	for c := range h.clients {
		clients = append(clients, c)
	}
	h.mu.Unlock()

	for _, c := range clients {
		closeConn(c.conn, websocket.CloseGoingAway, "server shutting down")
	}
}

// closeConn sends a close frame (best effort) and closes the connection.
// Both calls are safe concurrently with the connection's reader and writer.
func closeConn(conn *websocket.Conn, code int, text string) {
	conn.WriteControl(websocket.CloseMessage, websocket.FormatCloseMessage(code, text), time.Now().Add(writeWait))
	conn.Close()
}
