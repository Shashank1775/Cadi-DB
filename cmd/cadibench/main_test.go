package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func parseArgs(t *testing.T, args ...string) (*Config, error) {
	t.Helper()
	return parseConfig(args, &bytes.Buffer{})
}

func mustParse(t *testing.T, args ...string) *Config {
	t.Helper()
	cfg, err := parseArgs(t, args...)
	if err != nil {
		t.Fatalf("parseConfig(%q) error: %v", args, err)
	}
	return cfg
}

func TestParseConfigDefaults(t *testing.T) {
	cfg := mustParse(t)
	if cfg.Subcommand != "all" {
		t.Errorf("Subcommand = %q, want all", cfg.Subcommand)
	}
	if cfg.N != 200000 {
		t.Errorf("N = %d, want 200000", cfg.N)
	}
	if cfg.C != 8 {
		t.Errorf("C = %d, want 8", cfg.C)
	}
	if cfg.ValueSize != 100 {
		t.Errorf("ValueSize = %d, want 100", cfg.ValueSize)
	}
	if cfg.SyncName != "interval" {
		t.Errorf("SyncName = %q, want interval", cfg.SyncName)
	}
	if cfg.Tables != 16 {
		t.Errorf("Tables = %d, want 16", cfg.Tables)
	}
	if cfg.Seed != 1 {
		t.Errorf("Seed = %d, want 1", cfg.Seed)
	}
}

func TestParseConfigQuick(t *testing.T) {
	cfg := mustParse(t, "-quick")
	if cfg.Subcommand != "all" || cfg.N != 20000 || !cfg.Quick {
		t.Errorf("quick: Subcommand=%q N=%d Quick=%t", cfg.Subcommand, cfg.N, cfg.Quick)
	}
}

func TestParseConfigExplicitNOverridesQuick(t *testing.T) {
	cfg := mustParse(t, "engine", "-quick", "-n", "500")
	if cfg.N != 500 {
		t.Errorf("N = %d, want 500", cfg.N)
	}
	if cfg.Subcommand != "engine" {
		t.Errorf("Subcommand = %q, want engine", cfg.Subcommand)
	}
}

func TestParseConfigURLTrailingSlash(t *testing.T) {
	cfg := mustParse(t, "http", "-url", "http://x:1/")
	if cfg.URL != "http://x:1" {
		t.Errorf("URL = %q, want http://x:1", cfg.URL)
	}
}

func TestParseConfigSyncCaseInsensitive(t *testing.T) {
	cfg := mustParse(t, "bloom", "-sync", "NEVER")
	if cfg.SyncName != "never" {
		t.Errorf("SyncName = %q, want never", cfg.SyncName)
	}
}

func TestParseConfigUsageErrors(t *testing.T) {
	cases := [][]string{
		{"bogus"},
		{"engine", "-sync", "weird"},
		{"-c", "0"},
		{"-n", "0"},
		{"-tables", "0"},
		{"-value-size", "-1"},
		{"-nosuchflag"},
		{"engine", "extra"},
	}
	for _, args := range cases {
		_, err := parseArgs(t, args...)
		if !errors.Is(err, errUsage) {
			t.Errorf("parseConfig(%q) error = %v, want errUsage", args, err)
		}
	}
}

func TestRunExitCodes(t *testing.T) {
	var out, errb bytes.Buffer
	if code := run([]string{"bogus"}, &out, &errb); code != 2 {
		t.Errorf("bogus subcommand: code = %d, want 2", code)
	}
	out.Reset()
	errb.Reset()
	if code := run([]string{"-c", "0"}, &out, &errb); code != 2 {
		t.Errorf("-c 0: code = %d, want 2", code)
	}
	out.Reset()
	errb.Reset()
	if code := run([]string{"-h"}, &out, &errb); code != 0 {
		t.Errorf("-h: code = %d, want 0", code)
	}
}

func TestRunAllSmall(t *testing.T) {
	if runEngine == nil || runHTTP == nil || runBloom == nil {
		t.Skip("workload runners not registered")
	}
	var out, errb bytes.Buffer
	jsonPath := filepath.Join(t.TempDir(), "b.json")
	code := run([]string{"all", "-n", "3000", "-c", "4", "-tables", "4", "-dir", t.TempDir(), "-json", jsonPath}, &out, &errb)
	if code != 0 {
		t.Fatalf("run(all) code = %d; stderr:\n%s", code, errb.String())
	}
	stdout := out.String()
	for _, want := range []string{"## engine", "## http (in-process)", "## bloom (keys=3000"} {
		if !strings.Contains(stdout, want) {
			t.Errorf("stdout missing %q", want)
		}
	}

	data, err := os.ReadFile(jsonPath)
	if err != nil {
		t.Fatal(err)
	}
	var rep Report
	if err := json.Unmarshal(data, &rep); err != nil {
		t.Fatalf("JSON report does not unmarshal: %v", err)
	}
	if rep.Engine == nil || rep.HTTP == nil || rep.Bloom == nil {
		t.Fatalf("missing section(s): engine=%v http=%v bloom=%v", rep.Engine != nil, rep.HTTP != nil, rep.Bloom != nil)
	}
	if rep.Engine.Write.Ops != 3000 {
		t.Errorf("engine write ops = %d, want 3000", rep.Engine.Write.Ops)
	}
	if rep.HTTP.Write.Ops != 1000 {
		t.Errorf("http write ops = %d, want 1000", rep.HTTP.Write.Ops)
	}
	if rep.Bloom.Lookups != 1500 {
		t.Errorf("bloom lookups = %d, want 1500", rep.Bloom.Lookups)
	}
	if n := sectionErrors(&rep); n != 0 {
		t.Errorf("sectionErrors = %d, want 0", n)
	}
	if rep.Config.Subcommand != "all" {
		t.Errorf("config subcommand = %q, want all", rep.Config.Subcommand)
	}
}

func TestRunEngineOnlySmall(t *testing.T) {
	if runEngine == nil {
		t.Skip("engine runner not built yet")
	}
	var out, errb bytes.Buffer
	code := run([]string{"engine", "-n", "500", "-c", "2", "-dir", t.TempDir()}, &out, &errb)
	if code != 0 {
		t.Fatalf("run(engine) code = %d; stderr:\n%s", code, errb.String())
	}
	if strings.Contains(out.String(), "## http") {
		t.Errorf("engine-only run printed http section:\n%s", out.String())
	}
}
