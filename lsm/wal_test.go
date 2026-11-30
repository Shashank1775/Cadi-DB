package lsm

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

// aTWALPayload returns the i-th test batch payload (one or two entries).
func aTWALPayload(i int) []byte {
	key := []byte(fmt.Sprintf("wal-key-%04d", i))
	val := bytes.Repeat([]byte{byte('a' + i%26)}, (i*13)%300)
	p := appendEntry(nil, kindPut, key, val)
	if i%3 == 0 {
		p = appendEntry(p, kindDelete, []byte(fmt.Sprintf("wal-del-%04d", i)), nil)
	}
	return p
}

// aTWriteWAL writes the payloads as one WAL file and returns its path.
func aTWriteWAL(t *testing.T, dir string, num uint64, payloads [][]byte) string {
	t.Helper()
	w, err := createWAL(dir, num)
	if err != nil {
		t.Fatal(err)
	}
	for _, p := range payloads {
		if _, err := w.addRecord(p); err != nil {
			t.Fatal(err)
		}
	}
	if err := w.flush(); err != nil {
		t.Fatal(err)
	}
	if err := w.sync(); err != nil {
		t.Fatal(err)
	}
	if err := w.close(); err != nil {
		t.Fatal(err)
	}
	return walFileName(dir, num)
}

// aTReplay returns the payloads delivered by replayWAL and the returned count and error.
func aTReplay(t *testing.T, path string) ([][]byte, int, error) {
	t.Helper()
	var got [][]byte
	n, err := replayWAL(path, func(p []byte) error {
		got = append(got, p)
		return nil
	})
	return got, n, err
}

func TestWALRoundTrip(t *testing.T) {
	dir := t.TempDir()
	payloads := make([][]byte, 100)
	for i := range payloads {
		payloads[i] = aTWALPayload(i)
	}
	path := aTWriteWAL(t, dir, 1, payloads)
	got, n, err := aTReplay(t, path)
	if err != nil {
		t.Fatal(err)
	}
	if n != 100 || len(got) != 100 {
		t.Fatalf("replayed %d (count %d), want 100", len(got), n)
	}
	for i := range payloads {
		if !bytes.Equal(got[i], payloads[i]) {
			t.Fatalf("payload %d mismatch", i)
		}
	}
}

func TestWALAddRecordSizes(t *testing.T) {
	dir := t.TempDir()
	w, err := createWAL(dir, 2)
	if err != nil {
		t.Fatal(err)
	}
	p := aTWALPayload(5)
	n, err := w.addRecord(p)
	if err != nil || n != 8+len(p) {
		t.Fatalf("addRecord = %d, %v; want %d, nil", n, err, 8+len(p))
	}
	if _, err := w.addRecord(nil); err == nil {
		t.Fatal("empty payload accepted")
	}
	if _, err := w.addRecord([]byte{}); err == nil {
		t.Fatal("empty payload accepted")
	}
	if err := w.close(); err != nil {
		t.Fatal(err)
	}
	got, count, err := aTReplay(t, walFileName(dir, 2))
	if err != nil || count != 1 || !bytes.Equal(got[0], p) {
		t.Fatalf("replay after rejected empty record: count %d err %v", count, err)
	}
}

// aTTornCase describes a mutation of a 100-record WAL whose last record must be discarded.
type aTTornCase struct {
	name   string
	mutate func(raw []byte, lastStart int) []byte
}

func TestWALTornTails(t *testing.T) {
	dir := t.TempDir()
	payloads := make([][]byte, 100)
	for i := range payloads {
		payloads[i] = aTWALPayload(i)
	}
	lastLen := len(payloads[99])
	cases := []aTTornCase{
		{"truncate one byte", func(raw []byte, lastStart int) []byte {
			return raw[:len(raw)-1]
		}},
		{"five bytes of last header", func(raw []byte, lastStart int) []byte {
			return raw[:lastStart+5]
		}},
		{"payload byte flipped", func(raw []byte, lastStart int) []byte {
			raw[len(raw)-1] ^= 0xFF
			return raw
		}},
		{"last header len zero", func(raw []byte, lastStart int) []byte {
			binary.LittleEndian.PutUint32(raw[lastStart+4:], 0)
			return raw
		}},
		{"last header len 0xFFFFFFFF", func(raw []byte, lastStart int) []byte {
			binary.LittleEndian.PutUint32(raw[lastStart+4:], 0xFFFFFFFF)
			return raw
		}},
	}
	for i, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			sub := filepath.Join(dir, fmt.Sprint("case", i))
			if err := os.Mkdir(sub, 0o755); err != nil {
				t.Fatal(err)
			}
			path := aTWriteWAL(t, sub, 1, payloads)
			raw, err := os.ReadFile(path)
			if err != nil {
				t.Fatal(err)
			}
			lastStart := len(raw) - (8 + lastLen)
			raw = c.mutate(raw, lastStart)
			if err := os.WriteFile(path, raw, 0o644); err != nil {
				t.Fatal(err)
			}
			got, n, err := aTReplay(t, path)
			if err != nil {
				t.Fatalf("replay error: %v", err)
			}
			if n != 99 || len(got) != 99 {
				t.Fatalf("replayed %d, want 99", n)
			}
		})
	}
}

func TestWALBadPayloadTail(t *testing.T) {
	dir := t.TempDir()
	payloads := make([][]byte, 99)
	for i := range payloads {
		payloads[i] = aTWALPayload(i)
	}
	path := aTWriteWAL(t, dir, 3, payloads)
	// Append a record with a valid CRC whose payload does not decode.
	bad := []byte{0x07}
	var hdr [8]byte
	binary.LittleEndian.PutUint32(hdr[0:], crc32c(bad))
	binary.LittleEndian.PutUint32(hdr[4:], uint32(len(bad)))
	f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := f.Write(append(hdr[:], bad...)); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	_, n, err := aTReplay(t, path)
	if err != nil || n != 99 {
		t.Fatalf("replay = %d, %v; want 99, nil", n, err)
	}
}

func TestWALCallbackErrorPropagates(t *testing.T) {
	dir := t.TempDir()
	path := aTWriteWAL(t, dir, 4, [][]byte{aTWALPayload(1), aTWALPayload(2), aTWALPayload(3)})
	boom := errors.New("boom")
	n, err := replayWAL(path, func(p []byte) error {
		if bytes.Contains(p, []byte("wal-key-0002")) {
			return boom
		}
		return nil
	})
	if !errors.Is(err, boom) {
		t.Fatalf("err = %v, want boom", err)
	}
	if n != 1 {
		t.Fatalf("count = %d, want 1", n)
	}
}

func TestWALMissingFile(t *testing.T) {
	if _, err := replayWAL(filepath.Join(t.TempDir(), "nope.log"), func([]byte) error { return nil }); err == nil {
		t.Fatal("missing file did not return an error")
	}
}
