package server

import (
	"bytes"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"testing"

	"cadicont/lsm"
)

func TestHealthBody(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "GET", "/health", nil, nil)
	if r.Status != 200 {
		t.Fatalf("status = %d, want 200", r.Status)
	}
	if string(r.Body) != `{"status":"ok","version":"dev"}` {
		t.Fatalf("body = %q", r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
}

func TestHealthVersion(t *testing.T) {
	_, srv := newTestServer(t, Config{Version: "1.2.3"})
	r := doRequest(t, srv, "GET", "/health", nil, nil)
	var h struct {
		Status  string `json:"status"`
		Version string `json:"version"`
	}
	decodeJSON(t, r.Body, &h)
	if h.Status != "ok" || h.Version != "1.2.3" {
		t.Fatalf("health = %+v", h)
	}
}

func TestHealthHeadEmptyBody(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "HEAD", "/health", nil, nil)
	if r.Status != 200 {
		t.Fatalf("status = %d, want 200", r.Status)
	}
	if len(r.Body) != 0 {
		t.Fatalf("HEAD body = %q, want empty", r.Body)
	}
}

func TestHealthWithTokenNoAuth(t *testing.T) {
	_, srv := newTestServer(t, Config{Token: "t"})
	for _, m := range []string{"GET", "HEAD"} {
		r := doRequest(t, srv, m, "/health", nil, nil)
		if r.Status != 200 {
			t.Fatalf("%s /health status = %d, want 200", m, r.Status)
		}
	}
}

func TestKVPutGet(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "PUT", "/v1/kv/hello", []byte("world"), nil)
	if r.Status != 204 || len(r.Body) != 0 {
		t.Fatalf("PUT status = %d body %q, want 204 empty", r.Status, r.Body)
	}
	r = doRequest(t, srv, "GET", "/v1/kv/hello", nil, nil)
	if r.Status != 200 || string(r.Body) != "world" {
		t.Fatalf("GET status = %d body %q", r.Status, r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/octet-stream" {
		t.Fatalf("Content-Type = %q", ct)
	}
	if cl := r.Header.Get("Content-Length"); cl != "5" {
		t.Fatalf("Content-Length = %q, want 5", cl)
	}
}

func TestKVEmptyValue(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "PUT", "/v1/kv/empty", []byte{}, nil)
	if r.Status != 204 {
		t.Fatalf("PUT status = %d, want 204", r.Status)
	}
	r = doRequest(t, srv, "GET", "/v1/kv/empty", nil, nil)
	if r.Status != 200 || len(r.Body) != 0 {
		t.Fatalf("GET status = %d body %q, want 200 empty", r.Status, r.Body)
	}
	if cl := r.Header.Get("Content-Length"); cl != "0" {
		t.Fatalf("Content-Length = %q, want 0", cl)
	}
}

func TestKVBinaryRoundTrip(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	bin := make([]byte, 256)
	for i := range bin {
		bin[i] = byte(i)
	}
	if r := doRequest(t, srv, "PUT", "/v1/kv/bin", bin, nil); r.Status != 204 {
		t.Fatalf("PUT status = %d", r.Status)
	}
	r := doRequest(t, srv, "GET", "/v1/kv/bin", nil, nil)
	if r.Status != 200 || !bytes.Equal(r.Body, bin) {
		t.Fatalf("binary round trip mismatch (status %d, len %d)", r.Status, len(r.Body))
	}
}

func TestKVGetMissing(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	expectError(t, doRequest(t, srv, "GET", "/v1/kv/nope", nil, nil), 404, "not found")
}

func TestKVHeadExisting(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	doRequest(t, srv, "PUT", "/v1/kv/h", []byte("abc"), nil)
	r := doRequest(t, srv, "HEAD", "/v1/kv/h", nil, nil)
	if r.Status != 200 {
		t.Fatalf("HEAD status = %d, want 200", r.Status)
	}
	if cl := r.Header.Get("Content-Length"); cl != strconv.Itoa(3) {
		t.Fatalf("Content-Length = %q, want 3", cl)
	}
	if len(r.Body) != 0 {
		t.Fatalf("HEAD body = %q, want empty", r.Body)
	}
}

func TestKVHeadMissing(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "HEAD", "/v1/kv/nope", nil, nil)
	if r.Status != 404 {
		t.Fatalf("HEAD missing status = %d, want 404", r.Status)
	}
}

func TestKVDelete(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	doRequest(t, srv, "PUT", "/v1/kv/d", []byte("x"), nil)
	r := doRequest(t, srv, "DELETE", "/v1/kv/d", nil, nil)
	if r.Status != 204 || len(r.Body) != 0 {
		t.Fatalf("DELETE status = %d body %q, want 204", r.Status, r.Body)
	}
	expectError(t, doRequest(t, srv, "GET", "/v1/kv/d", nil, nil), 404, "not found")
	if r := doRequest(t, srv, "DELETE", "/v1/kv/never-existed", nil, nil); r.Status != 204 {
		t.Fatalf("DELETE missing status = %d, want 204", r.Status)
	}
}

