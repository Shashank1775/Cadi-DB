package server

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"strings"
	"testing"

	"cadicont/lsm"
)

// bodyMGetResp decodes {"values":[...]} into a slice of optional strings.
type bodyMGetResp struct {
	Values []*string `json:"values"`
}

func TestMGetBasic(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "a", "1")
	bodyPut(t, store, "b", "2")
	bodyPut(t, store, "e", "")

	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a","missing","b","e"]}`), nil)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d, body %q", r.Status, r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
	if got := string(r.Body); got != `{"values":["1",null,"2",""]}` {
		t.Fatalf("body = %s", got)
	}
}

func TestMGetEmptyKeys(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":[]}`), nil)
	if r.Status != http.StatusOK || string(r.Body) != `{"values":[]}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestMGetExplicitUTF8(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "a", "1")
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a"],"encoding":"utf8"}`), nil)
	if r.Status != http.StatusOK || string(r.Body) != `{"values":["1"]}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestMGetBase64(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	key := []byte{0, 255, '/'}
	val := []byte{1, 2, 3, 0}
	if err := store.DB.Put(key, val); err != nil {
		t.Fatal(err)
	}
	body := fmt.Sprintf(`{"keys":[%q,%q],"encoding":"base64"}`,
		base64.StdEncoding.EncodeToString(key), base64.StdEncoding.EncodeToString([]byte("nope")))
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(body), nil)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d, body %q", r.Status, r.Body)
	}
	var got bodyMGetResp
	decodeJSON(t, r.Body, &got)
	if len(got.Values) != 2 || got.Values[0] == nil || got.Values[1] != nil {
		t.Fatalf("values = %s", r.Body)
	}
	dec, err := base64.StdEncoding.DecodeString(*got.Values[0])
	if err != nil || !bytes.Equal(dec, val) {
		t.Fatalf("decoded value = %v (err %v), want %v", dec, err, val)
	}
}

func TestMGetInvalidEncoding(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a"],"encoding":"hex"}`), nil)
	expectError(t, r, http.StatusBadRequest, "invalid encoding")
}

func TestMGetInvalidBase64Key(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["!!!"],"encoding":"base64"}`), nil)
	if r.Status != http.StatusBadRequest {
		t.Fatalf("status = %d, want 400", r.Status)
	}
	if msg := errorMessage(t, r.Body); !strings.HasPrefix(msg, "invalid base64: ") {
		t.Fatalf("error = %q", msg)
	}
}

func TestMGetKeysParameter(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	for _, body := range []string{`{}`, `{"keys":null}`} {
		r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(body), nil)
		expectError(t, r, http.StatusBadRequest, "invalid parameter: keys")
	}
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":"a"}`), nil)
	if r.Status != http.StatusBadRequest || !strings.HasPrefix(errorMessage(t, r.Body), "invalid json: ") {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestMGetKeyCountLimit(t *testing.T) {
	_, srv := newTestServer(t, Config{})

	tooMany := make([]string, maxMGetKeys+1)
	for i := range tooMany {
		tooMany[i] = "k"
	}
	big, err := json.Marshal(mgetRequest{Keys: tooMany})
	if err != nil {
		t.Fatal(err)
	}
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", big, nil)
	expectError(t, r, http.StatusBadRequest, "invalid parameter: keys")

	exact := tooMany[:maxMGetKeys]
	ok, err := json.Marshal(mgetRequest{Keys: exact})
	if err != nil {
		t.Fatal(err)
	}
	r = doRequest(t, srv, http.MethodPost, "/v1/mget", ok, nil)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d, body %q", r.Status, r.Body)
	}
	var got bodyMGetResp
	decodeJSON(t, r.Body, &got)
	if len(got.Values) != maxMGetKeys {
		t.Fatalf("values = %d, want %d", len(got.Values), maxMGetKeys)
	}
}

func TestMGetEmptyAndOversizedKey(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":[""]}`), nil)
	expectError(t, r, http.StatusBadRequest, "empty key")

	long, err := json.Marshal(mgetRequest{Keys: []string{strings.Repeat("a", lsm.MaxKeySize+1)}})
	if err != nil {
		t.Fatal(err)
	}
	r = doRequest(t, srv, http.MethodPost, "/v1/mget", long, nil)
	expectError(t, r, http.StatusBadRequest, "key too large")
}

func TestMGetBadJSON(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte("   "), nil)
	expectError(t, r, http.StatusBadRequest, "invalid json: empty body")

	r = doRequest(t, srv, http.MethodPost, "/v1/mget", []byte("{"), nil)
	if r.Status != http.StatusBadRequest || !strings.HasPrefix(errorMessage(t, r.Body), "invalid json: ") {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestMGetUnknownFieldIgnored(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a"],"x":1}`), nil)
	if r.Status != http.StatusOK {
		t.Fatalf("status = %d, body %q", r.Status, r.Body)
	}
}

func TestMGetStoreErrors(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "a", "1")

	store.setErr(lsm.ErrClosed)
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a"]}`), nil)
	expectError(t, r, http.StatusServiceUnavailable, "database closed")

	store.setErr(errors.New("boom"))
	r = doRequest(t, srv, http.MethodPost, "/v1/mget", []byte(`{"keys":["a"]}`), nil)
	expectError(t, r, http.StatusInternalServerError, "internal error: boom")
}

func TestMGetBodyTooLarge(t *testing.T) {
	_, srv := newTestServer(t, Config{MaxBodyBytes: 32})
	body := []byte(`{"keys":["` + strings.Repeat("a", 100) + `"]}`)
	r := doRequest(t, srv, http.MethodPost, "/v1/mget", body, nil)
	expectError(t, r, http.StatusRequestEntityTooLarge, "request body too large")
}

// bodyPut seeds a value through the real engine, failing the test on error.
func bodyPut(t *testing.T, store *testStore, key, value string) {
	t.Helper()
	if err := store.DB.Put([]byte(key), []byte(value)); err != nil {
		t.Fatalf("Put(%q): %v", key, err)
	}
}
