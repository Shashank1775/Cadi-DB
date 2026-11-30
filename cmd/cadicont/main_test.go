package main

import (
	"bytes"
	"context"
	"io"
	"log"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"cadicont/lsm"
)

// envFrom returns a getenv function backed by m.
func envFrom(m map[string]string) func(string) string {
	return func(k string) string { return m[k] }
}

func mustParse(t *testing.T, args []string, env map[string]string) config {
	t.Helper()
	cfg, err := parseConfig(args, envFrom(env), io.Discard)
	if err != nil {
		t.Fatalf("parseConfig(%v) error: %v", args, err)
	}
	return cfg
}

func TestDefaults(t *testing.T) {
	cfg := mustParse(t, nil, nil)
	want := config{
		addr:         ":7070",
		data:         "./data",
		token:        "",
		syncMode:     lsm.SyncAlways,
		syncInterval: 100 * time.Millisecond,
		memtableMB:   4,
		bloomBits:    10,
		fanout:       4,
		maxBodyMB:    16,
		healthcheck:  false,
		showVersion:  false,
	}
	if cfg != want {
		t.Fatalf("defaults:\n got %+v\nwant %+v", cfg, want)
	}
}

func TestEnvOverridesDefaults(t *testing.T) {
	env := map[string]string{
		"CADICONT_ADDR":          "127.0.0.1:9999",
		"CADICONT_DATA":          "/var/lib/cadi",
		"CADICONT_TOKEN":         "secret",
		"CADICONT_SYNC":          "interval",
		"CADICONT_SYNC_INTERVAL": "250ms",
		"CADICONT_MEMTABLE_MB":   "8",
		"CADICONT_BLOOM_BITS":    "12",
		"CADICONT_FANOUT":        "6",
		"CADICONT_MAX_BODY_MB":   "32",
	}
	cfg := mustParse(t, nil, env)
	want := config{
		addr:         "127.0.0.1:9999",
		data:         "/var/lib/cadi",
		token:        "secret",
		syncMode:     lsm.SyncInterval,
		syncInterval: 250 * time.Millisecond,
		memtableMB:   8,
		bloomBits:    12,
		fanout:       6,
		maxBodyMB:    32,
	}
	if cfg != want {
		t.Fatalf("env overrides:\n got %+v\nwant %+v", cfg, want)
	}
}

func TestFlagOverridesEnv(t *testing.T) {
	env := map[string]string{
		"CADICONT_ADDR":        ":1",
		"CADICONT_MEMTABLE_MB": "8",
	}
	cfg := mustParse(t, []string{"-addr", ":2", "-memtable-mb", "16"}, env)
	if cfg.addr != ":2" {
		t.Errorf("addr = %q, want \":2\"", cfg.addr)
	}
	if cfg.memtableMB != 16 {
		t.Errorf("memtableMB = %d, want 16", cfg.memtableMB)
	}
}

func TestInvalidEnv(t *testing.T) {
	cases := []map[string]string{
		{"CADICONT_MEMTABLE_MB": "abc"},
		{"CADICONT_SYNC": "sometimes"},
		{"CADICONT_SYNC_INTERVAL": "fast"},
		{"CADICONT_FANOUT": "x"},
		{"CADICONT_BLOOM_BITS": "x"},
		{"CADICONT_MAX_BODY_MB": "x"},
	}
	for _, env := range cases {
		if _, err := parseConfig(nil, envFrom(env), io.Discard); err == nil {
			t.Errorf("env %v: expected error", env)
		}
	}
}

func TestInvalidFlags(t *testing.T) {
	cases := [][]string{
		{"-memtable-mb", "0"},
		{"-fanout", "1"},
		{"-max-body-mb", "0"},
		{"-bloom-bits=-1"},
		{"-sync", "bogus"},
		{"-sync-interval", "0s"},
		{"-nope"},
		{"extra"},
	}
	for _, args := range cases {
		if _, err := parseConfig(args, envFrom(nil), io.Discard); err == nil {
			t.Errorf("args %v: expected error", args)
		}
	}
}

func TestRealMain(t *testing.T) {
	var stdout, stderr bytes.Buffer
	if code := realMain([]string{"-version"}, envFrom(nil), &stdout, &stderr); code != 0 {
		t.Errorf("-version exit = %d, want 0", code)
	}
	if got := stdout.String(); got != "cadicont dev\n" {
		t.Errorf("-version stdout = %q, want %q", got, "cadicont dev\n")
	}

	stdout.Reset()
	stderr.Reset()
	if code := realMain([]string{"-fanout", "1"}, envFrom(nil), &stdout, &stderr); code != 2 {
		t.Errorf("-fanout 1 exit = %d, want 2", code)
	}
	if !strings.Contains(stderr.String(), "fanout") {
		t.Errorf("-fanout 1 stderr = %q, want a fanout message", stderr.String())
	}

	stdout.Reset()
	stderr.Reset()
	if code := realMain([]string{"-h"}, envFrom(nil), &stdout, &stderr); code != 0 {
		t.Errorf("-h exit = %d, want 0", code)
	}
}

