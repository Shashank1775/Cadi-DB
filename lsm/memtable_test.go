package lsm

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"sort"
	"strconv"
	"sync"
	"testing"
)

// bTApply applies one batch to m and fails the test on error.
func bTApply(t *testing.T, m *memtable, b *Batch) {
	t.Helper()
	if err := m.apply(b.data); err != nil {
		t.Fatalf("apply: %v", err)
	}
}

// bTKeys drains an internal iterator into keys and kinds.
func bTKeys(t *testing.T, it internalIterator) ([]string, []byte) {
	t.Helper()
	var keys []string
	var kinds []byte
	for ; it.Valid(); it.Next() {
		keys = append(keys, string(it.Key()))
		kinds = append(kinds, it.Kind())
	}
	if err := it.Err(); err != nil {
		t.Fatalf("iterator error: %v", err)
	}
	if err := it.Close(); err != nil {
		t.Fatalf("close: %v", err)
	}
	return keys, kinds
}

func TestMemtableBasics(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	b.Put([]byte("a"), []byte("1"))
	b.Put([]byte("b"), []byte("2"))
	b.Delete([]byte("c"))
	bTApply(t, m, b)

	if got := m.count(); got != 3 {
		t.Fatalf("count = %d, want 3", got)
	}
	if got, want := m.approxSize(), int64((1+1+32)+(1+1+32)+(1+0+32)); got != want {
		t.Fatalf("approxSize = %d, want %d", got, want)
	}
	v, kind, found := m.get([]byte("a"))
	if !found || kind != kindPut || string(v) != "1" {
		t.Fatalf("get a = (%q, %d, %v)", v, kind, found)
	}
	v, kind, found = m.get([]byte("c"))
	if !found || kind != kindDelete || len(v) != 0 {
		t.Fatalf("get tombstone c = (%q, %d, %v)", v, kind, found)
	}
	if _, _, found := m.get([]byte("zz")); found {
		t.Fatal("get zz found a missing key")
	}
	if _, _, found := m.get([]byte("aa")); found {
		t.Fatal("exact match expected: get aa must not find a")
	}
}

func TestMemtableOverwriteAccounting(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	b.Put([]byte("a"), []byte("xx"))
	bTApply(t, m, b)
	if got, want := m.approxSize(), int64(1+2+32); got != want {
		t.Fatalf("after insert size = %d, want %d", got, want)
	}

	b.Reset()
	b.Put([]byte("a"), []byte("yyyy"))
	bTApply(t, m, b)
	if got, want := m.count(), int64(1); got != want {
		t.Fatalf("count after overwrite = %d, want %d", got, want)
	}
	if got, want := m.approxSize(), int64(1+2+32+2); got != want {
		t.Fatalf("size after growing overwrite = %d, want %d", got, want)
	}

	b.Reset()
	b.Put([]byte("a"), nil)
	bTApply(t, m, b)
	v, kind, found := m.get([]byte("a"))
	if !found || kind != kindPut || v == nil || len(v) != 0 {
		t.Fatalf("empty overwrite: (%q, %d, %v)", v, kind, found)
	}
	if got, want := m.approxSize(), int64(1+0+32); got != want {
		t.Fatalf("size after shrinking overwrite = %d, want %d", got, want)
	}

	b.Reset()
	b.Delete([]byte("a"))
	bTApply(t, m, b)
	if _, kind, found := m.get([]byte("a")); !found || kind != kindDelete {
		t.Fatalf("tombstone overwrite: kind=%d found=%v", kind, found)
	}
	if got, want := m.approxSize(), int64(1+0+32); got != want {
		t.Fatalf("size after tombstone = %d, want %d", got, want)
	}
	if got := m.count(); got != 1 {
		t.Fatalf("count = %d, want 1", got)
	}
}

func TestMemtableSameBatchLaterWins(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	b.Put([]byte("a"), []byte("1"))
	b.Put([]byte("a"), []byte("2"))
	b.Delete([]byte("a"))
	bTApply(t, m, b)
	if _, kind, found := m.get([]byte("a")); !found || kind != kindDelete {
		t.Fatalf("later delete must win: kind=%d found=%v", kind, found)
	}
	if got := m.count(); got != 1 {
		t.Fatalf("count = %d, want 1", got)
	}

	b.Reset()
	b.Put([]byte("a"), []byte("3"))
	bTApply(t, m, b)
	if v, kind, _ := m.get([]byte("a")); kind != kindPut || string(v) != "3" {
		t.Fatalf("later batch put must win: (%q, %d)", v, kind)
	}
}

func TestMemtableEmptyValue(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	b.Put([]byte("k"), nil)
	bTApply(t, m, b)
	v, kind, found := m.get([]byte("k"))
	if !found || kind != kindPut || len(v) != 0 {
		t.Fatalf("empty value: (%q, %d, %v)", v, kind, found)
	}
}

