package lsm

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"testing"
)

// aTKey is the i-th test key.
func aTKey(i int) []byte { return []byte(fmt.Sprintf("k%06d", i)) }

// aTEntry is the i-th test entry: every 7th is a tombstone, others have sizes 0..199.
func aTEntry(i int) (byte, []byte) {
	if i%7 == 0 {
		return kindDelete, nil
	}
	return kindPut, bytes.Repeat([]byte{byte('a' + i%26)}, (i*37)%200)
}

// aTBuildTable writes n sorted test entries to path and returns the reported size.
func aTBuildTable(t *testing.T, path string, n, blockSize, bloomBits int) int64 {
	t.Helper()
	w, err := newTableWriter(path, blockSize, bloomBits)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < n; i++ {
		kind, v := aTEntry(i)
		if err := w.add(kind, aTKey(i), v); err != nil {
			t.Fatal(err)
		}
	}
	size, err := w.finish()
	if err != nil {
		t.Fatal(err)
	}
	return size
}

// aTOpen opens a table and registers its release with t.Cleanup.
func aTOpen(t *testing.T, path string, num uint64) *table {
	t.Helper()
	tb, err := openTable(path, num)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(tb.unref)
	return tb
}

// aTFooter returns the six footer fields of raw file bytes.
func aTFooter(raw []byte) [6]uint64 {
	var out [6]uint64
	foot := raw[len(raw)-footerSize:]
	for i := range out {
		out[i] = binary.LittleEndian.Uint64(foot[i*8:])
	}
	return out
}

func TestSSTRoundTrip(t *testing.T) {
	dir := t.TempDir()
	path := sstFileName(dir, 7)
	const n = 5000
	size := aTBuildTable(t, path, n, 256, 10)

	st, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if st.Size() != size {
		t.Fatalf("finish size %d, file size %d", size, st.Size())
	}

	tb := aTOpen(t, path, 7)
	if tb.num != 7 || tb.size != size {
		t.Fatalf("num/size = %d/%d", tb.num, tb.size)
	}
	if tb.entryCount != n {
		t.Fatalf("entryCount = %d, want %d", tb.entryCount, n)
	}
	if !bytes.Equal(tb.smallest, aTKey(0)) || !bytes.Equal(tb.largest, aTKey(n-1)) {
		t.Fatalf("smallest/largest = %q/%q", tb.smallest, tb.largest)
	}
	if len(tb.index) < 2 {
		t.Fatalf("index has %d blocks, want > 1", len(tb.index))
	}
	if tb.bloom == nil {
		t.Fatal("bloom is nil for a table with a filter")
	}

	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if string(raw[len(raw)-8:]) != "CADICONT" {
		t.Fatalf("file does not end with CADICONT: %q", raw[len(raw)-8:])
	}
	f := aTFooter(raw)
	bloomOff, bloomLen, indexOff, indexLen, entries, magic := f[0], f[1], f[2], f[3], f[4], f[5]
	if bloomLen == 0 || bloomOff == 0 {
		t.Fatalf("bloom off/len = %d/%d", bloomOff, bloomLen)
	}
	if bloomOff+bloomLen+4 != indexOff {
		t.Fatalf("bloom block does not end at indexOff: %d+%d+4 != %d", bloomOff, bloomLen, indexOff)
	}
	if indexOff+indexLen+4 != uint64(len(raw))-footerSize {
		t.Fatalf("index block does not end at footer")
	}
	if entries != n || magic != tableMagic {
		t.Fatalf("footer entries/magic = %d/%#x", entries, magic)
	}
	if !bytes.Equal(tb.bloom, raw[bloomOff:bloomOff+bloomLen]) {
		t.Fatal("in-memory bloom differs from file bytes")
	}

	var c counters
	for i := 0; i < n; i++ {
		wantKind, want := aTEntry(i)
		v, kind, found, err := tb.get(aTKey(i), true, &c)
		if err != nil {
			t.Fatalf("get %d: %v", i, err)
		}
		if !found {
			t.Fatalf("get %d: not found", i)
		}
		if kind != wantKind {
			t.Fatalf("get %d: kind %d want %d", i, kind, wantKind)
		}
		if len(v) != len(want) || !bytes.Equal(v, want) {
			t.Fatalf("get %d: value length %d want %d", i, len(v), len(want))
		}
	}

	absent := [][]byte{
		[]byte("a"),
		[]byte("k000001a"),  // between k000001 and k000002
		[]byte("k002500z"),  // between keys in the middle
		[]byte("k004999zz"), // after the largest key
		[]byte("k005000"),   // just above largest
		[]byte("z"),         // above everything
	}
	for _, k := range absent {
		_, _, found, err := tb.get(k, true, nil)
		if err != nil || found {
			t.Fatalf("get absent %q: found=%v err=%v", k, found, err)
		}
		_, _, found, err = tb.get(k, false, nil)
		if err != nil || found {
			t.Fatalf("get absent (no bloom) %q: found=%v err=%v", k, found, err)
		}
	}

	it := tb.newIterator(nil)
	i := 0
	for ; it.Valid(); it.Next() {
		if !bytes.Equal(it.Key(), aTKey(i)) {
			t.Fatalf("iter %d: key %q", i, it.Key())
		}
		wantKind, _ := aTEntry(i)
		if it.Kind() != wantKind {
			t.Fatalf("iter %d: kind %d want %d", i, it.Kind(), wantKind)
		}
		i++
	}
	if err := it.Err(); err != nil {
		t.Fatal(err)
	}
	if i != n {
		t.Fatalf("iterated %d entries, want %d", i, n)
	}
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
	if err := it.Close(); err != nil {
		t.Fatalf("second Close: %v", err)
	}

	for _, start := range []int{1234, 1235} {
		it := tb.newIterator(aTKey(start))
		if !it.Valid() || !bytes.Equal(it.Key(), aTKey(start)) {
			t.Fatalf("start %d: first key %q", start, it.Key())
		}
		_ = it.Close()
	}
	it2 := tb.newIterator([]byte("k001234a"))
	if !it2.Valid() || !bytes.Equal(it2.Key(), aTKey(1235)) {
		t.Fatalf("non-present start: first key %q, want %q", it2.Key(), aTKey(1235))
	}
	_ = it2.Close()

	for _, start := range [][]byte{[]byte("k005000"), []byte("z")} {
		it := tb.newIterator(start)
		if it.Valid() {
			t.Fatalf("start %q beyond largest: iterator valid", start)
		}
		if err := it.Close(); err != nil {
			t.Fatal(err)
		}
	}
}

