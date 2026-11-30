package main

import (
	"io"
	"os"
	"testing"

	"cadicont/lsm"
)

func ehConfig(t *testing.T, n, c int) *Config {
	t.Helper()
	return &Config{
		Subcommand: "engine",
		N:          n,
		C:          c,
		ValueSize:  32,
		Sync:       lsm.SyncNever,
		SyncName:   "never",
		Dir:        t.TempDir(),
		Tables:     4,
		Seed:       1,
		Log:        io.Discard,
	}
}

func ehCheckPhase(t *testing.T, name string, p Phase, ops int) {
	t.Helper()
	if p.Ops != ops {
		t.Errorf("%s: Ops = %d, want %d", name, p.Ops, ops)
	}
	if p.Errors != 0 {
		t.Errorf("%s: Errors = %d, want 0", name, p.Errors)
	}
	if p.OpsPerSec <= 0 {
		t.Errorf("%s: OpsPerSec = %v, want > 0", name, p.OpsPerSec)
	}
	if !(p.P50Us <= p.P99Us && p.P99Us <= p.MaxUs) {
		t.Errorf("%s: percentiles not ordered: p50=%v p99=%v max=%v", name, p.P50Us, p.P99Us, p.MaxUs)
	}
}

func TestBenchEngine(t *testing.T) {
	cfg := ehConfig(t, 2000, 4)
	sec, err := benchEngine(cfg)
	if err != nil {
		t.Fatalf("benchEngine: %v", err)
	}
	ehCheckPhase(t, "write", sec.Write, 2000)
	ehCheckPhase(t, "read", sec.Read, 2000)

	entries, err := os.ReadDir(cfg.Dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Errorf("data dir not removed: %d entries left in %s", len(entries), cfg.Dir)
	}
}

func TestBenchEngineRegistered(t *testing.T) {
	if runEngine == nil {
		t.Fatal("runEngine is nil")
	}
}

func TestBenchEngineMoreWorkersThanKeys(t *testing.T) {
	sec, err := benchEngine(ehConfig(t, 3, 8))
	if err != nil {
		t.Fatalf("benchEngine: %v", err)
	}
	ehCheckPhase(t, "write", sec.Write, 3)
	ehCheckPhase(t, "read", sec.Read, 3)
}
