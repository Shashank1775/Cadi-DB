// Package lsm implements CadiCont's embeddable LSM-tree key-value engine.
package lsm

import (
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// Size limits.
const (
	MaxKeySize   = 16 << 10 // 16 KiB; keys longer than this are rejected
	MaxValueSize = 64 << 20 // 64 MiB; values longer than this are rejected
)

// Scan limits.
const (
	DefaultScanLimit = 100   // used when ScanOptions.Limit <= 0
	MaxScanLimit     = 10000 // ScanOptions.Limit is clamped to this
)

// MaxBatchBytes is the maximum encoded size of one batch (sum over entries of
// 1 + uvarintLen(len(key)) + uvarintLen(len(value)) + len(key) + len(value)).
const MaxBatchBytes = 1 << 30 // 1 GiB

// Errors. Callers MUST compare with errors.Is (returned errors may be wrapped).
var (
	ErrNotFound      = errors.New("lsm: not found")
	ErrClosed        = errors.New("lsm: database closed")
	ErrEmptyKey      = errors.New("lsm: empty key")
	ErrKeyTooLarge   = errors.New("lsm: key too large")
	ErrValueTooLarge = errors.New("lsm: value too large")
	ErrBatchTooLarge = errors.New("lsm: batch too large")
	ErrCorrupt       = errors.New("lsm: corruption")
	ErrLocked        = errors.New("lsm: database directory locked by another process")
)

// SyncMode controls WAL durability.
type SyncMode int

const (
	SyncAlways   SyncMode = iota // fsync the WAL once per commit group before acknowledging (default, zero value)
	SyncInterval                 // background fsync every Options.SyncInterval; acks before fsync
	SyncNever                    // no fsync on the write path or at rotation; only Close fsyncs
)

// String returns "always", "interval" or "never" (or "SyncMode(N)" for unknown values).
func (m SyncMode) String() string {
	switch m {
	case SyncAlways:
		return "always"
	case SyncInterval:
		return "interval"
	case SyncNever:
		return "never"
	default:
		return fmt.Sprintf("SyncMode(%d)", int(m))
	}
}

// ParseSyncMode parses "always", "interval", "never" (case-insensitive, surrounding
// whitespace ignored). The empty string parses as SyncAlways. Anything else returns
// a non-nil error whose message contains the bad input.
func ParseSyncMode(s string) (SyncMode, error) {
	switch strings.ToLower(strings.TrimSpace(s)) {
	case "", "always":
		return SyncAlways, nil
	case "interval":
		return SyncInterval, nil
	case "never":
		return SyncNever, nil
	default:
		return SyncAlways, fmt.Errorf("lsm: invalid sync mode %q (want always, interval or never)", s)
	}
}

// Options configures Open. The zero value is valid and means "all defaults".
// Defaults are applied by Open for any field <= 0 unless stated otherwise.
type Options struct {
	// MemtableSize is the approximate active-memtable size (bytes) that triggers rotation.
	// Default 4 MiB (4 << 20).
	MemtableSize int64

	// SyncMode: zero value is SyncAlways.
	SyncMode SyncMode

	// SyncInterval is the background fsync period for SyncInterval mode. Default 100ms.
	SyncInterval time.Duration

	// BloomBitsPerKey: 0 => default 10. < 0 => no bloom filters are written for new tables.
	// Values above 32 are clamped to 32.
	BloomBitsPerKey int

	// BlockSize is the target uncompressed data block size in bytes. Default 4096.
	BlockSize int

	// TierFanout: a tier with >= TierFanout tables is compacted. Default 4. Values 1 are treated as 2.
	TierFanout int

	// MaxImmutableMemtables: writers stall while a rotation is needed and this many
	// immutable memtables are already waiting to be flushed. Default 2.
	MaxImmutableMemtables int

	// L0StopWrites: writers stall while the number of tier-0 tables is >= this value.
	// Only enforced when auto-compaction is enabled. Default 12.
	L0StopWrites int

	// DisableAutoCompaction turns off the background compactor (manual Compact still works).
	DisableAutoCompaction bool

	// Logger receives background-event logs (flush/compaction/recovery). nil => discard.
	Logger *log.Logger
}

// withDefaults returns a copy of o with every default applied. After this:
// MemtableSize > 0, SyncInterval > 0, BloomBitsPerKey in [1,32] or < 0 (= no filters),
// BlockSize > 0, TierFanout >= 2, MaxImmutableMemtables >= 1, L0StopWrites >= 1, Logger != nil.
func (o Options) withDefaults() Options {
	if o.MemtableSize <= 0 {
		o.MemtableSize = 4 << 20
	}
	if o.SyncInterval <= 0 {
		o.SyncInterval = 100 * time.Millisecond
	}
	if o.BloomBitsPerKey == 0 {
		o.BloomBitsPerKey = 10
	} else if o.BloomBitsPerKey > 32 {
		o.BloomBitsPerKey = 32
	}
	if o.BlockSize <= 0 {
		o.BlockSize = 4096
	}
	if o.TierFanout <= 0 {
		o.TierFanout = 4
	} else if o.TierFanout == 1 {
		o.TierFanout = 2
	}
	if o.MaxImmutableMemtables <= 0 {
		o.MaxImmutableMemtables = 2
	}
	if o.L0StopWrites <= 0 {
		o.L0StopWrites = 12
	}
	if o.Logger == nil {
		o.Logger = log.New(io.Discard, "", 0)
	}
	return o
}

// KV is one Scan result. Value is nil when ScanOptions.KeysOnly is set.
type KV struct {
	Key   []byte
	Value []byte
}

// ScanOptions selects a key range. All bounds are optional.
type ScanOptions struct {
	Start    []byte // inclusive lower bound; nil/empty = from the first key
	End      []byte // exclusive upper bound; nil/empty = no upper bound
	Prefix   []byte // only keys with this prefix; intersected with [Start, End)
	Limit    int    // max items; <= 0 => DefaultScanLimit; > MaxScanLimit => MaxScanLimit
	KeysOnly bool   // if true, KV.Value is nil
}

// Batch is an ordered list of puts/deletes applied atomically by DB.Write.
// The zero value is NOT usable; use NewBatch. A Batch is not safe for concurrent use.
// Put/Delete copy key and value. Within one batch, a later op on the same key wins.
type Batch struct {
	data    []byte // concatenated entries (see docs/FORMAT.md), exactly the WAL record payload
	ops     int    // number of entries in data
	puts    int    // number of put entries
	deletes int    // number of delete entries
}

// NewBatch returns an empty batch.
func NewBatch() *Batch { return &Batch{} }

// Put appends a put op. nil value == empty value (NOT a delete).
func (b *Batch) Put(key, value []byte) {
	b.data = appendEntry(b.data, kindPut, key, value)
	b.ops++
	b.puts++
}

// Delete appends a delete (tombstone) op.
func (b *Batch) Delete(key []byte) {
	b.data = appendEntry(b.data, kindDelete, key, nil)
	b.ops++
	b.deletes++
}

// Len returns the number of ops.
func (b *Batch) Len() int { return b.ops }

// Size returns the encoded payload size in bytes (WAL entry encoding, see docs/FORMAT.md).
func (b *Batch) Size() int { return len(b.data) }

// Reset removes all ops and keeps capacity.
func (b *Batch) Reset() {
	b.data = b.data[:0]
	b.ops, b.puts, b.deletes = 0, 0, 0
}

// validate checks every op in order (first invalid op's error wins), then the total size.
// Returns nil, ErrEmptyKey, ErrKeyTooLarge, ErrValueTooLarge, ErrBatchTooLarge or a wrapped
// ErrCorrupt (only if the internal encoding is broken, which cannot happen via Put/Delete).
func (b *Batch) validate() error {
	p := b.data
	for len(p) > 0 {
		_, key, value, n, ok := decodeEntry(p)
		if !ok {
			return fmt.Errorf("%w: malformed batch encoding", ErrCorrupt)
		}
		if err := validateKV(key, value); err != nil {
			return err
		}
		p = p[n:]
	}
	if len(b.data) > MaxBatchBytes {
		return ErrBatchTooLarge
	}
	return nil
}

// validateKV applies the key and value size limits to one key/value (value may be nil for deletes).
func validateKV(key, value []byte) error {
	if len(key) == 0 {
		return ErrEmptyKey
	}
	if len(key) > MaxKeySize {
		return ErrKeyTooLarge
	}
	if len(value) > MaxValueSize {
		return ErrValueTooLarge
	}
	return nil
}

// Stats is a point-in-time snapshot. Counters are cumulative since Open.
// JSON field names are part of the HTTP API (GET /v1/stats) and the Node client.
type Stats struct {
	// Gauges
	MemtableBytes      int64  `json:"memtable_bytes"`      // approx size of active memtable
	MemtableEntries    int64  `json:"memtable_entries"`    // entries (incl. tombstones) in active memtable
	ImmutableMemtables int    `json:"immutable_memtables"` // memtables waiting to be flushed
	Tables             int    `json:"tables"`              // live SSTables in the current version
	TablesPerTier      []int  `json:"tables_per_tier"`     // index = tier; len = highest tier + 1; [] (never null) when no tables
	TableBytes         int64  `json:"table_bytes"`         // sum of live SSTable file sizes
	TableEntries       int64  `json:"table_entries"`       // sum of footer entryCount (incl. tombstones)
	NextFileNum        uint64 `json:"next_file_num"`
	BloomEnabled       bool   `json:"bloom_enabled"`   // runtime toggle state (SetBloomEnabled)
	SyncMode           string `json:"sync_mode"`       // SyncMode.String()
	AutoCompaction     bool   `json:"auto_compaction"` // !DisableAutoCompaction

	// Operation counters
	Gets    uint64 `json:"gets"`    // Get calls (hits + misses)
	Puts    uint64 `json:"puts"`    // put entries committed (Put calls + puts inside batches)
	Deletes uint64 `json:"deletes"` // delete entries committed (Delete calls + deletes inside batches)
	Batches uint64 `json:"batches"` // committed write requests (each Put/Delete/Write call = 1; empty batches not counted)
	Scans   uint64 `json:"scans"`   // Scan calls

	// Write path counters
	WriteGroups uint64 `json:"write_groups"` // group commits performed by the writer goroutine
	WALSyncs    uint64 `json:"wal_syncs"`    // fsync calls on WAL files
	WALBytes    uint64 `json:"wal_bytes"`    // bytes appended to WAL files (incl. record headers)
	WriteStalls uint64 `json:"write_stalls"` // times a write group had to wait (immutable limit or L0StopWrites)

	// Background counters
	Flushes                uint64 `json:"flushes"`                  // memtables written to SSTables (incl. recovery flush)
	Compactions            uint64 `json:"compactions"`              // completed compactions (auto + manual)
	CompactionBytesWritten uint64 `json:"compaction_bytes_written"` // bytes of SSTables written by compaction

	// Read path counters (point lookups via Get ONLY; Scan and compaction do not touch these)
	TableProbes         uint64 `json:"table_probes"`          // (Get, table) pairs whose [smallest,largest] range contained the key
	BloomChecks         uint64 `json:"bloom_checks"`          // probes where a bloom filter was consulted (bloom enabled AND table has a filter)
	BloomNegatives      uint64 `json:"bloom_negatives"`       // bloom said "definitely absent" => block read skipped
	BloomFalsePositives uint64 `json:"bloom_false_positives"` // bloom said "maybe", block read, key absent from that table
	TableBlockReads     uint64 `json:"table_block_reads"`     // data blocks read from disk by Get
}

// DB is an open database. Create with Open.
//
// Lock order (always acquire in this order, never the reverse):
//
//	compactMu -> manifestMu -> mu -> walMu
type DB struct {
	dir      string
	opts     Options  // Options.withDefaults() applied
	lockFile *os.File // from lockDir; released by unlockDir in Close

	// mu guards the fields in this group. cond = sync.NewCond(&mu) (uses the write lock).
	// cond is Broadcast on: Close, setBgErr, every installVersion, every change of imm.
	mu         sync.RWMutex
	cond       *sync.Cond
	closed     bool
	bgErr      error       // sticky background / WAL error
	mem        *memtable   // active memtable; pointer changed only by the writer goroutine (under mu.Lock)
	imm        []*memtable // immutable memtables, OLDEST FIRST; copy-on-write (always assign a new slice)
	immPushed  uint64      // total memtables ever appended to imm
	immFlushed uint64      // total memtables ever removed from imm by the flusher
	current    *version    // swapped only by installVersion (under manifestMu + mu.Lock)

	closedFlag atomic.Bool // mirrors closed; set under mu together with closed; lock-free checks

	manifestMu  sync.Mutex    // serializes table-set edits (installVersion)
	compactMu   sync.Mutex    // serializes compactions (auto + manual)
	nextFileNum atomic.Uint64 // next unused file number (allocFileNum)

	walMu    sync.Mutex // guards wal and walDirty (writer goroutine, syncer, Close)
	wal      *walWriter
	walDirty bool // bytes appended since last fsync

	writeCh   chan *writeRequest // UNBUFFERED; Put/Delete/Write/Flush -> writer goroutine
	quit      chan struct{}      // closed by Close; all goroutines exit on it
	flushCh   chan struct{}      // cap 1; nudge(flushCh) wakes the flusher
	compactCh chan struct{}      // cap 1; nudge(compactCh) wakes the compactor
	wg        sync.WaitGroup     // writer, flusher, compactor, syncer

	bloomEnabled atomic.Bool
	ctr          counters
}

// SetBloomEnabled toggles use of bloom filters on the Get path at runtime (atomic).
// Filters are still written for new tables regardless (unless BloomBitsPerKey < 0).
// Default after Open: enabled.
func (db *DB) SetBloomEnabled(enabled bool) { db.bloomEnabled.Store(enabled) }

// BloomEnabled reports the current runtime toggle.
func (db *DB) BloomEnabled() bool { return db.bloomEnabled.Load() }
