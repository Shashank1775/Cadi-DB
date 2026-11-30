package server

import (
	"encoding/base64"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"reflect"
	"strconv"
	"strings"
	"testing"

	"cadicont/lsm"
)

// bodyScanItem mirrors one scan item; Value is nil when absent from the JSON.
type bodyScanItem struct {
	Key   string  `json:"key"`
	Value *string `json:"value"`
}

// bodyScanPage mirrors a GET /v1/scan response.
type bodyScanPage struct {
	Items []bodyScanItem `json:"items"`
	Next  *string        `json:"next"`
}

// bodyScan issues GET /v1/scan with the given query and returns the raw response.
func bodyScan(t *testing.T, srv *httptest.Server, q url.Values) response {
	t.Helper()
	path := "/v1/scan"
	if len(q) > 0 {
		path += "?" + q.Encode()
	}
	return doRequest(t, srv, http.MethodGet, path, nil, nil)
}

// bodyScanOK issues a scan that must succeed and decodes the page.
func bodyScanOK(t *testing.T, srv *httptest.Server, q url.Values) bodyScanPage {
	t.Helper()
	r := bodyScan(t, srv, q)
	if r.Status != http.StatusOK {
		t.Fatalf("scan %v: status %d body %q", q, r.Status, r.Body)
	}
	var page bodyScanPage
	decodeJSON(t, r.Body, &page)
	return page
}

// bodyKeys returns the keys of a page in order.
func bodyKeys(p bodyScanPage) []string {
	out := make([]string, 0, len(p.Items))
	for _, it := range p.Items {
		out = append(out, it.Key)
	}
	return out
}

// bodySeed writes all keys with value "v" + key through one batch.
func bodySeed(t *testing.T, store *testStore, keys []string) {
	t.Helper()
	b := lsm.NewBatch()
	for _, k := range keys {
		b.Put([]byte(k), []byte("v"+k))
	}
	if err := store.DB.Write(b); err != nil {
		t.Fatalf("seed write: %v", err)
	}
}

func TestScanEmptyDB(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, http.MethodGet, "/v1/scan", nil, nil)
	if r.Status != http.StatusOK || string(r.Body) != `{"items":[],"next":null}` {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
}

func TestScanBasicExactBody(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "a", "1")
	bodyPut(t, store, "b", "2")
	r := doRequest(t, srv, http.MethodGet, "/v1/scan", nil, nil)
	want := `{"items":[{"key":"a","value":"1"},{"key":"b","value":"2"}],"next":null}`
	if r.Status != http.StatusOK || string(r.Body) != want {
		t.Fatalf("got %d %s, want %s", r.Status, r.Body, want)
	}
}

func TestScanOrderDeletesAndRanges(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	var keys []string
	for i := 1; i <= 5; i++ {
		keys = append(keys, fmt.Sprintf("a%d", i))
	}
	for i := 1; i <= 3; i++ {
		keys = append(keys, fmt.Sprintf("b%d", i))
	}
	bodySeed(t, store, keys)
	if err := store.DB.Delete([]byte("a3")); err != nil {
		t.Fatal(err)
	}

	all := bodyKeys(bodyScanOK(t, srv, url.Values{}))
	want := []string{"a1", "a2", "a4", "a5", "b1", "b2", "b3"}
	if !reflect.DeepEqual(all, want) {
		t.Fatalf("all keys = %v, want %v", all, want)
	}

	pre := bodyKeys(bodyScanOK(t, srv, url.Values{"prefix": {"a"}}))
	if !reflect.DeepEqual(pre, []string{"a1", "a2", "a4", "a5"}) {
		t.Fatalf("prefix a = %v", pre)
	}

	rng := bodyKeys(bodyScanOK(t, srv, url.Values{"start": {"a2"}, "end": {"b2"}}))
	if !reflect.DeepEqual(rng, []string{"a2", "a4", "a5", "b1"}) {
		t.Fatalf("start a2 end b2 = %v", rng)
	}
}

func TestScanKeysOnly(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "a", "1")
	bodyPut(t, store, "b", "2")

	for _, val := range []string{"true", "1"} {
		r := bodyScan(t, srv, url.Values{"keys_only": {val}})
		if r.Status != http.StatusOK {
			t.Fatalf("keys_only=%s status %d", val, r.Status)
		}
		if strings.Contains(string(r.Body), `"value"`) {
			t.Fatalf("keys_only=%s body contains value: %s", val, r.Body)
		}
		if got := bodyKeys(bodyScanOK(t, srv, url.Values{"keys_only": {val}})); !reflect.DeepEqual(got, []string{"a", "b"}) {
			t.Fatalf("keys_only=%s keys = %v", val, got)
		}
	}

	r := bodyScan(t, srv, url.Values{"keys_only": {"false"}})
	if !strings.Contains(string(r.Body), `"value":"1"`) {
		t.Fatalf("keys_only=false body = %s", r.Body)
	}

	r = bodyScan(t, srv, url.Values{"keys_only": {"maybe"}})
	expectError(t, r, http.StatusBadRequest, "invalid parameter: keys_only")
}

