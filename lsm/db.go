package lsm

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"sync"
)

// Open opens (creating if needed, MkdirAll 0o755) the database in dir and runs recovery (2.6).
// Returns ErrLocked (wrapped) if another process holds the directory lock,
// ErrCorrupt (wrapped) for an unreadable MANIFEST or referenced SSTable.
func Open(dir string, opts Options) (*DB, error) {
	opts = opts.withDefaults()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	lf, err := lockDir(dir)
	if err != nil {
		return nil, err
	}
	db := &DB{
		dir:       dir,
		opts:      opts,
		lockFile:  lf,
		writeCh:   make(chan *writeRequest),
		quit:      make(chan struct{}),
		flushCh:   make(chan struct{}, 1),
		compactCh: make(chan struct{}, 1),
	}
	db.cond = sync.NewCond(&db.mu)
	db.bloomEnabled.Store(true)

	if err := db.recover(); err != nil {
		if db.wal != nil {
			_ = db.wal.close()
		}
		if db.current != nil {
			db.current.unref()
		}
		_ = unlockDir(lf)
		return nil, err
	}

	n := 3 // writer, flusher, compactor
	if opts.SyncMode == SyncInterval {
		n++
	}
	db.wg.Add(n)
	go db.writerLoop()
	go db.flusherLoop()
	go db.compactorLoop()
	if opts.SyncMode == SyncInterval {
		go db.syncerLoop()
	}
	nudge(db.compactCh)
	return db, nil
}

// recover implements the recovery procedure described in docs/FORMAT.md. It runs before any goroutine starts.
func (db *DB) recover() error {
	if err := os.Remove(filepath.Join(db.dir, manifestTmpFileName)); err != nil && !os.IsNotExist(err) {
		return err
	}

	mf, err := readManifest(db.dir)
	if err != nil {
		return err
	}

	var tables []*table
	inManifest := make(map[uint64]bool)
	var manifestNext uint64
	if mf != nil {
		manifestNext = mf.NextFileNum
		for _, mt := range mf.Tables {
			t, err := openTable(sstFileName(db.dir, mt.Num), mt.Num)
			if err != nil {
				for _, o := range tables {
					o.unref()
				}
				if !errors.Is(err, ErrCorrupt) {
					err = fmt.Errorf("%w: table %d: %v", ErrCorrupt, mt.Num, err)
				}
				return err
			}
			t.seq = mt.Seq
			t.tier = mt.Tier
			tables = append(tables, t)
			inManifest[mt.Num] = true
		}
	}
	db.current = newVersion(tables)
	for _, t := range tables {
		t.unref() // drop the creator refs; the version holds its own
	}

	entries, err := os.ReadDir(db.dir)
	if err != nil {
		return err
	}
	var highest uint64
	for num := range inManifest {
		highest = max(highest, num)
	}
	var logNums []uint64
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		num, ext, ok := parseFileName(e.Name())
		if !ok {
			continue
		}
		highest = max(highest, num)
		switch ext {
		case sstExt:
			if !inManifest[num] {
				db.logf("lsm: removing orphan table %s", e.Name())
				if err := os.Remove(filepath.Join(db.dir, e.Name())); err != nil && !os.IsNotExist(err) {
					return err
				}
			}
		case walExt:
			logNums = append(logNums, num)
		}
	}

	db.nextFileNum.Store(max(manifestNext, highest+1, 1))

	slices.Sort(logNums)
	mem := newMemtable()
	for _, num := range logNums {
		path := walFileName(db.dir, num)
		n, err := replayWAL(path, mem.apply)
		if err != nil {
			return err
		}
		db.logf("lsm: replayed %d records from %s", n, filepath.Base(path))
	}

	if mem.count() > 0 {
		t, err := db.writeMemtableToTable(mem)
		if err != nil {
			return err
		}
		db.manifestMu.Lock()
		err = db.installVersion([]*table{t}, nil)
		db.manifestMu.Unlock()
		if err != nil {
			t.obsolete.Store(true)
			t.unref()
			return err
		}
		db.ctr.flushes.Add(1)
		t.unref()
	}

	for _, num := range logNums {
		if err := os.Remove(walFileName(db.dir, num)); err != nil && !os.IsNotExist(err) {
			return err
		}
	}

	num := db.allocFileNum()
	w, err := createWAL(db.dir, num)
	if err != nil {
		return err
	}
	db.wal = w
	db.mem = newMemtable()
	db.mem.walNum = num

	db.manifestMu.Lock()
	err = db.installVersion(nil, nil)
	db.manifestMu.Unlock()
	return err
}

