package lsm

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"
)

// cTOpen opens dir with opts and registers a Close cleanup (a second Close is ignored).
func cTOpen(t *testing.T, dir string, opts Options) *DB {
	t.Helper()
	db, err := Open(dir, opts)
	if err != nil {
		t.Fatalf("Open(%s): %v", dir, err)
	}
	t.Cleanup(func() { _ = db.Close() })
	return db
}

// cTMust fails the test on a non-nil error.
func cTMust(t *testing.T, err error, what string) {
	t.Helper()
	if err != nil {
		t.Fatalf("%s: %v", what, err)
	}
}

// cTKey is the canonical test key for index i.
func cTKey(i int) []byte { return []byte(fmt.Sprintf("key%08d", i)) }

// cTCountFiles counts directory entries with the given suffix.
func cTCountFiles(t *testing.T, dir, suffix string) int {
	t.Helper()
	entries, err := os.ReadDir(dir)
	cTMust(t, err, "ReadDir")
	n := 0
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), suffix) {
			n++
		}
	}
	return n
}

func TestDBBasic(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	cTMust(t, db.Put([]byte("k1"), []byte("v1")), "Put")
	v, err := db.Get([]byte("k1"))
	cTMust(t, err, "Get k1")
	if string(v) != "v1" {
		t.Fatalf("Get k1 = %q, want v1", v)
	}

	cTMust(t, db.Put([]byte("k1"), []byte("v2")), "overwrite")
	if v, _ := db.Get([]byte("k1")); string(v) != "v2" {
		t.Fatalf("after overwrite = %q, want v2", v)
	}

	cTMust(t, db.Delete([]byte("k1")), "Delete")
	if _, err := db.Get([]byte("k1")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("Get after Delete: err = %v, want ErrNotFound", err)
	}

	cTMust(t, db.Delete([]byte("never-existed")), "Delete missing")

	cTMust(t, db.Put([]byte("empty"), []byte{}), "Put empty")
	v, err = db.Get([]byte("empty"))
	cTMust(t, err, "Get empty")
	if v == nil || len(v) != 0 {
		t.Fatalf("empty value = %v (nil=%v), want non-nil len 0", v, v == nil)
	}

	cTMust(t, db.Put([]byte("nilval"), nil), "Put nil value")
	if v, err := db.Get([]byte("nilval")); err != nil || v == nil || len(v) != 0 {
		t.Fatalf("nil value: v=%v err=%v", v, err)
	}
}

func TestDBCopies(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	in := []byte("abc")
	cTMust(t, db.Put([]byte("key"), in), "Put")
	in[0] = 'X'

	got, err := db.Get([]byte("key"))
	cTMust(t, err, "Get")
	if string(got) != "abc" {
		t.Fatalf("stored value changed by input mutation: %q", got)
	}
	got[0] = 'Y'
	again, err := db.Get([]byte("key"))
	cTMust(t, err, "Get again")
	if string(again) != "abc" {
		t.Fatalf("stored value changed by output mutation: %q", again)
	}
}

