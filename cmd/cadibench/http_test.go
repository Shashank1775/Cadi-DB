package main

import (
	"io"
	"net/http/httptest"
	"os"
	"testing"

	"cadicont/lsm"
	"cadicont/server"
)

func ehHTTPConfig(t *testing.T, n, c int) *Config {
	t.Helper()
	return &Config{
		Subcommand: "http",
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

// ehRemoteServer starts a real server.New handler over a fresh lsm database.
// Cleanup closes the HTTP server before the database.
func ehRemoteServer(t *testing.T, token string) (*lsm.DB, string) {
	t.Helper()
	db, err := lsm.Open(t.TempDir(), lsm.Options{SyncMode: lsm.SyncNever})
	if err != nil {
		t.Fatalf("lsm.Open: %v", err)
	}
	t.Cleanup(func() { _ = db.Close() })
	ts := httptest.NewServer(server.New(db, server.Config{Token: token}))
	t.Cleanup(ts.Close)
	return db, ts.URL
}

func ehCheckHTTPPhase(t *testing.T, name string, p Phase, ops int) {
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

func TestBenchHTTPInProcess(t *testing.T) {
	cfg := ehHTTPConfig(t, 4000, 4)
	sec, err := benchHTTP(cfg)
	if err != nil {
		t.Fatalf("benchHTTP: %v", err)
	}
	if sec.Target != "in-process" {
		t.Errorf("Target = %q, want in-process", sec.Target)
	}
	ehCheckHTTPPhase(t, "write", sec.Write, 1000)
	ehCheckHTTPPhase(t, "read", sec.Read, 1000)

	entries, err := os.ReadDir(cfg.Dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Errorf("data dir not removed: %d entries left in %s", len(entries), cfg.Dir)
	}
}

func TestBenchHTTPExternal(t *testing.T) {
	db, url := ehRemoteServer(t, "s3cret")
	cfg := ehHTTPConfig(t, 4000, 4)
	cfg.URL = url
	cfg.Token = "s3cret"

	sec, err := benchHTTP(cfg)
	if err != nil {
		t.Fatalf("benchHTTP: %v", err)
	}
	if sec.Target != url {
		t.Errorf("Target = %q, want %q", sec.Target, url)
	}
	ehCheckHTTPPhase(t, "write", sec.Write, 1000)
	ehCheckHTTPPhase(t, "read", sec.Read, 1000)

	items, _, err := db.Scan(lsm.ScanOptions{Prefix: []byte("bench/"), Limit: 10})
	if err != nil {
		t.Fatalf("Scan: %v", err)
	}
	if len(items) == 0 {
		t.Fatal("no keys stored under bench/ prefix")
	}
}

func TestBenchHTTPBadToken(t *testing.T) {
	_, url := ehRemoteServer(t, "s3cret")
	cfg := ehHTTPConfig(t, 4000, 4)
	cfg.URL = url
	cfg.Token = "wrong"

	sec, err := benchHTTP(cfg)
	if err != nil {
		t.Fatalf("benchHTTP: %v", err)
	}
	if sec.Write.Errors != 1000 {
		t.Errorf("Write.Errors = %d, want 1000 (every PUT should get 401)", sec.Write.Errors)
	}
	if sec.Read.Errors != 1000 {
		t.Errorf("Read.Errors = %d, want 1000 (every GET should get 401)", sec.Read.Errors)
	}
}

func TestBenchHTTPRegistered(t *testing.T) {
	if runHTTP == nil {
		t.Fatal("runHTTP is nil")
	}
}