func TestLSMOptions(t *testing.T) {
	logger := log.New(io.Discard, "", 0)

	cfg := config{bloomBits: 0, memtableMB: 8, fanout: 6, syncMode: lsm.SyncNever, syncInterval: 250 * time.Millisecond}
	o := cfg.lsmOptions(logger)
	if o.BloomBitsPerKey != -1 {
		t.Errorf("bloomBits 0: BloomBitsPerKey = %d, want -1", o.BloomBitsPerKey)
	}
	if o.MemtableSize != 8<<20 {
		t.Errorf("MemtableSize = %d, want %d", o.MemtableSize, int64(8<<20))
	}
	if o.TierFanout != 6 {
		t.Errorf("TierFanout = %d, want 6", o.TierFanout)
	}
	if o.SyncMode != lsm.SyncNever {
		t.Errorf("SyncMode = %v, want SyncNever", o.SyncMode)
	}
	if o.SyncInterval != 250*time.Millisecond {
		t.Errorf("SyncInterval = %v, want 250ms", o.SyncInterval)
	}
	if o.Logger != logger {
		t.Errorf("Logger not passed through")
	}

	cfg.bloomBits = 12
	if got := cfg.lsmOptions(logger).BloomBitsPerKey; got != 12 {
		t.Errorf("bloomBits 12: BloomBitsPerKey = %d, want 12", got)
	}
}

func TestServerConfig(t *testing.T) {
	logger := log.New(io.Discard, "", 0)
	cfg := config{maxBodyMB: 16, token: "tok"}
	sc := cfg.serverConfig(logger)
	if sc.MaxBodyBytes != 16<<20 {
		t.Errorf("MaxBodyBytes = %d, want %d", sc.MaxBodyBytes, int64(16<<20))
	}
	if sc.Version != version {
		t.Errorf("Version = %q, want %q", sc.Version, version)
	}
	if sc.Token != "tok" {
		t.Errorf("Token = %q, want \"tok\"", sc.Token)
	}
	if sc.Logger != logger {
		t.Errorf("Logger not passed through")
	}
}

func TestHealthURL(t *testing.T) {
	cases := []struct {
		addr, want string
		wantErr    bool
	}{
		{addr: ":7070", want: "http://127.0.0.1:7070/health"},
		{addr: "0.0.0.0:8080", want: "http://127.0.0.1:8080/health"},
		{addr: "[::]:7070", want: "http://127.0.0.1:7070/health"},
		{addr: "localhost:9000", want: "http://localhost:9000/health"},
		{addr: "[::1]:7070", want: "http://[::1]:7070/health"},
		{addr: "nonsense", wantErr: true},
	}
	for _, c := range cases {
		got, err := healthURL(c.addr)
		if c.wantErr {
			if err == nil {
				t.Errorf("healthURL(%q) = %q, want error", c.addr, got)
			}
			continue
		}
		if err != nil {
			t.Errorf("healthURL(%q) error: %v", c.addr, err)
			continue
		}
		if got != c.want {
			t.Errorf("healthURL(%q) = %q, want %q", c.addr, got, c.want)
		}
	}
}

func TestRunHealthcheck(t *testing.T) {
	ok := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/health" {
			w.WriteHeader(http.StatusOK)
			return
		}
		http.NotFound(w, r)
	}))
	defer ok.Close()
	if code := runHealthcheck(ok.Listener.Addr().String(), time.Second); code != 0 {
		t.Errorf("healthy server: exit = %d, want 0", code)
	}

	bad := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.WriteHeader(http.StatusServiceUnavailable)
	}))
	defer bad.Close()
	if code := runHealthcheck(bad.Listener.Addr().String(), time.Second); code != 1 {
		t.Errorf("503 server: exit = %d, want 1", code)
	}

	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := ln.Addr().String()
	ln.Close()
	if code := runHealthcheck(addr, time.Second); code != 1 {
		t.Errorf("closed port: exit = %d, want 1", code)
	}
}

func TestRunIntegration(t *testing.T) {
	dir := t.TempDir()
	cfg := mustParse(t, []string{"-addr", "127.0.0.1:0", "-data", dir, "-sync", "never"}, nil)
	logger := log.New(io.Discard, "", 0)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	ready := make(chan string, 1)
	done := make(chan int, 1)
	go func() {
		done <- run(ctx, cfg, logger, func(addr string) { ready <- addr })
	}()

	var addr string
	select {
	case addr = <-ready:
	case code := <-done:
		t.Fatalf("run exited before becoming ready, code %d", code)
	case <-time.After(10 * time.Second):
		t.Fatal("timed out waiting for listener")
	}

	client := &http.Client{Timeout: 5 * time.Second}
	base := "http://" + addr

	resp, err := client.Get(base + "/health")
	if err != nil {
		t.Fatalf("GET /health: %v", err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		t.Fatalf("GET /health status = %d, want 200", resp.StatusCode)
	}

	req, err := http.NewRequest(http.MethodPut, base+"/v1/kv/x", strings.NewReader("y"))
	if err != nil {
		t.Fatal(err)
	}
	resp, err = client.Do(req)
	if err != nil {
		t.Fatalf("PUT /v1/kv/x: %v", err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusNoContent {
		t.Fatalf("PUT /v1/kv/x status = %d, want 204", resp.StatusCode)
	}

	cancel()
	select {
	case code := <-done:
		if code != 0 {
			t.Fatalf("run exit code = %d, want 0", code)
		}
	case <-time.After(20 * time.Second):
		t.Fatal("run did not return after cancel")
	}

	// Reopening the same directory proves Close released the lock and flushed the write.
	db, err := lsm.Open(dir, cfg.lsmOptions(logger))
	if err != nil {
		t.Fatalf("reopen: %v", err)
	}
	defer db.Close()
	v, err := db.Get([]byte("x"))
	if err != nil {
		t.Fatalf("Get(x): %v", err)
	}
	if string(v) != "y" {
		t.Fatalf("Get(x) = %q, want \"y\"", v)
	}
}