func TestDBValidation(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	if _, err := db.Get(nil); !errors.Is(err, ErrEmptyKey) {
		t.Fatalf("Get(nil) = %v, want ErrEmptyKey", err)
	}
	if err := db.Put([]byte{}, []byte("v")); !errors.Is(err, ErrEmptyKey) {
		t.Fatalf("Put empty key = %v, want ErrEmptyKey", err)
	}
	if err := db.Delete(nil); !errors.Is(err, ErrEmptyKey) {
		t.Fatalf("Delete(nil) = %v, want ErrEmptyKey", err)
	}
	b := NewBatch()
	b.Put(nil, []byte("v"))
	if err := db.Write(b); !errors.Is(err, ErrEmptyKey) {
		t.Fatalf("batch empty key = %v, want ErrEmptyKey", err)
	}

	bigKey := make([]byte, MaxKeySize+1)
	for i := range bigKey {
		bigKey[i] = 'k'
	}
	if _, err := db.Get(bigKey); !errors.Is(err, ErrKeyTooLarge) {
		t.Fatalf("Get big key = %v, want ErrKeyTooLarge", err)
	}
	if err := db.Put(bigKey, []byte("v")); !errors.Is(err, ErrKeyTooLarge) {
		t.Fatalf("Put big key = %v, want ErrKeyTooLarge", err)
	}
	if err := db.Delete(bigKey); !errors.Is(err, ErrKeyTooLarge) {
		t.Fatalf("Delete big key = %v, want ErrKeyTooLarge", err)
	}

	bigVal := make([]byte, MaxValueSize+1)
	if err := db.Put([]byte("big"), bigVal); !errors.Is(err, ErrValueTooLarge) {
		t.Fatalf("Put big value = %v, want ErrValueTooLarge", err)
	}
	bb := NewBatch()
	bb.Put([]byte("big"), bigVal)
	if err := db.Write(bb); !errors.Is(err, ErrValueTooLarge) {
		t.Fatalf("batch big value = %v, want ErrValueTooLarge", err)
	}
}

func TestDBBatchAllOrNothing(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	b := NewBatch()
	b.Put([]byte("a1"), []byte("x"))
	b.Put(nil, []byte("bad"))
	b.Put([]byte("a3"), []byte("y"))
	if err := db.Write(b); !errors.Is(err, ErrEmptyKey) {
		t.Fatalf("Write with bad op = %v, want ErrEmptyKey", err)
	}
	if _, err := db.Get([]byte("a1")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("a1 visible after failed batch: %v", err)
	}
	if _, err := db.Get([]byte("a3")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("a3 visible after failed batch: %v", err)
	}
}

func TestDBNilAndEmptyBatch(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})
	if err := db.Write(nil); err != nil {
		t.Fatalf("Write(nil) = %v, want nil", err)
	}
	if err := db.Write(NewBatch()); err != nil {
		t.Fatalf("Write(empty) = %v, want nil", err)
	}
}

func TestDBClosedErrors(t *testing.T) {
	db, err := Open(t.TempDir(), Options{})
	cTMust(t, err, "Open")
	cTMust(t, db.Put([]byte("k"), []byte("v")), "Put")
	cTMust(t, db.Close(), "Close")

	if _, err := db.Get([]byte("k")); !errors.Is(err, ErrClosed) {
		t.Errorf("Get after Close = %v", err)
	}
	if err := db.Put([]byte("k"), []byte("v")); !errors.Is(err, ErrClosed) {
		t.Errorf("Put after Close = %v", err)
	}
	if err := db.Delete([]byte("k")); !errors.Is(err, ErrClosed) {
		t.Errorf("Delete after Close = %v", err)
	}
	b := NewBatch()
	b.Put([]byte("k"), []byte("v"))
	if err := db.Write(b); !errors.Is(err, ErrClosed) {
		t.Errorf("Write after Close = %v", err)
	}
	if err := db.Write(NewBatch()); !errors.Is(err, ErrClosed) {
		t.Errorf("empty Write after Close = %v", err)
	}
	if _, _, err := db.Scan(ScanOptions{}); !errors.Is(err, ErrClosed) {
		t.Errorf("Scan after Close = %v", err)
	}
	if err := db.Flush(); !errors.Is(err, ErrClosed) {
		t.Errorf("Flush after Close = %v", err)
	}
	if err := db.Compact(); !errors.Is(err, ErrClosed) {
		t.Errorf("Compact after Close = %v", err)
	}
	if err := db.Close(); !errors.Is(err, ErrClosed) {
		t.Errorf("second Close = %v, want ErrClosed", err)
	}

	db.SetBloomEnabled(false)
	if db.BloomEnabled() {
		t.Errorf("BloomEnabled after SetBloomEnabled(false) = true")
	}
	s := db.Stats()
	if s.Puts != 1 || s.BloomEnabled {
		t.Errorf("Stats after Close: Puts=%d BloomEnabled=%v", s.Puts, s.BloomEnabled)
	}
}

