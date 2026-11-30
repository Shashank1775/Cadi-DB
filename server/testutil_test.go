package server

// Shared test harness. All server tests use these helpers.
// Do NOT redefine any of these names in other _test.go files.

import (
	"bytes"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"sync"
	"testing"

	"cadicont/lsm"
)

// testStore is a Store backed by a real *lsm.DB in t.TempDir(), with error injection
// and call counters. When an injected error is set, every error-returning method
// (Get, Put, Delete, Write, Scan, Flush, Compact) returns it WITHOUT touching the DB.
type testStore struct {
	*lsm.DB

	mu       sync.Mutex
	err      error
	flushes  int
	compacts int
	writes   int // number of Write calls that reached the DB
}

// newTestStore opens a fresh engine (SyncNever for speed) and closes it at test cleanup.
func newTestStore(t *testing.T) *testStore {
	t.Helper()
	db, err := lsm.Open(t.TempDir(), lsm.Options{SyncMode: lsm.SyncNever})
	if err != nil {
		t.Fatalf("lsm.Open: %v", err)
	}
	t.Cleanup(func() { _ = db.Close() })
	return &testStore{DB: db}
}

// setErr makes every error-returning method return err (nil clears it).
func (s *testStore) setErr(err error) {
	s.mu.Lock()
	s.err = err
	s.mu.Unlock()
}

func (s *testStore) injected() error {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.err
}

// counts returns (flushes, compacts, writes) that reached the DB.
func (s *testStore) counts() (flushes, compacts, writes int) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.flushes, s.compacts, s.writes
}

func (s *testStore) Get(key []byte) ([]byte, error) {
	if err := s.injected(); err != nil {
		return nil, err
	}
	return s.DB.Get(key)
}

func (s *testStore) Put(key, value []byte) error {
	if err := s.injected(); err != nil {
		return err
	}
	return s.DB.Put(key, value)
}

func (s *testStore) Delete(key []byte) error {
	if err := s.injected(); err != nil {
		return err
	}
	return s.DB.Delete(key)
}

func (s *testStore) Write(b *lsm.Batch) error {
	if err := s.injected(); err != nil {
		return err
	}
	s.mu.Lock()
	s.writes++
	s.mu.Unlock()
	return s.DB.Write(b)
}

func (s *testStore) Scan(opts lsm.ScanOptions) ([]lsm.KV, []byte, error) {
	if err := s.injected(); err != nil {
		return nil, nil, err
	}
	return s.DB.Scan(opts)
}

func (s *testStore) Flush() error {
	if err := s.injected(); err != nil {
		return err
	}
	s.mu.Lock()
	s.flushes++
	s.mu.Unlock()
	return s.DB.Flush()
}

func (s *testStore) Compact() error {
	if err := s.injected(); err != nil {
		return err
	}
	s.mu.Lock()
	s.compacts++
	s.mu.Unlock()
	return s.DB.Compact()
}

var _ Store = (*testStore)(nil)
var _ Store = (*lsm.DB)(nil)

// newTestServer starts an httptest.Server running New(store, cfg) and closes it at cleanup.
func newTestServer(t *testing.T, cfg Config) (*testStore, *httptest.Server) {
	t.Helper()
	store := newTestStore(t)
	srv := httptest.NewServer(New(store, cfg))
	t.Cleanup(srv.Close)
	return store, srv
}

// response is a fully-read HTTP response.
type response struct {
	Status int
	Header http.Header
	Body   []byte
}

// doRequest sends method srv.URL+path (path is sent verbatim, e.g. "/v1/kv/a%2Fb" keeps %2F)
// with an optional body (nil = none) and extra headers, and returns the fully-read response.
func doRequest(t *testing.T, srv *httptest.Server, method, path string, body []byte, headers map[string]string) response {
	t.Helper()
	var rd io.Reader
	if body != nil {
		rd = bytes.NewReader(body)
	}
	req, err := http.NewRequest(method, srv.URL+path, rd)
	if err != nil {
		t.Fatalf("NewRequest %s %s: %v", method, path, err)
	}
	for k, v := range headers {
		req.Header.Set(k, v)
	}
	resp, err := srv.Client().Do(req)
	if err != nil {
		t.Fatalf("Do %s %s: %v", method, path, err)
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(resp.Body)
	if err != nil {
		t.Fatalf("read body %s %s: %v", method, path, err)
	}
	return response{Status: resp.StatusCode, Header: resp.Header, Body: data}
}

// errorMessage parses {"error":"..."} from body, failing the test if it is not that shape.
func errorMessage(t *testing.T, body []byte) string {
	t.Helper()
	var eb struct {
		Error *string `json:"error"`
	}
	if err := json.Unmarshal(body, &eb); err != nil || eb.Error == nil {
		t.Fatalf("expected JSON error body, got %q (err=%v)", body, err)
	}
	return *eb.Error
}

// expectError asserts status, Content-Type application/json and the exact error message.
func expectError(t *testing.T, r response, status int, msg string) {
	t.Helper()
	if r.Status != status {
		t.Fatalf("status = %d, want %d (body %q)", r.Status, status, r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q, want application/json", ct)
	}
	if got := errorMessage(t, r.Body); got != msg {
		t.Fatalf("error = %q, want %q", got, msg)
	}
}

// decodeJSON unmarshals body into v, failing the test on error.
func decodeJSON(t *testing.T, body []byte, v any) {
	t.Helper()
	if err := json.Unmarshal(body, v); err != nil {
		t.Fatalf("decode %q: %v", body, err)
	}
}