// Close stops background work (aborting an in-progress compaction), wakes and fails
// stalled writers with ErrClosed, fsyncs and closes the active WAL (in ALL sync modes),
// closes tables and releases the directory lock. It does NOT flush the memtable
// (the WAL is replayed on next Open). After Close every method returns ErrClosed
// (except Stats/BloomEnabled/SetBloomEnabled). A second Close returns ErrClosed.
func (db *DB) Close() error {
	db.mu.Lock()
	if db.closed {
		db.mu.Unlock()
		return ErrClosed
	}
	db.closed = true
	db.closedFlag.Store(true)
	db.cond.Broadcast()
	db.mu.Unlock()

	close(db.quit)
	db.wg.Wait()

	db.compactMu.Lock()
	db.manifestMu.Lock()
	defer db.compactMu.Unlock()
	defer db.manifestMu.Unlock()

	var errs []error
	db.walMu.Lock()
	if db.wal != nil {
		if err := db.wal.flush(); err != nil {
			errs = append(errs, err)
		}
		if err := db.wal.sync(); err != nil {
			errs = append(errs, err)
		}
		db.ctr.walSyncs.Add(1)
		if err := db.wal.close(); err != nil {
			errs = append(errs, err)
		}
		db.wal = nil
	}
	db.walMu.Unlock()

	db.mu.RLock()
	v := db.current
	db.mu.RUnlock()
	if v != nil {
		v.unref()
	}

	if err := unlockDir(db.lockFile); err != nil {
		errs = append(errs, err)
	}
	return errors.Join(errs...)
}

// Stats returns a snapshot. Never fails; works after Close (returns last known values).
func (db *DB) Stats() Stats {
	db.mu.RLock()
	defer db.mu.RUnlock()

	mem := db.mem
	v := db.current
	s := Stats{
		MemtableBytes:      mem.approxSize(),
		MemtableEntries:    mem.count(),
		ImmutableMemtables: len(db.imm),
		Tables:             len(v.tables),
		TablesPerTier:      v.tierCounts(),
		NextFileNum:        db.nextFileNum.Load(),
		BloomEnabled:       db.bloomEnabled.Load(),
		SyncMode:           db.opts.SyncMode.String(),
		AutoCompaction:     !db.opts.DisableAutoCompaction,

		Gets:    db.ctr.gets.Load(),
		Puts:    db.ctr.puts.Load(),
		Deletes: db.ctr.deletes.Load(),
		Batches: db.ctr.batches.Load(),
		Scans:   db.ctr.scans.Load(),

		WriteGroups: db.ctr.writeGroups.Load(),
		WALSyncs:    db.ctr.walSyncs.Load(),
		WALBytes:    db.ctr.walBytes.Load(),
		WriteStalls: db.ctr.writeStalls.Load(),

		Flushes:                db.ctr.flushes.Load(),
		Compactions:            db.ctr.compactions.Load(),
		CompactionBytesWritten: db.ctr.compactionBytesWritten.Load(),

		TableProbes:         db.ctr.tableProbes.Load(),
		BloomChecks:         db.ctr.bloomChecks.Load(),
		BloomNegatives:      db.ctr.bloomNegatives.Load(),
		BloomFalsePositives: db.ctr.bloomFalsePositives.Load(),
		TableBlockReads:     db.ctr.tableBlockReads.Load(),
	}
	for _, t := range v.tables {
		s.TableBytes += t.size
		s.TableEntries += t.entryCount
	}
	return s
}