func TestDBBatchAtomicityAndOrder(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	// Seed a and b so readers always see both.
	seed := NewBatch()
	seed.Put([]byte("a"), []byte("0"))
	seed.Put([]byte("b"), []byte("0"))
	cTMust(t, db.Write(seed), "seed")

	stop := make(chan struct{})
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 1; i <= 500; i++ {
			b := NewBatch()
			v := []byte(fmt.Sprint(i))
			b.Put([]byte("a"), v)
			b.Put([]byte("b"), v)
			if err := db.Write(b); err != nil {
				t.Errorf("Write %d: %v", i, err)
				break
			}
		}
		close(stop)
	}()

	readers := 3
	var rwg sync.WaitGroup
	for r := 0; r < readers; r++ {
		rwg.Add(1)
		go func() {
			defer rwg.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				items, _, err := db.Scan(ScanOptions{Start: []byte("a"), End: []byte("c")})
				if err != nil {
					t.Errorf("Scan: %v", err)
					return
				}
				if len(items) != 2 {
					t.Errorf("Scan returned %d items, want 2", len(items))
					return
				}
				if !bytes.Equal(items[0].Value, items[1].Value) {
					t.Errorf("torn batch: a=%q b=%q", items[0].Value, items[1].Value)
					return
				}
			}
		}()
	}
	wg.Wait()
	rwg.Wait()

	// Later op on the same key within one batch wins.
	b := NewBatch()
	b.Put([]byte("x"), []byte("1"))
	b.Put([]byte("x"), []byte("2"))
	b.Delete([]byte("y"))
	b.Put([]byte("y"), []byte("z"))
	b.Put([]byte("w"), []byte("1"))
	b.Delete([]byte("w"))
	cTMust(t, db.Write(b), "ordered batch")
	if v, err := db.Get([]byte("x")); err != nil || string(v) != "2" {
		t.Fatalf("x = %q, %v; want 2", v, err)
	}
	if v, err := db.Get([]byte("y")); err != nil || string(v) != "z" {
		t.Fatalf("y = %q, %v; want z", v, err)
	}
	if _, err := db.Get([]byte("w")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("w = %v, want ErrNotFound", err)
	}
}

func TestDBStatsCounters(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	s := db.Stats()
	js, err := json.Marshal(s)
	cTMust(t, err, "Marshal")
	if !strings.Contains(string(js), `"tables_per_tier":[]`) {
		t.Fatalf("fresh stats JSON lacks tables_per_tier []: %s", js)
	}
	if s.SyncMode != "always" || !s.AutoCompaction || s.Tables != 0 || !s.BloomEnabled {
		t.Fatalf("fresh stats: %+v", s)
	}

	for i := 0; i < 3; i++ {
		cTMust(t, db.Put(cTKey(i), []byte("v")), "Put")
	}
	cTMust(t, db.Delete(cTKey(0)), "Delete")
	b := NewBatch()
	b.Put(cTKey(10), []byte("a"))
	b.Put(cTKey(11), []byte("b"))
	b.Delete(cTKey(1))
	cTMust(t, db.Write(b), "Write")

	for i := 0; i < 2; i++ {
		if _, err := db.Get(cTKey(2)); err != nil {
			t.Fatalf("Get: %v", err)
		}
	}
	if _, _, err := db.Scan(ScanOptions{}); err != nil {
		t.Fatalf("Scan: %v", err)
	}
	if _, _, err := db.Scan(ScanOptions{}); err != nil {
		t.Fatalf("Scan: %v", err)
	}

	s = db.Stats()
	if s.Puts != 5 {
		t.Errorf("Puts = %d, want 5", s.Puts)
	}
	if s.Deletes != 2 {
		t.Errorf("Deletes = %d, want 2", s.Deletes)
	}
	if s.Batches != 5 {
		t.Errorf("Batches = %d, want 5", s.Batches)
	}
	if s.Gets != 2 {
		t.Errorf("Gets = %d, want 2", s.Gets)
	}
	if s.Scans != 2 {
		t.Errorf("Scans = %d, want 2", s.Scans)
	}
	if s.WriteGroups != 5 {
		t.Errorf("WriteGroups = %d, want 5 (sequential writes)", s.WriteGroups)
	}
	if s.WALBytes == 0 {
		t.Errorf("WALBytes = 0")
	}
	if s.WALSyncs == 0 {
		t.Errorf("WALSyncs = 0 under SyncAlways")
	}
	if s.MemtableEntries != 5 { // distinct keys: key0,key1,key2,key10,key11
		t.Errorf("MemtableEntries = %d, want 5", s.MemtableEntries)
	}
}

