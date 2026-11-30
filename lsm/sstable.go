package lsm

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"sort"
)

const (
	sstDefaultBlockSize = 4096
	sstWriteBufSize     = 64 << 10
)

// tableWriter builds one SSTable file (see docs/FORMAT.md). It is not safe for concurrent use.
//
// state: 0 = open, 1 = finished successfully, 2 = aborted or failed.
type tableWriter struct {
	path      string
	f         *os.File
	bw        *bufio.Writer
	blockSize int
	bloomBits int // 0 => no filter
	block     []byte
	index     []blockHandle
	offset    uint64 // bytes written so far
	count     int64
	smallest  []byte
	lastKey   []byte // private copy of the last added key
	hashes    []uint64
	err       error // sticky write error
	state     int
}

// newTableWriter creates path (truncating any existing file). blockSize <= 0 means 4096;
// bloomBitsPerKey <= 0 means no filter.
func newTableWriter(path string, blockSize, bloomBitsPerKey int) (*tableWriter, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
	if err != nil {
		return nil, err
	}
	if blockSize <= 0 {
		blockSize = sstDefaultBlockSize
	}
	if bloomBitsPerKey < 0 {
		bloomBitsPerKey = 0
	}
	return &tableWriter{
		path:      path,
		f:         f,
		bw:        bufio.NewWriterSize(f, sstWriteBufSize),
		blockSize: blockSize,
		bloomBits: bloomBitsPerKey,
	}, nil
}

// add appends one entry. Keys must be non-empty and strictly ascending. The key and value
// are copied, so callers may reuse their buffers. A failed add leaves the writer unchanged,
// except for write errors, which are sticky.
func (w *tableWriter) add(kind byte, key, value []byte) error {
	if w.state != 0 {
		return errors.New("lsm: sstable writer is already finished or aborted")
	}
	if w.err != nil {
		return w.err
	}
	if kind != kindPut && kind != kindDelete {
		return fmt.Errorf("lsm: sstable: invalid entry kind %d", kind)
	}
	if len(key) == 0 {
		return ErrEmptyKey
	}
	if w.count > 0 && bytes.Compare(key, w.lastKey) <= 0 {
		return fmt.Errorf("lsm: sstable: key %q is not greater than the previous key", key)
	}
	if w.count == 0 {
		w.smallest = copyBytes(key)
	}
	w.block = appendEntry(w.block, kind, key, value)
	w.lastKey = append(w.lastKey[:0], key...)
	if w.bloomBits > 0 {
		w.hashes = append(w.hashes, bloomHash(key))
	}
	w.count++
	if len(w.block) >= w.blockSize {
		if err := w.flushBlock(); err != nil {
			w.err = err
			return err
		}
	}
	return nil
}

// entryCount returns the number of entries added so far.
func (w *tableWriter) entryCount() int64 { return w.count }

// finish writes the bloom block, index and footer, syncs and closes the file, and returns the
// total file size. On any error the file is removed and the writer is aborted. An SSTable with
// zero entries is never written.
func (w *tableWriter) finish() (int64, error) {
	if w.state != 0 {
		return 0, errors.New("lsm: sstable writer is already finished or aborted")
	}
	if w.count == 0 {
		w.abort()
		return 0, errors.New("lsm: sstable: refusing to write an empty table")
	}
	size, err := w.finishLocked()
	if err != nil {
		w.abort()
		return 0, err
	}
	w.state = 1
	return size, nil
}

func (w *tableWriter) finishLocked() (int64, error) {
	if len(w.block) > 0 {
		if err := w.flushBlock(); err != nil {
			return 0, err
		}
	}
	var bloomOff, bloomLen uint64
	if w.bloomBits > 0 {
		filter := buildBloom(w.hashes, w.bloomBits)
		bloomOff = w.offset
		if err := w.writeChecked(filter); err != nil {
			return 0, err
		}
		bloomLen = uint64(len(filter))
	}
	indexOff := w.offset
	index := sstEncodeIndex(w.smallest, w.index)
	if err := w.writeChecked(index); err != nil {
		return 0, err
	}
	indexLen := uint64(len(index))

	var foot [footerSize]byte
	le := binary.LittleEndian
	le.PutUint64(foot[0:], bloomOff)
	le.PutUint64(foot[8:], bloomLen)
	le.PutUint64(foot[16:], indexOff)
	le.PutUint64(foot[24:], indexLen)
	le.PutUint64(foot[32:], uint64(w.count))
	le.PutUint64(foot[40:], tableMagic)
	if _, err := w.bw.Write(foot[:]); err != nil {
		return 0, err
	}
	w.offset += footerSize
	if err := w.bw.Flush(); err != nil {
		return 0, err
	}
	if err := w.f.Sync(); err != nil {
		return 0, err
	}
	if err := w.f.Close(); err != nil {
		return 0, err
	}
	return int64(w.offset), nil
}

