package main

import (
	"bytes"
	"errors"
	"fmt"
	"math/rand"
	"os"

	"cadicont/lsm"
)

// bloomBatchOps is the number of puts grouped into one lsm batch while
// building the benchmark tables.
const bloomBatchOps = 1000

// bloomKind describes one lookup kind (negative or positive) of the bloom
// benchmark. Off and on runs of a kind share timedSalt so they see identical
// key sequences, which makes the comparison fair.
type bloomKind struct {
	name      string
	warmSalt  int64
	timedSalt int64
	lookup    func(k int) error
}

func init() { runBloom = benchBloom }

// benchBloom implements the "bloom" workload. It builds -tables
// overlapping tier-0 SSTables holding the even key indices, then measures
// point lookups of absent (odd) and present (even) keys with bloom filters
// disabled and enabled.
func benchBloom(cfg *Config) (*BloomSection, error) {
	n := cfg.N
	lookups := max(n/2, 1000)

	dir, err := newDataDir(cfg, "bloom")
	if err != nil {
		return nil, fmt.Errorf("data dir: %w", err)
	}
	defer os.RemoveAll(dir)

	db, err := lsm.Open(dir, lsm.Options{
		DisableAutoCompaction: true,
		MemtableSize:          256 << 20,
		SyncMode:              lsm.SyncNever,
	})
	if err != nil {
		return nil, fmt.Errorf("open: %w", err)
	}
	closed := false
	closeDB := func() error {
		if closed {
			return nil
		}
		closed = true
		return db.Close()
	}
	defer func() { _ = closeDB() }()

	present := make([][]byte, n)
	absent := make([][]byte, n)
	for i := range n {
		present[i] = []byte(keyName(2 * i))
		absent[i] = []byte(keyName(2*i + 1))
	}
	vals := newValuePool(cfg.Seed, cfg.ValueSize)

	if err := bloomBuild(db, cfg, present, vals); err != nil {
		_ = closeDB()
		return nil, fmt.Errorf("build: %w", err)
	}
	tables := db.Stats().Tables

	negative := bloomKind{
		name:      "negative",
		warmSalt:  20,
		timedSalt: 21,
		lookup: func(k int) error {
			_, err := db.Get(absent[k])
			if errors.Is(err, lsm.ErrNotFound) {
				return nil
			}
			if err == nil {
				return fmt.Errorf("negative lookup %s: unexpectedly found", absent[k])
			}
			return err
		},
	}
	positive := bloomKind{
		name:      "positive",
		warmSalt:  30,
		timedSalt: 31,
		lookup: func(k int) error {
			v, err := db.Get(present[k])
			if err != nil {
				return err
			}
			if !bytes.Equal(v, vals.get(k)) {
				return fmt.Errorf("positive lookup %s: value mismatch", present[k])
			}
			return nil
		},
	}

	sec := &BloomSection{Keys: n, Tables: tables, Lookups: lookups}
	sec.Negative = bloomMeasure(db, cfg, lookups, negative)
	sec.Positive = bloomMeasure(db, cfg, lookups, positive)

	if err := closeDB(); err != nil {
		return sec, fmt.Errorf("close: %w", err)
	}
	return sec, nil
}

// bloomBuild inserts present[j] = vals.get(j) for every j, in a seeded random
// permutation split into cfg.Tables chunks, flushing after each chunk so that
// each chunk becomes one SSTable. The build is not timed.
func bloomBuild(db *lsm.DB, cfg *Config, present [][]byte, vals *valuePool) error {
	n := len(present)
	perm := rand.New(rand.NewSource(cfg.Seed)).Perm(n)
	b := lsm.NewBatch()
	for t := range cfg.Tables {
		chunk := perm[t*n/cfg.Tables : (t+1)*n/cfg.Tables]
		for _, j := range chunk {
			b.Put(present[j], vals.get(j))
			if b.Len() >= bloomBatchOps {
				if err := db.Write(b); err != nil {
					return err
				}
				b.Reset()
			}
		}
		if b.Len() > 0 {
			if err := db.Write(b); err != nil {
				return err
			}
			b.Reset()
		}
		if err := db.Flush(); err != nil {
			return err
		}
	}
	return nil
}

// bloomMeasure runs one lookup kind with bloom filters off, then on.
func bloomMeasure(db *lsm.DB, cfg *Config, lookups int, kind bloomKind) BloomPair {
	off := bloomRunOnce(db, cfg, lookups, kind, false)
	on := bloomRunOnce(db, cfg, lookups, kind, true)
	return BloomPair{Off: off, On: on, Speedup: bloomSpeedup(off, on)}
}

// bloomRunOnce toggles bloom filters, performs an untimed warm-up pass, then a
// timed pass, and derives the bloom counters for the timed pass.
func bloomRunOnce(db *lsm.DB, cfg *Config, lookups int, kind bloomKind, enabled bool) BloomRun {
	mode := "off"
	if enabled {
		mode = "on"
	}
	db.SetBloomEnabled(enabled)

	_, _ = bloomLookups(cfg, lookups, kind.warmSalt, kind.lookup)

	before := db.Stats()
	ph, firstErr := bloomLookups(cfg, lookups, kind.timedSalt, kind.lookup)
	after := db.Stats()

	if firstErr != nil {
		logf(cfg, "bloom %s/%s: %d errors, first: %v", kind.name, mode, ph.Errors, firstErr)
	}
	return BloomRun{
		Phase:               ph,
		BlockReadsPerLookup: float64(after.TableBlockReads-before.TableBlockReads) / float64(lookups),
		BloomChecks:         after.BloomChecks - before.BloomChecks,
		BloomNegatives:      after.BloomNegatives - before.BloomNegatives,
		FalsePositives:      after.BloomFalsePositives - before.BloomFalsePositives,
	}
}

// bloomLookups runs lookups operations across cfg.C goroutines. Each worker
// draws key indices in [0, cfg.N) from its own RNG seeded by (seed, salt, worker).
func bloomLookups(cfg *Config, lookups int, salt int64, lookup func(k int) error) (Phase, error) {
	c := max(cfg.C, 1)
	rngs := make([]*rand.Rand, c)
	for w := range c {
		rngs[w] = newRNG(cfg.Seed, salt, w)
	}
	n := cfg.N
	return runPhase(lookups, c, func(w, _ int) error {
		return lookup(rngs[w].Intn(n))
	})
}

// bloomSpeedup returns on/off throughput, or 0 when the off run has no throughput.
func bloomSpeedup(off, on BloomRun) float64 {
	if off.OpsPerSec == 0 {
		return 0
	}
	return on.OpsPerSec / off.OpsPerSec
}