func TestDBFlushAndReopen(t *testing.T) {
	dir := t.TempDir()
	db := cTOpen(t, dir, Options{})
	for i := 0; i < 1000; i++ {
		cTMust(t, db.Put(cTKey(i), []byte(fmt.Sprintf("v%d", i))), "Put")
	}
	cTMust(t, db.Flush(), "Flush")
	s := db.Stats()
	if s.Tables < 1 || s.ImmutableMemtables != 0 || s.MemtableEntries != 0 || s.Flushes < 1 {
		t.Fatalf("after Flush: tables=%d imm=%d memEntries=%d flushes=%d",
			s.Tables, s.ImmutableMemtables, s.MemtableEntries, s.Flushes)
	}
	cTMust(t, db.Close(), "Close")

	db2 := cTOpen(t, dir, Options{})
	for i := 0; i < 1000; i++ {
		v, err := db2.Get(cTKey(i))
		if err != nil || string(v) != fmt.Sprintf("v%d", i) {
			t.Fatalf("reopen key %d = %q, %v", i, v, err)
		}
	}
}

func TestDBReopenWithoutFlushReplaysWAL(t *testing.T) {
	dir := t.TempDir()
	db := cTOpen(t, dir, Options{})
	for i := 0; i < 50; i++ {
		cTMust(t, db.Put(cTKey(i), []byte(fmt.Sprintf("w%d", i))), "Put")
	}
	cTMust(t, db.Close(), "Close")

	db2 := cTOpen(t, dir, Options{})
	for i := 0; i < 50; i++ {
		v, err := db2.Get(cTKey(i))
		if err != nil || string(v) != fmt.Sprintf("w%d", i) {
			t.Fatalf("replayed key %d = %q, %v", i, v, err)
		}
	}
	s := db2.Stats()
	if s.Flushes != 1 {
		t.Fatalf("Flushes after recovery = %d, want 1", s.Flushes)
	}
	if n := cTCountFiles(t, dir, ".log"); n != 1 {
		t.Fatalf("*.log files = %d, want 1 (fresh WAL only)", n)
	}
}

func TestDBRotationUnderLoad(t *testing.T) {
	dir := t.TempDir()
	opts := Options{MemtableSize: 64 << 10, DisableAutoCompaction: true}
	db := cTOpen(t, dir, opts)

	value := bytes.Repeat([]byte("x"), 100)
	const total = 20000
	for start := 0; start < total; start += 100 {
		b := NewBatch()
		for i := start; i < start+100; i++ {
			v := append([]byte(fmt.Sprintf("%05d:", i)), value...)
			b.Put(cTKey(i), v)
		}
		cTMust(t, db.Write(b), "Write")
	}
	cTMust(t, db.Flush(), "Flush")
	if s := db.Stats(); s.Tables < 2 {
		t.Fatalf("expected several tables, got %d", s.Tables)
	}

	check := func(d *DB) {
		t.Helper()
		for i := 0; i < total; i++ {
			v, err := d.Get(cTKey(i))
			if err != nil {
				t.Fatalf("Get %d: %v", i, err)
			}
			if !bytes.HasPrefix(v, []byte(fmt.Sprintf("%05d:", i))) || len(v) != 6+len(value) {
				t.Fatalf("Get %d returned wrong value (len %d)", i, len(v))
			}
		}
	}
	check(db)
	cTMust(t, db.Close(), "Close")

	db2 := cTOpen(t, dir, opts)
	check(db2)
}

