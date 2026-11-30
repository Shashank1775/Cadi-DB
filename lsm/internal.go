// Shared internal types, constants and helpers used across the engine.

package lsm

import (
	"encoding/binary"
	"errors"
	"fmt"
	"hash/crc32"
	"os"
	"path/filepath"
	"runtime"
	"sort"
	"strconv"
	"strings"
	"sync/atomic"
)

// Entry kinds (see docs/FORMAT.md).
const (
	kindDelete byte = 0
	kindPut    byte = 1
)

// File names and format constants.
const (
	manifestFileName    = "MANIFEST"
	manifestTmpFileName = "MANIFEST.tmp"
	lockFileName        = "LOCK"
	walExt              = ".log"
	sstExt              = ".sst"

	footerSize        = 48                 // six u64 LE (see docs/FORMAT.md)
	tableMagic uint64 = 0x544E4F4349444143 // "CADICONT" little-endian

	maxGroupBytes        = 4 << 20 // writer group cap: encoded payload bytes
	maxGroupRequests     = 1024    // writer group cap: requests
	compactionCheckEvery = 1000    // compaction checks db.closedFlag every N entries
	skiplistMaxHeight    = 12      // memtable skiplist
)

// errCompactionAborted is returned by compactTables when Close interrupted it.
var errCompactionAborted = errors.New("lsm: compaction aborted")

var crcTable = crc32.MakeTable(crc32.Castagnoli)

// crc32c returns CRC-32C (Castagnoli) of b.
func crc32c(b []byte) uint32 { return crc32.Checksum(b, crcTable) }

// uvarintLen returns the encoded length of x as a uvarint.
func uvarintLen(x uint64) int {
	n := 1
	for x >= 0x80 {
		x >>= 7
		n++
	}
	return n
}

// entryLen returns the encoded size of one entry (see docs/FORMAT.md).
func entryLen(key, value []byte) int {
	return 1 + uvarintLen(uint64(len(key))) + uvarintLen(uint64(len(value))) + len(key) + len(value)
}

// appendEntry appends kind|uvarint(len(key))|uvarint(len(value))|key|value to dst.
// For kindDelete the value is ignored (encoded with length 0).
func appendEntry(dst []byte, kind byte, key, value []byte) []byte {
	if kind == kindDelete {
		value = nil
	}
	dst = append(dst, kind)
	dst = binary.AppendUvarint(dst, uint64(len(key)))
	dst = binary.AppendUvarint(dst, uint64(len(value)))
	dst = append(dst, key...)
	dst = append(dst, value...)
	return dst
}

// decodeEntry decodes the entry at the start of b. key and value alias b (capacity-limited,
// so appending to them never clobbers b). For a put with an empty value, value is a non-nil
// empty slice. ok=false if b is malformed: empty, unknown kind, bad uvarint, a delete with
// non-zero value length, or lengths exceeding the remaining bytes. n = bytes consumed.
func decodeEntry(b []byte) (kind byte, key, value []byte, n int, ok bool) {
	if len(b) < 1 {
		return 0, nil, nil, 0, false
	}
	kind = b[0]
	if kind != kindDelete && kind != kindPut {
		return 0, nil, nil, 0, false
	}
	pos := 1
	klen, m := binary.Uvarint(b[pos:])
	if m <= 0 {
		return 0, nil, nil, 0, false
	}
	pos += m
	vlen, m := binary.Uvarint(b[pos:])
	if m <= 0 {
		return 0, nil, nil, 0, false
	}
	pos += m
	if kind == kindDelete && vlen != 0 {
		return 0, nil, nil, 0, false
	}
	rem := uint64(len(b) - pos)
	if klen > rem || vlen > rem-klen {
		return 0, nil, nil, 0, false
	}
	ke := pos + int(klen)
	key = b[pos:ke:ke]
	ve := ke + int(vlen)
	value = b[ke:ve:ve]
	return kind, key, value, ve, true
}

// validateBatchPayload reports whether p is a non-empty sequence of well-formed entries
// that decodes completely (used by WAL replay and memtable.apply).
func validateBatchPayload(p []byte) bool {
	if len(p) == 0 {
		return false
	}
	for len(p) > 0 {
		_, _, _, n, ok := decodeEntry(p)
		if !ok {
			return false
		}
		p = p[n:]
	}
	return true
}

// makeFileName returns dir/NNNNNN<ext> (%06d; more digits when larger).
func makeFileName(dir string, num uint64, ext string) string {
	return filepath.Join(dir, fmt.Sprintf("%06d%s", num, ext))
}

// walFileName returns the path of WAL file num.
func walFileName(dir string, num uint64) string { return makeFileName(dir, num, walExt) }

