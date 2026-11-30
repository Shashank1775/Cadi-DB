//go:build !unix

package lsm

import (
	"os"
	"path/filepath"
)

// lockDir creates or opens the LOCK file in dir. No OS lock is taken on this platform.
func lockDir(dir string) (*os.File, error) {
	return os.OpenFile(filepath.Join(dir, lockFileName), os.O_CREATE|os.O_RDWR, 0o644)
}

// unlockDir closes f. nil is a no-op.
func unlockDir(f *os.File) error {
	if f == nil {
		return nil
	}
	return f.Close()
}