func TestDBWALTornTail(t *testing.T) {
	const n = 100
	writeKeys := func(dir string) {
		db, err := Open(dir, Options{MemtableSize: 64 << 20})
		cTMust(t, err, "Open")
		for i := 0; i < n; i++ {
			cTMust(t, db.Put(cTKey(i), []byte("val")), "Put")
		}
		cTMust(t, db.Close(), "Close")
	}
	findLog := func(dir string) string {
		t.Helper()
		matches, err := filepath.Glob(filepath.Join(dir, "*.log"))
		cTMust(t, err, "Glob")
		var best string
		var bestSize int64
		for _, m := range matches {
			fi, err := os.Stat(m)
			cTMust(t, err, "Stat")
			if fi.Size() > bestSize {
				best, bestSize = m, fi.Size()
			}
		}
		if best == "" {
			t.Fatalf("no non-empty WAL found")
		}
		return best
	}
	verify := func(dir string) {
		t.Helper()
		db := cTOpen(t, dir, Options{MemtableSize: 64 << 20})
		for i := 0; i < n-1; i++ {
			if _, err := db.Get(cTKey(i)); err != nil {
				t.Fatalf("key %d missing after torn tail: %v", i, err)
			}
		}
		if _, err := db.Get(cTKey(n - 1)); !errors.Is(err, ErrNotFound) {
			t.Fatalf("torn key %d: err = %v, want ErrNotFound", n-1, err)
		}
		cTMust(t, db.Close(), "Close")
	}

	t.Run("truncated", func(t *testing.T) {
		dir := t.TempDir()
		writeKeys(dir)
		p := findLog(dir)
		fi, err := os.Stat(p)
		cTMust(t, err, "Stat")
		cTMust(t, os.Truncate(p, fi.Size()-3), "Truncate")
		verify(dir)
	})

	t.Run("corrupted", func(t *testing.T) {
		dir := t.TempDir()
		writeKeys(dir)
		p := findLog(dir)
		data, err := os.ReadFile(p)
		cTMust(t, err, "ReadFile")
		data[len(data)-1] ^= 0xFF
		cTMust(t, os.WriteFile(p, data, 0o644), "WriteFile")
		verify(dir)
	})
}

func TestDBOrphanCleanup(t *testing.T) {
	dir := t.TempDir()
	db := cTOpen(t, dir, Options{})
	cTMust(t, db.Put([]byte("k"), []byte("v")), "Put")
	cTMust(t, db.Close(), "Close")

	orphan := filepath.Join(dir, "000999.sst")
	tmp := filepath.Join(dir, "MANIFEST.tmp")
	cTMust(t, os.WriteFile(orphan, []byte("garbage"), 0o644), "write orphan")
	cTMust(t, os.WriteFile(tmp, []byte("partial"), 0o644), "write tmp")

	db2 := cTOpen(t, dir, Options{})
	for _, p := range []string{orphan, tmp} {
		if _, err := os.Stat(p); !os.IsNotExist(err) {
			t.Errorf("%s still exists after Open (err=%v)", filepath.Base(p), err)
		}
	}
	if s := db2.Stats(); s.NextFileNum <= 999 {
		t.Errorf("NextFileNum = %d, want > 999", s.NextFileNum)
	}
	if v, err := db2.Get([]byte("k")); err != nil || string(v) != "v" {
		t.Errorf("Get k after recovery = %q, %v", v, err)
	}
}