func TestSSTNoFilter(t *testing.T) {
	path := sstFileName(t.TempDir(), 1)
	aTBuildTable(t, path, 300, 128, -1)
	tb := aTOpen(t, path, 1)
	if tb.bloom != nil {
		t.Fatal("bloom present for a table built without a filter")
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	f := aTFooter(raw)
	if f[0] != 0 || f[1] != 0 {
		t.Fatalf("bloomOff/bloomLen = %d/%d, want 0/0", f[0], f[1])
	}
	var c counters
	v, kind, found, err := tb.get(aTKey(0), true, &c)
	if err != nil || !found || kind != kindDelete || len(v) != 0 {
		t.Fatalf("get(0) = %q, %d, %v, %v", v, kind, found, err)
	}
	if c.bloomChecks.Load() != 0 {
		t.Fatalf("bloomChecks = %d, want 0", c.bloomChecks.Load())
	}
	_, _, found, err = tb.get(aTKey(6), true, &c)
	if err != nil || !found {
		t.Fatalf("get(6) found=%v err=%v", found, err)
	}
}

func TestSSTCounters(t *testing.T) {
	path := sstFileName(t.TempDir(), 2)
	aTBuildTable(t, path, 300, 256, 10)
	tb := aTOpen(t, path, 2)

	t.Run("present key without bloom", func(t *testing.T) {
		var c counters
		_, _, found, err := tb.get(aTKey(5), false, &c)
		if err != nil || !found {
			t.Fatalf("found=%v err=%v", found, err)
		}
		if c.tableProbes.Load() != 1 || c.tableBlockReads.Load() != 1 || c.bloomChecks.Load() != 0 {
			t.Fatalf("probes=%d reads=%d checks=%d", c.tableProbes.Load(), c.tableBlockReads.Load(), c.bloomChecks.Load())
		}
	})

	t.Run("out of range key counts nothing", func(t *testing.T) {
		var c counters
		for _, k := range [][]byte{[]byte("a"), []byte("z")} {
			if _, _, found, err := tb.get(k, true, &c); found || err != nil {
				t.Fatalf("found=%v err=%v", found, err)
			}
		}
		if c.tableProbes.Load() != 0 || c.tableBlockReads.Load() != 0 || c.bloomChecks.Load() != 0 {
			t.Fatal("out-of-range get changed counters")
		}
	})

	t.Run("absent in-range keys with bloom", func(t *testing.T) {
		var c counters
		for j := 0; j < 2000; j++ {
			k := []byte(fmt.Sprintf("k%06da", j%299))
			if _, _, found, err := tb.get(k, true, &c); found || err != nil {
				t.Fatalf("absent %q: found=%v err=%v", k, found, err)
			}
		}
		probes := c.tableProbes.Load()
		if probes != 2000 {
			t.Fatalf("probes = %d, want 2000", probes)
		}
		if c.bloomChecks.Load() != probes {
			t.Fatalf("bloomChecks = %d, probes = %d", c.bloomChecks.Load(), probes)
		}
		if c.bloomNegatives.Load()+c.bloomFalsePositives.Load() != c.bloomChecks.Load() {
			t.Fatalf("negatives %d + fp %d != checks %d", c.bloomNegatives.Load(), c.bloomFalsePositives.Load(), c.bloomChecks.Load())
		}
		if c.tableBlockReads.Load() != c.bloomFalsePositives.Load() {
			t.Fatalf("blockReads %d != falsePositives %d", c.tableBlockReads.Load(), c.bloomFalsePositives.Load())
		}
	})

	t.Run("absent in-range keys without bloom", func(t *testing.T) {
		var c counters
		if _, _, found, err := tb.get([]byte("k000007a"), false, &c); found || err != nil {
			t.Fatalf("found=%v err=%v", found, err)
		}
		if c.bloomChecks.Load() != 0 || c.bloomFalsePositives.Load() != 0 || c.tableBlockReads.Load() != 1 {
			t.Fatalf("checks=%d fp=%d reads=%d", c.bloomChecks.Load(), c.bloomFalsePositives.Load(), c.tableBlockReads.Load())
		}
	})

	t.Run("nil counters", func(t *testing.T) {
		if _, _, found, err := tb.get(aTKey(9), true, nil); err != nil || !found {
			t.Fatalf("found=%v err=%v", found, err)
		}
		if _, _, found, err := tb.get([]byte("k000009a"), true, nil); err != nil || found {
			t.Fatalf("found=%v err=%v", found, err)
		}
	})
}

func TestSSTWriterRules(t *testing.T) {
	dir := t.TempDir()
	path := sstFileName(dir, 3)
	w, err := newTableWriter(path, 0, 10)
	if err != nil {
		t.Fatal(err)
	}
	if err := w.add(kindPut, []byte("b"), []byte("1")); err != nil {
		t.Fatal(err)
	}
	if err := w.add(kindPut, []byte("a"), []byte("2")); err == nil {
		t.Fatal("out-of-order key accepted")
	}
	if err := w.add(kindPut, []byte("b"), []byte("3")); err == nil {
		t.Fatal("duplicate key accepted")
	}
	if err := w.add(kindPut, nil, []byte("x")); err == nil {
		t.Fatal("empty key accepted")
	}
	if err := w.add(7, []byte("c"), nil); err == nil {
		t.Fatal("invalid kind accepted")
	}
	if w.entryCount() != 1 {
		t.Fatalf("entryCount = %d, want 1", w.entryCount())
	}
	w.abort()
	if _, err := os.Stat(path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("abort left the file behind: %v", err)
	}
}

func TestSSTFinishEmptyAndAbort(t *testing.T) {
	dir := t.TempDir()
	path := sstFileName(dir, 4)
	w, err := newTableWriter(path, 0, 10)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := w.finish(); err == nil {
		t.Fatal("finish with zero entries succeeded")
	}
	if _, err := os.Stat(path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("empty finish left a file: %v", err)
	}

	path2 := sstFileName(dir, 5)
	w2, err := newTableWriter(path2, 0, 10)
	if err != nil {
		t.Fatal(err)
	}
	if err := w2.add(kindPut, []byte("a"), []byte("v")); err != nil {
		t.Fatal(err)
	}
	w2.abort()
	if _, err := os.Stat(path2); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("abort left a file: %v", err)
	}
}

