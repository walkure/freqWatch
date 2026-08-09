package e2e_test

import (
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

func TestE2E_Dump_PublishAndPoll(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	want := databin.FreqDatum{Epoch: time.Now().Unix(), Freq: 50.123}
	publishDatum(t, pub, "kyoto", want)

	got := pollDump(t, base, "kyoto")
	assertOnlyDatum(t, got, want)
}
