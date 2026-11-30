package lsm

import (
	"fmt"
	"time"
)

// Put stores key=value. Returns after the write is durable per SyncMode and visible to readers.
// Errors: ErrEmptyKey, ErrKeyTooLarge, ErrValueTooLarge, ErrClosed, sticky background error.
func (db *DB) Put(key, value []byte) error {
	if db.closedFlag.Load() {
		return ErrClosed
	}
	if err := validateKV(key, value); err != nil {
		return err
	}
	b := NewBatch()
	b.Put(key, value)
	return db.submit(b)
}

// Delete writes a tombstone for key (no error if the key does not exist).
func (db *DB) Delete(key []byte) error {
	if db.closedFlag.Load() {
		return ErrClosed
	}
	if err := validateKV(key, nil); err != nil {
		return err
	}
	b := NewBatch()
	b.Delete(key)
	return db.submit(b)
}

// Write applies b atomically (all ops or none; readers never observe a partial batch).
// A nil or empty batch is a no-op returning nil (or ErrClosed if closed).
// Every op is validated before anything is written; the first invalid op's error is
// returned and nothing is applied. Encoded size > MaxBatchBytes => ErrBatchTooLarge.
func (db *DB) Write(b *Batch) error {
	if b == nil || b.Len() == 0 {
		if db.closedFlag.Load() {
			return ErrClosed
		}
		return nil
	}
	if db.closedFlag.Load() {
		return ErrClosed
	}
	if err := b.validate(); err != nil {
		return err
	}
	return db.submit(b)
}

// submit hands a validated batch to the writer goroutine and waits for the group commit result.
func (db *DB) submit(b *Batch) error {
	req := &writeRequest{batch: b, done: make(chan error, 1)}
	select {
	case db.writeCh <- req:
	case <-db.quit:
		return ErrClosed
	}
	return <-req.done
}

// Flush rotates the active memtable (if non-empty) and blocks until it and every memtable
// that was already immutable have been written to SSTables and committed to the MANIFEST.
func (db *DB) Flush() error {
	if db.closedFlag.Load() {
		return ErrClosed
	}
	req := &writeRequest{rotate: true, done: make(chan error, 1)}
	select {
	case db.writeCh <- req:
	case <-db.quit:
		return ErrClosed
	}
	if err := <-req.done; err != nil {
		return err
	}
	nudge(db.flushCh)

	db.mu.Lock()
	defer db.mu.Unlock()
	target := db.immPushed
	for db.immFlushed < target && !db.closed && db.bgErr == nil {
		db.cond.Wait()
	}
	switch {
	case db.immFlushed >= target:
		return nil
	case db.bgErr != nil:
		return db.bgErr
	default:
		return ErrClosed
	}
}

// writerLoop is the single goroutine that owns the WAL and mutates the active memtable.
// It drains pending requests into group commits. Every request it receives gets exactly one
// result on its done channel.
func (db *DB) writerLoop() {
	defer db.wg.Done()
	var pending *writeRequest
	for {
		var req *writeRequest
		if pending != nil {
			req = pending
			pending = nil
		} else {
			select {
			case req = <-db.writeCh:
			case <-db.quit:
				return
			}
		}

		if req.rotate {
			req.done <- db.makeRoomForWrite(true)
			continue
		}

		group := []*writeRequest{req}
		size := req.batch.Size()
	drain:
		for len(group) < maxGroupRequests && size < maxGroupBytes {
			select {
			case r := <-db.writeCh:
				if r.rotate {
					pending = r
					break drain
				}
				group = append(group, r)
				size += r.batch.Size()
			default:
				break drain
			}
		}
		db.commitGroup(group)
	}
}

// commitGroup writes one group of batches: room, one WAL record per batch, one flush and
// optional fsync, then the memtable apply and the acknowledgements.
func (db *DB) commitGroup(group []*writeRequest) {
	if err := db.makeRoomForWrite(false); err != nil {
		for _, r := range group {
			r.done <- err
		}
		return
	}

	db.walMu.Lock()
	var err error
	for _, r := range group {
		var n int
		n, err = db.wal.addRecord(r.batch.data)
		if err != nil {
			break
		}
		db.ctr.walBytes.Add(uint64(n))
	}
	if err == nil {
		err = db.wal.flush()
	}
	if err == nil {
		if db.opts.SyncMode == SyncAlways {
			err = db.wal.sync()
			db.ctr.walSyncs.Add(1)
		} else {
			db.walDirty = true
		}
	}
	db.walMu.Unlock()

	if err != nil {
		err = fmt.Errorf("lsm: wal: %w", err)
		db.setBgErr(err)
		for _, r := range group {
			r.done <- err
		}
		return
	}

	// Only the writer goroutine changes db.mem, so it may be read here without db.mu.
	for i, r := range group {
		if aerr := db.mem.apply(r.batch.data); aerr != nil {
			aerr = fmt.Errorf("lsm: apply: %w", aerr)
			db.setBgErr(aerr)
			for _, rr := range group[i:] {
				rr.done <- aerr
			}
			db.finishGroup(group[:i])
			return
		}
	}
	db.finishGroup(group)
}

