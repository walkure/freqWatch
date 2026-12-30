package httpsv

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/walkure/freqWatch/databin"
	"github.com/walkure/freqWatch/mqttrecv"
)

// Config holds fully-resolved server configuration (no environment-variable
// reading — that happens in configFromEnv). DumpBin/MetricBin are taken
// pre-built (via initDumper, which validates buffer sizes) rather than as
// raw sizes, so that validation stays in one place.
type Config struct {
	// Listener is a "host:port" address, e.g. "127.0.0.1:0" for an
	// ephemeral port in tests.
	Listener    string
	MetricsPath string
	DumpBin     *databin.DataBin
	MetricBin   *databin.DataBin
	MQTT        mqttrecv.Config
}

// Server wires an MQTT subscriber to the /dump, /metrics, and /ws HTTP
// handlers on its own ServeMux (never the global http.DefaultServeMux, so
// multiple Servers can coexist in one process — notably in tests).
type Server struct {
	httpServer *http.Server
	listener   net.Listener
	sub        *mqttrecv.Subscriber
	notifier   *notificatorHandler
	metricBin  *databin.DataBin
	stopCheck  chan struct{}
	stopOnce   sync.Once
	disconnect sync.Once
}

// NewServer builds the handlers, starts the MQTT subscriber, and binds
// cfg.Listener. It does not start serving HTTP — call Serve (blocking) or
// `go srv.Serve()` followed by Close for graceful shutdown.
func NewServer(cfg Config) (*Server, error) {
	notifier := NewNotificationHandler()
	dumper := NewDumperHandler(cfg.DumpBin)
	openmetrics := NewOpenMetricsHandler(cfg.MetricBin)
	sources := cfg.MQTT.Places.Sources()
	health := newDeviceHealth(sources)
	openmetrics.health = health
	selector := newSourceSelector(sources)

	liveGate := newEpochGate()

	callback := func(place, device string, datum *databin.FreqDatum) {
		health.reading(place, device, datum.Epoch)
		// A place fed by several devices records one of them at a time
		// (see sourceSelector); a single-device place passes through.
		for _, sel := range selector.push(place, device, datum) {
			dumper.Update(place, sel.datum)
			// Only the live stream is gated (see epochGate); /metrics is
			// long-term storage and must receive every datum, duplicates
			// included.
			if liveGate.accept(place, sel.datum.Epoch) {
				notifier.Notify(place, sel.datum)
			}
			openmetrics.Update(place, sel.datum)
			health.recorded(place, sel.device, sel.datum.Epoch)
		}
	}

	sub := mqttrecv.NewSubscriber(cfg.MQTT, callback)
	sub.OnStatus(health.statusMessage)
	sub.OnError(health.errorMessage)
	if err := sub.Start(); err != nil {
		return nil, fmt.Errorf("failed to start MQTT subscriber: %w", err)
	}

	mux := http.NewServeMux()
	mux.Handle(cfg.MetricsPath, openmetrics)
	mux.Handle("/dump", dumper)
	mux.Handle("/ws", notifier)

	ln, err := net.Listen("tcp", cfg.Listener)
	if err != nil {
		sub.Disconnect()
		return nil, fmt.Errorf("failed to listen on %q: %w", cfg.Listener, err)
	}

	// Report a place's primary going silent (and whether a fallback is
	// sending) as it happens: with nothing arriving, nothing else would.
	stopCheck := make(chan struct{})
	go func() {
		tick := time.NewTicker(time.Second)
		defer tick.Stop()
		for {
			select {
			case now := <-tick.C:
				health.checkSources(now)
			case <-stopCheck:
				return
			}
		}
	}()

	return &Server{
		httpServer: newHTTPServer(mux),
		listener:   ln,
		sub:        sub,
		notifier:   notifier,
		metricBin:  cfg.MetricBin,
		stopCheck:  stopCheck,
	}, nil
}

