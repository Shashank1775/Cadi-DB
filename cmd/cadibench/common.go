// Shared types, defaults and helpers for cadibench.
//
// Each workload lives in its own file and registers its runner from an init()
// function, e.g.
//
//	func init() { runEngine = benchEngine }
package main

import (
	"fmt"
	"io"
	"math"
	"math/rand"
	"net/url"
	"os"
	"slices"
	"sync"
	"time"

	"cadicont/lsm"
)

// Defaults.
const (
	defaultN         = 200000
	quickN           = 20000
	defaultC         = 8
	defaultValueSize = 100
	defaultSync      = "interval"
	defaultTables    = 16
	defaultSeed      = 1

	reportVersion  = 1
	valuePoolSize  = 1024 // number of distinct pre-generated random values
	inProcessLabel = "in-process"
)

// Config is the fully validated, effective configuration passed to runners.
// Built by parseConfig in main.go; runners treat it as read-only.
type Config struct {
	Subcommand string       // "engine" | "http" | "bloom" | "all"
	N          int          // effective -n (>= 1); already reflects -quick
	C          int          // -c (>= 1)
	ValueSize  int          // -value-size (>= 0)
	Sync       lsm.SyncMode // parsed -sync
	SyncName   string       // Sync.String()
	Quick      bool         // -quick
	JSONPath   string       // -json ("" = no JSON file)
	URL        string       // -url with trailing '/' stripped ("" = in-process)
	Token      string       // -token
	Dir        string       // existing parent directory for data (temp root or -dir)
	Tables     int          // -tables (>= 1)
	Seed       int64        // -seed
	Log        io.Writer    // progress / diagnostic output (stderr); never nil
}

// logf writes one diagnostic line to cfg.Log.
func logf(cfg *Config, format string, args ...any) {
	fmt.Fprintf(cfg.Log, "cadibench: "+format+"\n", args...)
}

// Phase is one timed phase. Latencies are microseconds.
type Phase struct {
	Ops       int     `json:"ops"`
	Seconds   float64 `json:"seconds"`
	OpsPerSec float64 `json:"ops_per_sec"`
	P50Us     float64 `json:"p50_us"`
	P95Us     float64 `json:"p95_us"`
	P99Us     float64 `json:"p99_us"`
	MaxUs     float64 `json:"max_us"`
	Errors    int     `json:"errors"`
}

// BloomRun is a Phase plus bloom fields (embedded => flattened JSON).
type BloomRun struct {
	Phase
	BlockReadsPerLookup float64 `json:"block_reads_per_lookup"`
	BloomChecks         uint64  `json:"bloom_checks"`
	BloomNegatives      uint64  `json:"bloom_negatives"`
	FalsePositives      uint64  `json:"false_positives"`
}

// BloomPair holds the off/on runs for one lookup kind.
type BloomPair struct {
	Off     BloomRun `json:"off"`
	On      BloomRun `json:"on"`
	Speedup float64  `json:"speedup"` // On.OpsPerSec / Off.OpsPerSec (0 if Off.OpsPerSec == 0)
}

// EngineSection is the "engine" report section.
type EngineSection struct {
	Write Phase `json:"write"`
	Read  Phase `json:"read"`
}

// HTTPSection is the "http" report section.
type HTTPSection struct {
	Target string `json:"target"` // "in-process" or the -url value
	Write  Phase  `json:"write"`
	Read   Phase  `json:"read"`
}

// BloomSection is the "bloom" report section.
type BloomSection struct {
	Keys     int       `json:"keys"`    // n
	Tables   int       `json:"tables"`  // ACTUAL Stats().Tables after building
	Lookups  int       `json:"lookups"` // L = max(n/2, 1000)
	Negative BloomPair `json:"negative"`
	Positive BloomPair `json:"positive"`
}

// ReportConfig is the "config" object of the JSON report.
type ReportConfig struct {
	Subcommand string `json:"subcommand"`
	N          int    `json:"n"`
	C          int    `json:"c"`
	ValueSize  int    `json:"value_size"`
	Sync       string `json:"sync"`
	Quick      bool   `json:"quick"`
	Seed       int64  `json:"seed"`
	Tables     int    `json:"tables"`
}

// Report is the complete JSON report. Sections not run are nil and omitted.
type Report struct {
	Version   int            `json:"version"`
	Timestamp string         `json:"timestamp"` // RFC 3339, UTC
	GoVersion string         `json:"go_version"`
	GOOS      string         `json:"goos"`
	GOARCH    string         `json:"goarch"`
	NumCPU    int            `json:"num_cpu"`
	Config    ReportConfig   `json:"config"`
	Engine    *EngineSection `json:"engine,omitempty"`
	HTTP      *HTTPSection   `json:"http,omitempty"`
	Bloom     *BloomSection  `json:"bloom,omitempty"`
}

// Registry. Each variable is assigned in init() by the file named in its comment.
// A returned error is FATAL for that section (setup failure: open DB, listen,
// flush...). Per-operation failures are NOT returned as errors; they are counted
// in Phase.Errors (and the first one is logged with logf).
// A runner may return a non-nil partial section together with a non-nil error.
var (
	runEngine      func(cfg *Config) (*EngineSection, error) // engine.go
	runHTTP        func(cfg *Config) (*HTTPSection, error)   // http.go
	runBloom       func(cfg *Config) (*BloomSection, error)  // bloom.go
	renderMarkdown func(w io.Writer, rep *Report)            // report.go
)

// keyName returns the benchmark key for index i: fmt.Sprintf("key%016d", i).
func keyName(i int) string { return fmt.Sprintf("key%016d", i) }