// aTCorruptCopy writes a copy of the table at src with mutate applied to its bytes, and returns the new path.
func aTCorruptCopy(t *testing.T, src string, mutate func(raw []byte) []byte) string {
	t.Helper()
	raw, err := os.ReadFile(src)
	if err != nil {
		t.Fatal(err)
	}
	dst := filepath.Join(t.TempDir(), "bad.sst")
	if err := os.WriteFile(dst, mutate(raw), 0o644); err != nil {
		t.Fatal(err)
	}
	return dst
}

func TestSSTCorruption(t *testing.T) {
	src := sstFileName(t.TempDir(), 6)
	aTBuildTable(t, src, 500, 256, 10)

	t.Run("data block byte flipped", func(t *testing.T) {
		path := aTCorruptCopy(t, src, func(raw []byte) []byte {
			raw[4] ^= 0xFF // inside data block 0 (first key bytes)
			return raw
		})
		tb, err := openTable(path, 6)
		if err != nil {
			t.Fatalf("openTable should succeed: %v", err)
		}
		defer tb.unref()
		if _, _, _, err := tb.get(aTKey(0), true, nil); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("get err = %v, want ErrCorrupt", err)
		}
		it := tb.newIterator(nil)
		if it.Valid() {
			t.Fatal("iterator valid over corrupt block")
		}
		if err := it.Err(); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("iterator Err = %v, want ErrCorrupt", err)
		}
		_ = it.Close()
	})

	t.Run("footer magic flipped", func(t *testing.T) {
		path := aTCorruptCopy(t, src, func(raw []byte) []byte {
			raw[len(raw)-1] ^= 0xFF
			return raw
		})
		if _, err := openTable(path, 6); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("err = %v, want ErrCorrupt", err)
		}
	})

	t.Run("truncated to 20 bytes", func(t *testing.T) {
		path := aTCorruptCopy(t, src, func(raw []byte) []byte { return raw[:20] })
		if _, err := openTable(path, 6); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("err = %v, want ErrCorrupt", err)
		}
	})

	t.Run("index crc corrupted", func(t *testing.T) {
		path := aTCorruptCopy(t, src, func(raw []byte) []byte {
			f := aTFooter(raw)
			indexOff, indexLen := f[2], f[3]
			raw[indexOff+indexLen] ^= 0x01
			return raw
		})
		if _, err := openTable(path, 6); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("err = %v, want ErrCorrupt", err)
		}
	})

	t.Run("bloom crc corrupted", func(t *testing.T) {
		path := aTCorruptCopy(t, src, func(raw []byte) []byte {
			f := aTFooter(raw)
			bloomOff, bloomLen := f[0], f[1]
			raw[bloomOff+bloomLen] ^= 0x01
			return raw
		})
		if _, err := openTable(path, 6); !errors.Is(err, ErrCorrupt) {
			t.Fatalf("err = %v, want ErrCorrupt", err)
		}
	})

	t.Run("missing file", func(t *testing.T) {
		if _, err := openTable(filepath.Join(t.TempDir(), "absent.sst"), 9); err == nil {
			t.Fatal("missing file opened")
		}
	})
}

func TestSSTConcurrentGets(t *testing.T) {
	path := sstFileName(t.TempDir(), 8)
	const n = 2000
	aTBuildTable(t, path, n, 256, 10)
	tb := aTOpen(t, path, 8)

	var wg sync.WaitGroup
	var c counters
	for g := 0; g < 8; g++ {
		wg.Add(1)
		go func(g int) {
			defer wg.Done()
			for i := g; i < n; i += 8 {
				wantKind, want := aTEntry(i)
				v, kind, found, err := tb.get(aTKey(i), true, &c)
				if err != nil || !found || kind != wantKind || !bytes.Equal(v, want) {
					t.Errorf("goroutine %d key %d: found=%v kind=%d err=%v", g, i, found, kind, err)
					return
				}
			}
		}(g)
	}
	wg.Wait()
	if c.tableBlockReads.Load() != n {
		t.Fatalf("tableBlockReads = %d, want %d", c.tableBlockReads.Load(), n)
	}
}