// serverTimeouts bound how long one HTTP client can hold a connection
// (variable only so tests can shorten them). Without them a client that
// never finishes its headers, or a scraper that stops reading, keeps its
// connection and goroutine forever. The write timeout covers /dump and
// /metrics responses only: /ws connections are hijacked, and gorilla clears
// the deadline on upgrade (Test_server_writeTimeoutSparesWebsocket).
var serverTimeouts = struct{ readHeader, write, idle time.Duration }{
	readHeader: 10 * time.Second,
	write:      30 * time.Second,
	idle:       120 * time.Second,
}

func newHTTPServer(h http.Handler) *http.Server {
	return &http.Server{
		Handler:           h,
		ReadHeaderTimeout: serverTimeouts.readHeader,
		WriteTimeout:      serverTimeouts.write,
		IdleTimeout:       serverTimeouts.idle,
	}
}

// Addr returns the actual bound address, e.g. useful to read back the port
// when Config.Listener used ":0".
func (s *Server) Addr() string {
	return s.listener.Addr().String()
}

// Serve blocks, serving HTTP on the bound listener until Close is called.
func (s *Server) Serve() error {
	return s.httpServer.Serve(s.listener)
}

// Close disconnects the MQTT subscriber, closes every /ws connection (which
// http.Server.Shutdown does not track, since they are hijacked), and
// gracefully shuts down the HTTP server.
func (s *Server) Close(ctx context.Context) error {
	s.stopIngest()
	s.notifier.Close()
	return s.httpServer.Shutdown(ctx)
}

// stopIngest stops the source checks and disconnects from MQTT (once). The
// checks go first: with nothing arriving any more they would report every
// place's primary as silent.
func (s *Server) stopIngest() {
	s.stopOnce.Do(func() { close(s.stopCheck) })
	s.disconnect.Do(s.sub.Disconnect)
}

// Drain stops taking readings and waits, still serving HTTP, until a flush
// scrape of /metrics has collected everything buffered (or ctx ends), so a
// restart loses nothing from long-term storage. After the MQTT DISCONNECT
// the broker keeps what arrives in the persistent session (CleanSession is
// false) for the next start; without Drain, whatever had arrived since the
// last scrape was gone with the process. Call Close afterwards. It returns
// ctx's error if the wait ended first; the samples still buffered are lost.
func (s *Server) Drain(ctx context.Context) error {
	s.stopIngest()
	tick := time.NewTicker(drainPoll)
	defer tick.Stop()
	for s.MetricsPending() > 0 {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-tick.C:
		}
	}
	return nil
}

// drainPoll is how often Drain looks at the /metrics buffers.
const drainPoll = 100 * time.Millisecond

// MetricsPending returns how many samples the /metrics buffers hold, i.e.
// have not been collected by a flush scrape yet.
func (s *Server) MetricsPending() int {
	n := 0
	for _, place := range s.metricBin.ListRingBuffer() {
		if drb := s.metricBin.LookupRingBuffer(place); drb != nil {
			n += drb.Count()
		}
	}
	return n
}

// defaultDrainTimeout bounds Drain on SIGINT/SIGTERM unless SHUTDOWN_DRAIN
// says otherwise: two of production's 15 s scrape intervals. Without a flush
// scraper the buffers never empty, so shutdown always takes this long.
const defaultDrainTimeout = 30 * time.Second

// shutdownTimeout bounds the graceful shutdown on SIGINT/SIGTERM, after
// Drain. Drain plus this stays well under systemd's default TimeoutStopSec
// (90 s).
const shutdownTimeout = 5 * time.Second

