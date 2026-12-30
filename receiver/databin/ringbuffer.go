package databin

import (
	"sort"
	"sync"
)

type DataRingBuffer struct {
	data []*FreqDatum
	head int
	tail int
	// pushed counts every PushBack since creation (Init does not reset
	// it), so SnapshotOlder/DropThrough can name "everything up to here".
	pushed uint64
	mu     sync.RWMutex
}

func NewDataRingBuffer(length int) *DataRingBuffer {
	if length <= 0 {
		panic("invalid length! OTL")
	}
	drb := &DataRingBuffer{}
	drb.Init(length)

	return drb
}

func (f *DataRingBuffer) Init(length int) {
	f.mu.Lock()
	defer f.mu.Unlock()

	if length < 0 {
		if f.data == nil {
			panic("RingBuffer broken")
		}
		length = len(f.data)
	}

	f.data = make([]*FreqDatum, length)
	f.head = -1 * length
	f.tail = -1
}

func (f *DataRingBuffer) PushBack(d *FreqDatum) {
	f.mu.Lock()
	defer f.mu.Unlock()
	f.pushBackLocked(d)
}

func (f *DataRingBuffer) pushBackLocked(d *FreqDatum) {
	f.head++
	if f.head >= len(f.data) {
		f.head = 0
	}
	f.tail++
	if f.tail >= len(f.data) {
		f.tail = 0
	}

	f.data[f.tail] = d
	f.pushed++
}

func (f *DataRingBuffer) PeekFromOlder(peeker func(d *FreqDatum) bool) bool {
	return f.peekAll(true, peeker)
}

func (f *DataRingBuffer) PeekFromNewer(peeker func(d *FreqDatum) bool) bool {
	return f.peekAll(false, peeker)
}

func (f *DataRingBuffer) peekAll(startFromOlder bool, peeker func(d *FreqDatum) bool) bool {
	f.mu.RLock()
	cbArgs := f.newestFirstLocked()
	f.mu.RUnlock()

	if startFromOlder {
		sortByEpoch(cbArgs)
	}

	for _, cbArg := range cbArgs {
		if peeker(cbArg) {
			return true
		}
	}
	return false
}

// newestFirstLocked returns the buffered data in insertion order, newest
// first. f.mu must be held.
func (f *DataRingBuffer) newestFirstLocked() []*FreqDatum {
	if f.tail < 0 {
		return nil
	}

	out := make([]*FreqDatum, 0, len(f.data))
	head := f.head
	if head < 0 {
		head = 0
	}
	for i := f.tail; ; i-- {
		if i < 0 {
			i = len(f.data) - 1
		}
		if f.data[i] != nil {
			out = append(out, f.data[i])
		}
		if i == head {
			break
		}
	}
	return out
}

func sortByEpoch(data []*FreqDatum) {
	sort.SliceStable(data, func(i, j int) bool {
		return data[i].Epoch < data[j].Epoch
	})
}

// SnapshotOlder returns a copy of the buffered data in ascending Epoch
// order, together with the push count it covers. Pass that count to
// DropThrough to remove exactly what the snapshot held, keeping anything
// pushed since.
func (f *DataRingBuffer) SnapshotOlder() ([]*FreqDatum, uint64) {
	f.mu.RLock()
	data := f.newestFirstLocked()
	pushed := f.pushed
	f.mu.RUnlock()

	sortByEpoch(data)
	return data, pushed
}

// DropThrough removes the data pushed up to and including push count n (as
// returned by SnapshotOlder), keeping the data pushed after it.
func (f *DataRingBuffer) DropThrough(n uint64) {
	f.mu.Lock()
	defer f.mu.Unlock()

	var keep []*FreqDatum
	if n < f.pushed {
		keep = f.newestFirstLocked()
		if later := f.pushed - n; uint64(len(keep)) > later {
			keep = keep[:later]
		}
	}

	pushed := f.pushed
	length := len(f.data)
	f.data = make([]*FreqDatum, length)
	f.head = -1 * length
	f.tail = -1
	for i := len(keep) - 1; i >= 0; i-- { // re-insert oldest first
		f.pushBackLocked(keep[i])
	}
	f.pushed = pushed
}

func (f *DataRingBuffer) Length() int {
	return len(f.data)
}

// Count returns how many data the buffer holds now (at most Length()).
func (f *DataRingBuffer) Count() int {
	f.mu.RLock()
	defer f.mu.RUnlock()
	switch {
	case f.tail < 0:
		return 0
	case f.head < 0:
		return f.tail + 1
	default:
		return len(f.data)
	}
}
