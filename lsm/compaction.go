package lsm

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"sort"
)

// flusherLoop writes immutable memtables to SSTables until Close.
func (db *DB) flusherLoop() {
	defer db.wg.Done()
	for {
		select {
		case <-db.quit:
			return
		case <-db.flushCh:
			db.flushPending()
		}
	}
}

// flushPending flushes immutable memtables FIFO until none remain, an error occurs or the DB
// closes. Only the flusher removes entries from db.imm, so imm[0] stays the same memtable
// while it is being flushed. The table is installed before the memtable leaves imm, so readers
// always find the data.
func (db *DB) flushPending() {
	for {
		db.mu.Lock()
		if db.closed || db.bgErr != nil || len(db.imm) == 0 {
			db.mu.Unlock()
			return
		}
		m := db.imm[0]
		db.mu.Unlock()

		if m.count() > 0 {
			t, err := db.writeMemtableToTable(m)
			if err != nil {
				db.setBgErr(fmt.Errorf("lsm: flush: %w", err))
				return
			}
			db.manifestMu.Lock()
			err = db.installVersion([]*table{t}, nil)
			db.manifestMu.Unlock()
			if err != nil {
				t.obsolete.Store(true)
				t.unref()
				if !errors.Is(err, ErrClosed) {
					db.setBgErr(fmt.Errorf("lsm: flush: %w", err))
				}
				return
			}
			t.unref()
			db.ctr.flushes.Add(1)
			db.logf("lsm: flushed memtable (wal %d) to table %d: %d entries, %d bytes",
				m.walNum, t.num, m.count(), t.size)
		}

		db.mu.Lock()
		newImm := make([]*memtable, len(db.imm)-1)
		copy(newImm, db.imm[1:])
		db.imm = newImm
		db.immFlushed++
		db.cond.Broadcast()
		db.mu.Unlock()

		if err := os.Remove(walFileName(db.dir, m.walNum)); err != nil && !errors.Is(err, fs.ErrNotExist) {
			db.setBgErr(err)
			return
		}
		nudge(db.compactCh)

		select {
		case <-db.quit:
			return
		default:
		}
	}
}

// writeMemtableToTable writes every entry of mem (tombstones included) to a new SSTable with a
// fresh file number. The returned table has seq = file number, tier 0 and refs == 1 (owned by
// the caller). It does not take db.mu, so recovery can use it too.
func (db *DB) writeMemtableToTable(mem *memtable) (*table, error) {
	num := db.allocFileNum()
	path := sstFileName(db.dir, num)
	w, err := newTableWriter(path, db.opts.BlockSize, db.opts.BloomBitsPerKey)
	if err != nil {
		return nil, err
	}
	it := mem.newIterator(nil)
	for ; it.Valid(); it.Next() {
		if err := w.add(it.Kind(), it.Key(), it.Value()); err != nil {
			_ = it.Close()
			w.abort()
			return nil, err
		}
	}
	itErr := it.Err()
	_ = it.Close()
	if itErr != nil {
		w.abort()
		return nil, itErr
	}
	if w.entryCount() == 0 {
		w.abort()
		return nil, errors.New("lsm: flush: memtable has no entries")
	}
	if _, err := w.finish(); err != nil {
		return nil, err
	}
	t, err := openTable(path, num)
	if err != nil {
		_ = os.Remove(path)
		return nil, err
	}
	t.seq = num
	t.tier = 0
	return t, nil
}

// compactorLoop runs automatic size-tiered compactions until Close.
func (db *DB) compactorLoop() {
	defer db.wg.Done()
	for {
		select {
		case <-db.quit:
			return
		case <-db.compactCh:
		}
		if db.opts.DisableAutoCompaction {
			continue
		}
		db.compactMu.Lock()
		err := db.runAutoCompactions()
		db.compactMu.Unlock()
		if err != nil && !errors.Is(err, errCompactionAborted) && !errors.Is(err, ErrClosed) {
			db.setBgErr(fmt.Errorf("lsm: compaction: %w", err))
		}
	}
}

// runAutoCompactions repeatedly compacts the lowest qualifying tier until none qualifies.
// The caller holds compactMu.
func (db *DB) runAutoCompactions() error {
	for {
		if db.closedFlag.Load() {
			return errCompactionAborted
		}
		v := db.currentVersion()
		inputs, outTier, drop, ok := compactPick(v, db.opts.TierFanout)
		if !ok {
			v.unref()
			return nil
		}
		err := db.compactTables(inputs, outTier, drop)
		v.unref()
		if err != nil {
			return err
		}
	}
}