// StartHttpServer reads configuration from environment variables and runs
// the server until SIGINT/SIGTERM, then shuts it down gracefully (MQTT
// DISCONNECT, finish in-flight HTTP requests). It exits the process
// (log.Fatal/Fatalf) on misconfiguration or an unexpected server error.
func StartHttpServer() {
	cfg := configFromEnv()
	drainTimeout, err := drainTimeoutFromEnv()
	if err != nil {
		log.Fatal(err)
	}

	srv, err := NewServer(cfg)
	if err != nil {
		log.Fatalf("failed to start server: %v\n", err)
	}

	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	serveErr := make(chan error, 1)
	go func() { serveErr <- srv.Serve() }()
	log.Printf("Start listening at %s\n", srv.Addr())

	select {
	case err := <-serveErr:
		log.Fatalf("http server error: %v\n", err)
	case <-ctx.Done():
		stop() // a second signal kills the process immediately
	}

	if drainTimeout > 0 {
		log.Printf("shutting down: disconnecting from MQTT, then waiting up to %s for a flush scrape to collect the buffered samples (%d now)\n", drainTimeout, srv.MetricsPending())
		drainCtx, cancel := context.WithTimeout(context.Background(), drainTimeout)
		if err := srv.Drain(drainCtx); err != nil {
			log.Printf("shutdown: %d samples were not scraped and are lost: %v\n", srv.MetricsPending(), err)
		} else {
			log.Println("shutdown: buffered samples scraped")
		}
		cancel()
	}

	log.Println("shutting down")
	shutdownCtx, cancel := context.WithTimeout(context.Background(), shutdownTimeout)
	defer cancel()
	if err := srv.Close(shutdownCtx); err != nil {
		log.Printf("shutdown: %v\n", err)
	}
	if err := <-serveErr; err != nil && !errors.Is(err, http.ErrServerClosed) {
		log.Printf("http server error: %v\n", err)
	}
}

func configFromEnv() Config {
	// 60(seconds) * 10(minutes)
	dumpBin := initDumper(60*10, "DUMP_BUFFER")
	// 60(seconds) * 60(minutes) per place. With flush, everything that
	// arrives between two scrapes has to fit, including the backlog of up to
	// 1200 samples (300 until 2026-12-29) the ESP8266 publishes within
	// seconds of reconnecting after an outage, and whatever piles up while
	// the scraper itself is down; anything beyond the buffer is overwritten
	// before it is ever served, i.e. lost from long-term storage. (It was
	// 600 until 2026-12-30, smaller than the new backlog.)
	metricBin := initDumper(60*60, "METRIC_BUFFER")

	metricsPath, err := metricsPathFromEnv()
	if err != nil {
		log.Fatal(err)
	}
	if metricsPath != "/metrics" {
		log.Printf("metrics at %s\n", metricsPath)
	}

	listener, err := listenerFromEnv("", 8080)
	if err != nil {
		log.Fatal(err)
	}

	return Config{
		Listener:    listener,
		MetricsPath: metricsPath,
		DumpBin:     dumpBin,
		MetricBin:   metricBin,
		MQTT:        mqttConfigFromEnv(),
	}
}

// mqttConfigFromEnv builds an mqttrecv.Config from the MQTT_* environment
// variables (see the "freq_recv MQTT契約" project memory: topic
// "power/freq/<place>", JSON payload {"t":epoch,"f":freq}, QoS1/retain on
// the publisher side). The broker is only reachable through a WireGuard
// tunnel that must already be established on the host running this process.
func mqttConfigFromEnv() mqttrecv.Config {
	broker := os.Getenv("MQTT_BROKER")
	if broker == "" {
		log.Fatal("MQTT_BROKER is mandatory envrions.")
	}

	clientID := os.Getenv("MQTT_CLIENT_ID")
	if clientID == "" {
		clientID = "freq-go-receiver"
	}

	topicPrefix := os.Getenv("MQTT_TOPIC_PREFIX")
	if topicPrefix == "" {
		topicPrefix = "power/freq/"
	}

	cfg := mqttrecv.Config{
		Broker:      broker,
		ClientID:    clientID,
		Username:    os.Getenv("MQTT_USERNAME"),
		Password:    os.Getenv("MQTT_PASSWORD"),
		TopicPrefix: topicPrefix,
		Places:      placesFromEnv(),
	}

	log.Printf("MQTT: connecting to %s as %s, topic prefix %s\n", cfg.Broker, cfg.ClientID, cfg.TopicPrefix)

	return cfg
}

