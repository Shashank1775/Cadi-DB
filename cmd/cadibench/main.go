// Command cadibench benchmarks the CadiCont engine, HTTP server and bloom
// filters.
//
// Usage:
//
//	cadibench [engine|http|bloom|all] [flags]
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"runtime"
	"strings"
	"time"

	"cadicont/lsm"
)

func main() {
	os.Exit(run(os.Args[1:], os.Stdout, os.Stderr))
}

const usageText = `usage: cadibench [engine|http|bloom|all] [flags]

If the subcommand is omitted (or the first argument starts with '-'), "all" is run.
`

// errUsage marks configuration errors (exit code 2).
var errUsage = errors.New("usage error")

// parseConfig parses the subcommand and flags. On success the returned Config
// has every field set except Dir and Log (filled in by run). Errors wrap
// errUsage, except flag.ErrHelp which is returned as-is.
func parseConfig(args []string, stderr io.Writer) (*Config, error) {
	sub := "all"
	if len(args) > 0 && !strings.HasPrefix(args[0], "-") {
		sub = args[0]
		args = args[1:]
	}
	switch sub {
	case "engine", "http", "bloom", "all":
	default:
		fmt.Fprint(stderr, usageText)
		return nil, fmt.Errorf("%w: unknown subcommand %q", errUsage, sub)
	}

	fs := flag.NewFlagSet("cadibench "+sub, flag.ContinueOnError)
	fs.SetOutput(stderr)
	fs.Usage = func() {
		fmt.Fprint(stderr, usageText)
		fs.PrintDefaults()
	}
	n := fs.Int("n", defaultN, "base operation/key count (20000 with -quick unless -n is given)")
	c := fs.Int("c", defaultC, "concurrent goroutines/clients")
	valueSize := fs.Int("value-size", defaultValueSize, "value size in bytes")
	syncName := fs.String("sync", defaultSync, "engine sync mode: always|interval|never")
	quick := fs.Bool("quick", false, "smoke run with smaller sizes")
	jsonPath := fs.String("json", "", "write the JSON report to this path")
	target := fs.String("url", "", "http: target an external server (empty = in-process)")
	token := fs.String("token", "", "bearer token for -url")
	dir := fs.String("dir", "", "parent dir for data (empty = temp dir removed at exit)")
	tables := fs.Int("tables", defaultTables, "bloom: number of overlapping SSTables")
	seed := fs.Int64("seed", defaultSeed, "RNG seed")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil, err
		}
		return nil, fmt.Errorf("%w: %v", errUsage, err)
	}
	if fs.NArg() > 0 {
		return nil, fmt.Errorf("%w: unexpected arguments: %v", errUsage, fs.Args())
	}

	nSet := false
	fs.Visit(func(f *flag.Flag) {
		if f.Name == "n" {
			nSet = true
		}
	})
	effN := *n
	if *quick && !nSet {
		effN = quickN
	}
	mode, err := lsm.ParseSyncMode(*syncName)
	if err != nil {
		return nil, fmt.Errorf("%w: -sync: %v", errUsage, err)
	}
	switch {
	case effN < 1:
		return nil, fmt.Errorf("%w: -n must be >= 1", errUsage)
	case *c < 1:
		return nil, fmt.Errorf("%w: -c must be >= 1", errUsage)
	case *valueSize < 0:
		return nil, fmt.Errorf("%w: -value-size must be >= 0", errUsage)
	case *valueSize > lsm.MaxValueSize:
		return nil, fmt.Errorf("%w: -value-size must be <= %d", errUsage, lsm.MaxValueSize)
	case *tables < 1:
		return nil, fmt.Errorf("%w: -tables must be >= 1", errUsage)
	}

	return &Config{
		Subcommand: sub,
		N:          effN,
		C:          *c,
		ValueSize:  *valueSize,
		Sync:       mode,
		SyncName:   mode.String(),
		Quick:      *quick,
		JSONPath:   *jsonPath,
		URL:        strings.TrimRight(*target, "/"),
		Token:      *token,
		Dir:        *dir,
		Tables:     *tables,
		Seed:       *seed,
	}, nil
}

