package lsm

import (
	"fmt"
	"reflect"
	"sort"
	"strings"
	"testing"
)

// cTKeysOf returns the keys of items as strings.
func cTKeysOf(items []KV) []string {
	out := make([]string, 0, len(items))
	for _, it := range items {
		out = append(out, string(it.Key))
	}
	return out
}

// cTPageAll follows next from Start until the range is exhausted and returns every key/value.
func cTPageAll(t *testing.T, db *DB, opts ScanOptions) (keys, vals []string) {
	t.Helper()
	keys = []string{}
	vals = []string{}
	for iter := 0; ; iter++ {
		if iter > 100000 {
			t.Fatalf("pagination did not terminate")
		}
		items, next, err := db.Scan(opts)
		if err != nil {
			t.Fatalf("Scan(%+v): %v", opts, err)
		}
		for _, it := range items {
			keys = append(keys, string(it.Key))
			vals = append(vals, string(it.Value))
		}
		if next == nil {
			return keys, vals
		}
		opts.Start = next
	}
}

func TestScanBounds(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})
	all := []string{"a", "ab", "a\xff", "a\xffz", "b", "b\xff\xff", "c", "\xff", "\xff\xff"}
	b := NewBatch()
	for _, k := range all {
		b.Put([]byte(k), []byte("v"))
	}
	cTMust(t, db.Write(b), "Write")

	cases := []struct {
		name string
		opts ScanOptions
		want []string
	}{
		{"all", ScanOptions{}, all},
		{"start inclusive", ScanOptions{Start: []byte("b")}, []string{"b", "b\xff\xff", "c", "\xff", "\xff\xff"}},
		{"end exclusive", ScanOptions{Start: []byte("a"), End: []byte("b")}, []string{"a", "ab", "a\xff", "a\xffz"}},
		{"prefix a", ScanOptions{Prefix: []byte("a")}, []string{"a", "ab", "a\xff", "a\xffz"}},
		{"prefix a\\xff", ScanOptions{Prefix: []byte("a\xff")}, []string{"a\xff", "a\xffz"}},
		{"prefix b with start ab", ScanOptions{Prefix: []byte("b"), Start: []byte("ab")}, []string{"b", "b\xff\xff"}},
		{"prefix a with end a\\xff", ScanOptions{Prefix: []byte("a"), End: []byte("a\xff")}, []string{"a", "ab"}},
		{"prefix \\xff (successor unbounded)", ScanOptions{Prefix: []byte("\xff")}, []string{"\xff", "\xff\xff"}},
		{"prefix \\xff\\xff", ScanOptions{Prefix: []byte("\xff\xff")}, []string{"\xff\xff"}},
		{"prefix no match", ScanOptions{Prefix: []byte("zz")}, []string{}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			items, next, err := db.Scan(tc.opts)
			if err != nil {
				t.Fatalf("Scan: %v", err)
			}
			if items == nil {
				t.Fatalf("items is nil")
			}
			got := cTKeysOf(items)
			if !reflect.DeepEqual(got, tc.want) {
				t.Fatalf("keys = %q, want %q", got, tc.want)
			}
			if next != nil {
				t.Fatalf("next = %q, want nil (range exhausted)", next)
			}
		})
	}

	t.Run("start >= end is empty", func(t *testing.T) {
		items, next, err := db.Scan(ScanOptions{Start: []byte("c"), End: []byte("b")})
		if err != nil || items == nil || len(items) != 0 || next != nil {
			t.Fatalf("items=%v next=%v err=%v", items, next, err)
		}
		items, next, err = db.Scan(ScanOptions{Start: []byte("c"), End: []byte("c")})
		if err != nil || items == nil || len(items) != 0 || next != nil {
			t.Fatalf("equal bounds: items=%v next=%v err=%v", items, next, err)
		}
	})
}

func TestScanEmptyDB(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})
	items, next, err := db.Scan(ScanOptions{})
	if err != nil {
		t.Fatalf("Scan: %v", err)
	}
	if items == nil || len(items) != 0 {
		t.Fatalf("items = %#v, want empty non-nil", items)
	}
	if next != nil {
		t.Fatalf("next = %q, want nil", next)
	}
}

func TestScanLimit(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{})

	for start := 0; start < 10050; start += 1000 {
		b := NewBatch()
		for i := start; i < start+1000 && i < 10050; i++ {
			b.Put([]byte(fmt.Sprintf("k%06d", i)), []byte("v"))
		}
		cTMust(t, db.Write(b), "Write")
	}

	items, next, err := db.Scan(ScanOptions{})
	cTMust(t, err, "Scan default")
	if len(items) != DefaultScanLimit || next == nil {
		t.Fatalf("default limit: %d items, next nil=%v", len(items), next == nil)
	}

	items, next, err = db.Scan(ScanOptions{Limit: 20000})
	cTMust(t, err, "Scan clamped")
	if len(items) != MaxScanLimit || next == nil {
		t.Fatalf("clamped limit: %d items, next nil=%v", len(items), next == nil)
	}

	items, _, err = db.Scan(ScanOptions{Limit: 3, KeysOnly: true})
	cTMust(t, err, "Scan keys only")
	if len(items) != 3 {
		t.Fatalf("keys only: %d items", len(items))
	}
	for _, it := range items {
		if it.Value != nil {
			t.Fatalf("KeysOnly returned a value for %q", it.Key)
		}
	}
}

