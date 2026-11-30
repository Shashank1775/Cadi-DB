package lsm

import (
	"errors"
	"testing"
)

// bTEntry builds a memEntry for tests (tombstones get an empty value).
func bTEntry(key string, kind byte, value string) memEntry {
	if kind == kindDelete {
		value = ""
	}
	return memEntry{key: []byte(key), value: []byte(value), kind: kind}
}

// bTCountIter wraps an iterator and counts Close calls; err is returned by Err once the
// wrapped iterator is exhausted (or immediately when the wrapper is built with an error only).
type bTCountIter struct {
	inner  internalIterator
	err    error
	closes int
}

func (c *bTCountIter) Valid() bool   { return c.inner.Valid() }
func (c *bTCountIter) Key() []byte   { return c.inner.Key() }
func (c *bTCountIter) Value() []byte { return c.inner.Value() }
func (c *bTCountIter) Kind() byte    { return c.inner.Kind() }
func (c *bTCountIter) Next()         { c.inner.Next() }
func (c *bTCountIter) Err() error {
	if c.inner.Valid() {
		return nil
	}
	if c.err != nil {
		return c.err
	}
	return c.inner.Err()
}
func (c *bTCountIter) Close() error {
	c.closes++
	return c.inner.Close()
}

// bTMergeAll drains a merge iterator into parallel key/value/kind slices.
func bTMergeAll(t *testing.T, it internalIterator) (keys, values []string, kinds []byte) {
	t.Helper()
	for ; it.Valid(); it.Next() {
		keys = append(keys, string(it.Key()))
		values = append(values, string(it.Value()))
		kinds = append(kinds, it.Kind())
	}
	return keys, values, kinds
}

func TestSliceIterBasics(t *testing.T) {
	it := newSliceIterator([]memEntry{
		bTEntry("a", kindPut, "1"),
		bTEntry("b", kindDelete, ""),
		bTEntry("c", kindPut, "3"),
	})
	keys, values, kinds := bTMergeAll(t, it)
	if len(keys) != 3 || keys[0] != "a" || keys[2] != "c" {
		t.Fatalf("keys = %v", keys)
	}
	if values[0] != "1" || values[2] != "3" || kinds[1] != kindDelete {
		t.Fatalf("values=%v kinds=%v", values, kinds)
	}
	if it.Err() != nil {
		t.Fatal("slice iterator Err must be nil")
	}
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
	if err := it.Close(); err != nil {
		t.Fatal("second Close must be nil:", err)
	}
	if it.Valid() {
		t.Fatal("valid after Close")
	}
}

func TestSliceIterEmpty(t *testing.T) {
	it := newSliceIterator(nil)
	if it.Valid() {
		t.Fatal("empty slice iterator is valid")
	}
	if it.Key() != nil || it.Value() != nil {
		t.Fatal("Key/Value on invalid iterator must be nil")
	}
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestMergeIterPrecedenceAndOrder(t *testing.T) {
	newest := newSliceIterator([]memEntry{
		bTEntry("a", kindPut, "0"),
		bTEntry("c", kindDelete, ""),
	})
	middle := newSliceIterator([]memEntry{
		bTEntry("a", kindPut, "1"),
		bTEntry("b", kindPut, "1"),
		bTEntry("d", kindPut, "1"),
	})
	oldest := newSliceIterator([]memEntry{
		bTEntry("a", kindDelete, ""),
		bTEntry("b", kindPut, "old"),
		bTEntry("c", kindPut, "old"),
		bTEntry("e", kindPut, "2"),
	})
	it := newMergeIterator([]internalIterator{newest, middle, oldest})
	keys, values, kinds := bTMergeAll(t, it)

	wantKeys := []string{"a", "b", "c", "d", "e"}
	wantValues := []string{"0", "1", "", "1", "2"}
	wantKinds := []byte{kindPut, kindPut, kindDelete, kindPut, kindPut}
	if len(keys) != len(wantKeys) {
		t.Fatalf("keys = %v, want %v", keys, wantKeys)
	}
	for i := range wantKeys {
		if keys[i] != wantKeys[i] || values[i] != wantValues[i] || kinds[i] != wantKinds[i] {
			t.Fatalf("entry %d = (%s, %q, %d), want (%s, %q, %d)",
				i, keys[i], values[i], kinds[i], wantKeys[i], wantValues[i], wantKinds[i])
		}
	}
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestMergeIterEmptyChildren(t *testing.T) {
	it := newMergeIterator(nil)
	if it.Valid() || it.Err() != nil {
		t.Fatal("merge of no children must be invalid with nil error")
	}
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}

	it = newMergeIterator([]internalIterator{
		newSliceIterator(nil),
		newSliceIterator(nil),
		newSliceIterator(nil),
	})
	if it.Valid() || it.Err() != nil {
		t.Fatal("all-empty merge must be invalid with nil error")
	}
	it.Next()
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestMergeIterChildError(t *testing.T) {
	boom := errors.New("boom")

	// A child that fails before yielding anything.
	it := newMergeIterator([]internalIterator{
		newSliceIterator([]memEntry{bTEntry("a", kindPut, "1")}),
		&bTCountIter{inner: newSliceIterator(nil), err: boom},
	})
	if it.Valid() {
		t.Fatal("merge with failed child must not be valid")
	}
	if !errors.Is(it.Err(), boom) {
		t.Fatalf("Err = %v, want boom", it.Err())
	}
	if err := it.Close(); !errors.Is(err, boom) {
		t.Fatalf("Close = %v, want boom", err)
	}

	// A child that fails after yielding entries: the stream stops and Err reports it.
	it = newMergeIterator([]internalIterator{
		&bTCountIter{inner: newSliceIterator([]memEntry{bTEntry("a", kindPut, "1"), bTEntry("b", kindPut, "2")}), err: boom},
	})
	keys, _, _ := bTMergeAll(t, it)
	if len(keys) != 2 {
		t.Fatalf("yielded %v before error, want 2 entries", keys)
	}
	if !errors.Is(it.Err(), boom) {
		t.Fatalf("Err after exhaustion = %v, want boom", it.Err())
	}
	if it.Valid() {
		t.Fatal("valid after error")
	}
	if err := it.Close(); !errors.Is(err, boom) {
		t.Fatalf("Close = %v, want boom", err)
	}
}

func TestMergeIterCloseOnce(t *testing.T) {
	a := &bTCountIter{inner: newSliceIterator([]memEntry{bTEntry("a", kindPut, "1")})}
	b := &bTCountIter{inner: newSliceIterator([]memEntry{bTEntry("a", kindPut, "2"), bTEntry("b", kindPut, "2")})}
	c := &bTCountIter{inner: newSliceIterator(nil)}
	it := newMergeIterator([]internalIterator{a, b, c})
	it.Next() // partially consumed; exhausted children must be closed too
	if err := it.Close(); err != nil {
		t.Fatal(err)
	}
	if err := it.Close(); err != nil {
		t.Fatal("second Close must be nil:", err)
	}
	if a.closes != 1 || b.closes != 1 || c.closes != 1 {
		t.Fatalf("close counts = %d %d %d, want 1 1 1", a.closes, b.closes, c.closes)
	}
	if it.Valid() {
		t.Fatal("valid after Close")
	}
}
