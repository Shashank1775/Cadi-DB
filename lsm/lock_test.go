package lsm

import (
	"errors"
	"runtime"
	"testing"
)

func TestLockExclusiveAndRelease(t *testing.T) {
	dir := t.TempDir()
	f1, err := lockDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if runtime.GOOS != "windows" {
		f2, err := lockDir(dir)
		if err == nil {
			_ = unlockDir(f2)
			_ = unlockDir(f1)
			t.Fatal("second lockDir succeeded while the first lock was held")
		}
		if !errors.Is(err, ErrLocked) {
			_ = unlockDir(f1)
			t.Fatalf("second lockDir error = %v, want ErrLocked", err)
		}
	}
	if err := unlockDir(f1); err != nil {
		t.Fatal(err)
	}
	f3, err := lockDir(dir)
	if err != nil {
		t.Fatalf("lockDir after unlock: %v", err)
	}
	if err := unlockDir(f3); err != nil {
		t.Fatal(err)
	}
}

func TestLockUnlockNil(t *testing.T) {
	if err := unlockDir(nil); err != nil {
		t.Fatalf("unlockDir(nil) = %v", err)
	}
}