func TestDBCorruptManifest(t *testing.T) {
	t.Run("garbage", func(t *testing.T) {
		dir := t.TempDir()
		db := cTOpen(t, dir, Options{})
		cTMust(t, db.Put([]byte("k"), []byte("v")), "Put")
		cTMust(t, db.Close(), "Close")
		cTMust(t, os.WriteFile(filepath.Join(dir, "MANIFEST"), []byte("{not json"), 0o644), "write")
		if _, err := Open(dir, Options{}); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("Open with garbage MANIFEST: err = %v, want ErrCorrupt", err)
		}
	})

	t.Run("missing table", func(t *testing.T) {
		dir := t.TempDir()
		db := cTOpen(t, dir, Options{})
		cTMust(t, db.Put([]byte("k"), []byte("v")), "Put")
		cTMust(t, db.Flush(), "Flush")
		cTMust(t, db.Close(), "Close")
		matches, err := filepath.Glob(filepath.Join(dir, "*.sst"))
		cTMust(t, err, "Glob")
		if len(matches) == 0 {
			t.Fatalf("no sst after Flush")
		}
		for _, m := range matches {
			cTMust(t, os.Remove(m), "Remove")
		}
		if _, err := Open(dir, Options{}); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("Open with missing table: err = %v, want ErrCorrupt", err)
		}
	})
}

func TestDBLocked(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("directory lock semantics differ on windows")
	}
	dir := t.TempDir()
	db1, err := Open(dir, Options{})
	cTMust(t, err, "Open first")
	if _, err := Open(dir, Options{}); !errors.Is(err, ErrLocked) {
		t.Fatalf("second Open: err = %v, want ErrLocked", err)
	}
	cTMust(t, db1.Close(), "Close first")
	db2, err := Open(dir, Options{})
	cTMust(t, err, "Open after close")
	cTMust(t, db2.Close(), "Close second")
}

// cTReadCounts is the difference of the Get-path counters between two Stats snapshots.
type cTReadCounts struct {
	probes, checks, negatives, falsePos, reads uint64
}

func cTReadDelta(a, b Stats) cTReadCounts {
	return cTReadCounts{
		probes:    b.TableProbes - a.TableProbes,
		checks:    b.BloomChecks - a.BloomChecks,
		negatives: b.BloomNegatives - a.BloomNegatives,
		falsePos:  b.BloomFalsePositives - a.BloomFalsePositives,
		reads:     b.TableBlockReads - a.TableBlockReads,
	}
}

func TestDBBloom(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{DisableAutoCompaction: true})

	// Four overlapping tables holding the even keys 0, 2, 4, ... 3998.
	for c := 0; c < 4; c++ {
		for i := c; i < 2000; i += 4 {
			cTMust(t, db.Put(cTKey(2*i), []byte(fmt.Sprintf("val%d", i))), "Put")
		}
		cTMust(t, db.Flush(), "Flush")
	}
	if s := db.Stats(); s.Tables != 4 {
		t.Fatalf("Tables = %d, want 4", s.Tables)
	}

	var absent, present [][]byte
	var presentWant []string
	for i := 0; i < 500; i++ {
		absent = append(absent, cTKey(2*i+1))
		present = append(present, cTKey(2*i))
		presentWant = append(presentWant, fmt.Sprintf("val%d", i))
	}

	lookup := func(keys [][]byte) ([]string, cTReadCounts) {
		t.Helper()
		before := db.Stats()
		out := make([]string, len(keys))
		for i, k := range keys {
			v, err := db.Get(k)
			switch {
			case errors.Is(err, ErrNotFound):
				out[i] = "<nf>"
			case err != nil:
				t.Fatalf("Get %q: %v", k, err)
			default:
				out[i] = string(v)
			}
		}
		return out, cTReadDelta(before, db.Stats())
	}

	db.SetBloomEnabled(false)
	if db.BloomEnabled() || db.Stats().BloomEnabled {
		t.Fatalf("bloom should be reported disabled")
	}
	offAbs, dOffAbs := lookup(absent)
	offPres, dOffPres := lookup(present)
	if dOffAbs.checks != 0 || dOffPres.checks != 0 {
		t.Errorf("bloom disabled: BloomChecks delta = %d/%d, want 0", dOffAbs.checks, dOffPres.checks)
	}
	if dOffAbs.reads != dOffAbs.probes || dOffPres.reads != dOffPres.probes {
		t.Errorf("bloom disabled: block reads %d != probes %d", dOffAbs.reads, dOffAbs.probes)
	}

	db.SetBloomEnabled(true)
	if !db.BloomEnabled() || !db.Stats().BloomEnabled {
		t.Fatalf("bloom should be reported enabled")
	}
	onAbs, dOnAbs := lookup(absent)
	onPres, _ := lookup(present)
	for i := range absent {
		if onAbs[i] != "<nf>" || offAbs[i] != "<nf>" {
			t.Fatalf("absent key %d: off=%q on=%q", i, offAbs[i], onAbs[i])
		}
	}
	for i := range present {
		if offPres[i] != presentWant[i] || onPres[i] != presentWant[i] {
			t.Fatalf("present key %d: off=%q on=%q want %q", i, offPres[i], onPres[i], presentWant[i])
		}
	}
	if dOnAbs.checks != dOnAbs.probes {
		t.Errorf("bloom on: checks %d != probes %d", dOnAbs.checks, dOnAbs.probes)
	}
	if dOnAbs.negatives == 0 {
		t.Errorf("bloom on: no negatives for absent keys")
	}
	if dOnAbs.falsePos != dOnAbs.reads {
		t.Errorf("bloom on: false positives %d != block reads %d", dOnAbs.falsePos, dOnAbs.reads)
	}
	if dOnAbs.reads >= dOffAbs.reads {
		t.Errorf("bloom on did not reduce block reads: on=%d off=%d", dOnAbs.reads, dOffAbs.reads)
	}
}