// compactPick chooses the inputs for one size-tiered compaction of v. It picks the lowest tier
// holding at least fanout tables and merges all of them into tier t+1. Inputs are in seq
// descending order. Tombstones may be dropped only when no table in v is older (seq below the
// smallest input seq). ok is false when no tier qualifies.
func compactPick(v *version, fanout int) (inputs []*table, outTier int, dropTombstones bool, ok bool) {
	counts := v.tierCounts()
	tier := -1
	for t, c := range counts {
		if c >= fanout {
			tier = t
			break
		}
	}
	if tier < 0 {
		return nil, 0, false, false
	}
	var minSeq uint64
	for _, t := range v.tables {
		if t.tier != tier {
			continue
		}
		if len(inputs) == 0 || t.seq < minSeq {
			minSeq = t.seq
		}
		inputs = append(inputs, t)
	}
	dropTombstones = true
	for _, t := range v.tables {
		if t.seq < minSeq {
			dropTombstones = false
			break
		}
	}
	return inputs, tier + 1, dropTombstones, true
}

// compactTables merges inputs into one table at outTier and installs the result. The caller
// holds compactMu and a ref on a version that contains every input for the whole call. The
// output seq is the largest input seq, so shadowing order is preserved.
func (db *DB) compactTables(inputs []*table, outTier int, dropTombstones bool) error {
	sorted := make([]*table, len(inputs))
	copy(sorted, inputs)
	sort.SliceStable(sorted, func(i, j int) bool { return sorted[i].seq > sorted[j].seq })

	children := make([]internalIterator, len(sorted))
	var maxSeq uint64
	for i, t := range sorted {
		children[i] = t.newIterator(nil)
		if t.seq > maxSeq {
			maxSeq = t.seq
		}
	}
	it := newMergeIterator(children)
	defer func() { _ = it.Close() }()

	num := db.allocFileNum()
	path := sstFileName(db.dir, num)
	w, err := newTableWriter(path, db.opts.BlockSize, db.opts.BloomBitsPerKey)
	if err != nil {
		return err
	}

	var scanned int64
	for ; it.Valid(); it.Next() {
		scanned++
		if scanned%compactionCheckEvery == 0 && db.closedFlag.Load() {
			w.abort()
			return errCompactionAborted
		}
		if dropTombstones && it.Kind() == kindDelete {
			continue
		}
		if err := w.add(it.Kind(), it.Key(), it.Value()); err != nil {
			w.abort()
			return err
		}
	}
	if err := it.Err(); err != nil {
		w.abort()
		return err
	}

	var add []*table
	var size int64
	if w.entryCount() == 0 {
		w.abort()
	} else {
		size, err = w.finish()
		if err != nil {
			return err
		}
		t, err := openTable(path, num)
		if err != nil {
			_ = os.Remove(path)
			return err
		}
		t.seq = maxSeq
		t.tier = outTier
		add = []*table{t}
	}

	db.manifestMu.Lock()
	err = db.installVersion(add, inputs)
	db.manifestMu.Unlock()
	if err != nil {
		for _, t := range add {
			t.obsolete.Store(true)
			t.unref()
		}
		if errors.Is(err, ErrClosed) {
			return errCompactionAborted
		}
		return err
	}
	for _, t := range add {
		t.unref()
	}
	db.ctr.compactions.Add(1)
	db.ctr.compactionBytesWritten.Add(uint64(size))
	db.logf("lsm: compacted %d tables into tier %d (%d input entries scanned, %d bytes)",
		len(inputs), outTier, scanned, size)
	return nil
}

// Compact calls Flush, then merges ALL live tables into a single table (dropping
// tombstones and shadowed versions), and blocks until the new version is installed.
// No-op with 0 tables. Serialized with auto-compaction (never concurrent with it).
func (db *DB) Compact() error {
	if db.closedFlag.Load() {
		return ErrClosed
	}
	if err := db.Flush(); err != nil {
		return err
	}
	db.compactMu.Lock()
	defer db.compactMu.Unlock()
	if db.closedFlag.Load() {
		return ErrClosed
	}
	v := db.currentVersion()
	defer v.unref()
	if len(v.tables) == 0 {
		return nil
	}
	outTier := 0
	for _, t := range v.tables {
		if t.tier > outTier {
			outTier = t.tier
		}
	}
	err := db.compactTables(v.tables, outTier, true)
	if errors.Is(err, errCompactionAborted) {
		return ErrClosed
	}
	return err
}
