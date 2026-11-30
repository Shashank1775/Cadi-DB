package lsm

import (
	"bufio"
	"encoding/binary"
	"errors"
	"io"
	"os"
)

const (
	walWriteBufSize = 256 << 10
	walHeaderSize   = 8
)

// walWriter appends batch records to one WAL file (see docs/FORMAT.md). Not safe for concurrent use.
type walWriter struct {
	num uint64
	f   *os.File
	bw  *bufio.Writer
}

// createWAL creates (truncating) WAL file num in dir and makes its directory entry durable.
func createWAL(dir string, num uint64) (*walWriter, error) {
	path := walFileName(dir, num)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
	if err != nil {
		return nil, err
	}
	if err := syncDir(dir); err != nil {
		_ = f.Close()
		_ = os.Remove(path)
		return nil, err
	}
	return &walWriter{
		num: num,
		f:   f,
		bw:  bufio.NewWriterSize(f, walWriteBufSize),
	}, nil
}

// addRecord buffers one record (crc | len | payload). It returns the number of bytes added.
// The payload must be non-empty and at most MaxBatchBytes. Call flush to push it to the file.
func (w *walWriter) addRecord(payload []byte) (int, error) {
	if len(payload) == 0 {
		return 0, errors.New("lsm: wal: empty record payload")
	}
	if len(payload) > MaxBatchBytes {
		return 0, ErrBatchTooLarge
	}
	var hdr [walHeaderSize]byte
	binary.LittleEndian.PutUint32(hdr[0:], crc32c(payload))
	binary.LittleEndian.PutUint32(hdr[4:], uint32(len(payload)))
	if _, err := w.bw.Write(hdr[:]); err != nil {
		return 0, err
	}
	if _, err := w.bw.Write(payload); err != nil {
		return 0, err
	}
	return walHeaderSize + len(payload), nil
}

// flush writes buffered records to the file (no fsync).
func (w *walWriter) flush() error { return w.bw.Flush() }

// sync fsyncs the file. It does not flush the buffer; callers flush first.
func (w *walWriter) sync() error { return w.f.Sync() }

// close flushes the buffer and closes the file without fsync. It returns the first error.
func (w *walWriter) close() error {
	ferr := w.bw.Flush()
	cerr := w.f.Close()
	if ferr != nil {
		return ferr
	}
	return cerr
}

// replayWAL calls fn with each intact record payload in file order and returns how many were
// delivered. A torn or corrupt tail ends replay without error (see docs/FORMAT.md). Only I/O failures and
// errors returned by fn are reported. Each payload is a fresh slice.
func replayWAL(path string, fn func(payload []byte) error) (int, error) {
	f, err := os.Open(path)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return 0, err
	}
	remaining := st.Size()
	br := bufio.NewReaderSize(f, walWriteBufSize)
	count := 0
	var hdr [walHeaderSize]byte
	for {
		if remaining < walHeaderSize {
			return count, nil
		}
		if err := walReadFull(br, hdr[:]); err != nil {
			if walIsTail(err) {
				return count, nil
			}
			return count, err
		}
		remaining -= walHeaderSize
		crc := binary.LittleEndian.Uint32(hdr[0:])
		n := binary.LittleEndian.Uint32(hdr[4:])
		if n == 0 || n > MaxBatchBytes {
			return count, nil
		}
		if int64(n) > remaining {
			return count, nil
		}
		payload := make([]byte, n)
		if err := walReadFull(br, payload); err != nil {
			if walIsTail(err) {
				return count, nil
			}
			return count, err
		}
		remaining -= int64(n)
		if crc32c(payload) != crc {
			return count, nil
		}
		if !validateBatchPayload(payload) {
			return count, nil
		}
		if err := fn(payload); err != nil {
			return count, err
		}
		count++
	}
}

func walReadFull(r io.Reader, b []byte) error {
	_, err := io.ReadFull(r, b)
	return err
}

// walIsTail reports whether a read error just means the file ended early.
func walIsTail(err error) bool {
	return errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF)
}