func TestDBBloomDisabledByOptions(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{DisableAutoCompaction: true, BloomBitsPerKey: -1})
	for i := 0; i < 100; i++ {
		cTMust(t, db.Put(cTKey(2*i), []byte("v")), "Put")
	}
	cTMust(t, db.Flush(), "Flush")
	before := db.Stats()
	for i := 0; i < 100; i++ {
		if _, err := db.Get(cTKey(2*i + 1)); !errors.Is(err, ErrNotFound) {
			t.Fatalf("absent key: %v", err)
		}
	}
	if d := cTReadDelta(before, db.Stats()); d.checks != 0 {
		t.Fatalf("BloomChecks = %d with BloomBitsPerKey < 0, want 0", d.checks)
	}
}

func TestDBCloseWakesStalledWriters(t *testing.T) {
	db, err := Open(t.TempDir(), Options{L0StopWrites: 1, TierFanout: 4})
	cTMust(t, err, "Open")
	cTMust(t, db.Put([]byte("a"), []byte("1")), "Put a")
	cTMust(t, db.Flush(), "Flush")

	result := make(chan error, 1)
	go func() { result <- db.Put([]byte("b"), []byte("2")) }()

	select {
	case err := <-result:
		t.Fatalf("stalled Put returned early: %v", err)
	case <-time.After(200 * time.Millisecond):
	}

	cTMust(t, db.Close(), "Close")
	select {
	case err := <-result:
		if !errors.Is(err, ErrClosed) {
			t.Fatalf("stalled Put after Close: %v, want ErrClosed", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatalf("stalled Put not woken by Close")
	}
	if s := db.Stats(); s.WriteStalls < 1 {
		t.Fatalf("WriteStalls = %d, want >= 1", s.WriteStalls)
	}
}

func TestDBSyncModes(t *testing.T) {
	for _, mode := range []SyncMode{SyncInterval, SyncNever} {
		t.Run(mode.String(), func(t *testing.T) {
			dir := t.TempDir()
			opts := Options{SyncMode: mode, SyncInterval: 10 * time.Millisecond}
			db, err := Open(dir, opts)
			cTMust(t, err, "Open")
			for i := 0; i < 10; i++ {
				cTMust(t, db.Put(cTKey(i), []byte("v")), "Put")
			}
			if mode == SyncInterval {
				before := db.Stats().WALSyncs
				deadline := time.Now().Add(2 * time.Second)
				for db.Stats().WALSyncs <= before && time.Now().Before(deadline) {
					time.Sleep(5 * time.Millisecond)
				}
				if db.Stats().WALSyncs <= before {
					t.Fatalf("WALSyncs did not grow in interval mode")
				}
			}
			if s := db.Stats(); s.SyncMode != mode.String() {
				t.Fatalf("SyncMode = %q, want %q", s.SyncMode, mode.String())
			}
			cTMust(t, db.Close(), "Close")

			db2 := cTOpen(t, dir, opts)
			for i := 0; i < 10; i++ {
				if _, err := db2.Get(cTKey(i)); err != nil {
					t.Fatalf("key %d after reopen: %v", i, err)
				}
			}
		})
	}
}

func TestDBConcurrency(t *testing.T) {
	base := runtime.NumGoroutine()
	dir := t.TempDir()
	opts := Options{MemtableSize: 32 << 10, TierFanout: 2, SyncMode: SyncNever}
	db, err := Open(dir, opts)
	cTMust(t, err, "Open")

	const writers, keysPer, rounds = 4, 300, 20
	key := func(w, k int) []byte { return []byte(fmt.Sprintf("w%d-%05d", w, k)) }

	stop := make(chan struct{})
	var bg, wwg sync.WaitGroup

	// Flusher.
	bg.Add(1)
	go func() {
		defer bg.Done()
		tk := time.NewTicker(20 * time.Millisecond)
		defer tk.Stop()
		for {
			select {
			case <-stop:
				return
			case <-tk.C:
				if err := db.Flush(); err != nil {
					t.Errorf("Flush: %v", err)
					return
				}
			}
		}
	}()

	// Readers.
	for r := 0; r < 4; r++ {
		bg.Add(1)
		go func(r int) {
			defer bg.Done()
			for i := 0; ; i++ {
				select {
				case <-stop:
					return
				default:
				}
				if _, err := db.Get(key(r%writers, i%keysPer)); err != nil && !errors.Is(err, ErrNotFound) {
					t.Errorf("Get: %v", err)
					return
				}
				items, _, err := db.Scan(ScanOptions{Start: []byte(fmt.Sprintf("w%d-", i%writers)), Limit: 5})
				if err != nil {
					t.Errorf("Scan: %v", err)
					return
				}
				for j := 1; j < len(items); j++ {
					if bytes.Compare(items[j-1].Key, items[j].Key) >= 0 {
						t.Errorf("scan out of order")
						return
					}
				}
			}
		}(r)
	}

	// Writers: disjoint key ranges, final value known.
	for w := 0; w < writers; w++ {
		wwg.Add(1)
		go func(w int) {
			defer wwg.Done()
			for round := 0; round < rounds; round++ {
				for k := 0; k < keysPer; k++ {
					if err := db.Put(key(w, k), []byte(fmt.Sprintf("r%d", round))); err != nil {
						t.Errorf("Put: %v", err)
						return
					}
				}
			}
		}(w)
	}
	wwg.Wait()
	close(stop)
	bg.Wait()

	want := fmt.Sprintf("r%d", rounds-1)
	for w := 0; w < writers; w++ {
		for k := 0; k < keysPer; k++ {
			v, err := db.Get(key(w, k))
			if err != nil || string(v) != want {
				t.Fatalf("final %s = %q, %v; want %q", key(w, k), v, err, want)
			}
		}
		items, _, err := db.Scan(ScanOptions{Prefix: []byte(fmt.Sprintf("w%d-", w)), Limit: 1000})
		if err != nil || len(items) != keysPer {
			t.Fatalf("prefix scan w%d: %d items, %v", w, len(items), err)
		}
	}

	cTMust(t, db.Close(), "Close")
	deadline := time.Now().Add(2 * time.Second)
	for runtime.NumGoroutine() > base && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if n := runtime.NumGoroutine(); n > base {
		t.Fatalf("goroutines after Close = %d, before Open = %d (leak?)", n, base)
	}
}