// abort closes the file and removes it. It does nothing after a successful finish and is
// safe to call after an error.
func (w *tableWriter) abort() {
	if w.state == 1 {
		return
	}
	w.state = 2
	if w.f != nil {
		_ = w.f.Close()
	}
	_ = os.Remove(w.path)
}

// writeChecked writes data followed by its CRC-32C (u32 LE).
func (w *tableWriter) writeChecked(data []byte) error {
	if _, err := w.bw.Write(data); err != nil {
		return err
	}
	var c [4]byte
	binary.LittleEndian.PutUint32(c[:], crc32c(data))
	if _, err := w.bw.Write(c[:]); err != nil {
		return err
	}
	w.offset += uint64(len(data)) + 4
	return nil
}

// flushBlock writes the pending data block and records its index handle.
func (w *tableWriter) flushBlock() error {
	off := w.offset
	if err := w.writeChecked(w.block); err != nil {
		return err
	}
	w.index = append(w.index, blockHandle{
		lastKey: copyBytes(w.lastKey),
		offset:  off,
		length:  uint64(len(w.block)),
	})
	w.block = w.block[:0]
	return nil
}

// sstEncodeIndex encodes the index block (see docs/FORMAT.md) without its CRC.
func sstEncodeIndex(smallest []byte, handles []blockHandle) []byte {
	b := binary.AppendUvarint(nil, uint64(len(smallest)))
	b = append(b, smallest...)
	b = binary.AppendUvarint(b, uint64(len(handles)))
	for _, h := range handles {
		b = binary.AppendUvarint(b, uint64(len(h.lastKey)))
		b = append(b, h.lastKey...)
		b = binary.AppendUvarint(b, h.offset)
		b = binary.AppendUvarint(b, h.length)
	}
	return b
}

// openTable opens and validates an SSTable file. The returned table holds refs == 1 and keeps
// its file open until the last unref. Format or checksum failures wrap ErrCorrupt.
func openTable(path string, num uint64) (*table, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	t, err := sstOpenFile(f, path, num)
	if err != nil {
		_ = f.Close()
		return nil, err
	}
	return t, nil
}

func sstOpenFile(f *os.File, path string, num uint64) (*table, error) {
	st, err := f.Stat()
	if err != nil {
		return nil, err
	}
	size := st.Size()
	if size < footerSize {
		return nil, sstCorrupt(path, "file smaller than footer")
	}
	var foot [footerSize]byte
	if _, err := f.ReadAt(foot[:], size-footerSize); err != nil {
		return nil, sstIOErr(path, "footer", err)
	}
	le := binary.LittleEndian
	bloomOff := le.Uint64(foot[0:])
	bloomLen := le.Uint64(foot[8:])
	indexOff := le.Uint64(foot[16:])
	indexLen := le.Uint64(foot[24:])
	entries := le.Uint64(foot[32:])
	if le.Uint64(foot[40:]) != tableMagic {
		return nil, sstCorrupt(path, "bad footer magic")
	}

	limit := uint64(size - footerSize) // footer starts here
	if indexLen == 0 || !sstFits(indexOff, indexLen, limit) {
		return nil, sstCorrupt(path, "index range out of bounds")
	}
	if bloomLen == 0 {
		if bloomOff != 0 {
			return nil, sstCorrupt(path, "bloom offset set without bloom length")
		}
	} else if !sstFits(bloomOff, bloomLen, indexOff) {
		return nil, sstCorrupt(path, "bloom range out of bounds")
	}
	if entries == 0 || entries > math.MaxInt64 {
		return nil, sstCorrupt(path, "invalid entry count")
	}
	dataEnd := indexOff
	if bloomLen > 0 {
		dataEnd = bloomOff
	}

	idxData, err := sstReadChecked(f, path, indexOff, indexLen, "index block")
	if err != nil {
		return nil, err
	}
	smallest, handles, err := sstDecodeIndex(idxData, dataEnd)
	if err != nil {
		return nil, sstCorrupt(path, "index: "+err.Error())
	}

	var bloom []byte
	if bloomLen > 0 {
		bloom, err = sstReadChecked(f, path, bloomOff, bloomLen, "bloom block")
		if err != nil {
			return nil, err
		}
	}

	t := &table{
		num:        num,
		path:       path,
		f:          f,
		size:       size,
		smallest:   copyBytes(smallest),
		largest:    copyBytes(handles[len(handles)-1].lastKey),
		entryCount: int64(entries),
		index:      handles,
		bloom:      bloom,
	}
	t.refs.Store(1)
	return t, nil
}