func TestMemtableInvalidPayload(t *testing.T) {
	m := newMemtable()
	good := appendEntry(nil, kindPut, []byte("a"), []byte("1"))
	cases := map[string][]byte{
		"unknown kind":       {7},
		"nil":                nil,
		"valid then garbage": append(append([]byte{}, good...), 7),
		"truncated":          good[:len(good)-1],
	}
	for name, payload := range cases {
		err := m.apply(payload)
		if !errors.Is(err, ErrCorrupt) {
			t.Fatalf("%s: err = %v, want ErrCorrupt", name, err)
		}
	}
	if m.count() != 0 || m.approxSize() != 0 {
		t.Fatalf("invalid payload changed memtable: count=%d size=%d", m.count(), m.approxSize())
	}
	if _, _, found := m.get([]byte("a")); found {
		t.Fatal("invalid payload partially applied")
	}
}

func TestMemtableIterator(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	for i := 0; i < 10; i++ {
		if i == 5 {
			b.Delete([]byte(fmt.Sprintf("k%02d", i)))
			continue
		}
		b.Put([]byte(fmt.Sprintf("k%02d", i)), []byte("v"))
	}
	bTApply(t, m, b)

	keys, kinds := bTKeys(t, m.newIterator(nil))
	if len(keys) != 10 {
		t.Fatalf("iterated %d keys, want 10: %v", len(keys), keys)
	}
	for i, k := range keys {
		if k != fmt.Sprintf("k%02d", i) {
			t.Fatalf("key %d = %q", i, k)
		}
		wantKind := kindPut
		if i == 5 {
			wantKind = kindDelete
		}
		if kinds[i] != wantKind {
			t.Fatalf("kind of %s = %d, want %d", k, kinds[i], wantKind)
		}
	}

	keys, _ = bTKeys(t, m.newIterator([]byte("k035")))
	if len(keys) == 0 || keys[0] != "k04" || len(keys) != 6 {
		t.Fatalf("start at absent k035: %v", keys)
	}
	keys, _ = bTKeys(t, m.newIterator([]byte("k07")))
	if len(keys) != 3 || keys[0] != "k07" {
		t.Fatalf("start at k07: %v", keys)
	}
	keys, _ = bTKeys(t, m.newIterator([]byte("zzz")))
	if len(keys) != 0 {
		t.Fatalf("start past end: %v", keys)
	}

	it := m.newIterator(nil)
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
	if err := it.Close(); err != nil {
		t.Fatal("second Close must be nil:", err)
	}
	if it.Valid() {
		t.Fatal("iterator valid after Close")
	}
	if it.Err() != nil {
		t.Fatal("memIterator Err must be nil")
	}
}

func TestMemtableEmptyIterator(t *testing.T) {
	m := newMemtable()
	if keys, _ := bTKeys(t, m.newIterator(nil)); len(keys) != 0 {
		t.Fatalf("empty memtable yielded %v", keys)
	}
	if entries, truncated, next := m.collect(nil, nil, 5); len(entries) != 0 || truncated || next != nil {
		t.Fatalf("collect on empty: %v %v %q", entries, truncated, next)
	}
}

func TestMemtableCollect(t *testing.T) {
	m := newMemtable()
	b := NewBatch()
	for i := 0; i < 10; i++ {
		b.Put([]byte(fmt.Sprintf("k%02d", i)), []byte(fmt.Sprintf("v%02d", i)))
	}
	b.Delete([]byte("k03"))
	bTApply(t, m, b)

	keysOf := func(es []memEntry) []string {
		var out []string
		for _, e := range es {
			out = append(out, string(e.key))
		}
		return out
	}
	eq := func(a, b []string) bool {
		if len(a) != len(b) {
			return false
		}
		for i := range a {
			if a[i] != b[i] {
				return false
			}
		}
		return true
	}

	// All, unbounded, not truncated.
	es, tr, nx := m.collect(nil, nil, 100)
	if tr || nx != nil || len(es) != 10 {
		t.Fatalf("all: len=%d truncated=%v next=%q", len(es), tr, nx)
	}
	if es[3].kind != kindDelete || len(es[3].value) != 0 {
		t.Fatalf("tombstone not returned as such: %+v", es[3])
	}

	// End cuts the range: k03..k06 exclusive of k07.
	es, tr, _ = m.collect([]byte("k03"), []byte("k07"), 10)
	if want := []string{"k03", "k04", "k05", "k06"}; !eq(keysOf(es), want) || tr {
		t.Fatalf("end bound: %v truncated=%v", keysOf(es), tr)
	}

	// Truncated with more remaining.
	es, tr, nx = m.collect(nil, nil, 4)
	if want := []string{"k00", "k01", "k02", "k03"}; !eq(keysOf(es), want) || !tr || string(nx) != "k04" {
		t.Fatalf("truncated: %v %v %q", keysOf(es), tr, nx)
	}

	// Exactly max remaining: not truncated.
	es, tr, nx = m.collect(nil, nil, 10)
	if len(es) != 10 || tr || nx != nil {
		t.Fatalf("exact max: len=%d truncated=%v next=%q", len(es), tr, nx)
	}

	// Start in the middle with exactly max remaining.
	es, tr, nx = m.collect([]byte("k05"), nil, 5)
	if want := []string{"k05", "k06", "k07", "k08", "k09"}; !eq(keysOf(es), want) || tr || nx != nil {
		t.Fatalf("middle exact: %v %v %q", keysOf(es), tr, nx)
	}
	es, tr, nx = m.collect([]byte("k05"), nil, 4)
	if want := []string{"k05", "k06", "k07", "k08"}; !eq(keysOf(es), want) || !tr || string(nx) != "k09" {
		t.Fatalf("middle truncated: %v %v %q", keysOf(es), tr, nx)
	}

	// Truncation inside an end-bounded range reports the next in-range key only.
	es, tr, nx = m.collect([]byte("k03"), []byte("k06"), 2)
	if want := []string{"k03", "k04"}; !eq(keysOf(es), want) || !tr || string(nx) != "k05" {
		t.Fatalf("bounded truncated: %v %v %q", keysOf(es), tr, nx)
	}

	// Start past every key.
	es, tr, nx = m.collect([]byte("zz"), nil, 3)
	if len(es) != 0 || tr || nx != nil {
		t.Fatalf("start past end: %v %v %q", keysOf(es), tr, nx)
	}
}

