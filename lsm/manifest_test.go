package lsm

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestManifestMissingIsEmpty(t *testing.T) {
	m, err := readManifest(t.TempDir())
	if err != nil || m != nil {
		t.Fatalf("readManifest on empty dir = %v, %v; want nil, nil", m, err)
	}
}

func TestManifestRoundTrip(t *testing.T) {
	dir := t.TempDir()
	in := &manifestFile{
		Version:     1,
		NextFileNum: 42,
		Tables: []manifestTable{
			{Num: 40, Seq: 40, Tier: 0},
			{Num: 37, Seq: 31, Tier: 1},
		},
	}
	if err := writeManifest(dir, in); err != nil {
		t.Fatal(err)
	}
	out, err := readManifest(dir)
	if err != nil {
		t.Fatal(err)
	}
	if out.Version != 1 || out.NextFileNum != 42 || len(out.Tables) != 2 {
		t.Fatalf("round trip mismatch: %+v", out)
	}
	for i := range in.Tables {
		if out.Tables[i] != in.Tables[i] {
			t.Fatalf("table %d: got %+v want %+v", i, out.Tables[i], in.Tables[i])
		}
	}
}

func TestManifestExactBytes(t *testing.T) {
	dir := t.TempDir()
	m := &manifestFile{
		Version:     1,
		NextFileNum: 42,
		Tables:      []manifestTable{{Num: 40, Seq: 40, Tier: 0}, {Num: 37, Seq: 31, Tier: 1}},
	}
	if err := writeManifest(dir, m); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(dir, manifestFileName))
	if err != nil {
		t.Fatal(err)
	}
	want := `{"version":1,"next_file_num":42,"tables":[{"num":40,"seq":40,"tier":0},{"num":37,"seq":31,"tier":1}]}`
	if string(raw) != want {
		t.Fatalf("manifest bytes:\n got %s\nwant %s", raw, want)
	}
	if m.Tables == nil || len(m.Tables) != 2 {
		t.Fatal("writeManifest modified the caller's table list")
	}
}

func TestManifestEmptyTables(t *testing.T) {
	dir := t.TempDir()
	if err := writeManifest(dir, &manifestFile{Version: 1, NextFileNum: 5}); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(filepath.Join(dir, manifestFileName))
	if err != nil {
		t.Fatal(err)
	}
	want := `{"version":1,"next_file_num":5,"tables":[]}`
	if string(raw) != want {
		t.Fatalf("got %s want %s", raw, want)
	}
	m, err := readManifest(dir)
	if err != nil || m == nil || m.Tables == nil || len(m.Tables) != 0 {
		t.Fatalf("readManifest = %+v, %v", m, err)
	}
}

func TestManifestNoTempLeftBehind(t *testing.T) {
	dir := t.TempDir()
	for i := 0; i < 3; i++ {
		if err := writeManifest(dir, &manifestFile{Version: 1, NextFileNum: uint64(i + 1)}); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := os.Stat(filepath.Join(dir, manifestTmpFileName)); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("MANIFEST.tmp still present: %v", err)
	}
}

func TestManifestInvalidJSON(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, manifestFileName), []byte("{bad"), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := readManifest(dir); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("err = %v, want ErrCorrupt", err)
	}
}

func TestManifestUnsupportedVersion(t *testing.T) {
	dir := t.TempDir()
	data := []byte(`{"version":2,"next_file_num":1,"tables":[]}`)
	if err := os.WriteFile(filepath.Join(dir, manifestFileName), data, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := readManifest(dir); !errors.Is(err, ErrCorrupt) {
		t.Fatalf("err = %v, want ErrCorrupt", err)
	}
}
