package main

import (
	"bytes"
	"fmt"
	"math/rand"
	"os"

	"cadicont/lsm"
)

func init() { runEngine = benchEngine }

// benchEngine measures the embedded lsm engine directly: a seeded random-order
// write phase over all keys followed by a random-read phase that verifies every
// returned value.
func benchEngine(cfg *Config) (*EngineSection, error) {
	dir, err := newDataDir(cfg, "engine")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(dir)

	db, err := lsm.Open(dir, lsm.Options{SyncMode: cfg.Sync})
	if err != nil {
		return nil, fmt.Errorf("open: %w", err)
	}
	closed := false
	defer func() {
		if !closed {
			_ = db.Close()
		}
	}()

	keys := makeKeys("", cfg.N)
	vals := newValuePool(cfg.Seed, cfg.ValueSize)
	perm := rand.New(rand.NewSource(cfg.Seed)).Perm(cfg.N)

	write, firstErr := runPhase(cfg.N, cfg.C, func(_, i int) error {
		k := perm[i]
		return db.Put(keys[k], vals.get(k))
	})
	if firstErr != nil {
		logf(cfg, "engine write: %d errors, first: %v", write.Errors, firstErr)
	}

	rngs := make([]*rand.Rand, cfg.C)
	for w := range rngs {
		rngs[w] = newRNG(cfg.Seed, 2, w)
	}
	read, firstErr := runPhase(cfg.N, cfg.C, func(w, _ int) error {
		k := rngs[w].Intn(cfg.N)
		v, err := db.Get(keys[k])
		if err != nil {
			return err
		}
		if !bytes.Equal(v, vals.get(k)) {
			return fmt.Errorf("key %s: value mismatch", keys[k])
		}
		return nil
	})
	if firstErr != nil {
		logf(cfg, "engine read: %d errors, first: %v", read.Errors, firstErr)
	}

	sec := &EngineSection{Write: write, Read: read}
	closed = true
	if cerr := db.Close(); cerr != nil {
		return sec, fmt.Errorf("close: %w", cerr)
	}
	return sec, nil
}
