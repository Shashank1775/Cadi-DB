package lsm

import (
	"bytes"
)

// Get returns a copy of the value for key, or ErrNotFound.
// Errors: ErrEmptyKey, ErrKeyTooLarge, ErrClosed, ErrCorrupt (bad block CRC), I/O errors.
func (db *DB) Get(key []byte) ([]byte, error) {
	if db.closedFlag.Load() {
		return nil, ErrClosed
	}
	if err := validateKV(key, nil); err != nil {
		return nil, err
	}
	db.ctr.gets.Add(1)

	db.mu.RLock()
	if db.closed {
		db.mu.RUnlock()
		return nil, ErrClosed
	}
	mem := db.mem
	imm := db.imm
	v := db.current
	v.ref()
	db.mu.RUnlock()
	defer v.unref()

	if value, kind, found := mem.get(key); found {
		return dbGetResult(value, kind)
	}
	for i := len(imm) - 1; i >= 0; i-- {
		if value, kind, found := imm[i].get(key); found {
			return dbGetResult(value, kind)
		}
	}

	useBloom := db.bloomEnabled.Load()
	for _, t := range v.tables {
		value, kind, found, err := t.get(key, useBloom, &db.ctr)
		if err != nil {
			return nil, err
		}
		if found {
			return dbGetResult(value, kind)
		}
	}
	return nil, ErrNotFound
}

// dbGetResult converts a found entry into Get's result: a tombstone is ErrNotFound, a value is
// returned as a fresh non-nil copy so an empty value is distinguishable from a miss.
func dbGetResult(value []byte, kind byte) ([]byte, error) {
	if kind == kindDelete {
		return nil, ErrNotFound
	}
	return copyBytes(value), nil
}

// Scan returns up to Limit live (non-deleted) entries in ascending key order within the
// range, plus next: the first key NOT returned (use as Start for the next page), or nil
// when the range is exhausted. next == nil GUARANTEES no more results. next != nil means
// there MAY be more (the next page can legitimately be empty with next == nil).
// Each call observes a consistent snapshot; successive pages are not mutually consistent.
func (db *DB) Scan(opts ScanOptions) (items []KV, next []byte, err error) {
	if db.closedFlag.Load() {
		return nil, nil, ErrClosed
	}
	limit := opts.Limit
	if limit <= 0 {
		limit = DefaultScanLimit
	}
	if limit > MaxScanLimit {
		limit = MaxScanLimit
	}
	db.ctr.scans.Add(1)

	start, end := scanBounds(opts.Start, opts.End, opts.Prefix)
	if start != nil && end != nil && bytes.Compare(start, end) >= 0 {
		return []KV{}, nil, nil
	}

	db.mu.RLock()
	if db.closed {
		db.mu.RUnlock()
		return nil, nil, ErrClosed
	}
	v := db.current
	v.ref()
	imm := db.imm
	memEntries, truncated, k := db.mem.collect(start, end, limit+1)
	db.mu.RUnlock()
	defer v.unref()

	if truncated {
		end = k
	}

	children := make([]internalIterator, 0, 1+len(imm)+len(v.tables))
	children = append(children, newSliceIterator(memEntries))
	for i := len(imm) - 1; i >= 0; i-- {
		children = append(children, imm[i].newIterator(start))
	}
	for _, t := range v.tables {
		if scanOverlaps(t, start, end) {
			children = append(children, t.newIterator(start))
		}
	}
	it := newMergeIterator(children)
	defer it.Close()

	items = make([]KV, 0, min(limit, 256))
	for ; it.Valid(); it.Next() {
		key := it.Key()
		if end != nil && bytes.Compare(key, end) >= 0 {
			break
		}
		if len(items) == limit {
			next = copyBytes(key)
			break
		}
		if it.Kind() == kindDelete {
			continue
		}
		if len(opts.Prefix) > 0 && !bytes.HasPrefix(key, opts.Prefix) {
			continue
		}
		kv := KV{Key: copyBytes(key)}
		if !opts.KeysOnly {
			kv.Value = copyBytes(it.Value())
		}
		items = append(items, kv)
	}
	if err := it.Err(); err != nil {
		return nil, nil, err
	}
	if next == nil && truncated {
		next = copyBytes(k)
	}
	return items, next, nil
}

// scanBounds returns the effective half-open range [lo, hi) for a scan. nil means unbounded.
// The range is the intersection of [start, end) with the prefix's key range.
func scanBounds(start, end, prefix []byte) (lo, hi []byte) {
	if len(start) > 0 {
		lo = start
	}
	if len(end) > 0 {
		hi = end
	}
	if len(prefix) > 0 {
		if lo == nil || bytes.Compare(prefix, lo) > 0 {
			lo = prefix
		}
		if ps := prefixSuccessor(prefix); ps != nil && (hi == nil || bytes.Compare(ps, hi) < 0) {
			hi = ps
		}
	}
	return lo, hi
}

// prefixSuccessor returns the smallest key greater than every key with prefix p, or nil when
// no such key exists (p is empty or all 0xFF bytes).
func prefixSuccessor(p []byte) []byte {
	c := copyBytes(p)
	for i := len(c) - 1; i >= 0; i-- {
		if c[i] != 0xFF {
			c[i]++
			return c[:i+1]
		}
	}
	return nil
}

// scanOverlaps reports whether table t may contain keys in [start, end) (nil = unbounded).
func scanOverlaps(t *table, start, end []byte) bool {
	return (end == nil || bytes.Compare(t.smallest, end) < 0) &&
		(start == nil || bytes.Compare(t.largest, start) >= 0)
}
