package lsm

import "bytes"

// sliceIterator iterates a fixed, already ascending slice of memEntry values.
type sliceIterator struct {
	entries []memEntry
	pos     int
	closed  bool
}

// newSliceIterator returns an iterator over entries in the given order.
func newSliceIterator(entries []memEntry) internalIterator {
	return &sliceIterator{entries: entries}
}

func (it *sliceIterator) Valid() bool { return !it.closed && it.pos < len(it.entries) }

func (it *sliceIterator) Key() []byte {
	if !it.Valid() {
		return nil
	}
	return it.entries[it.pos].key
}

func (it *sliceIterator) Value() []byte {
	if !it.Valid() {
		return nil
	}
	return it.entries[it.pos].value
}

func (it *sliceIterator) Kind() byte {
	if !it.Valid() {
		return 0
	}
	return it.entries[it.pos].kind
}

func (it *sliceIterator) Next() {
	if it.Valid() {
		it.pos++
	}
}

func (it *sliceIterator) Err() error { return nil }

func (it *sliceIterator) Close() error {
	it.closed = true
	return nil
}

// mergeIterator merges several sorted children into one sorted stream. children[0] is the
// newest source; for equal keys the lowest-index child wins. Each distinct key is yielded
// once; tombstones are yielded (callers skip them).
type mergeIterator struct {
	children []internalIterator
	heap     []int // indexes of valid children, min-heap ordered by (Key, index)
	err      error // first child error seen
	closed   bool
	closeRes error
}

// newMergeIterator builds a merge iterator over children. Ownership of the children passes
// to the merge iterator: Close closes every one of them.
func newMergeIterator(children []internalIterator) internalIterator {
	it := &mergeIterator{children: children}
	for i, c := range children {
		if c.Valid() {
			it.heap = append(it.heap, i)
		} else if err := c.Err(); err != nil && it.err == nil {
			it.err = err
		}
	}
	for i := len(it.heap)/2 - 1; i >= 0; i-- {
		it.down(i)
	}
	return it
}

// less reports whether heap position i orders before heap position j.
func (it *mergeIterator) less(i, j int) bool {
	a, b := it.heap[i], it.heap[j]
	c := bytes.Compare(it.children[a].Key(), it.children[b].Key())
	return c < 0 || (c == 0 && a < b)
}

// down sifts the element at heap position i towards the leaves.
func (it *mergeIterator) down(i int) {
	n := len(it.heap)
	for {
		l := 2*i + 1
		if l >= n {
			return
		}
		m := l
		if r := l + 1; r < n && it.less(r, l) {
			m = r
		}
		if !it.less(m, i) {
			return
		}
		it.heap[i], it.heap[m] = it.heap[m], it.heap[i]
		i = m
	}
}

// pop removes the heap top.
func (it *mergeIterator) pop() {
	n := len(it.heap) - 1
	it.heap[0] = it.heap[n]
	it.heap = it.heap[:n]
	if n > 0 {
		it.down(0)
	}
}

func (it *mergeIterator) Valid() bool { return it.err == nil && len(it.heap) > 0 }

func (it *mergeIterator) Key() []byte {
	if !it.Valid() {
		return nil
	}
	return it.children[it.heap[0]].Key()
}

func (it *mergeIterator) Value() []byte {
	if !it.Valid() {
		return nil
	}
	return it.children[it.heap[0]].Value()
}

func (it *mergeIterator) Kind() byte {
	if !it.Valid() {
		return 0
	}
	return it.children[it.heap[0]].Kind()
}

// Next advances past the current key in every child that holds it.
func (it *mergeIterator) Next() {
	if !it.Valid() {
		return
	}
	cur := it.children[it.heap[0]].Key()
	for len(it.heap) > 0 && bytes.Equal(it.children[it.heap[0]].Key(), cur) {
		c := it.children[it.heap[0]]
		c.Next()
		if c.Valid() {
			it.down(0)
			continue
		}
		if err := c.Err(); err != nil && it.err == nil {
			it.err = err
		}
		it.pop()
	}
}

func (it *mergeIterator) Err() error { return it.err }

// Close closes every child exactly once and returns the first error (recorded child error
// first, then close errors). Repeated calls return the same result.
func (it *mergeIterator) Close() error {
	if it.closed {
		return it.closeRes
	}
	it.closed = true
	first := it.err
	for _, c := range it.children {
		if err := c.Close(); err != nil && first == nil {
			first = err
		}
	}
	it.heap = nil
	it.closeRes = first
	return first
}
