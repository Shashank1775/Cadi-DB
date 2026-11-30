package main

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// sampleReport returns a report with all three sections filled with known numbers.
func sampleReport() *Report {
	rep := &Report{
		Version:   reportVersion,
		Timestamp: "2026-01-02T03:04:05Z",
		GoVersion: "go1.22.0",
		GOOS:      "linux",
		GOARCH:    "amd64",
		NumCPU:    8,
		Config: ReportConfig{
			Subcommand: "all",
			N:          200000,
			C:          8,
			ValueSize:  100,
			Sync:       "interval",
			Quick:      false,
			Seed:       1,
			Tables:     16,
		},
		Engine: &EngineSection{
			Write: Phase{Ops: 200000, Seconds: 1.2341, OpsPerSec: 162074.4, P50Us: 3.14, P95Us: 9.8, P99Us: 25, MaxUs: 2100.44, Errors: 0},
			Read:  Phase{Ops: 200000, Seconds: 0.5, OpsPerSec: 400000, P50Us: 1.2, P95Us: 4.5, P99Us: 8.25, MaxUs: 900.1, Errors: 1},
		},
		HTTP: &HTTPSection{
			Target: inProcessLabel,
			Write:  Phase{Ops: 50000, Seconds: 2, OpsPerSec: 25000, P50Us: 40, P95Us: 80, P99Us: 120, MaxUs: 3000, Errors: 0},
			Read:   Phase{Ops: 50000, Seconds: 1, OpsPerSec: 50000, P50Us: 20, P95Us: 35, P99Us: 60, MaxUs: 1500, Errors: 0},
		},
		Bloom: &BloomSection{
			Keys:    3000,
			Tables:  4,
			Lookups: 1500,
			Negative: BloomPair{
				Off:     BloomRun{Phase: Phase{Ops: 1500, OpsPerSec: 1000, P50Us: 100, P99Us: 300, Errors: 0}, BlockReadsPerLookup: 3.5, BloomChecks: 0, BloomNegatives: 0, FalsePositives: 0},
				On:      BloomRun{Phase: Phase{Ops: 1500, OpsPerSec: 7420, P50Us: 12.5, P99Us: 40, Errors: 0}, BlockReadsPerLookup: 0.125, BloomChecks: 1500, BloomNegatives: 1480, FalsePositives: 20},
				Speedup: 7.42,
			},
			Positive: BloomPair{
				Off:     BloomRun{Phase: Phase{Ops: 1500, OpsPerSec: 2000, P50Us: 50, P99Us: 90, Errors: 0}, BlockReadsPerLookup: 2, BloomChecks: 0},
				On:      BloomRun{Phase: Phase{Ops: 1500, OpsPerSec: 2100, P50Us: 48, P99Us: 88, Errors: 3}, BlockReadsPerLookup: 2, BloomChecks: 1500},
				Speedup: 1.05,
			},
		},
	}
	return rep
}

func TestWriteMarkdownFull(t *testing.T) {
	var buf bytes.Buffer
	writeMarkdown(&buf, sampleReport())
	out := buf.String()

	header := "# cadibench all (n=200000, c=8, value=100B, sync=interval, quick=false, go=go1.22.0, linux/amd64, cpus=8)\n"
	if !strings.HasPrefix(out, header+"\n") {
		t.Fatalf("header mismatch; output starts with:\n%s", out)
	}
	if !strings.Contains(out, "| phase | ops | seconds | ops/s | p50 µs | p95 µs | p99 µs | max µs | errors |\n|---|---|---|---|---|---|---|---|---|\n") {
		t.Errorf("engine table header missing")
	}
	wantWrite := "| write | 200000 | 1.234 | 162074 | 3.1 | 9.8 | 25.0 | 2100.4 | 0 |"
	if !strings.Contains(out, wantWrite+"\n") {
		t.Errorf("missing exact write row %q in:\n%s", wantWrite, out)
	}
	if got := phaseRow("write", Phase{Ops: 200000, Seconds: 1.2341, OpsPerSec: 162074.4, P50Us: 3.14, P95Us: 9.8, P99Us: 25, MaxUs: 2100.44, Errors: 0}); got != wantWrite {
		t.Errorf("phaseRow = %q, want %q", got, wantWrite)
	}
	if !strings.Contains(out, "## http (in-process)\n") {
		t.Errorf("missing http heading")
	}
	if !strings.Contains(out, "## bloom (keys=3000, tables=4, lookups=1500)\n") {
		t.Errorf("missing bloom heading")
	}
	wantBloomRow := "| negative | on | 7420 | 12.5 | 40.0 | 0.125 | 1500 | 1480 | 20 | 0 |"
	if !strings.Contains(out, wantBloomRow+"\n") {
		t.Errorf("missing bloom row %q in:\n%s", wantBloomRow, out)
	}
	if !strings.Contains(out, "| lookup | speedup (on vs off) |\n|---|---|\n") {
		t.Errorf("missing speedup table header")
	}
	if !strings.Contains(out, "| negative | 7.42x |\n") {
		t.Errorf("missing speedup row")
	}
	if !strings.Contains(out, "| positive | 1.05x |\n") {
		t.Errorf("missing positive speedup row")
	}

	iEngine := strings.Index(out, "## engine")
	iHTTP := strings.Index(out, "## http")
	iBloom := strings.Index(out, "## bloom")
	if iEngine < 0 || iHTTP < 0 || iBloom < 0 {
		t.Fatalf("a section is missing: engine=%d http=%d bloom=%d", iEngine, iHTTP, iBloom)
	}
	if !(iEngine < iHTTP && iHTTP < iBloom) {
		t.Errorf("sections out of order: engine=%d http=%d bloom=%d", iEngine, iHTTP, iBloom)
	}
}

