package lsm

import (
	"bytes"
	"fmt"
	"math/rand"
	"sync"
	"sync/atomic"
	"time"
)

// skipNode is one entry of the memtable skiplist. The sentinel head has a nil key and
// skiplistMaxHeight next pointers. key and value are never modified after publication;
// value is replaced (assigned as a whole) on overwrite.
type skipNode struct {
	key, value []byte
	kind       byte
	next       []*skipNode
}

// memtable is an in-memory sorted map of entries (puts and tombstones). A single writer
// (the DB writer goroutine) mutates it through apply under mu.Lock; readers take mu.RLock.
type memtable struct {
	walNum uint64 // WAL file that holds this memtable's writes; set by the DB, read by the flusher

	mu     sync.RWMutex
	head   *skipNode
	height int          // highest level in use (1..skiplistMaxHeight); guarded by mu
	rnd    *rand.Rand   // node heights; used only under mu.Lock
	size   atomic.Int64 // approximate bytes (sum of len(key)+len(value)+32 per entry)
	n      atomic.Int64 // number of distinct keys (incl. tombstones)
}

// newMemtable returns an empty memtable.
func newMemtable() *memtable {
	return &memtable{
		head:   &skipNode{next: make([]*skipNode, skiplistMaxHeight)},
		height: 1,
		rnd:    rand.New(rand.NewSource(time.Now().UnixNano())),
	}
}

// findGE returns the first node whose key is >= key, or nil. When prev is non-nil, prev[i]
// receives the last node at level i whose key is < key (only levels below m.height are set).
// Caller holds mu (read or write).
func (m *memtable) findGE(key []byte, prev []*skipNode) *skipNode {
	x := m.head
	for lvl := m.height - 1; lvl >= 0; lvl-- {
		for {
			nx := x.next[lvl]
			if nx == nil || bytes.Compare(nx.key, key) >= 0 {
				break
			}
			x = nx
		}
		if prev != nil {
			prev[lvl] = x
		}
	}
	return x.next[0]
}

// apply inserts or overwrites every entry of one encoded batch payload (see docs/FORMAT.md). The whole
// batch is applied under one write lock, so readers never observe a partial batch. Invalid
// payloads are rejected before anything is applied.
func (m *memtable) apply(payload []byte) error {
	if !validateBatchPayload(payload) {
		return fmt.Errorf("%w: invalid batch payload", ErrCorrupt)
	}
	buf := make([]byte, len(payload))
	copy(buf, payload)

	m.mu.Lock()
	defer m.mu.Unlock()

	var prev [skiplistMaxHeight]*skipNode
	for p := buf; len(p) > 0; {
		kind, key, value, n, ok := decodeEntry(p)
		if !ok {
			// Unreachable: the same bytes were validated above.
			return fmt.Errorf("%w: invalid batch payload", ErrCorrupt)
		}
		x := m.findGE(key, prev[:])
		if x != nil && bytes.Equal(x.key, key) {
			m.size.Add(int64(len(value)) - int64(len(x.value)))
			x.kind = kind
			x.value = value
		} else {
			h := 1
			for h < skiplistMaxHeight && m.rnd.Intn(4) == 0 {
				h++
			}
			if h > m.height {
				for i := m.height; i < h; i++ {
					prev[i] = m.head
				}
				m.height = h
			}
			nd := &skipNode{key: key, value: value, kind: kind, next: make([]*skipNode, h)}
			for i := 0; i < h; i++ {
				nd.next[i] = prev[i].next[i]
				prev[i].next[i] = nd
			}
			m.size.Add(int64(len(key) + len(value) + 32))
			m.n.Add(1)
		}
		p = p[n:]
	}
	return nil
}

// get returns the entry for key (exact match). found is true for tombstones too; kind tells
// them apart. The returned value aliases memtable memory and must be copied by callers.
func (m *memtable) get(key []byte) (value []byte, kind byte, found bool) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	x := m.findGE(key, nil)
	if x == nil || !bytes.Equal(x.key, key) {
		return nil, 0, false
	}
	return x.value, x.kind, true
}

// collect returns up to max entries with start <= key < end (nil/empty bounds are open),
// tombstones included, in ascending order. If more in-range entries remain after max entries,
// truncated is true and next is the key of the first entry not returned.
func (m *memtable) collect(start, end []byte, max int) (entries []memEntry, truncated bool, next []byte) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	var x *skipNode
	if len(start) == 0 {
		x = m.head.next[0]
	} else {
		x = m.findGE(start, nil)
	}
	for ; x != nil; x = x.next[0] {
		if len(end) > 0 && bytes.Compare(x.key, end) >= 0 {
			break
		}
		if len(entries) == max {
			return entries, true, x.key
		}
		entries = append(entries, memEntry{key: x.key, value: x.value, kind: x.kind})
	}
	return entries, false, nil
}

// memIterator walks a memtable. Every positioning step copies the current node's key, value
// and kind under the read lock, so it is race-free even while the memtable is written.
type memIterator struct {
	m      *memtable
	node   *skipNode // current node (nil when exhausted or closed)
	key    []byte
	value  []byte
	kind   byte
	valid  bool
	closed bool
}

// load makes x the current node and copies its fields. Caller holds m.mu (read or write).
func (it *memIterator) load(x *skipNode) {
	it.node = x
	if x == nil {
		it.key, it.value, it.kind, it.valid = nil, nil, 0, false
		return
	}
	it.key, it.value, it.kind, it.valid = x.key, x.value, x.kind, true
}

// newIterator returns an iterator positioned at the first entry with key >= start.
func (m *memtable) newIterator(start []byte) internalIterator {
	it := &memIterator{m: m}
	m.mu.RLock()
	var x *skipNode
	if len(start) == 0 {
		x = m.head.next[0]
	} else {
		x = m.findGE(start, nil)
	}
	it.load(x)
	m.mu.RUnlock()
	return it
}

func (it *memIterator) Valid() bool   { return it.valid }
func (it *memIterator) Key() []byte   { return it.key }
func (it *memIterator) Value() []byte { return it.value }
func (it *memIterator) Kind() byte    { return it.kind }
func (it *memIterator) Err() error    { return nil }

// Next advances to the following entry. It is a no-op when the iterator is not valid.
func (it *memIterator) Next() {
	if !it.valid || it.closed {
		return
	}
	it.m.mu.RLock()
	it.load(it.node.next[0])
	it.m.mu.RUnlock()
}

// Close invalidates the iterator. Safe to call more than once.
func (it *memIterator) Close() error {
	it.closed = true
	it.load(nil)
	return nil
}

// approxSize returns the approximate memory footprint in bytes (lock-free).
func (m *memtable) approxSize() int64 { return m.size.Load() }

// count returns the number of entries, tombstones included (lock-free).
func (m *memtable) count() int64 { return m.n.Load() }
