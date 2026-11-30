package main

import (
	"io"
	"os"
	"testing"

	"cadicont/lsm"
)

// blConfig returns a small bloom benchmark configuration rooted in a test temp dir.
func blConfig(t *testing.T, n, tables int) *Config {
	t.Helper()
	return &Config{
		Subcommand: "bloom",
		N:          n,
		C:          4,
		ValueSize:  16,
		Sync:       lsm.SyncNever,
		SyncName:   "never",
		Dir:        t.TempDir(),
		Tables:     tables,
		Seed:       1,
		Log:        io.Discard,
	}
}

// blRun runs benchBloom and fails the test on a setup error.
func blRun(t *testing.T, cfg *Config) *BloomSection {
	t.Helper()
	sec, err := benchBloom(cfg)
	if err != nil {
		t.Fatalf("benchBloom: %v", err)
	}
	if sec == nil {
		t.Fatal("benchBloom returned nil section")
	}
	return sec
}

// blAssertDirEmpty checks that the benchmark left nothing behind in cfg.Dir.
func blAssertDirEmpty(t *testing.T, dir string) {
	t.Helper()
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatalf("ReadDir: %v", err)
	}
	if len(entries) != 0 {
		t.Fatalf("data dir not cleaned up, found %d entries", len(entries))
	}
}

func TestBenchBloom(t *testing.T) {
	cfg := blConfig(t, 4000, 4)
	sec := blRun(t, cfg)

	if sec.Keys != 4000 {
		t.Errorf("Keys = %d, want 4000", sec.Keys)
	}
	if sec.Tables != 4 {
		t.Errorf("Tables = %d, want 4", sec.Tables)
	}
	if sec.Lookups != 2000 {
		t.Errorf("Lookups = %d, want 2000", sec.Lookups)
	}

	runs := map[string]BloomRun{
		"negative/off": sec.Negative.Off,
		"negative/on":  sec.Negative.On,
		"positive/off": sec.Positive.Off,
		"positive/on":  sec.Positive.On,
	}
	for name, r := range runs {
		if r.Ops != 2000 {
			t.Errorf("%s: Ops = %d, want 2000", name, r.Ops)
		}
		if r.Errors != 0 {
			t.Errorf("%s: Errors = %d, want 0", name, r.Errors)
		}
	}

	if sec.Negative.Off.BloomChecks != 0 {
		t.Errorf("negative/off BloomChecks = %d, want 0", sec.Negative.Off.BloomChecks)
	}
	if sec.Negative.Off.BlockReadsPerLookup < 3.9 {
		t.Errorf("negative/off BlockReadsPerLookup = %v, want >= 3.9", sec.Negative.Off.BlockReadsPerLookup)
	}
	if sec.Negative.On.BloomChecks == 0 {
		t.Error("negative/on BloomChecks = 0, want > 0")
	}
	if sec.Negative.On.BloomNegatives == 0 {
		t.Error("negative/on BloomNegatives = 0, want > 0")
	}
	if sec.Negative.On.BlockReadsPerLookup >= sec.Negative.Off.BlockReadsPerLookup {
		t.Errorf("negative/on BlockReadsPerLookup = %v, want < off (%v)",
			sec.Negative.On.BlockReadsPerLookup, sec.Negative.Off.BlockReadsPerLookup)
	}
	if sec.Positive.On.BlockReadsPerLookup < 1 {
		t.Errorf("positive/on BlockReadsPerLookup = %v, want >= 1", sec.Positive.On.BlockReadsPerLookup)
	}
	if sec.Positive.Off.BloomChecks != 0 {
		t.Errorf("positive/off BloomChecks = %d, want 0", sec.Positive.Off.BloomChecks)
	}
	if sec.Negative.Speedup <= 0 || sec.Positive.Speedup <= 0 {
		t.Errorf("speedups = %v/%v, want both > 0", sec.Negative.Speedup, sec.Positive.Speedup)
	}

	blAssertDirEmpty(t, cfg.Dir)
}

func TestBenchBloomMoreTablesThanKeys(t *testing.T) {
	cfg := blConfig(t, 3, 8)
	sec := blRun(t, cfg)

	if sec.Lookups != 1000 {
		t.Errorf("Lookups = %d, want 1000", sec.Lookups)
	}
	if sec.Tables < 1 || sec.Tables > 3 {
		t.Errorf("Tables = %d, want in [1,3]", sec.Tables)
	}
	for name, p := range map[string]BloomPair{"negative": sec.Negative, "positive": sec.Positive} {
		if p.Off.Errors != 0 || p.On.Errors != 0 {
			t.Errorf("%s: errors off=%d on=%d, want 0", name, p.Off.Errors, p.On.Errors)
		}
	}
	blAssertDirEmpty(t, cfg.Dir)
}

func TestBenchBloomDeterministic(t *testing.T) {
	first := blRun(t, blConfig(t, 4000, 4))
	second := blRun(t, blConfig(t, 4000, 4))

	if first.Negative.On.BloomChecks != second.Negative.On.BloomChecks {
		t.Errorf("negative/on BloomChecks differ across identical runs: %d vs %d",
			first.Negative.On.BloomChecks, second.Negative.On.BloomChecks)
	}
	if first.Negative.On.BloomNegatives != second.Negative.On.BloomNegatives {
		t.Errorf("negative/on BloomNegatives differ across identical runs: %d vs %d",
			first.Negative.On.BloomNegatives, second.Negative.On.BloomNegatives)
	}
}

func TestBenchBloomRegistered(t *testing.T) {
	if runBloom == nil {
		t.Fatal("runBloom is nil; bloom.go init did not register the runner")
	}
}
