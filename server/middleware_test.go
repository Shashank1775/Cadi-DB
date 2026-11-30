package server

import (
	"bytes"
	"log"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestMiddlewareAuthRequired(t *testing.T) {
	_, srv := newTestServer(t, Config{Token: "s3cret"})
	r := doRequest(t, srv, "GET", "/v1/stats", nil, nil)
	expectError(t, r, 401, "unauthorized")
	if got := r.Header.Get("WWW-Authenticate"); got != "Bearer" {
		t.Fatalf("WWW-Authenticate = %q, want Bearer", got)
	}

	cases := []struct {
		name   string
		auth   string
		status int
	}{
		{"wrong token", "Bearer wrong", 401},
		{"basic scheme", "Basic s3cret", 401},
		{"correct token", "Bearer s3cret", 200},
		{"lowercase scheme", "bearer s3cret", 200},
	}
	for _, c := range cases {
		r := doRequest(t, srv, "GET", "/v1/stats", nil, map[string]string{"Authorization": c.auth})
		if r.Status != c.status {
			t.Fatalf("%s: status = %d, want %d", c.name, r.Status, c.status)
		}
		if c.status == 401 {
			expectError(t, r, 401, "unauthorized")
		}
	}
}

func TestMiddlewareUnknownRouteAuth(t *testing.T) {
	_, srv := newTestServer(t, Config{Token: "s3cret"})
	expectError(t, doRequest(t, srv, "GET", "/nope", nil, nil), 401, "unauthorized")
	expectError(t, doRequest(t, srv, "GET", "/nope", nil, map[string]string{"Authorization": "Bearer s3cret"}), 404, "not found")
}

func TestMiddlewareAuthBeforeBody(t *testing.T) {
	_, srv := newTestServer(t, Config{Token: "s3cret", MaxBodyBytes: 4})
	body := bytes.Repeat([]byte("x"), 100)
	expectError(t, doRequest(t, srv, "PUT", "/v1/kv/k", body, nil), 401, "unauthorized")
}

func TestMiddlewareNoTokenOpen(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	if r := doRequest(t, srv, "GET", "/v1/stats", nil, nil); r.Status != 200 {
		t.Fatalf("status = %d, want 200", r.Status)
	}
}

func TestMiddlewareCatchAll(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	expectError(t, doRequest(t, srv, "GET", "/nope", nil, nil), 404, "not found")
	expectError(t, doRequest(t, srv, "GET", "/v1", nil, nil), 404, "not found")
	expectError(t, doRequest(t, srv, "POST", "/v1/nope", nil, nil), 404, "not found")
}

func TestMiddlewareMethodNotAllowed(t *testing.T) {
	_, srv := newTestServer(t, Config{})

	r := doRequest(t, srv, "POST", "/v1/stats", nil, nil)
	expectError(t, r, 405, "method not allowed")
	if !strings.Contains(r.Header.Get("Allow"), "GET") {
		t.Fatalf("Allow = %q, want GET", r.Header.Get("Allow"))
	}

	r = doRequest(t, srv, "GET", "/v1/mget", nil, nil)
	expectError(t, r, 405, "method not allowed")
	if !strings.Contains(r.Header.Get("Allow"), "POST") {
		t.Fatalf("Allow = %q, want POST", r.Header.Get("Allow"))
	}

	r = doRequest(t, srv, "POST", "/v1/kv/x", nil, nil)
	expectError(t, r, 405, "method not allowed")
	if allow := r.Header.Get("Allow"); !strings.Contains(allow, "PUT") || !strings.Contains(allow, "DELETE") {
		t.Fatalf("Allow = %q, want PUT and DELETE", allow)
	}

	r = doRequest(t, srv, "PUT", "/v1/scan", nil, nil)
	if r.Status != 405 {
		t.Fatalf("PUT /v1/scan status = %d, want 405", r.Status)
	}
}

func TestMiddlewareRequestLogging(t *testing.T) {
	var buf bytes.Buffer
	h := New(newTestStore(t), Config{Logger: log.New(&buf, "", 0)})

	h.ServeHTTP(httptest.NewRecorder(), httptest.NewRequest("GET", "/v1/kv/missing", nil))
	if !strings.Contains(buf.String(), "GET /v1/kv/missing 404") {
		t.Fatalf("log = %q, want GET /v1/kv/missing 404", buf.String())
	}

	h.ServeHTTP(httptest.NewRecorder(), httptest.NewRequest("PUT", "/v1/kv/k", strings.NewReader("v")))
	if !strings.Contains(buf.String(), "PUT /v1/kv/k 204") {
		t.Fatalf("log = %q, want PUT /v1/kv/k 204", buf.String())
	}

	h.ServeHTTP(httptest.NewRecorder(), httptest.NewRequest("GET", "/health", nil))
	if !strings.Contains(buf.String(), "GET /health 200") {
		t.Fatalf("log = %q, want GET /health 200", buf.String())
	}
}

func TestMiddlewareNilLoggerNoPanic(t *testing.T) {
	h := New(newTestStore(t), Config{})
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest("GET", "/v1/kv/missing", nil))
	if rec.Code != 404 {
		t.Fatalf("status = %d, want 404", rec.Code)
	}
}
