package httpsv

import (
	"fmt"
	"log"
	"net/http"
	"os"
	"strconv"

	"github.com/walkure/freqWatch/databin"
	"github.com/walkure/freqWatch/mqttrecv"
)

func StartHttpServer() {
	// 60(seconds) * 10(minutes)
	dumpBuffer := initDumper(60*10, "DUMP_BUFFER")

	notifier := NewNotificationHandler()
	dumper := NewDumperHandler(dumpBuffer)

	// 30(seconds)
	metricBuffer := initDumper(30, "METRIC_BUFFER")
	openmetrics := NewOpenMetricsHandler(metricBuffer)

	callback := func(place string, datum *databin.FreqDatum) {
		dumper.Update(place, datum)
		notifier.Notify(place, datum)
		openmetrics.Update(place, datum)

		//log.Printf("place:%s freq:%f ts:%+v\n", place, datum.Freq, datum.Epoch)
	}

	sub, err := startMqttSubscriber(callback)
	if err != nil {
		log.Fatalf("failed to start MQTT subscriber: %v\n", err)
	}
	defer sub.Disconnect()

	metricsPath := os.Getenv("METRICS_PATH")
	if metricsPath == "" {
		metricsPath = "/metrics"
	} else {
		log.Printf("metrics at %s\n", metricsPath)
	}

	http.Handle(metricsPath, openmetrics)
	http.Handle("/dump", dumper)
	http.Handle("/ws", notifier)

	listener := getListener("", 8080)
	log.Printf("Start listening at %s\n", listener)
	http.ListenAndServe(listener, nil)
}

// startMqttSubscriber connects to the broker configured via MQTT_* environment
// variables and subscribes to the freq_recv MQTT contract's topic (see the
// "freq_recv MQTT契約" project memory: topic "power/freq/<place>", JSON
// payload {"t":epoch,"f":freq}, QoS1/retain on the publisher side). The
// broker is only reachable through a WireGuard tunnel that must already be
// established on the host running this process.
func startMqttSubscriber(callback mqttrecv.ReceiveCallback) (*mqttrecv.Subscriber, error) {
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
	}

	log.Printf("MQTT: connecting to %s as %s, topic prefix %s\n", cfg.Broker, cfg.ClientID, cfg.TopicPrefix)

	sub := mqttrecv.NewSubscriber(cfg, callback)
	if err := sub.Start(); err != nil {
		return nil, err
	}
	return sub, nil
}

func initDumper(defaultSize int, keyName string) *databin.DataBin {
	size := defaultSize
	sizeVal := os.Getenv(keyName)
	if sizeVal != "" {
		parsedSize, err := strconv.Atoi(sizeVal)
		if err == nil {
			size = parsedSize
		}
	}

	if size <= 0 {
		log.Fatalf("%s must be positive, but got %d\n", keyName, size)
	}

	log.Printf("DataBin(%s) size:%d\n", keyName, size)

	return databin.NewDataBin(size)
}

func getListener(defaultListener string, defaultPort uint16) string {

	envPort := os.Getenv("PORT")
	listener := os.Getenv("LISTEN")

	if listener == "" {
		listener = defaultListener
	}
	port, _ := strconv.Atoi(envPort)
	if port > 65535 || port < 1 {
		port = int(defaultPort)
	}

	return fmt.Sprintf("%s:%d", listener, port)
}