// sstFileName returns the path of SSTable file num.
func sstFileName(dir string, num uint64) string { return makeFileName(dir, num, sstExt) }

// parseFileName parses a bare file name (no directory) like "000042.sst".
// ok=false unless ext is ".log" or ".sst" and the stem parses with strconv.ParseUint.
func parseFileName(name string) (num uint64, ext string, ok bool) {
	ext = filepath.Ext(name)
	if ext != walExt && ext != sstExt {
		return 0, "", false
	}
	stem := strings.TrimSuffix(name, ext)
	n, err := strconv.ParseUint(stem, 10, 64)
	if err != nil {
		return 0, "", false
	}
	return n, ext, true
}

// syncDir fsyncs a directory. No-op (nil) on Windows.
func syncDir(dir string) error {
	if runtime.GOOS == "windows" {
		return nil
	}
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	err = d.Sync()
	if cerr := d.Close(); err == nil {
		err = cerr
	}
	return err
}

// copyBytes returns a fresh copy of b; never nil (an empty input yields []byte{}).
func copyBytes(b []byte) []byte {
	c := make([]byte, len(b))
	copy(c, b)
	return c
}

// internalIterator iterates entries (INCLUDING tombstones) in strictly ascending key order.
// Constructors position it at the first entry with key >= start (start nil/empty = first entry).
//
// Key()/Value() return slices that stay valid and unchanged for as long as the underlying
// source (memtable / table) is alive, even after Next; callers must not modify them and must
// copy before handing them to users. Key/Value/Kind may only be called when Valid().
// Valid() returns false at the end OR after an error; then Err() returns the error (nil at a
// clean end). Close releases resources and returns the first error seen (or nil); it is safe
// to call Close more than once.
type internalIterator interface {
	Valid() bool
	Key() []byte
	Value() []byte
	Kind() byte
	Next()
	Err() error
	Close() error
}

// memEntry is one memtable entry copied out by memtable.collect.
type memEntry struct {
	key   []byte
	value []byte // empty (len 0) for tombstones
	kind  byte
}

// manifestTable / manifestFile are the MANIFEST JSON (see docs/FORMAT.md).
type manifestTable struct {
	Num  uint64 `json:"num"`
	Seq  uint64 `json:"seq"`
	Tier int    `json:"tier"`
}

type manifestFile struct {
	Version     int             `json:"version"` // always 1
	NextFileNum uint64          `json:"next_file_num"`
	Tables      []manifestTable `json:"tables"` // seq descending; never nil when written ([] for none)
}

// blockHandle is one SSTable index entry (see docs/FORMAT.md).
type blockHandle struct {
	lastKey []byte // last key in the block
	offset  uint64 // offset of block bytes (excluding trailing CRC)
	length  uint64 // length of block bytes (excluding trailing CRC)
}

// table is an open SSTable. openTable fills every field except seq/tier (set by the creator
// before the table is handed to newVersion) and returns it with refs == 1 (the creator's ref).
// All fields are immutable after publication except refs/obsolete.
type table struct {
	num        uint64
	seq        uint64
	tier       int
	path       string
	f          *os.File
	size       int64  // file size in bytes
	smallest   []byte // first key
	largest    []byte // last key (= last block's lastKey)
	entryCount int64  // footer entryCount (incl. tombstones)
	index      []blockHandle
	bloom      []byte // whole bloom block (bitArray|k) without CRC; nil if the table has no filter

	refs     atomic.Int32
	obsolete atomic.Bool // file is deleted when refs reaches 0
}

func (t *table) ref() { t.refs.Add(1) }

// unref drops one reference; at zero it closes the file and, if obsolete, deletes it.
func (t *table) unref() {
	n := t.refs.Add(-1)
	if n > 0 {
		return
	}
	if n < 0 {
		panic("lsm: table refcount below zero")
	}
	if t.f != nil {
		_ = t.f.Close()
	}
	if t.obsolete.Load() {
		_ = os.Remove(t.path)
	}
}

// version is an immutable set of live tables sorted by seq DESCENDING (newest first).
// It holds one ref on each table. Readers ref the version while using its tables.
type version struct {
	tables []*table
	refs   atomic.Int32
}

// newVersion copies tables, sorts the copy by seq descending, refs each table once and
// returns a version with refs == 1 (owned by the caller, normally installed as db.current).
func newVersion(tables []*table) *version {
	ts := make([]*table, len(tables))
	copy(ts, tables)
	sort.SliceStable(ts, func(i, j int) bool { return ts[i].seq > ts[j].seq })
	for _, t := range ts {
		t.ref()
	}
	v := &version{tables: ts}
	v.refs.Store(1)
	return v
}

