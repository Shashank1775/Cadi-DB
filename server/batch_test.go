package server

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"cadicont/lsm"
)

// bodyPostBatch sends body to POST /v1/batch.
func bodyPostBatch(t *testing.T, srv *httptest.Server, body string) response {
	t.Helper()
	return doRequest(t, srv, http.MethodPost, "/v1/batch", []byte(body), nil)
}

func TestBatchMixedOps(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "k2", "old")

	r := doRequest(t, srv, http.MethodPost, "/v1/batch",
		[]byte(`{"ops":[{"op":"put","key":"k","value":"v"},{"op":"delete","key":"k2"}]}`), nil)
	if r.Status != http.StatusOK || string(r.Body) != `{"applied":2}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
	if v, err := store.DB.Get([]byte("k")); err != nil || string(v) != "v" {
		t.Fatalf("k = %q, %v", v, err)
	}
	if _, err := store.DB.Get([]byte("k2")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("k2 err = %v, want ErrNotFound", err)
	}
}

func TestBatchLaterOpWins(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"ops":[{"op":"put","key":"x","value":"1"},{"op":"delete","key":"x"},{"op":"put","key":"y","value":"1"},{"op":"put","key":"y","value":"2"}]}`)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d body %q", r.Status, r.Body)
	}
	if _, err := store.DB.Get([]byte("x")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("x err = %v, want ErrNotFound", err)
	}
	if v, err := store.DB.Get([]byte("y")); err != nil || string(v) != "2" {
		t.Fatalf("y = %q, %v; want 2", v, err)
	}
}

func TestBatchEmptyValue(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"ops":[{"op":"put","key":"e","value":""}]}`)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d body %q", r.Status, r.Body)
	}
	v, err := store.DB.Get([]byte("e"))
	if err != nil || len(v) != 0 {
		t.Fatalf("e = %q, %v; want empty value", v, err)
	}
}

func TestBatchEmptyOps(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"ops":[]}`)
	if r.Status != http.StatusOK || string(r.Body) != `{"applied":0}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestBatchOpsParameter(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{}`)
	expectError(t, r, http.StatusBadRequest, "invalid parameter: ops")

	many := make([]batchOp, maxBatchOps+1)
	for i := range many {
		many[i] = batchOp{Op: "delete", Key: "k"}
	}
	big, err := json.Marshal(batchRequest{Ops: many})
	if err != nil {
		t.Fatal(err)
	}
	r = doRequest(t, srv, http.MethodPost, "/v1/batch", big, nil)
	expectError(t, r, http.StatusBadRequest, "invalid parameter: ops")
}

func TestBatchInvalidOp(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	for _, body := range []string{
		`{"ops":[{"op":"upsert","key":"a","value":"1"}]}`,
		`{"ops":[{"key":"a","value":"1"}]}`,
		`{"ops":[{"op":"PUT","key":"a","value":"1"}]}`,
	} {
		r := bodyPostBatch(t, srv, body)
		expectError(t, r, http.StatusBadRequest, "invalid parameter: op")
	}
}

func TestBatchInvalidValue(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	for _, body := range []string{
		`{"ops":[{"op":"put","key":"a"}]}`,
		`{"ops":[{"op":"put","key":"a","value":null}]}`,
		`{"ops":[{"op":"put","key":"a","value":5}]}`,
		`{"ops":[{"op":"put","key":"a","value":{"x":1}}]}`,
		`{"ops":[{"op":"put","key":"a","value":true}]}`,
	} {
		r := bodyPostBatch(t, srv, body)
		expectError(t, r, http.StatusBadRequest, "invalid parameter: value")
	}
}

func TestBatchDeleteIgnoresValue(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "d", "x")
	r := bodyPostBatch(t, srv, `{"ops":[{"op":"delete","key":"d","value":5}]}`)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d body %q", r.Status, r.Body)
	}
	if _, err := store.DB.Get([]byte("d")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("d err = %v, want ErrNotFound", err)
	}
}

func TestBatchAtomicityEmptyKey(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"ops":[{"op":"put","key":"a","value":"1"},{"op":"put","key":"","value":"x"}]}`)
	expectError(t, r, http.StatusBadRequest, "empty key")
	if _, err := store.DB.Get([]byte("a")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("a was stored despite failed batch: %v", err)
	}
}

func TestBatchAtomicityInvalidOp(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"ops":[{"op":"put","key":"a","value":"1"},{"op":"bad"}]}`)
	expectError(t, r, http.StatusBadRequest, "invalid parameter: op")
	if _, err := store.DB.Get([]byte("a")); !errors.Is(err, lsm.ErrNotFound) {
		t.Fatalf("a was stored despite invalid op: %v", err)
	}
	if _, _, writes := store.counts(); writes != 0 {
		t.Fatalf("writes = %d, want 0", writes)
	}
}

func TestBatchBase64RoundTrip(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	key := []byte{0, 255, '+', '/'}
	val := []byte{1, 0, 254, 'x'}
	k64 := base64.StdEncoding.EncodeToString(key)
	v64 := base64.StdEncoding.EncodeToString(val)
	body := fmt.Sprintf(`{"encoding":"base64","ops":[{"op":"put","key":%q,"value":%q}]}`, k64, v64)
	r := bodyPostBatch(t, srv, body)
	if r.Status != http.StatusOK || string(r.Body) != `{"applied":1}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
	got, err := store.DB.Get(key)
	if err != nil || !bytes.Equal(got, val) {
		t.Fatalf("stored value = %v, %v; want %v", got, err, val)
	}
}

func TestBatchInvalidBase64Value(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"encoding":"base64","ops":[{"op":"put","key":"YQ==","value":"!!!"}]}`)
	if r.Status != http.StatusBadRequest || !strings.HasPrefix(errorMessage(t, r.Body), "invalid base64: ") {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestBatchInvalidEncoding(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyPostBatch(t, srv, `{"encoding":"nope","ops":[]}`)
	expectError(t, r, http.StatusBadRequest, "invalid encoding")
}

func TestBatchKeyTooLarge(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	body, err := json.Marshal(batchRequest{Ops: []batchOp{{
		Op:    "put",
		Key:   strings.Repeat("k", lsm.MaxKeySize+1),
		Value: json.RawMessage(`"v"`),
	}}})
	if err != nil {
		t.Fatal(err)
	}
	r := doRequest(t, srv, http.MethodPost, "/v1/batch", body, nil)
	expectError(t, r, http.StatusBadRequest, "key too large")
}

func TestBatchStoreErrors(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	req := []byte(`{"ops":[{"op":"put","key":"a","value":"1"}]}`)

	store.setErr(lsm.ErrBatchTooLarge)
	r := doRequest(t, srv, http.MethodPost, "/v1/batch", req, nil)
	expectError(t, r, http.StatusRequestEntityTooLarge, "batch too large")

	store.setErr(fmt.Errorf("w: %w", lsm.ErrValueTooLarge))
	r = doRequest(t, srv, http.MethodPost, "/v1/batch", req, nil)
	expectError(t, r, http.StatusRequestEntityTooLarge, "value too large")

	store.setErr(lsm.ErrClosed)
	r = doRequest(t, srv, http.MethodPost, "/v1/batch", req, nil)
	expectError(t, r, http.StatusServiceUnavailable, "database closed")
}
