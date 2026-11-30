package server

import (
	"testing"

	"cadicont/lsm"
)

func TestStatsFields(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "GET", "/v1/stats", nil, nil)
	if r.Status != 200 {
		t.Fatalf("status = %d, want 200", r.Status)
	}
	if ct := r.Header.Get("Content-Type"); ct != "application/json" {
		t.Fatalf("Content-Type = %q", ct)
	}
	var m map[string]any
	decodeJSON(t, r.Body, &m)
	keys := []string{
		"memtable_bytes", "memtable_entries", "immutable_memtables", "tables", "tables_per_tier",
		"table_bytes", "table_entries", "next_file_num", "bloom_enabled", "sync_mode", "auto_compaction",
		"gets", "puts", "deletes", "batches", "scans", "write_groups", "wal_syncs", "wal_bytes",
		"write_stalls", "flushes", "compactions", "compaction_bytes_written", "table_probes",
		"bloom_checks", "bloom_negatives", "bloom_false_positives", "table_block_reads",
	}
	if len(keys) != 28 {
		t.Fatalf("test key list has %d entries, want 28", len(keys))
	}
	for _, k := range keys {
		if _, ok := m[k]; !ok {
			t.Errorf("stats missing key %q", k)
		}
	}
	if len(m) != len(keys) {
		t.Errorf("stats has %d keys, want %d", len(m), len(keys))
	}
	if arr, ok := m["tables_per_tier"].([]any); !ok || arr == nil {
		t.Fatalf("tables_per_tier = %#v, want non-null JSON array", m["tables_per_tier"])
	}
}

func TestStatsCountsPuts(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	if r := doRequest(t, srv, "PUT", "/v1/kv/s", []byte("1"), nil); r.Status != 204 {
		t.Fatalf("PUT status = %d", r.Status)
	}
	r := doRequest(t, srv, "GET", "/v1/stats", nil, nil)
	var st lsm.Stats
	decodeJSON(t, r.Body, &st)
	if st.Puts < 1 {
		t.Fatalf("puts = %d, want >= 1", st.Puts)
	}
}

func TestAdminFlush(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	doRequest(t, srv, "PUT", "/v1/kv/f", []byte("v"), nil)
	r := doRequest(t, srv, "POST", "/v1/admin/flush", nil, nil)
	if r.Status != 200 || string(r.Body) != `{"ok":true}` {
		t.Fatalf("flush = %d %q", r.Status, r.Body)
	}
	if flushes, _, _ := store.counts(); flushes != 1 {
		t.Fatalf("flushes = %d, want 1", flushes)
	}
	var st lsm.Stats
	decodeJSON(t, doRequest(t, srv, "GET", "/v1/stats", nil, nil).Body, &st)
	if st.Tables < 1 {
		t.Fatalf("tables = %d, want >= 1", st.Tables)
	}
}

func TestAdminCompact(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	doRequest(t, srv, "PUT", "/v1/kv/c", []byte("v"), nil)
	r := doRequest(t, srv, "POST", "/v1/admin/compact", nil, nil)
	if r.Status != 200 || string(r.Body) != `{"ok":true}` {
		t.Fatalf("compact = %d %q", r.Status, r.Body)
	}
	if _, compacts, _ := store.counts(); compacts != 1 {
		t.Fatalf("compacts = %d, want 1", compacts)
	}
}

func TestAdminClosed(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	store.setErr(lsm.ErrClosed)
	expectError(t, doRequest(t, srv, "POST", "/v1/admin/flush", nil, nil), 503, "database closed")
	expectError(t, doRequest(t, srv, "POST", "/v1/admin/compact", nil, nil), 503, "database closed")
}

func TestAdminBloom(t *testing.T) {
	store, srv := newTestServer(t, Config{})
	okCases := []struct {
		query string
		want  bool
	}{
		{"enabled=false", false},
		{"enabled=1", true},
		{"enabled=0", false},
		{"enabled=true", true},
	}
	for _, c := range okCases {
		r := doRequest(t, srv, "POST", "/v1/admin/bloom?"+c.query, nil, nil)
		wantBody := `{"bloom_enabled":false}`
		if c.want {
			wantBody = `{"bloom_enabled":true}`
		}
		if r.Status != 200 || string(r.Body) != wantBody {
			t.Fatalf("%s: status %d body %q, want 200 %s", c.query, r.Status, r.Body, wantBody)
		}
		if store.BloomEnabled() != c.want {
			t.Fatalf("%s: BloomEnabled() = %v, want %v", c.query, store.BloomEnabled(), c.want)
		}
	}
	for _, q := range []string{"", "enabled=yes"} {
		path := "/v1/admin/bloom"
		if q != "" {
			path += "?" + q
		}
		expectError(t, doRequest(t, srv, "POST", path, nil, nil), 400, "invalid parameter: enabled")
	}
}

func TestAdminFlushWrongMethod(t *testing.T) {
	_, srv := newTestServer(t, Config{})
	r := doRequest(t, srv, "GET", "/v1/admin/flush", nil, nil)
	if r.Status != 405 {
		t.Fatalf("GET /v1/admin/flush status = %d, want 405", r.Status)
	}
}
