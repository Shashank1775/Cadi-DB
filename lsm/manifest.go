package lsm

import (
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
)

// readManifest loads MANIFEST from dir (see docs/FORMAT.md). A missing file returns (nil, nil).
// Malformed JSON or an unsupported version wraps ErrCorrupt.
func readManifest(dir string) (*manifestFile, error) {
	data, err := os.ReadFile(filepath.Join(dir, manifestFileName))
	if err != nil {
		if errors.Is(err, fs.ErrNotExist) {
			return nil, nil
		}
		return nil, err
	}
	var m manifestFile
	if err := json.Unmarshal(data, &m); err != nil {
		return nil, fmt.Errorf("%w: manifest: %v", ErrCorrupt, err)
	}
	if m.Version != 1 {
		return nil, fmt.Errorf("%w: manifest: unsupported version %d", ErrCorrupt, m.Version)
	}
	if m.Tables == nil {
		m.Tables = []manifestTable{}
	}
	return &m, nil
}

// writeManifest atomically replaces MANIFEST in dir: write MANIFEST.tmp, fsync, close, rename,
// then fsync the directory. Tables are written in the order given. A nil Tables is written as [].
// The caller's manifestFile is not modified.
func writeManifest(dir string, m *manifestFile) error {
	out := *m
	if out.Tables == nil {
		out.Tables = []manifestTable{}
	}
	data, err := json.Marshal(&out)
	if err != nil {
		return err
	}
	tmp := filepath.Join(dir, manifestTmpFileName)
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
	if err != nil {
		return err
	}
	renamed := false
	defer func() {
		if !renamed {
			_ = os.Remove(tmp)
		}
	}()
	if _, err := f.Write(data); err != nil {
		_ = f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		_ = f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	if err := os.Rename(tmp, filepath.Join(dir, manifestFileName)); err != nil {
		return err
	}
	renamed = true
	return syncDir(dir)
}
