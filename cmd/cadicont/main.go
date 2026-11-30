// Command cadicont runs the CadiCont HTTP key-value server.
//
// Configuration comes from flags; each flag defaults to the value of its
// environment variable when that variable is set, and to a built-in default
// otherwise. Run "cadicont -h" for the full list.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strconv"
	"syscall"
	"time"

	"cadicont/lsm"
	"cadicont/server"
)

// version is reported by -version and /health. Override at build time with
// -ldflags "-X main.version=<v>".
var version = "dev"

// config holds the effective, validated settings.
type config struct {
	addr, data, token string
	syncMode          lsm.SyncMode
	syncInterval      time.Duration
	memtableMB        int
	bloomBits         int
	fanout            int
	maxBodyMB         int
	healthcheck       bool
	showVersion       bool
}

func main() {
	os.Exit(realMain(os.Args[1:], os.Getenv, os.Stdout, os.Stderr))
}

// realMain is main with its environment and I/O injected. It returns the
// process exit code.
func realMain(args []string, getenv func(string) string, stdout, stderr io.Writer) int {
	cfg, err := parseConfig(args, getenv, stderr)
	if errors.Is(err, flag.ErrHelp) {
		return 0
	}
	if err != nil {
		fmt.Fprintln(stderr, "cadicont:", err)
		return 2
	}
	if cfg.showVersion {
		fmt.Fprintf(stdout, "cadicont %s\n", version)
		return 0
	}
	if cfg.healthcheck {
		return runHealthcheck(cfg.addr, 3*time.Second)
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	// After the first signal, restore default signal handling so a second
	// SIGINT/SIGTERM terminates the process immediately instead of waiting for
	// the graceful shutdown to finish.
	context.AfterFunc(ctx, stop)
	return run(ctx, cfg, log.New(stderr, "", log.LstdFlags), nil)
}

// parseConfig parses args, with defaults taken from getenv, and validates the
// result.
func parseConfig(args []string, getenv func(string) string, stderr io.Writer) (config, error) {
	envString := func(name, def string) string {
		if v := getenv(name); v != "" {
			return v
		}
		return def
	}
	envInt := func(name string, def int) (int, error) {
		v := getenv(name)
		if v == "" {
			return def, nil
		}
		n, err := strconv.Atoi(v)
		if err != nil {
			return 0, fmt.Errorf("invalid %s=%q: %v", name, v, err)
		}
		return n, nil
	}
	envDuration := func(name string, def time.Duration) (time.Duration, error) {
		v := getenv(name)
		if v == "" {
			return def, nil
		}
		d, err := time.ParseDuration(v)
		if err != nil {
			return 0, fmt.Errorf("invalid %s=%q: %v", name, v, err)
		}
		return d, nil
	}

	// Environment defaults are parsed before the flags are defined so that a
	// malformed variable is reported even when the flag is given explicitly.
	syncDef := envString("CADICONT_SYNC", "always")
	syncIntervalDef, err := envDuration("CADICONT_SYNC_INTERVAL", 100*time.Millisecond)
	if err != nil {
		return config{}, err
	}
	memtableDef, err := envInt("CADICONT_MEMTABLE_MB", 4)
	if err != nil {
		return config{}, err
	}
	bloomDef, err := envInt("CADICONT_BLOOM_BITS", 10)
	if err != nil {
		return config{}, err
	}
	fanoutDef, err := envInt("CADICONT_FANOUT", 4)
	if err != nil {
		return config{}, err
	}
	maxBodyDef, err := envInt("CADICONT_MAX_BODY_MB", 16)
	if err != nil {
		return config{}, err
	}

	var cfg config
	var syncStr string
	fs := flag.NewFlagSet("cadicont", flag.ContinueOnError)
	fs.SetOutput(stderr)
	fs.StringVar(&cfg.addr, "addr", envString("CADICONT_ADDR", ":7070"), "listen address (env CADICONT_ADDR)")
	fs.StringVar(&cfg.data, "data", envString("CADICONT_DATA", "./data"), "data directory (env CADICONT_DATA)")
	fs.StringVar(&cfg.token, "token", envString("CADICONT_TOKEN", ""), "bearer token; empty disables auth (env CADICONT_TOKEN)")
	fs.StringVar(&syncStr, "sync", syncDef, "WAL sync mode: always, interval or never (env CADICONT_SYNC)")
	fs.DurationVar(&cfg.syncInterval, "sync-interval", syncIntervalDef, "background fsync period for -sync interval (env CADICONT_SYNC_INTERVAL)")
	fs.IntVar(&cfg.memtableMB, "memtable-mb", memtableDef, "memtable size in MiB, must be >= 1 (env CADICONT_MEMTABLE_MB)")
	fs.IntVar(&cfg.bloomBits, "bloom-bits", bloomDef, "bloom filter bits per key; 0 disables filters (env CADICONT_BLOOM_BITS)")
	fs.IntVar(&cfg.fanout, "fanout", fanoutDef, "compaction tier fanout, must be >= 2 (env CADICONT_FANOUT)")
	fs.IntVar(&cfg.maxBodyMB, "max-body-mb", maxBodyDef, "maximum request body in MiB, must be >= 1 (env CADICONT_MAX_BODY_MB)")
	fs.BoolVar(&cfg.healthcheck, "healthcheck", false, "probe the local /health endpoint and exit 0 if it returns 200")
	fs.BoolVar(&cfg.showVersion, "version", false, "print the version and exit")

	if err := fs.Parse(args); err != nil {
		return config{}, err
	}
	if fs.NArg() > 0 {
		return config{}, fmt.Errorf("unexpected arguments: %v", fs.Args())
	}

	mode, err := lsm.ParseSyncMode(syncStr)
	if err != nil {
		return config{}, fmt.Errorf("invalid -sync: %w", err)
	}
	cfg.syncMode = mode

	if cfg.syncInterval <= 0 {
		return config{}, fmt.Errorf("-sync-interval must be > 0, got %s", cfg.syncInterval)
	}
	if cfg.memtableMB < 1 {
		return config{}, fmt.Errorf("-memtable-mb must be >= 1, got %d", cfg.memtableMB)
	}
	if cfg.bloomBits < 0 {
		return config{}, fmt.Errorf("-bloom-bits must be >= 0, got %d", cfg.bloomBits)
	}
	if cfg.fanout < 2 {
		return config{}, fmt.Errorf("-fanout must be >= 2, got %d", cfg.fanout)
	}
	if cfg.maxBodyMB < 1 {
		return config{}, fmt.Errorf("-max-body-mb must be >= 1, got %d", cfg.maxBodyMB)
	}
	return cfg, nil
}

// lsmOptions maps the configuration onto engine options.
func (c config) lsmOptions(logger *log.Logger) lsm.Options {
	bloom := c.bloomBits
	if bloom == 0 {
		bloom = -1 // lsm treats 0 as "default"; -1 disables filters.
	}
	return lsm.Options{
		MemtableSize:    int64(c.memtableMB) << 20,
		SyncMode:        c.syncMode,
		SyncInterval:    c.syncInterval,
		BloomBitsPerKey: bloom,
		TierFanout:      c.fanout,
		Logger:          logger,
	}
}

// serverConfig maps the configuration onto HTTP handler options.
func (c config) serverConfig(logger *log.Logger) server.Config {
	return server.Config{
		Token:        c.token,
		MaxBodyBytes: int64(c.maxBodyMB) << 20,
		Version:      version,
		Logger:       logger,
	}
}

// healthURL returns the /health URL that a probe of addr should use. Wildcard
// listen hosts are probed through the loopback address.
func healthURL(addr string) (string, error) {
	host, port, err := net.SplitHostPort(addr)
	if err != nil {
		return "", err
	}
	if port == "" {
		return "", fmt.Errorf("address %q has no port", addr)
	}
	switch host {
	case "", "0.0.0.0", "::":
		host = "127.0.0.1"
	}
	return "http://" + net.JoinHostPort(host, port) + "/health", nil
}

// runHealthcheck probes the server listening on addr and returns the exit code:
// 0 if /health answers 200, 1 otherwise. It never opens the database.
func runHealthcheck(addr string, timeout time.Duration) int {
	u, err := healthURL(addr)
	if err != nil {
		return 1
	}
	// No proxy: the probe always targets the local listener.
	client := &http.Client{Timeout: timeout, Transport: &http.Transport{Proxy: nil}}
	resp, err := client.Get(u)
	if err != nil {
		return 1
	}
	defer resp.Body.Close()
	_, _ = io.Copy(io.Discard, resp.Body)
	if resp.StatusCode == http.StatusOK {
		return 0
	}
	return 1
}

// run opens the database, serves HTTP until ctx is done, then shuts down
// gracefully and closes the database. If ready is non-nil it is called with the
// bound listener address once the server is accepting connections. The return
// value is the process exit code.
func run(ctx context.Context, cfg config, logger *log.Logger, ready func(addr string)) int {
	db, err := lsm.Open(cfg.data, cfg.lsmOptions(logger))
	if err != nil {
		logger.Printf("open %s: %v", cfg.data, err)
		return 1
	}

	ln, err := net.Listen("tcp", cfg.addr)
	if err != nil {
		logger.Printf("listen: %v", err)
		_ = db.Close()
		return 1
	}

	srv := &http.Server{
		Addr:              cfg.addr,
		Handler:           server.New(db, cfg.serverConfig(logger)),
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       120 * time.Second,
		ErrorLog:          logger,
	}

	logger.Printf("cadicont %s listening on %s data=%s sync=%s", version, ln.Addr().String(), cfg.data, cfg.syncMode.String())
	if ready != nil {
		ready(ln.Addr().String())
	}

	errc := make(chan error, 1)
	go func() { errc <- srv.Serve(ln) }()

	select {
	case err := <-errc:
		logger.Printf("serve: %v", err)
		_ = db.Close()
		return 1
	case <-ctx.Done():
	}

	logger.Printf("shutting down")
	sctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	if err := srv.Shutdown(sctx); err != nil {
		logger.Printf("shutdown: %v", err)
	}
	<-errc // Serve returns http.ErrServerClosed after Shutdown.
	if err := db.Close(); err != nil {
		logger.Printf("close db: %v", err)
	}
	return 0
}
