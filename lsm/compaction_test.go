package lsm

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

// bTTable returns a synthetic table without a file. refs starts at 1 (the creator ref), so
// unref never reaches zero and never touches a nil file.
func bTTable(num, seq uint64, tier int) *table {
	t := &table{num: num, seq: seq, tier: tier}
	t.refs.Store(1)
	return t
}

// bTVersion builds a version from tables and returns it with the caller's ref.
func bTVersion(tables ...*table) *version {
	v := newVersion(tables)
	return v
}

func bTNums(ts []*table) []uint64 {
	out := make([]uint64, 0, len(ts))
	for _, t := range ts {
		out = append(out, t.num)
	}
	return out
}

func TestCompactionPickLowestTier(t *testing.T) {
	// Tier 0 has one table (not qualifying); tiers 1 and 2 both qualify with fanout 2.
	t1 := bTTable(1, 20, 0)
	t2 := bTTable(2, 15, 1)
	t3 := bTTable(3, 12, 1)
	t4 := bTTable(4, 2, 2)
	t5 := bTTable(5, 1, 2)
	v := bTVersion(t1, t2, t3, t4, t5)
	defer v.unref()

	inputs, outTier, drop, ok := compactPick(v, 2)
	if !ok {
		t.Fatal("expected a qualifying tier")
	}
	if got := bTNums(inputs); len(got) != 2 || got[0] != 2 || got[1] != 3 {
		t.Fatalf("inputs = %v, want [2 3] (seq descending)", got)
	}
	if outTier != 2 {
		t.Fatalf("outTier = %d, want 2", outTier)
	}
	if drop {
		t.Fatal("dropTombstones must be false: older tables exist")
	}
}

func TestCompactionPickInputOrderAndDrop(t *testing.T) {
	// Tier 0 holds three tables; no table is older than the smallest input.
	t1 := bTTable(7, 30, 0)
	t2 := bTTable(8, 29, 0)
	t3 := bTTable(9, 28, 0)
	v := bTVersion(t3, t1, t2)
	defer v.unref()

	inputs, outTier, drop, ok := compactPick(v, 3)
	if !ok {
		t.Fatal("expected tier 0 to qualify")
	}
	if got := bTNums(inputs); len(got) != 3 || got[0] != 7 || got[1] != 8 || got[2] != 9 {
		t.Fatalf("inputs = %v, want [7 8 9]", got)
	}
	if outTier != 1 {
		t.Fatalf("outTier = %d, want 1", outTier)
	}
	if !drop {
		t.Fatal("dropTombstones must be true: no older table exists")
	}
}

func TestCompactionPickDropOnlyWithNoOlderTable(t *testing.T) {
	// Tier 0 qualifies, but a tier-1 table with a lower seq exists, so tombstones stay.
	a := bTTable(10, 50, 0)
	b := bTTable(11, 49, 0)
	old := bTTable(3, 5, 1)
	v := bTVersion(a, b, old)
	defer v.unref()

	inputs, outTier, drop, ok := compactPick(v, 2)
	if !ok || len(inputs) != 2 || outTier != 1 {
		t.Fatalf("pick = %v %d %v", bTNums(inputs), outTier, ok)
	}
	if drop {
		t.Fatal("dropTombstones must be false when an older table exists")
	}
}

func TestCompactionPickNone(t *testing.T) {
	v := bTVersion(bTTable(1, 1, 0), bTTable(2, 2, 0), bTTable(3, 3, 1))
	defer v.unref()
	inputs, outTier, drop, ok := compactPick(v, 3)
	if ok || inputs != nil || outTier != 0 || drop {
		t.Fatalf("expected no pick, got %v %d %v %v", bTNums(inputs), outTier, drop, ok)
	}

	empty := bTVersion()
	defer empty.unref()
	if _, _, _, ok := compactPick(empty, 2); ok {
		t.Fatal("empty version must not qualify")
	}
}

// bTOpenDB opens dir and returns the DB plus an idempotent closer. The closer is also
// registered with t.Cleanup, so a failed test does not leak an open database.
func bTOpenDB(t *testing.T, dir string, opts Options) (*DB, func()) {
	t.Helper()
	db, err := Open(dir, opts)
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	var once sync.Once
	closer := func() {
		once.Do(func() {
			if err := db.Close(); err != nil {
				t.Errorf("Close: %v", err)
			}
		})
	}
	t.Cleanup(closer)
	return db, closer
}