func TestWriteMarkdownBloomOnly(t *testing.T) {
	rep := sampleReport()
	rep.Engine = nil
	rep.HTTP = nil
	var buf bytes.Buffer
	writeMarkdown(&buf, rep)
	out := buf.String()
	if strings.Contains(out, "## engine") {
		t.Errorf("bloom-only report contains engine section:\n%s", out)
	}
	if strings.Contains(out, "## http") {
		t.Errorf("bloom-only report contains http section:\n%s", out)
	}
	if !strings.Contains(out, "## bloom (keys=3000, tables=4, lookups=1500)") {
		t.Errorf("bloom-only report missing bloom section:\n%s", out)
	}
}

func TestWriteMarkdownNoSections(t *testing.T) {
	rep := sampleReport()
	rep.Engine, rep.HTTP, rep.Bloom = nil, nil, nil
	var buf bytes.Buffer
	writeMarkdown(&buf, rep)
	want := "# cadibench all (n=200000, c=8, value=100B, sync=interval, quick=false, go=go1.22.0, linux/amd64, cpus=8)\n\n"
	if buf.String() != want {
		t.Errorf("output = %q, want %q", buf.String(), want)
	}
}

func TestEngineOnlyJSONKeys(t *testing.T) {
	rep := sampleReport()
	rep.HTTP = nil
	rep.Bloom = nil
	b, err := json.Marshal(rep)
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]any
	if err := json.Unmarshal(b, &m); err != nil {
		t.Fatal(err)
	}
	if _, ok := m["engine"]; !ok {
		t.Error(`"engine" key missing`)
	}
	if _, ok := m["http"]; ok {
		t.Error(`"http" key present but section is nil`)
	}
	if _, ok := m["bloom"]; ok {
		t.Error(`"bloom" key present but section is nil`)
	}
}

func TestBloomRunFlattened(t *testing.T) {
	b, err := json.Marshal(BloomRun{Phase: Phase{Ops: 1}, BlockReadsPerLookup: 2.5, BloomChecks: 3, BloomNegatives: 4, FalsePositives: 5})
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]any
	if err := json.Unmarshal(b, &m); err != nil {
		t.Fatal(err)
	}
	for _, k := range []string{"ops", "seconds", "ops_per_sec", "p50_us", "p95_us", "p99_us", "max_us", "errors",
		"block_reads_per_lookup", "bloom_checks", "bloom_negatives", "false_positives"} {
		if _, ok := m[k]; !ok {
			t.Errorf("BloomRun JSON missing key %q", k)
		}
	}
	if _, ok := m["Phase"]; ok {
		t.Error("BloomRun JSON contains a Phase key; embedding should be flattened")
	}
}

func TestWriteJSONReportFormat(t *testing.T) {
	path := filepath.Join(t.TempDir(), "r.json")
	if err := writeJSONReport(path, sampleReport()); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(string(data), "{\n  \"version\": 1,") {
		t.Errorf("unexpected JSON prefix: %q", string(data[:min(len(data), 40)]))
	}
	var rep Report
	if err := json.Unmarshal(data, &rep); err != nil {
		t.Fatalf("written JSON does not unmarshal: %v", err)
	}
	if rep.Engine == nil || rep.Engine.Write.Ops != 200000 {
		t.Errorf("round-trip lost engine data: %+v", rep.Engine)
	}
}