func TestMemtableRandomSorted(t *testing.T) {
	m := newMemtable()
	rnd := rand.New(rand.NewSource(42))
	want := map[string]string{}
	for i := 0; i < 10000; i++ {
		k := strconv.Itoa(rnd.Intn(1000000000))
		v := strconv.Itoa(i)
		b := NewBatch()
		b.Put([]byte(k), []byte(v))
		bTApply(t, m, b)
		want[k] = v
	}
	keys := make([]string, 0, len(want))
	for k := range want {
		keys = append(keys, k)
	}
	sort.Strings(keys)

	if got := m.count(); got != int64(len(keys)) {
		t.Fatalf("count = %d, want %d", got, len(keys))
	}
	es, tr, _ := m.collect(nil, nil, len(keys)+1)
	if tr || len(es) != len(keys) {
		t.Fatalf("collect returned %d entries (truncated=%v), want %d", len(es), tr, len(keys))
	}
	for i, e := range es {
		if string(e.key) != keys[i] || string(e.value) != want[keys[i]] {
			t.Fatalf("entry %d = (%s, %s), want (%s, %s)", i, e.key, e.value, keys[i], want[keys[i]])
		}
	}
	got, _ := bTKeys(t, m.newIterator(nil))
	if len(got) != len(keys) {
		t.Fatalf("iterator yielded %d keys, want %d", len(got), len(keys))
	}
	for i := range got {
		if got[i] != keys[i] {
			t.Fatalf("iterator key %d = %s, want %s", i, got[i], keys[i])
		}
	}
	for _, k := range keys[:200] {
		v, kind, found := m.get([]byte(k))
		if !found || kind != kindPut || string(v) != want[k] {
			t.Fatalf("get %s = (%q, %d, %v)", k, v, kind, found)
		}
	}
}

func TestMemtableConcurrent(t *testing.T) {
	m := newMemtable()
	const batches = 2000
	stop := make(chan struct{})
	var writerDone sync.WaitGroup
	writerDone.Add(1)
	go func() {
		defer writerDone.Done()
		defer close(stop)
		for i := 1; i <= batches; i++ {
			v := []byte(strconv.Itoa(i))
			b := NewBatch()
			b.Put([]byte("pA"), v)
			b.Put([]byte("pB"), v)
			b.Put([]byte("c"+fmt.Sprintf("%05d", i%500)), v)
			if err := m.apply(b.data); err != nil {
				t.Errorf("apply: %v", err)
				return
			}
		}
	}()

	var readers sync.WaitGroup
	for r := 0; r < 4; r++ {
		readers.Add(1)
		go func(r int) {
			defer readers.Done()
			for {
				select {
				case <-stop:
					return
				default:
				}
				// Batch atomicity: pA and pB always hold the same version.
				es, _, _ := m.collect([]byte("p"), []byte("q"), 10)
				if len(es) == 2 && !bytes.Equal(es[0].value, es[1].value) {
					t.Errorf("reader %d saw partial batch: %s=%s %s=%s", r, es[0].key, es[0].value, es[1].key, es[1].value)
					return
				}
				_, _, _ = m.get([]byte("c00001"))
				it := m.newIterator(nil)
				for ; it.Valid(); it.Next() {
					_ = it.Key()
					_ = it.Value()
				}
				_ = it.Close()
			}
		}(r)
	}
	writerDone.Wait()
	readers.Wait()

	v, _, found := m.get([]byte("pA"))
	if !found || string(v) != strconv.Itoa(batches) {
		t.Fatalf("final pA = %q found=%v", v, found)
	}
}
