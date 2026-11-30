package server

import (
	"bytes"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"cadicont/lsm"
)

func TestRespondErrorStatus(t *testing.T) {
	cases := []struct {
		name   string
		err    error
		status int
		msg    string
	}{
		{"not found", lsm.ErrNotFound, 404, "not found"},
		{"empty key", lsm.ErrEmptyKey, 400, "empty key"},
		{"key too large", lsm.ErrKeyTooLarge, 400, "key too large"},
		{"value too large", lsm.ErrValueTooLarge, 413, "value too large"},
		{"batch too large", lsm.ErrBatchTooLarge, 413, "batch too large"},
		{"closed", lsm.ErrClosed, 503, "database closed"},
		{"max bytes", &http.MaxBytesError{Limit: 1}, 413, "request body too large"},
		{"generic", errors.New("boom"), 500, "internal error: boom"},
	}
	for _, c := range cases {
		wrapped := fmt.Errorf("x: %w", c.err)
		if status, msg := errorStatus(c.err); status != c.status || msg != c.msg {
			t.Errorf("%s: got (%d, %q), want (%d, %q)", c.name, status, msg, c.status, c.msg)
		}
		// The generic message carries err.Error(), so the wrapped form keeps its prefix.
		wantWrapped := c.msg
		if c.name == "generic" {
			wantWrapped = "internal error: x: boom"
		}
		if status, msg := errorStatus(wrapped); status != c.status || msg != wantWrapped {
			t.Errorf("%s wrapped: got (%d, %q), want (%d, %q)", c.name, status, msg, c.status, wantWrapped)
		}
	}
	// A wrapped MaxBytesError seen through a read-error path.
	status, msg := errorStatus(fmt.Errorf("read: %w", &http.MaxBytesError{Limit: 1}))
	if status != 413 || msg != "request body too large" {
		t.Errorf("wrapped MaxBytesError: got (%d, %q)", status, msg)
	}
}

func TestRespondParseEncoding(t *testing.T) {
	if e, ok := parseEncoding(""); !ok || e != encUTF8 {
		t.Errorf(`parseEncoding("") = %v, %v`, e, ok)
	}
	if e, ok := parseEncoding("utf8"); !ok || e != encUTF8 {
		t.Errorf(`parseEncoding("utf8") = %v, %v`, e, ok)
	}
	if e, ok := parseEncoding("base64"); !ok || e != encBase64 {
		t.Errorf(`parseEncoding("base64") = %v, %v`, e, ok)
	}
	for _, s := range []string{"UTF8", "hex", "base64url", "Base64"} {
		if _, ok := parseEncoding(s); ok {
			t.Errorf("parseEncoding(%q) accepted, want rejected", s)
		}
	}
}

func TestEncodingRoundTrip(t *testing.T) {
	bin := []byte{0, 1, 2, 254, 255, '/', '+', '='}
	for _, e := range []encoding{encUTF8, encBase64} {
		// utf8 only round-trips valid UTF-8; binary data is covered by base64.
		data := bin
		if e == encUTF8 {
			data = []byte("plain text ✓")
		}
		s := e.encode(data)
		back, err := e.decode(s)
		if err != nil || !bytes.Equal(back, data) {
			t.Errorf("encoding %v: round trip %v -> %q -> %v (err %v)", e, data, s, back, err)
		}
	}
}

func TestEncodingDecodeEmpty(t *testing.T) {
	for _, e := range []encoding{encUTF8, encBase64} {
		b, err := e.decode("")
		if err != nil {
			t.Errorf("encoding %v: decode(\"\") error %v", e, err)
		}
		if b == nil || len(b) != 0 {
			t.Errorf("encoding %v: decode(\"\") = %#v, want non-nil empty slice", e, b)
		}
	}
}

func TestEncodingBase64DecodeInvalid(t *testing.T) {
	if _, err := encBase64.decode("!!!"); err == nil {
		t.Fatal(`encBase64.decode("!!!") succeeded, want error`)
	}
}

func TestEncodingBase64Padding(t *testing.T) {
	if s := encBase64.encode([]byte{0xff}); s != "/w==" {
		t.Errorf("encode = %q, want padded /w==", s)
	}
	if _, err := encBase64.decode("/w"); err == nil {
		t.Error("unpadded base64 accepted, want error")
	}
}

func TestRespondWriteJSON(t *testing.T) {
	rec := httptest.NewRecorder()
	writeJSON(rec, http.StatusCreated, map[string]int{"a": 1})
	if rec.Code != http.StatusCreated {
		t.Errorf("status = %d", rec.Code)
	}
	if ct := rec.Header().Get("Content-Type"); ct != "application/json" {
		t.Errorf("Content-Type = %q", ct)
	}
	if got := rec.Body.String(); got != `{"a":1}` {
		t.Errorf("body = %q, want compact JSON", got)
	}
}

func TestRespondWriteJSONMarshalFailure(t *testing.T) {
	rec := httptest.NewRecorder()
	writeJSON(rec, http.StatusOK, make(chan int))
	if rec.Code != http.StatusInternalServerError {
		t.Errorf("status = %d, want 500", rec.Code)
	}
	if !strings.HasPrefix(rec.Body.String(), `{"error":"internal error: `) {
		t.Errorf("body = %q", rec.Body.String())
	}
}

func TestRespondDecodeJSONBodyEmpty(t *testing.T) {
	rec := httptest.NewRecorder()
	req := httptest.NewRequest(http.MethodPost, "/", strings.NewReader("   "))
	var v struct{}
	if decodeJSONBody(rec, req, &v) {
		t.Fatal("decodeJSONBody returned true for whitespace body")
	}
	if rec.Code != http.StatusBadRequest {
		t.Errorf("status = %d, want 400", rec.Code)
	}
	if got := rec.Body.String(); got != `{"error":"invalid json: empty body"}` {
		t.Errorf("body = %q", got)
	}
}