func (v *version) ref() { v.refs.Add(1) }

// unref drops one reference; at zero it unrefs every table.
func (v *version) unref() {
	n := v.refs.Add(-1)
	if n > 0 {
		return
	}
	if n < 0 {
		panic("lsm: version refcount below zero")
	}
	for _, t := range v.tables {
		t.unref()
	}
}

// tierCounts returns counts per tier: index = tier, len = highest tier + 1, and a non-nil
// empty slice when there are no tables.
func (v *version) tierCounts() []int {
	counts := []int{}
	for _, t := range v.tables {
		for len(counts) <= t.tier {
			counts = append(counts, 0)
		}
		counts[t.tier]++
	}
	return counts
}

// counters are the cumulative Stats counters (see Stats for exact semantics).
type counters struct {
	gets, puts, deletes, batches, scans          atomic.Uint64
	writeGroups, walSyncs, walBytes, writeStalls atomic.Uint64
	flushes, compactions, compactionBytesWritten atomic.Uint64
	tableProbes, bloomChecks, bloomNegatives     atomic.Uint64
	bloomFalsePositives, tableBlockReads         atomic.Uint64
}

// writeRequest is sent over db.writeCh (unbuffered) to the writer goroutine.
type writeRequest struct {
	batch  *Batch     // validated, non-empty batch; nil for a rotate-only request
	rotate bool       // Flush: rotate the active memtable if it is non-empty (batch is nil)
	done   chan error // cap 1; the writer sends exactly one result
}

// allocFileNum returns a fresh, never-before-used file number (shared by WALs and SSTs).
func (db *DB) allocFileNum() uint64 { return db.nextFileNum.Add(1) - 1 }

// currentVersion returns db.current with an extra ref (caller must unref). Does not check closed.
func (db *DB) currentVersion() *version {
	db.mu.RLock()
	v := db.current
	v.ref()
	db.mu.RUnlock()
	return v
}

// installVersion applies a table-set edit. The caller MUST hold db.manifestMu.
//
// New table list = current tables - remove (by pointer) + add. It writes the MANIFEST
// (next_file_num = db.nextFileNum.Load(), tables seq-desc), then marks every removed table
// obsolete, swaps db.current under db.mu (and Broadcasts db.cond), then unrefs the old version.
// The add tables must already have seq/tier set; installVersion takes its own refs on them via
// newVersion, so the caller still owns (and must drop) its creator refs.
//
// Returns ErrClosed (and changes nothing) if db.closedFlag is set. If the MANIFEST write fails it
// returns the error and changes nothing; the caller must then mark its add tables obsolete and
// unref them so their files are removed.
func (db *DB) installVersion(add, remove []*table) error {
	if db.closedFlag.Load() {
		return ErrClosed
	}
	db.mu.RLock()
	old := db.current
	db.mu.RUnlock()

	removed := make(map[*table]bool, len(remove))
	for _, t := range remove {
		removed[t] = true
	}
	var list []*table
	if old != nil {
		for _, t := range old.tables {
			if !removed[t] {
				list = append(list, t)
			}
		}
	}
	list = append(list, add...)
	sort.SliceStable(list, func(i, j int) bool { return list[i].seq > list[j].seq })

	mf := &manifestFile{Version: 1, NextFileNum: db.nextFileNum.Load(), Tables: []manifestTable{}}
	for _, t := range list {
		mf.Tables = append(mf.Tables, manifestTable{Num: t.num, Seq: t.seq, Tier: t.tier})
	}
	if err := writeManifest(db.dir, mf); err != nil {
		return err
	}
	for _, t := range remove {
		t.obsolete.Store(true)
	}
	nv := newVersion(list)
	db.mu.Lock()
	db.current = nv
	db.cond.Broadcast()
	db.mu.Unlock()
	if old != nil {
		old.unref()
	}
	return nil
}

// setBgErr records a sticky background error (first one wins), Broadcasts db.cond and logs it.
func (db *DB) setBgErr(err error) {
	if err == nil {
		return
	}
	db.mu.Lock()
	if db.bgErr == nil {
		db.bgErr = err
	}
	db.cond.Broadcast()
	db.mu.Unlock()
	db.logf("lsm: background error: %v", err)
}

// logf logs to opts.Logger (never nil after withDefaults; guarded anyway).
func (db *DB) logf(format string, args ...any) {
	if db.opts.Logger != nil {
		db.opts.Logger.Printf(format, args...)
	}
}

// nudge does a non-blocking send on a cap-1 channel.
func nudge(ch chan struct{}) {
	select {
	case ch <- struct{}{}:
	default:
	}
}