// finishGroup counts and acknowledges requests whose batches were applied successfully.
func (db *DB) finishGroup(group []*writeRequest) {
	if len(group) == 0 {
		return
	}
	db.ctr.writeGroups.Add(1)
	for _, r := range group {
		db.ctr.batches.Add(1)
		db.ctr.puts.Add(uint64(r.batch.puts))
		db.ctr.deletes.Add(uint64(r.batch.deletes))
		r.done <- nil
	}
}

// makeRoomForWrite stalls while L0 is full or the immutable queue is full and a rotation is
// needed, then rotates the memtable if it is due (or forced and non-empty).
//
// Rotation I/O (WAL create, directory fsync, old-WAL fsync) runs WITHOUT db.mu so readers are
// never blocked behind an fsync; this is safe because only the writer goroutine (the caller)
// changes db.wal and db.mem.
func (db *DB) makeRoomForWrite(force bool) error {
	db.mu.Lock()
	stalled := false
	for {
		if db.closed {
			db.mu.Unlock()
			return ErrClosed
		}
		if db.bgErr != nil {
			err := db.bgErr
			db.mu.Unlock()
			return err
		}
		l0 := 0
		for _, t := range db.current.tables {
			if t.tier == 0 {
				l0++
			}
		}
		l0Stop := !db.opts.DisableAutoCompaction && l0 >= db.opts.L0StopWrites
		needRotate := db.mem.approxSize() >= db.opts.MemtableSize || (force && db.mem.count() > 0)
		immFull := needRotate && len(db.imm) >= db.opts.MaxImmutableMemtables
		if l0Stop || immFull {
			if !stalled {
				stalled = true
				db.ctr.writeStalls.Add(1)
			}
			nudge(db.flushCh)
			nudge(db.compactCh)
			db.cond.Wait()
			continue
		}
		db.mu.Unlock()
		if needRotate {
			return db.rotate()
		}
		return nil
	}
}

// rotate moves the active memtable to the immutable queue and starts a new WAL. Only the
// writer goroutine may call it, and it must NOT hold db.mu (the file I/O happens unlocked;
// db.mu is taken only to publish the new memtable and immutable list).
func (db *DB) rotate() error {
	num := db.allocFileNum()
	nw, err := createWAL(db.dir, num)
	if err != nil {
		err = fmt.Errorf("lsm: create wal: %w", err)
		db.setBgErr(err)
		return err
	}

	db.walMu.Lock()
	old := db.wal
	var werr error
	if db.opts.SyncMode != SyncNever {
		werr = old.flush()
		if werr == nil {
			werr = old.sync()
			db.ctr.walSyncs.Add(1)
		}
	}
	if cerr := old.close(); werr == nil {
		werr = cerr
	}
	db.wal = nw
	db.walDirty = false
	db.walMu.Unlock()

	if werr != nil {
		werr = fmt.Errorf("lsm: rotate wal: %w", werr)
		db.setBgErr(werr)
		return werr
	}

	nm := newMemtable()
	nm.walNum = num

	db.mu.Lock()
	newImm := make([]*memtable, len(db.imm)+1)
	copy(newImm, db.imm)
	newImm[len(db.imm)] = db.mem
	db.imm = newImm
	db.immPushed++
	db.mem = nm
	db.cond.Broadcast()
	db.mu.Unlock()

	nudge(db.flushCh)
	return nil
}

// syncerLoop fsyncs the WAL every SyncInterval when unsynced bytes exist (SyncInterval mode).
func (db *DB) syncerLoop() {
	defer db.wg.Done()
	tk := time.NewTicker(db.opts.SyncInterval)
	defer tk.Stop()
	for {
		select {
		case <-db.quit:
			return
		case <-tk.C:
			var err error
			db.walMu.Lock()
			if db.walDirty && db.wal != nil {
				err = db.wal.sync()
				db.ctr.walSyncs.Add(1)
				db.walDirty = false
			}
			db.walMu.Unlock()
			if err != nil {
				db.setBgErr(fmt.Errorf("lsm: wal sync: %w", err))
			}
		}
	}
}