func TestKVKeyForms(t *testing.T) {
	store, srv := newTestServer(t, Config{})

	// Encoded slash in the path form.
	if r := doRequest(t, srv, "PUT", "/v1/kv/a%2Fb", []byte("slash"), nil); r.Status != 204 {
		t.Fatalf("PUT a%%2Fb status = %d", r.Status)
	}
	if v, err := store.DB.Get([]byte("a/b")); err != nil || string(v) != "slash" {
		t.Fatalf("store a/b = %q, %v", v, err)
	}
	if r := doRequest(t, srv, "GET", "/v1/kv?key=a%2Fb", nil, nil); r.Status != 200 || string(r.Body) != "slash" {
		t.Fatalf("GET ?key=a%%2Fb = %d %q", r.Status, r.Body)
	}
	if r := doRequest(t, srv, "GET", "/v1/kv/a/b", nil, nil); r.Status != 200 || string(r.Body) != "slash" {
		t.Fatalf("GET /v1/kv/a/b = %d %q", r.Status, r.Body)
	}

	// Dot and dot-dot via the query form.
	if r := doRequest(t, srv, "PUT", "/v1/kv?key=.", []byte("dot"), nil); r.Status != 204 {
		t.Fatalf("PUT ?key=. status = %d", r.Status)
	}
	if r := doRequest(t, srv, "PUT", "/v1/kv?key=..", []byte("dotdot"), nil); r.Status != 204 {
		t.Fatalf("PUT ?key=.. status = %d", r.Status)
	}
	if v, err := store.DB.Get([]byte(".")); err != nil || string(v) != "dot" {
		t.Fatalf("store . = %q, %v", v, err)
	}
	if v, err := store.DB.Get([]byte("..")); err != nil || string(v) != "dotdot" {
		t.Fatalf("store .. = %q, %v", v, err)
	}
	if r := doRequest(t, srv, "GET", "/v1/kv?key=.", nil, nil); r.Status != 200 || string(r.Body) != "dot" {
		t.Fatalf("GET ?key=. = %d %q", r.Status, r.Body)
	}
	if r := doRequest(t, srv, "GET", "/v1/kv?key=..", nil, nil); r.Status != 200 || string(r.Body) != "dotdot" {
		t.Fatalf("GET ?key=.. = %d %q", r.Status, r.Body)
	}

	// Percent-decoded and literal characters in the path form.
	if r := doRequest(t, srv, "PUT", "/v1/kv/%E2%9C%93", []byte("check"), nil); r.Status != 204 {
		t.Fatalf("PUT check status = %d", r.Status)
	}
	if v, err := store.DB.Get([]byte("✓")); err != nil || string(v) != "check" {
		t.Fatalf("store ✓ = %q, %v", v, err)
	}
	if r := doRequest(t, srv, "PUT", "/v1/kv/a+b", []byte("plus"), nil); r.Status != 204 {
		t.Fatalf("PUT a+b status = %d", r.Status)
	}
	if v, err := store.DB.Get([]byte("a+b")); err != nil || string(v) != "plus" {
		t.Fatalf("store a+b = %q, %v", v, err)
	}
	if r := doRequest(t, srv, "PUT", "/v1/kv/a%25b", []byte("pct"), nil); r.Status != 204 {
		t.Fatalf("PUT a%%25b status = %d", r.Status)
	}
	if v, err := store.DB.Get([]byte("a%b")); err != nil || string(v) != "pct" {
		t.Fatalf("store a%%b = %q, %v", v, err)
	}

	// Query-form delete of an encoded slash key.
	if r := doRequest(t, srv, "DELETE", "/v1/kv?key=a%2Fb", nil, nil); r.Status != 204 {
		t.Fatalf("DELETE ?key=a%%2Fb status = %d", r.Status)
	}
	if _, err := store.DB.Get([]byte("a/b")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("a/b after delete: err = %v, want ErrNotFound", err)
	}
}

func TestKVEmptyKey(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	cases := []struct {
		method, path string
		body         []byte
	}{
		{"GET", "/v1/kv/", nil},
		{"GET", "/v1/kv", nil},
		{"PUT", "/v1/kv", []byte("x")},
		{"DELETE", "/v1/kv?key=", nil},
	}
	for _, c := range cases {
		r := doRequest(t, srv, c.method, c.path, c.body, nil)
		expectError(t, r, 400, "empty key")
	}
}

func TestKVKeyTooLarge(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "PUT", "/v1/kv/"+strings.Repeat("k", lsm.MaxKeySize+1), []byte("v"), nil)
	expectError(t, r, 400, "key too large")
}

func TestKVBodyLimit(t *testing.T) {
	_, srv := newTestServer(t, Config{MaxBodyBytes: 10})
	r := doRequest(t, srv, "PUT", "/v1/kv/big", make([]byte, 11), nil)
	expectError(t, r, 413, "request body too large")
	if r := doRequest(t, srv, "PUT", "/v1/kv/exact", make([]byte, 10), nil); r.Status != 204 {
		t.Fatalf("10-byte PUT status = %d, want 204", r.Status)
	}
}

func TestKVInjectedErrors(t *testing.T) {
	store, srv := newTestServer(t, Config{})

	t.Run("value too large wrapped", func(t *testing.T) {
		store.setErr(fmt.Errorf("wrap: %w", lsm.ErrValueTooLarge))
		defer store.setErr(nil)
		expectError(t, doRequest(t, srv, "PUT", "/v1/kv/k", []byte("v"), nil), 413, "value too large")
	})

	t.Run("database closed", func(t *testing.T) {
		store.setErr(lsm.ErrClosed)
		defer store.setErr(nil)
		expectError(t, doRequest(t, srv, "GET", "/v1/kv/k", nil, nil), 503, "database closed")
		if r := doRequest(t, srv, "HEAD", "/v1/kv/k", nil, nil); r.Status != 503 {
			t.Fatalf("HEAD status = %d, want 503", r.Status)
		}
		expectError(t, doRequest(t, srv, "PUT", "/v1/kv/k", []byte("v"), nil), 503, "database closed")
		expectError(t, doRequest(t, srv, "DELETE", "/v1/kv/k", nil, nil), 503, "database closed")
	})

	t.Run("internal error", func(t *testing.T) {
		store.setErr(errors.New("boom"))
		defer store.setErr(nil)
		expectError(t, doRequest(t, srv, "GET", "/v1/kv/k", nil, nil), 500, "internal error: boom")
	})
}