// sstFits reports whether [off, off+n) followed by a 4-byte CRC lies within [0, limit),
// without overflowing.
func sstFits(off, n, limit uint64) bool {
	if off > limit || n > limit-off {
		return false
	}
	return limit-off-n >= 4
}

// sstDecodeIndex decodes an index block (without CRC). Block handles must lie inside the data
// region [0, dataEnd) and have ascending last keys.
func sstDecodeIndex(b []byte, dataEnd uint64) ([]byte, []blockHandle, error) {
	pos := 0
	smallest, err := sstReadBytes(b, &pos)
	if err != nil {
		return nil, nil, err
	}
	n, err := sstReadUvarint(b, &pos)
	if err != nil {
		return nil, nil, err
	}
	if n == 0 {
		return nil, nil, errors.New("no data blocks")
	}
	if n > uint64(len(b)) {
		return nil, nil, errors.New("block count exceeds index size")
	}
	handles := make([]blockHandle, 0, int(n))
	for i := uint64(0); i < n; i++ {
		lastKey, err := sstReadBytes(b, &pos)
		if err != nil {
			return nil, nil, err
		}
		off, err := sstReadUvarint(b, &pos)
		if err != nil {
			return nil, nil, err
		}
		ln, err := sstReadUvarint(b, &pos)
		if err != nil {
			return nil, nil, err
		}
		if off > dataEnd || ln > dataEnd-off || dataEnd-off-ln < 4 {
			return nil, nil, errors.New("block handle out of range")
		}
		if i > 0 && bytes.Compare(lastKey, handles[i-1].lastKey) <= 0 {
			return nil, nil, errors.New("block keys not ascending")
		}
		handles = append(handles, blockHandle{lastKey: copyBytes(lastKey), offset: off, length: ln})
	}
	if pos != len(b) {
		return nil, nil, errors.New("trailing bytes after last block handle")
	}
	if bytes.Compare(smallest, handles[0].lastKey) > 0 {
		return nil, nil, errors.New("smallest key greater than first block key")
	}
	return copyBytes(smallest), handles, nil
}

func sstReadUvarint(b []byte, pos *int) (uint64, error) {
	v, n := binary.Uvarint(b[*pos:])
	if n <= 0 {
		return 0, errors.New("malformed varint")
	}
	*pos += n
	return v, nil
}

func sstReadBytes(b []byte, pos *int) ([]byte, error) {
	n, err := sstReadUvarint(b, pos)
	if err != nil {
		return nil, err
	}
	if n > uint64(len(b)-*pos) {
		return nil, errors.New("length runs past end of index")
	}
	s := b[*pos : *pos+int(n)]
	*pos += int(n)
	return s, nil
}

// sstReadChecked reads n bytes at off plus their CRC and verifies the checksum. It returns the
// n data bytes. Short reads and checksum mismatches wrap ErrCorrupt.
func sstReadChecked(f *os.File, path string, off, n uint64, what string) ([]byte, error) {
	buf := make([]byte, n+4)
	if _, err := f.ReadAt(buf, int64(off)); err != nil {
		return nil, sstIOErr(path, what, err)
	}
	data := buf[:n]
	if crc32c(data) != binary.LittleEndian.Uint32(buf[n:]) {
		return nil, sstCorrupt(path, what+": checksum mismatch")
	}
	return data, nil
}

// sstReadBlock reads and verifies one data block into a fresh buffer.
func sstReadBlock(t *table, h blockHandle) ([]byte, error) {
	return sstReadChecked(t.f, t.path, h.offset, h.length, "data block")
}

