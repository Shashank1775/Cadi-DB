package main

import (
	"bytes"
	"context"
	"fmt"
	"io"
	"math/rand"
	"net"
	"net/http"
	"os"
	"time"

	"cadicont/lsm"
	"cadicont/server"
)

func init() { runHTTP = benchHTTP }

// benchHTTP measures the HTTP KV API. Without cfg.URL it serves
// a fresh in-process lsm database on 127.0.0.1; with cfg.URL it targets that
// server using a unique "bench/<nanos>/" key prefix.
func benchHTTP(cfg *Config) (*HTTPSection, error) {
	ops := max(cfg.N/4, 1000)

	var (
		base, target, prefix, token string
		srv                         *http.Server
		db                          *lsm.DB
	)
	if cfg.URL == "" {
		dir, err := newDataDir(cfg, "http")
		if err != nil {
			return nil, err
		}
		defer os.RemoveAll(dir)

		db, err = lsm.Open(dir, lsm.Options{SyncMode: cfg.Sync})
		if err != nil {
			return nil, fmt.Errorf("open: %w", err)
		}
		ln, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			_ = db.Close()
			return nil, fmt.Errorf("listen: %w", err)
		}
		srv = &http.Server{
			Handler:           server.New(db, server.Config{}),
			ReadHeaderTimeout: 10 * time.Second,
		}
		go func() { _ = srv.Serve(ln) }() // returns http.ErrServerClosed on Shutdown
		base = "http://" + ln.Addr().String()
		target = inProcessLabel
	} else {
		base = cfg.URL
		target = cfg.URL
		prefix = fmt.Sprintf("bench/%d/", time.Now().UnixNano())
		token = cfg.Token
	}

	tr := &http.Transport{
		Proxy:               nil,
		MaxIdleConns:        cfg.C * 2,
		MaxIdleConnsPerHost: cfg.C,
		IdleConnTimeout:     90 * time.Second,
	}
	client := &http.Client{Transport: tr, Timeout: 30 * time.Second}

	keys := makeKeys(prefix, ops)
	urls := make([]string, ops)
	for j := range ops {
		urls[j] = kvURL(base, string(keys[j]))
	}
	vals := newValuePool(cfg.Seed, cfg.ValueSize)
	perm := rand.New(rand.NewSource(cfg.Seed)).Perm(ops)

	writeOp := func(_, i int) error {
		k := perm[i]
		req, err := http.NewRequest(http.MethodPut, urls[k], bytes.NewReader(vals.get(k)))
		if err != nil {
			return err
		}
		req.Header.Set("Content-Type", "application/octet-stream")
		if token != "" {
			req.Header.Set("Authorization", "Bearer "+token)
		}
		resp, err := client.Do(req)
		if err != nil {
			return err
		}
		_, _ = io.Copy(io.Discard, resp.Body) // drain for keep-alive reuse
		resp.Body.Close()
		if resp.StatusCode != http.StatusNoContent {
			return fmt.Errorf("PUT %s: status %d", keys[k], resp.StatusCode)
		}
		return nil
	}
	write, firstErr := runPhase(ops, cfg.C, writeOp)
	if firstErr != nil {
		logf(cfg, "http write: %d errors, first: %v", write.Errors, firstErr)
	}

	rngs := make([]*rand.Rand, cfg.C)
	for w := range rngs {
		rngs[w] = newRNG(cfg.Seed, 3, w)
	}
	read, firstErr := runPhase(ops, cfg.C, func(w, _ int) error {
		k := rngs[w].Intn(ops)
		req, err := http.NewRequest(http.MethodGet, urls[k], nil)
		if err != nil {
			return err
		}
		if token != "" {
			req.Header.Set("Authorization", "Bearer "+token)
		}
		resp, err := client.Do(req)
		if err != nil {
			return err
		}
		body, err := io.ReadAll(resp.Body)
		resp.Body.Close()
		if err != nil {
			return err
		}
		if resp.StatusCode != http.StatusOK {
			return fmt.Errorf("GET %s: status %d", keys[k], resp.StatusCode)
		}
		if !bytes.Equal(body, vals.get(k)) {
			return fmt.Errorf("GET %s: value mismatch", keys[k])
		}
		return nil
	})
	if firstErr != nil {
		logf(cfg, "http read: %d errors, first: %v", read.Errors, firstErr)
	}

	// Teardown: idle client connections, then the server, then the database.
	tr.CloseIdleConnections()
	if srv != nil {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		if serr := srv.Shutdown(ctx); serr != nil {
			logf(cfg, "http server shutdown: %v", serr)
		}
		cancel()
	}
	sec := &HTTPSection{Target: target, Write: write, Read: read}
	if db != nil {
		if cerr := db.Close(); cerr != nil {
			return sec, fmt.Errorf("close: %w", cerr)
		}
	}
	return sec, nil
}
