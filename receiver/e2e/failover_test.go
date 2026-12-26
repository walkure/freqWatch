package e2e_test

import (
	"fmt"
	"testing"
	"time"

	"github.com/walkure/freqWatch/databin"
)

// A place with a primary and a fallback device: while the primary is silent
// the fallback's readings are recorded (including the seconds it waited),
// and once the primary is back its readings are recorded again.
func TestE2E_Failover(t *testing.T) {
	broker := startTestBroker(t)
	base := startTestServer(t, broker)
	pub := newTestPublisher(t, broker)

	const pFreq, sFreq = 60.001, 60.002
	// Current t: a retained copy older than 10 s is dropped by design.
	now := time.Now().Unix()
	// publishDatum retains, and the broker keeps only the last retained
	// message per topic: make sure the receiver is subscribed before the
	// sequence that matters.
	publishDatum(t, pub, "dual-s", databin.FreqDatum{Epoch: now - 1, Freq: sFreq})
	waitForMetrics(t, base, fmt.Sprintf(`power_freq_last_epoch_seconds{place="dual",device="dual-s"} %d`, now-1))

	for off := int64(0); off <= 12; off++ {
		publishDatum(t, pub, "dual-s", databin.FreqDatum{Epoch: now + off, Freq: sFreq})
	}
	waitForMetrics(t, base,
		`power_freq_source_active{place="dual",device="dual-s"} 1`,
		`power_freq_source_active{place="dual",device="dual-p"} 0`,
	)
	got := pollDump(t, base, "dual")
	seen := map[int64]bool{}
	for _, d := range got {
		if d.Freq != sFreq {
			t.Fatalf("unexpected reading %+v in %+v", d, got)
		}
		seen[d.Epoch] = true
	}
	for off := int64(0); off <= 12; off++ {
		if !seen[now+off] {
			t.Fatalf("second %d missing after failover: %+v", off, got)
		}
	}

	// The primary is back.
	publishDatum(t, pub, "dual-p", databin.FreqDatum{Epoch: now + 13, Freq: pFreq})
	waitForMetrics(t, base,
		`power_freq_source_active{place="dual",device="dual-p"} 1`,
		`power_freq_source_active{place="dual",device="dual-s"} 0`,
	)
	// The fallback's copy of the same second is not recorded.
	publishDatum(t, pub, "dual-s", databin.FreqDatum{Epoch: now + 13, Freq: sFreq})
	publishDatum(t, pub, "dual-p", databin.FreqDatum{Epoch: now + 14, Freq: pFreq})
	waitForMetrics(t, base, fmt.Sprintf(`power_freq_last_epoch_seconds{place="dual",device="dual-p"} %d`, now+14))
	ok := waitFor(t, 5*time.Second, func() bool {
		for _, d := range pollDump(t, base, "dual") {
			if d.Epoch == now+14 {
				return true
			}
		}
		return false
	})
	if !ok {
		t.Fatal("primary reading never reached /dump")
	}
	for _, d := range pollDump(t, base, "dual") {
		if d.Epoch >= now+13 && d.Freq != pFreq {
			t.Errorf("fallback reading %+v recorded while the primary was back", d)
		}
	}
}
