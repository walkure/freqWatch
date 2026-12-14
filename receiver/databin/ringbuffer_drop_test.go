package databin

import (
	"reflect"
	"testing"
)

func epochs(data []*FreqDatum) []int64 {
	out := []int64{}
	for _, d := range data {
		out = append(out, d.Epoch)
	}
	return out
}

func pushEpochs(f *DataRingBuffer, from, to int64) {
	for e := from; e <= to; e++ {
		f.PushBack(&FreqDatum{Epoch: e})
	}
}

func Test_DropThrough_keepsLaterPushes(t *testing.T) {
	f := NewDataRingBuffer(5)
	pushEpochs(f, 1, 3)
	snap, n := f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{1, 2, 3}) {
		t.Fatalf("snapshot = %v", got)
	}
	pushEpochs(f, 4, 5) // arrive while the snapshot is being served
	f.DropThrough(n)
	snap, _ = f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{4, 5}) {
		t.Errorf("after DropThrough = %v, want [4 5]", got)
	}
}

func Test_DropThrough_all(t *testing.T) {
	f := NewDataRingBuffer(5)
	pushEpochs(f, 1, 3)
	_, n := f.SnapshotOlder()
	f.DropThrough(n)
	if snap, _ := f.SnapshotOlder(); len(snap) != 0 {
		t.Errorf("after DropThrough = %v, want empty", epochs(snap))
	}
	pushEpochs(f, 10, 11)
	snap, n2 := f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{10, 11}) {
		t.Errorf("after refill = %v", got)
	}
	if n2 != n+2 {
		t.Errorf("push count %d, want %d (must keep counting across drops)", n2, n+2)
	}
}

// More pushes than the buffer holds after the snapshot: the served ones
// were already overwritten, and everything still buffered is newer.
func Test_DropThrough_afterOverflow(t *testing.T) {
	f := NewDataRingBuffer(3)
	pushEpochs(f, 1, 2)
	_, n := f.SnapshotOlder()
	pushEpochs(f, 3, 7) // wraps around: 5,6,7 remain
	f.DropThrough(n)
	snap, _ := f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{5, 6, 7}) {
		t.Errorf("after DropThrough = %v, want [5 6 7]", got)
	}
}

// Partially overwritten: some of the served data is still buffered.
func Test_DropThrough_partialWrap(t *testing.T) {
	f := NewDataRingBuffer(4)
	pushEpochs(f, 1, 4)
	_, n := f.SnapshotOlder()
	pushEpochs(f, 5, 6) // buffer now 3,4,5,6
	f.DropThrough(n)
	snap, _ := f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{5, 6}) {
		t.Errorf("after DropThrough = %v, want [5 6]", got)
	}
	pushEpochs(f, 7, 10) // wraps again over the rebuilt buffer
	snap, _ = f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{7, 8, 9, 10}) {
		t.Errorf("after refill = %v, want [7 8 9 10]", got)
	}
}

// Order is insertion order for DropThrough, not Epoch order: a replayed
// older sample pushed after the snapshot must survive.
func Test_DropThrough_lateOlderEpochSurvives(t *testing.T) {
	f := NewDataRingBuffer(5)
	pushEpochs(f, 100, 102)
	_, n := f.SnapshotOlder()
	f.PushBack(&FreqDatum{Epoch: 50}) // replayed backlog
	f.DropThrough(n)
	snap, _ := f.SnapshotOlder()
	if got := epochs(snap); !reflect.DeepEqual(got, []int64{50}) {
		t.Errorf("after DropThrough = %v, want [50]", got)
	}
}