func TestScanPaginationLimit2(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	var keys []string
	for i := 0; i < 7; i++ {
		keys = append(keys, fmt.Sprintf("p%02d", i))
	}
	bodySeed(t, store, keys)
	assertPaginated(t, srv, url.Values{"limit": {"2"}}, keys)
}

func TestScanPaginationWithPrefix(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodySeed(t, store, []string{"a1", "a2", "a3", "a4", "a5", "b1", "b2"})
	assertPaginated(t, srv, url.Values{"prefix": {"a"}, "limit": {"2"}}, []string{"a1", "a2", "a3", "a4", "a5"})
}

// assertPaginated follows next until it is null (bounded) and checks page sizes and the
// concatenated keys.
func assertPaginated(t *testing.T, srv *httptest.Server, q url.Values, want []string) {
	t.Helper()
	limit := 0
	if q.Get("limit") != "" {
		n, err := strconv.Atoi(q.Get("limit"))
		if err != nil {
			t.Fatalf("bad limit in test: %v", err)
		}
		limit = n
	}
	var got []string
	cur := url.Values{}
	for k, v := range q {
		cur[k] = append([]string(nil), v...)
	}
	for i := 0; ; i++ {
		if i > len(want)+2 {
			t.Fatalf("pagination did not terminate after %d pages", i)
		}
		page := bodyScanOK(t, srv, cur)
		if limit > 0 && len(page.Items) > limit {
			t.Fatalf("page has %d items, limit %d", len(page.Items), limit)
		}
		got = append(got, bodyKeys(page)...)
		if page.Next == nil {
			break
		}
		cur.Set("start", *page.Next)
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("paginated keys = %v, want %v", got, want)
	}
}

func TestScanInvalidLimit(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	for _, lim := range []string{"abc", "0", "-1", ""} {
		r := bodyScan(t, srv, url.Values{"limit": {lim}})
		expectError(t, r, http.StatusBadRequest, "invalid parameter: limit")
	}
}

func TestScanLimitClamp(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	keys := make([]string, 10001)
	for i := range keys {
		keys[i] = fmt.Sprintf("k%05d", i)
	}
	bodySeed(t, store, keys)

	page := bodyScanOK(t, srv, url.Values{"limit": {"20000"}})
	if len(page.Items) != 10000 || page.Next == nil {
		t.Fatalf("limit=20000: %d items, next nil=%v", len(page.Items), page.Next == nil)
	}

	page = bodyScanOK(t, srv, url.Values{"limit": {"99999999999999999999"}})
	if len(page.Items) != 10000 {
		t.Fatalf("huge limit: %d items, want 10000", len(page.Items))
	}

	page = bodyScanOK(t, srv, url.Values{})
	if len(page.Items) != 100 {
		t.Fatalf("default limit: %d items, want 100", len(page.Items))
	}
}

func TestScanEmptyValueAppears(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	bodyPut(t, store, "e", "")
	r := doRequest(t, srv, http.MethodGet, "/v1/scan", nil, nil)
	if !strings.Contains(string(r.Body), `"value":""`) {
		t.Fatalf("body = %s, want empty value field", r.Body)
	}
}

func TestScanBase64(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	prefix := []byte{0xff, 0x00}
	var want []string
	for i := 0; i < 4; i++ {
		k := append(append([]byte(nil), prefix...), byte('0'+i), 0x80)
		if err := store.DB.Put(k, []byte{byte(i)}); err != nil {
			t.Fatal(err)
		}
		want = append(want, string(k))
	}
	if err := store.DB.Put([]byte{0x01}, []byte("other")); err != nil {
		t.Fatal(err)
	}

	q := url.Values{
		"encoding": {"base64"},
		"prefix":   {base64.StdEncoding.EncodeToString(prefix)},
		"limit":    {"1"},
	}
	var got []string
	for i := 0; ; i++ {
		if i > len(want)+2 {
			t.Fatalf("base64 pagination did not terminate")
		}
		page := bodyScanOK(t, srv, q)
		for _, it := range page.Items {
			k, err := base64.StdEncoding.DecodeString(it.Key)
			if err != nil {
				t.Fatalf("key %q not base64: %v", it.Key, err)
			}
			got = append(got, string(k))
		}
		if page.Next == nil {
			break
		}
		q.Set("start", *page.Next)
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("base64 keys = %q, want %q", got, want)
	}
}

func TestScanBase64InvalidStart(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyScan(t, srv, url.Values{"encoding": {"base64"}, "start": {"!!!"}})
	if r.Status != http.StatusBadRequest || !strings.HasPrefix(errorMessage(t, r.Body), "invalid base64: ") {
		t.Fatalf("got %d %s", r.Status, r.Body)
	}
}

func TestScanInvalidEncoding(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := bodyScan(t, srv, url.Values{"encoding": {"bogus"}})
	expectError(t, r, http.StatusBadRequest, "invalid encoding")
}

func TestScanStoreClosed(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	store.setErr(lsm.ErrClosed)
	r := doRequest(t, srv, http.MethodGet, "/v1/scan", nil, nil)
	expectError(t, r, http.StatusServiceUnavailable, "database closed")
}