func sstCorrupt(path, detail string) error {
	return fmt.Errorf("%w: %s: %s", ErrCorrupt, path, detail)
}

// sstIOErr maps end-of-file during a read of a region that must exist to ErrCorrupt, and
// returns any other I/O error unchanged.
func sstIOErr(path, what string, err error) error {
	if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
		return sstCorrupt(path, what+": unexpected end of file")
	}
	return err
}

// get looks up key in the table. It is safe for concurrent use. c may be nil.
// value aliases a fresh block buffer and may be retained by the caller.
func (t *table) get(key []byte, useBloom bool, c *counters) (value []byte, kind byte, found bool, err error) {
	if bytes.Compare(key, t.smallest) < 0 || bytes.Compare(key, t.largest) > 0 {
		return nil, 0, false, nil
	}
	if c != nil {
		c.tableProbes.Add(1)
	}
	bloomUsed := useBloom && t.bloom != nil
	if bloomUsed {
		if c != nil {
			c.bloomChecks.Add(1)
		}
		if !bloomMayContain(t.bloom, bloomHash(key)) {
			if c != nil {
				c.bloomNegatives.Add(1)
			}
			return nil, 0, false, nil
		}
	}
	i := sort.Search(len(t.index), func(i int) bool {
		return bytes.Compare(t.index[i].lastKey, key) >= 0
	})
	if i == len(t.index) {
		return nil, 0, false, nil
	}
	block, err := sstReadBlock(t, t.index[i])
	if c != nil {
		c.tableBlockReads.Add(1)
	}
	if err != nil {
		return nil, 0, false, err
	}
	p := block
	for len(p) > 0 {
		k, ekey, val, n, ok := decodeEntry(p)
		if !ok {
			return nil, 0, false, sstCorrupt(t.path, "malformed entry in data block")
		}
		cmp := bytes.Compare(ekey, key)
		if cmp == 0 {
			return val, k, true, nil
		}
		if cmp > 0 {
			break
		}
		p = p[n:]
	}
	if bloomUsed && c != nil {
		c.bloomFalsePositives.Add(1)
	}
	return nil, 0, false, nil
}

// tableIterator walks a table in key order, one data block at a time.
type tableIterator struct {
	t     *table
	idx   int    // index of the block that rest belongs to
	rest  []byte // unread bytes of block idx
	key   []byte
	value []byte
	kind  byte
	valid bool
	err   error
	done  bool
}

// newIterator returns an iterator positioned at the first entry with key >= start.
func (t *table) newIterator(start []byte) internalIterator {
	i := sort.Search(len(t.index), func(i int) bool {
		return bytes.Compare(t.index[i].lastKey, start) >= 0
	})
	it := &tableIterator{t: t, idx: i - 1}
	it.fill()
	for it.valid && bytes.Compare(it.key, start) < 0 {
		it.fill()
	}
	return it
}

// fill decodes the next entry, loading following blocks as needed.
func (it *tableIterator) fill() {
	for len(it.rest) == 0 {
		it.idx++
		if it.idx >= len(it.t.index) {
			it.valid = false
			return
		}
		block, err := sstReadBlock(it.t, it.t.index[it.idx])
		if err != nil {
			it.fail(err)
			return
		}
		it.rest = block
	}
	k, key, val, n, ok := decodeEntry(it.rest)
	if !ok {
		it.fail(sstCorrupt(it.t.path, "malformed entry in data block"))
		return
	}
	it.rest = it.rest[n:]
	it.kind, it.key, it.value, it.valid = k, key, val, true
}

func (it *tableIterator) fail(err error) {
	it.valid = false
	if it.err == nil {
		it.err = err
	}
}

func (it *tableIterator) Valid() bool   { return it.valid }
func (it *tableIterator) Key() []byte   { return it.key }
func (it *tableIterator) Value() []byte { return it.value }
func (it *tableIterator) Kind() byte    { return it.kind }
func (it *tableIterator) Err() error    { return it.err }

// Next advances to the following entry. It does nothing when the iterator is not valid.
func (it *tableIterator) Next() {
	if !it.valid {
		return
	}
	it.fill()
}

// Close returns Err(). It does not close the table file, which the table owns. Safe to call twice.
func (it *tableIterator) Close() error {
	it.done = true
	it.valid = false
	return it.err
}