// makeKeys returns n keys: keys[j] = []byte(prefix + keyName(j)).
func makeKeys(prefix string, n int) [][]byte {
	keys := make([][]byte, n)
	for j := range n {
		keys[j] = []byte(prefix + keyName(j))
	}
	return keys
}

// valuePool is a fixed set of seeded random values. Safe for concurrent reads.
type valuePool struct {
	vals [][]byte
}

// newValuePool pre-generates valuePoolSize random values of size bytes each,
// deterministically from seed.
func newValuePool(seed int64, size int) *valuePool {
	rng := rand.New(rand.NewSource(seed ^ 0x5eed))
	p := &valuePool{vals: make([][]byte, valuePoolSize)}
	for i := range p.vals {
		b := make([]byte, size)
		rng.Read(b)
		p.vals[i] = b
	}
	return p
}

// get returns the value for operation index i (callers must not modify it).
func (p *valuePool) get(i int) []byte { return p.vals[i%len(p.vals)] }

// newRNG returns a deterministic RNG for (seed, salt, worker).
// Use a distinct salt per phase so phases do not share sequences.
func newRNG(seed int64, salt int64, worker int) *rand.Rand {
	return rand.New(rand.NewSource(seed*1000003 + salt*7919 + int64(worker)))
}

// newDataDir creates a fresh directory "<cfg.Dir>/<name>-*" for one DB.
// The caller must os.RemoveAll it after closing the DB.
func newDataDir(cfg *Config, name string) (string, error) {
	return os.MkdirTemp(cfg.Dir, name+"-*")
}

// kvURL returns the URL for a key: path form with url.PathEscape
// ('/' becomes %2F), or the query form for keys exactly "." or "..".
// base must not end with '/'.
func kvURL(base, key string) string {
	if key == "." || key == ".." {
		return base + "/v1/kv?key=" + url.QueryEscape(key)
	}
	return base + "/v1/kv/" + url.PathEscape(key)
}

// percentile returns the nearest-rank percentile of an ASCENDING-sorted slice:
// sorted[ceil(p/100*len)-1], index clamped to [0, len-1]. Empty slice => 0.
func percentile(sorted []time.Duration, p float64) time.Duration {
	if len(sorted) == 0 {
		return 0
	}
	idx := int(math.Ceil(p/100*float64(len(sorted)))) - 1
	if idx < 0 {
		idx = 0
	}
	if idx >= len(sorted) {
		idx = len(sorted) - 1
	}
	return sorted[idx]
}

// micros converts a duration to float microseconds.
func micros(d time.Duration) float64 { return float64(d) / float64(time.Microsecond) }

// summarize builds a Phase. lats is sorted IN PLACE. ops = number of operations
// attempted (including failed ones).
func summarize(ops int, wall time.Duration, lats []time.Duration, errs int) Phase {
	slices.Sort(lats)
	ph := Phase{Ops: ops, Seconds: wall.Seconds(), Errors: errs}
	if ph.Seconds > 0 {
		ph.OpsPerSec = float64(ops) / ph.Seconds
	}
	ph.P50Us = micros(percentile(lats, 50))
	ph.P95Us = micros(percentile(lats, 95))
	ph.P99Us = micros(percentile(lats, 99))
	if len(lats) > 0 {
		ph.MaxUs = micros(lats[len(lats)-1])
	}
	return ph
}

// runPhase executes op(worker, i) for every i in [0, total) using c goroutines.
// Worker w (0 <= w < c) handles the contiguous index range
// [w*total/c, (w+1)*total/c) in ascending order. Each op call is timed
// individually; the wall clock covers goroutine start to the last finish.
// op runs concurrently across workers, so any per-worker state (e.g. an RNG)
// must be indexed by worker. Returns the Phase and the first op error
// (lowest worker, earliest index; nil if none). c < 1 is treated as 1;
// c > total is fine (some workers get no indices).
func runPhase(total, c int, op func(worker, i int) error) (Phase, error) {
	if c < 1 {
		c = 1
	}
	lats := make([][]time.Duration, c)
	errCounts := make([]int, c)
	firstErrs := make([]error, c)
	var wg sync.WaitGroup
	start := time.Now()
	for w := range c {
		lo, hi := w*total/c, (w+1)*total/c
		wg.Add(1)
		go func(w, lo, hi int) {
			defer wg.Done()
			l := make([]time.Duration, 0, hi-lo)
			for i := lo; i < hi; i++ {
				t0 := time.Now()
				err := op(w, i)
				l = append(l, time.Since(t0))
				if err != nil {
					errCounts[w]++
					if firstErrs[w] == nil {
						firstErrs[w] = err
					}
				}
			}
			lats[w] = l
		}(w, lo, hi)
	}
	wg.Wait()
	wall := time.Since(start)

	all := make([]time.Duration, 0, total)
	errs := 0
	var first error
	for w := range c {
		all = append(all, lats[w]...)
		errs += errCounts[w]
		if first == nil && firstErrs[w] != nil {
			first = firstErrs[w]
		}
	}
	return summarize(total, wall, all, errs), first
}

// sectionErrors returns the total per-operation error count of a report
// (sum of Errors over every phase/run of every non-nil section).
func sectionErrors(rep *Report) int {
	n := 0
	if rep.Engine != nil {
		n += rep.Engine.Write.Errors + rep.Engine.Read.Errors
	}
	if rep.HTTP != nil {
		n += rep.HTTP.Write.Errors + rep.HTTP.Read.Errors
	}
	if rep.Bloom != nil {
		for _, p := range []BloomPair{rep.Bloom.Negative, rep.Bloom.Positive} {
			n += p.Off.Errors + p.On.Errors
		}
	}
	return n
}