// placesFromEnv loads the device -> place table from the TOML file named by
// PLACES_FILE. The table is mandatory: without it no reading would be accepted.
func placesFromEnv() mqttrecv.Places {
	path := os.Getenv("PLACES_FILE")
	if path == "" {
		log.Fatal("PLACES_FILE is mandatory envrions.")
	}

	places, err := mqttrecv.LoadPlacesFile(path)
	if err != nil {
		log.Fatalf("failed to load PLACES_FILE: %v\n", err)
	}

	devices := make([]string, 0, len(places))
	for device := range places {
		devices = append(devices, device)
	}
	sort.Strings(devices)
	for _, device := range devices {
		p := places[device]
		log.Printf("place: device %q -> %q (%vHz)\n", device, p.ID, p.Nominal)
	}

	return places
}

// The env helpers below return an error for a value that is set but
// invalid, and configFromEnv exits on it, like for a missing MQTT_BROKER. A
// typo must not silently fall back to the default: PORT=81l9 used to start
// on 8080, which in production shows up only as a 502 from nginx.

func initDumper(defaultSize int, keyName string) *databin.DataBin {
	size, err := bufferSizeFromEnv(defaultSize, keyName)
	if err != nil {
		log.Fatal(err)
	}
	log.Printf("DataBin(%s) size:%d\n", keyName, size)
	return databin.NewDataBin(size)
}

// bufferSizeFromEnv returns the positive integer in keyName, or defaultSize
// if it is unset or empty.
func bufferSizeFromEnv(defaultSize int, keyName string) (int, error) {
	val := os.Getenv(keyName)
	if val == "" {
		return defaultSize, nil
	}
	size, err := strconv.Atoi(val)
	if err != nil || size <= 0 {
		return 0, fmt.Errorf("%s must be a positive integer, but got %q", keyName, val)
	}
	return size, nil
}

// listenerFromEnv builds "LISTEN:PORT"; each falls back to its default only
// when unset or empty. PORT must be 1-65535.
func listenerFromEnv(defaultListener string, defaultPort uint16) (string, error) {
	listener := os.Getenv("LISTEN")
	if listener == "" {
		listener = defaultListener
	}

	port := int(defaultPort)
	if val := os.Getenv("PORT"); val != "" {
		p, err := strconv.Atoi(val)
		if err != nil || p < 1 || p > 65535 {
			return "", fmt.Errorf("PORT must be 1-65535, but got %q", val)
		}
		port = p
	}

	return fmt.Sprintf("%s:%d", listener, port), nil
}

// metricsPathFromEnv returns METRICS_PATH (default /metrics). It must be an
// absolute path not taken by another endpoint; ServeMux would otherwise
// panic at startup with a less helpful message.
// drainTimeoutFromEnv reads SHUTDOWN_DRAIN: how many seconds shutdown waits
// for a flush scrape to collect the buffered samples (see Server.Drain); 0
// skips the wait.
func drainTimeoutFromEnv() (time.Duration, error) {
	v, ok := os.LookupEnv("SHUTDOWN_DRAIN")
	if !ok {
		return defaultDrainTimeout, nil
	}
	sec, err := strconv.Atoi(v)
	if err != nil || sec < 0 {
		return 0, fmt.Errorf("SHUTDOWN_DRAIN must be a non-negative number of seconds, got %q", v)
	}
	return time.Duration(sec) * time.Second, nil
}

func metricsPathFromEnv() (string, error) {
	path := os.Getenv("METRICS_PATH")
	if path == "" {
		return "/metrics", nil
	}
	if !strings.HasPrefix(path, "/") {
		return "", fmt.Errorf("METRICS_PATH must start with /, but got %q", path)
	}
	if path == "/dump" || path == "/ws" {
		return "", fmt.Errorf("METRICS_PATH %q collides with another endpoint", path)
	}
	return path, nil
}