// newReport returns a Report with metadata and config filled in, no sections.
func newReport(cfg *Config) *Report {
	return &Report{
		Version:   reportVersion,
		Timestamp: time.Now().UTC().Format(time.RFC3339),
		GoVersion: runtime.Version(),
		GOOS:      runtime.GOOS,
		GOARCH:    runtime.GOARCH,
		NumCPU:    runtime.NumCPU(),
		Config: ReportConfig{
			Subcommand: cfg.Subcommand,
			N:          cfg.N,
			C:          cfg.C,
			ValueSize:  cfg.ValueSize,
			Sync:       cfg.SyncName,
			Quick:      cfg.Quick,
			Seed:       cfg.Seed,
			Tables:     cfg.Tables,
		},
	}
}

// writeJSONReport writes rep with json.MarshalIndent(rep, "", "  ") plus a newline.
func writeJSONReport(path string, rep *Report) error {
	b, err := json.MarshalIndent(rep, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(path, append(b, '\n'), 0o644)
}

// run is the testable entry point. Returns the process exit code:
// 0 success, 1 benchmark/setup errors (after printing and writing JSON), 2 usage.
func run(args []string, stdout, stderr io.Writer) int {
	cfg, err := parseConfig(args, stderr)
	if err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return 0
		}
		fmt.Fprintf(stderr, "cadibench: %v\n", err)
		return 2
	}
	cfg.Log = stderr

	if cfg.Dir == "" {
		root, err := os.MkdirTemp("", "cadibench-*")
		if err != nil {
			fmt.Fprintf(stderr, "cadibench: create temp dir: %v\n", err)
			return 1
		}
		defer os.RemoveAll(root)
		cfg.Dir = root
	} else if err := os.MkdirAll(cfg.Dir, 0o755); err != nil {
		fmt.Fprintf(stderr, "cadibench: -dir: %v\n", err)
		return 1
	}

	rep := newReport(cfg)
	failed := false
	fatal := func(section string, err error) {
		failed = true
		logf(cfg, "%s: %v", section, err)
	}
	want := func(s string) bool { return cfg.Subcommand == "all" || cfg.Subcommand == s }

	if want("engine") {
		if runEngine == nil {
			fatal("engine", errors.New("not built"))
		} else {
			logf(cfg, "running engine (n=%d, c=%d)", cfg.N, cfg.C)
			sec, err := runEngine(cfg)
			rep.Engine = sec
			if err != nil {
				fatal("engine", err)
			}
		}
	}
	if want("http") {
		if runHTTP == nil {
			fatal("http", errors.New("not built"))
		} else {
			logf(cfg, "running http (ops=%d, c=%d)", max(cfg.N/4, 1000), cfg.C)
			sec, err := runHTTP(cfg)
			rep.HTTP = sec
			if err != nil {
				fatal("http", err)
			}
		}
	}
	if want("bloom") {
		if runBloom == nil {
			fatal("bloom", errors.New("not built"))
		} else {
			logf(cfg, "running bloom (keys=%d, tables=%d, c=%d)", cfg.N, cfg.Tables, cfg.C)
			sec, err := runBloom(cfg)
			rep.Bloom = sec
			if err != nil {
				fatal("bloom", err)
			}
		}
	}

	if renderMarkdown != nil {
		renderMarkdown(stdout, rep)
	} else {
		logf(cfg, "markdown renderer not built")
		failed = true
	}
	if cfg.JSONPath != "" {
		if err := writeJSONReport(cfg.JSONPath, rep); err != nil {
			logf(cfg, "write json: %v", err)
			failed = true
		}
	}
	if n := sectionErrors(rep); n > 0 {
		logf(cfg, "%d benchmark operation errors", n)
		failed = true
	}
	if failed {
		return 1
	}
	return 0
}
