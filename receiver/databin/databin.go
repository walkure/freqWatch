package databin

import "sync"

type DataBin struct {
	alldata map[string]*DataRingBuffer
	dbMux   sync.RWMutex
	size    int
}

func NewDataBin(length int) *DataBin {
	return &DataBin{
		alldata: make(map[string]*DataRingBuffer),
		size:    length,
	}
}

func (db *DataBin) GetRingBuffer(place string) *DataRingBuffer {
	db.dbMux.Lock()
	defer db.dbMux.Unlock()
	drb, ok := db.alldata[place]
	if !ok {
		drb = NewDataRingBuffer(db.size)
		db.alldata[place] = drb
	}
	return drb
}

// Push gets-or-creates the ring buffer for place and appends datum to it
// atomically, so LookupRingBuffer/ListRingBuffer callers never observe a
// place that was just registered but not yet populated.
func (db *DataBin) Push(place string, datum *FreqDatum) {
	db.dbMux.Lock()
	defer db.dbMux.Unlock()

	drb, ok := db.alldata[place]
	if !ok {
		drb = NewDataRingBuffer(db.size)
		db.alldata[place] = drb
	}
	drb.PushBack(datum)
}

func (db *DataBin) LookupRingBuffer(place string) *DataRingBuffer {
	db.dbMux.RLock()
	defer db.dbMux.RUnlock()
	return db.alldata[place]
}

func (db *DataBin) ListRingBuffer() []string {
	db.dbMux.RLock()
	defer db.dbMux.RUnlock()

	keys := make([]string, len(db.alldata))
	i := 0
	for k := range db.alldata {
		keys[i] = k
		i++
	}

	return keys
}