// bTWaitStats polls Stats until cond holds (up to 5s).
func bTWaitStats(t *testing.T, db *DB, what string, cond func(Stats) bool) Stats {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for {
		s := db.Stats()
		if cond(s) {
			return s
		}
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s: tables=%d per-tier=%v compactions=%d",
				what, s.Tables, s.TablesPerTier, s.Compactions)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

// bTCheckGet asserts that key holds want.
func bTCheckGet(t *testing.T, db *DB, key, want string) {
	t.Helper()
	v, err := db.Get([]byte(key))
	if err != nil {
		t.Fatalf("Get(%s): %v", key, err)
	}
	if string(v) != want {
		t.Fatalf("Get(%s) = %q, want %q", key, v, want)
	}
}

// bTCountSST counts *.sst files in dir.
func bTCountSST(t *testing.T, dir string) int {
	t.Helper()
	ents, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	n := 0
	for _, e := range ents {
		if filepath.Ext(e.Name()) == ".sst" {
			n++
		}
	}
	return n
}

func TestCompactionAutoTier(t *testing.T) {
	dir := t.TempDir()
	opts := Options{TierFanout: 2, SyncMode: SyncNever}
	db, closeDB := bTOpenDB(t, dir, opts)

	const keysPerRound = 200
	const rounds = 4
	want := map[string]string{}
	for r := 0; r < rounds; r++ {
		for i := 0; i < keysPerRound; i++ {
			k := fmt.Sprintf("r%d-k%04d", r, i)
			v := fmt.Sprintf("val-%d-%d", r, i)
			if err := db.Put([]byte(k), []byte(v)); err != nil {
				t.Fatalf("Put: %v", err)
			}
			want[k] = v
		}
		if err := db.Flush(); err != nil {
			t.Fatalf("Flush: %v", err)
		}
	}

	s := bTWaitStats(t, db, "one table in tier 2", func(s Stats) bool {
		return s.Tables == 1 && len(s.TablesPerTier) == 3 && s.TablesPerTier[2] == 1
	})
	if s.Compactions < 3 {
		t.Fatalf("Compactions = %d, want >= 3", s.Compactions)
	}
	for k, v := range want {
		bTCheckGet(t, db, k, v)
	}

	closeDB()
	db, closeDB = bTOpenDB(t, dir, opts)
	defer closeDB()
	s = db.Stats()
	if s.Tables != 1 {
		t.Fatalf("after reopen Tables = %d, want 1", s.Tables)
	}
	for k, v := range want {
		bTCheckGet(t, db, k, v)
	}
}

func TestCompactionShadowing(t *testing.T) {
	dir := t.TempDir()
	opts := Options{TierFanout: 2, SyncMode: SyncNever}
	db, closeDB := bTOpenDB(t, dir, opts)

	if err := db.Put([]byte("k"), []byte("v1")); err != nil {
		t.Fatal(err)
	}
	if err := db.Put([]byte("f"), []byte("filler")); err != nil {
		t.Fatal(err)
	}
	if err := db.Flush(); err != nil {
		t.Fatal(err)
	}
	if err := db.Put([]byte("x"), []byte("1")); err != nil {
		t.Fatal(err)
	}
	if err := db.Flush(); err != nil {
		t.Fatal(err)
	}
	bTWaitStats(t, db, "tier-1 table holding k=v1", func(s Stats) bool {
		return len(s.TablesPerTier) == 2 && s.TablesPerTier[0] == 0 && s.TablesPerTier[1] == 1
	})
	bTCheckGet(t, db, "k", "v1")

	// Newer tier-0 value must shadow the older tier-1 value.
	if err := db.Put([]byte("k"), []byte("v2")); err != nil {
		t.Fatal(err)
	}
	if err := db.Flush(); err != nil {
		t.Fatal(err)
	}
	bTCheckGet(t, db, "k", "v2")
	items, _, err := db.Scan(ScanOptions{Prefix: []byte("k")})
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 1 || string(items[0].Key) != "k" || string(items[0].Value) != "v2" {
		t.Fatalf("Scan(prefix k) = %v, want k=v2", items)
	}

	for i := 0; i < 3; i++ {
		if err := db.Put([]byte(fmt.Sprintf("y%d", i)), []byte("1")); err != nil {
			t.Fatal(err)
		}
		if err := db.Flush(); err != nil {
			t.Fatal(err)
		}
	}
	bTWaitStats(t, db, "compactions to settle", func(s Stats) bool {
		return s.Compactions >= 2 && len(s.TablesPerTier) > 0 && s.TablesPerTier[0] < 2
	})
	bTCheckGet(t, db, "k", "v2")

	closeDB()
	db, closeDB = bTOpenDB(t, dir, opts)
	defer closeDB()
	bTCheckGet(t, db, "k", "v2")
	items, _, err = db.Scan(ScanOptions{Prefix: []byte("k")})
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 1 || string(items[0].Value) != "v2" {
		t.Fatalf("after reopen Scan(prefix k) = %v, want k=v2", items)
	}
}

func TestCompactionTombstones(t *testing.T) {
	dir := t.TempDir()
	db, closeDB := bTOpenDB(t, dir, Options{DisableAutoCompaction: true, SyncMode: SyncNever})

	for _, k := range []string{"a", "b", "c"} {
		if err := db.Put([]byte(k), []byte("v"+k)); err != nil {
			t.Fatal(err)
		}
	}
	if err := db.Flush(); err != nil {
		t.Fatal(err)
	}
	if err := db.Delete([]byte("b")); err != nil {
		t.Fatal(err)
	}
	if err := db.Flush(); err != nil {
		t.Fatal(err)
	}
	if err := db.Compact(); err != nil {
		t.Fatalf("Compact: %v", err)
	}
	s := db.Stats()
	if s.Tables != 1 || s.TableEntries != 2 {
		t.Fatalf("after Compact: tables=%d entries=%d, want 1 and 2", s.Tables, s.TableEntries)
	}
	if _, err := db.Get([]byte("b")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("Get(b) err = %v, want ErrNotFound", err)
	}
	bTCheckGet(t, db, "a", "va")
	bTCheckGet(t, db, "c", "vc")

	if err := db.Delete([]byte("a")); err != nil {
		t.Fatal(err)
	}
	if err := db.Delete([]byte("c")); err != nil {
		t.Fatal(err)
	}
	if err := db.Compact(); err != nil {
		t.Fatalf("Compact (all deleted): %v", err)
	}
	s = db.Stats()
	if s.Tables != 0 || s.TablesPerTier == nil || len(s.TablesPerTier) != 0 {
		t.Fatalf("all deleted: tables=%d per-tier=%#v, want 0 and []", s.Tables, s.TablesPerTier)
	}
	live := s.Tables
	closeDB()
	if n := bTCountSST(t, dir); n != live {
		t.Fatalf("%d .sst files on disk, want %d (live tables)", n, live)
	}
}

func TestCompactionManual(t *testing.T) {
	dir := t.TempDir()
	db, closeDB := bTOpenDB(t, dir, Options{DisableAutoCompaction: true, SyncMode: SyncNever})

	const rounds = 5
	const keys = 50
	for r := 0; r < rounds; r++ {
		for i := 0; i < keys; i++ {
			// Every round rewrites the even keys; odd keys are written only in rounds 0 and 3.
			if i%2 == 1 && r != 0 && r != 3 {
				continue
			}
			if err := db.Put([]byte(fmt.Sprintf("key%02d", i)), []byte(fmt.Sprintf("r%d", r))); err != nil {
				t.Fatal(err)
			}
		}
		if err := db.Flush(); err != nil {
			t.Fatal(err)
		}
	}
	if s := db.Stats(); s.Tables != rounds || s.Compactions != 0 {
		t.Fatalf("before Compact: tables=%d compactions=%d", s.Tables, s.Compactions)
	}

	if err := db.Compact(); err != nil {
		t.Fatalf("Compact: %v", err)
	}
	s := db.Stats()
	if s.Tables != 1 {
		t.Fatalf("after Compact Tables = %d, want 1", s.Tables)
	}
	if s.Compactions != 1 || s.CompactionBytesWritten == 0 {
		t.Fatalf("compaction counters: compactions=%d bytes=%d", s.Compactions, s.CompactionBytesWritten)
	}
	for i := 0; i < keys; i++ {
		k := fmt.Sprintf("key%02d", i)
		want := "r4"
		if i%2 == 1 {
			want = "r3"
		}
		bTCheckGet(t, db, k, want)
	}
	closeDB()

	emptyDB, closeEmpty := bTOpenDB(t, t.TempDir(), Options{SyncMode: SyncNever})
	if err := emptyDB.Compact(); err != nil {
		t.Fatalf("Compact on empty DB: %v", err)
	}
	closeEmpty()
	if err := emptyDB.Compact(); !errors.Is(err, ErrClosed) {
		t.Fatalf("Compact after Close: %v, want ErrClosed", err)
	}
}

func TestCompactionConcurrent(t *testing.T) {
	dir := t.TempDir()
	db, closeDB := bTOpenDB(t, dir, Options{MemtableSize: 32 << 10, TierFanout: 2, SyncMode: SyncNever})
	defer closeDB()

	const writers = 4
	const readers = 4
	const keysPerWriter = 200
	deadline := time.Now().Add(1500 * time.Millisecond)
	// Padded values make the memtable fill up (800 distinct keys x ~240 bytes), so rotation,
	// flushes and compactions really happen while the readers run.
	pad := strings.Repeat("x", 200)
	valueOf := func(version int) string { return fmt.Sprintf("%06d%s", version, pad) }

	lastVersion := make([][]int, writers)
	var wwg sync.WaitGroup
	for w := 0; w < writers; w++ {
		lastVersion[w] = make([]int, keysPerWriter)
		wwg.Add(1)
		go func(w int) {
			defer wwg.Done()
			// Whole passes only, so every key of this writer is written at least once.
			for version := 1; ; version++ {
				for i := 0; i < keysPerWriter; i++ {
					k := fmt.Sprintf("w%d-k%03d", w, i)
					if err := db.Put([]byte(k), []byte(valueOf(version))); err != nil {
						t.Errorf("Put(%s): %v", k, err)
						return
					}
					lastVersion[w][i] = version
				}
				if time.Now().After(deadline) {
					return
				}
			}
		}(w)
	}

	stop := make(chan struct{})
	var rwg sync.WaitGroup
	for r := 0; r < readers; r++ {
		rwg.Add(1)
		go func(r int) {
			defer rwg.Done()
			n := 0
			for {
				select {
				case <-stop:
					return
				default:
				}
				n++
				k := fmt.Sprintf("w%d-k%03d", n%writers, n%keysPerWriter)
				if _, err := db.Get([]byte(k)); err != nil && !errors.Is(err, ErrNotFound) {
					t.Errorf("reader %d Get(%s): %v", r, k, err)
					return
				}
				if _, _, err := db.Scan(ScanOptions{Start: []byte(fmt.Sprintf("w%d-", n%writers)), Limit: 50}); err != nil {
					t.Errorf("reader %d Scan: %v", r, err)
					return
				}
			}
		}(r)
	}

	wwg.Wait()
	close(stop)
	rwg.Wait()

	for w := 0; w < writers; w++ {
		for i := 0; i < keysPerWriter; i++ {
			bTCheckGet(t, db, fmt.Sprintf("w%d-k%03d", w, i), valueOf(lastVersion[w][i]))
		}
	}
	if s := db.Stats(); s.Compactions == 0 {
		t.Fatalf("no compactions happened (flushes=%d)", s.Flushes)
	}
}

func TestCompactionCloseAborts(t *testing.T) {
	dir := t.TempDir()
	opts := Options{DisableAutoCompaction: true, SyncMode: SyncNever, MemtableSize: 256 << 10}
	db, closeDB := bTOpenDB(t, dir, opts)

	const total = 50000
	val := strings.Repeat("x", 100)
	for i := 0; i < total; i++ {
		if err := db.Put([]byte(fmt.Sprintf("key%06d", i)), []byte(val)); err != nil {
			t.Fatal(err)
		}
		if i%10000 == 9999 {
			if err := db.Flush(); err != nil {
				t.Fatal(err)
			}
		}
	}
	if s := db.Stats(); s.Tables < 2 {
		t.Fatalf("expected several tables before Compact, got %d", s.Tables)
	}

	res := make(chan error, 1)
	go func() { res <- db.Compact() }()
	time.Sleep(5 * time.Millisecond)
	closeDB()
	if err := <-res; err != nil && !errors.Is(err, ErrClosed) {
		t.Fatalf("Compact returned %v, want nil or ErrClosed", err)
	}

	db, closeDB = bTOpenDB(t, dir, opts)
	defer closeDB()
	for i := 0; i < total; i += 97 {
		v, err := db.Get([]byte(fmt.Sprintf("key%06d", i)))
		if err != nil || string(v) != val {
			t.Fatalf("after reopen key %d: err=%v len=%d", i, err, len(v))
		}
	}
	if err := db.Compact(); err != nil {
		t.Fatalf("Compact after reopen: %v", err)
	}
	bTCheckGet(t, db, "key000001", val)
}