func TestScanTombstonesHidden(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{DisableAutoCompaction: true})

	for i := 0; i < 100; i++ {
		cTMust(t, db.Put(cTKey(i), []byte("v")), "Put")
	}
	cTMust(t, db.Flush(), "Flush")

	// Tombstones in a newer table shadow live values in an older one.
	for i := 0; i < 100; i += 3 {
		cTMust(t, db.Delete(cTKey(i)), "Delete")
	}
	cTMust(t, db.Flush(), "Flush 2")

	// Tombstones still in the active memtable.
	for i := 0; i < 100; i += 5 {
		cTMust(t, db.Delete(cTKey(i)), "Delete mem")
	}

	var want []string
	for i := 0; i < 100; i++ {
		if i%3 != 0 && i%5 != 0 {
			want = append(want, string(cTKey(i)))
		}
	}
	items, next, err := db.Scan(ScanOptions{Limit: 1000})
	cTMust(t, err, "Scan")
	if next != nil {
		t.Fatalf("next = %q, want nil", next)
	}
	if got := cTKeysOf(items); !reflect.DeepEqual(got, want) {
		t.Fatalf("live keys = %d, want %d; got %q", len(got), len(want), got)
	}
	for _, it := range items {
		if string(it.Value) != "v" {
			t.Fatalf("value for %q = %q", it.Key, it.Value)
		}
	}
}

func TestScanPaginationAcrossSources(t *testing.T) {
	// Small memtables and no compaction spread keys over many tables and immutables.
	db := cTOpen(t, t.TempDir(), Options{MemtableSize: 4 << 10, DisableAutoCompaction: true})

	const n = 200
	key := func(i int) string { return fmt.Sprintf("k%03d", i) }
	model := make(map[string]string)
	for i := 0; i < n; i++ {
		model[key(i)] = "base"
		cTMust(t, db.Put([]byte(key(i)), []byte("base")), "Put base")
	}
	cTMust(t, db.Flush(), "Flush")

	for i := 0; i < n; i++ {
		switch {
		case i%7 == 0:
			model[key(i)] = fmt.Sprintf("new%d", i)
			cTMust(t, db.Put([]byte(key(i)), []byte(model[key(i)])), "Put new")
		case i%11 == 0:
			delete(model, key(i))
			cTMust(t, db.Delete([]byte(key(i))), "Delete")
		}
	}

	var wantKeys, wantVals []string
	for k := range model {
		wantKeys = append(wantKeys, k)
	}
	sort.Strings(wantKeys)
	for _, k := range wantKeys {
		wantVals = append(wantVals, model[k])
	}

	keys, vals := cTPageAll(t, db, ScanOptions{Limit: 7})
	if !reflect.DeepEqual(keys, wantKeys) {
		t.Fatalf("paged keys mismatch: got %d, want %d\n got=%q\nwant=%q", len(keys), len(wantKeys), keys, wantKeys)
	}
	if !reflect.DeepEqual(vals, wantVals) {
		t.Fatalf("paged values mismatch")
	}

	// Same with a prefix; keys k00x..k01x only.
	var pKeys, pVals []string
	for i, k := range wantKeys {
		if strings.HasPrefix(k, "k01") {
			pKeys = append(pKeys, k)
			pVals = append(pVals, wantVals[i])
		}
	}
	keys, vals = cTPageAll(t, db, ScanOptions{Prefix: []byte("k01"), Limit: 7})
	if !reflect.DeepEqual(keys, pKeys) || !reflect.DeepEqual(vals, pVals) {
		t.Fatalf("prefix paging mismatch: got %q want %q", keys, pKeys)
	}
}

func TestScanTruncatedMemtableCopy(t *testing.T) {
	db := cTOpen(t, t.TempDir(), Options{DisableAutoCompaction: true})

	key := func(i int) string { return fmt.Sprintf("t%04d", i) }
	for i := 0; i < 400; i++ {
		cTMust(t, db.Put([]byte(key(i)), []byte("v")), "Put")
	}
	cTMust(t, db.Flush(), "Flush")

	// The active memtable now holds 50 tombstones ahead of the live keys in the table.
	for i := 0; i < 60; i++ {
		cTMust(t, db.Delete([]byte(key(i))), "Delete")
	}
	cTMust(t, db.Put([]byte(key(200)), []byte("new")), "Put overwrite")

	var want, wantVals []string
	for i := 60; i < 400; i++ {
		want = append(want, key(i))
		if i == 200 {
			wantVals = append(wantVals, "new")
		} else {
			wantVals = append(wantVals, "v")
		}
	}

	keys, vals := cTPageAll(t, db, ScanOptions{Limit: 5})
	if !reflect.DeepEqual(keys, want) {
		t.Fatalf("paged keys: got %d, want %d", len(keys), len(want))
	}
	if !reflect.DeepEqual(vals, wantVals) {
		t.Fatalf("paged values mismatch")
	}
}
