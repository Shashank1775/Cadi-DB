//go:build unix

package lsm

import (
	"fmt"
	"os"
	"path/filepath"
	"syscall"
)

// lockDir creates or opens the LOCK file in dir and takes an exclusive, non-blocking flock.
// A held lock returns an error wrapping ErrLocked. The returned file must be passed to unlockDir.
func lockDir(dir string) (*os.File, error) {
	f, err := os.OpenFile(filepath.Join(dir, lockFileName), os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		return nil, fmt.Errorf("%w: %v", ErrLocked, err)
	}
	return f, nil
}

// unlockDir releases the flock (closing the file also releases it) and closes f. nil is a no-op.
func unlockDir(f *os.File) error {
	if f == nil {
		return nil
	}
	_ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN)
	return f.Close()
}
