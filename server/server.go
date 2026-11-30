// Package server implements the CadiCont HTTP API.
package server

import (
	"crypto/sha256"
	"crypto/subtle"
	"log"
	"net/http"
	"strings"
	"time"

	"cadicont/lsm"
)

// Store is the subset of *lsm.DB the server uses. *lsm.DB satisfies it.
// Tests may supply a fake.
type Store interface {
	Get(key []byte) ([]byte, error)
	Put(key, value []byte) error
	Delete(key []byte) error
	Write(b *lsm.Batch) error
	Scan(opts lsm.ScanOptions) ([]lsm.KV, []byte, error)
	Flush() error
	Compact() error
	SetBloomEnabled(enabled bool)
	BloomEnabled() bool
	Stats() lsm.Stats
}

// Config configures the HTTP handler.
type Config struct {
	Token        string      // "" => auth disabled; else "Authorization: Bearer <Token>" required (except /health)
	MaxBodyBytes int64       // max request body; <= 0 => 16 MiB (16 << 20)
	Version      string      // reported by /health; "" => "dev"
	Logger       *log.Logger // nil => no request logging; else one line per request (method, path, status, duration)
}

// Internal limits.
const (
	defaultMaxBodyBytes = 16 << 20 // Config.MaxBodyBytes default
	maxMGetKeys         = 10000    // POST /v1/mget: more keys => 400 invalid parameter: keys
	maxBatchOps         = 100000   // POST /v1/batch: more ops => 400 invalid parameter: ops
	defaultScanLimit    = 100      // GET /v1/scan: limit absent
	maxScanLimit        = 10000    // GET /v1/scan: limit clamped to this
)

// handler holds the normalized configuration shared by every route handler.
// Route handlers are methods on *handler implemented in sibling files:
//
//	kv.go:    handleHealth, handleKVGet (GET+HEAD), handleKVPut, handleKVDelete
//	admin.go: handleStats, handleFlush, handleCompact, handleBloom
//	mget.go:  handleMGet
//	batch.go: handleBatch
//	scan.go:  handleScan
type handler struct {
	db       Store
	cfg      Config   // normalized: MaxBodyBytes > 0, Version != ""
	authOn   bool     // cfg.Token != ""
	tokenSum [32]byte // sha256(cfg.Token)
	mux      *http.ServeMux
}

// New returns the complete HTTP handler (routing, auth, limits, JSON errors).
func New(db Store, cfg Config) http.Handler {
	if cfg.MaxBodyBytes <= 0 {
		cfg.MaxBodyBytes = defaultMaxBodyBytes
	}
	if cfg.Version == "" {
		cfg.Version = "dev"
	}
	h := &handler{
		db:       db,
		cfg:      cfg,
		authOn:   cfg.Token != "",
		tokenSum: sha256.Sum256([]byte(cfg.Token)),
		mux:      http.NewServeMux(),
	}
	m := h.mux
	// GET patterns also serve HEAD (ServeMux behaviour).
	m.HandleFunc("GET /health", h.handleHealth)
	m.HandleFunc("GET /v1/kv/{key...}", h.handleKVGet)
	m.HandleFunc("GET /v1/kv", h.handleKVGet)
	m.HandleFunc("PUT /v1/kv/{key...}", h.handleKVPut)
	m.HandleFunc("PUT /v1/kv", h.handleKVPut)
	m.HandleFunc("DELETE /v1/kv/{key...}", h.handleKVDelete)
	m.HandleFunc("DELETE /v1/kv", h.handleKVDelete)
	m.HandleFunc("POST /v1/mget", h.handleMGet)
	m.HandleFunc("POST /v1/batch", h.handleBatch)
	m.HandleFunc("GET /v1/scan", h.handleScan)
	m.HandleFunc("GET /v1/stats", h.handleStats)
	m.HandleFunc("POST /v1/admin/flush", h.handleFlush)
	m.HandleFunc("POST /v1/admin/compact", h.handleCompact)
	m.HandleFunc("POST /v1/admin/bloom", h.handleBloom)
	m.HandleFunc("/", h.handleFallback)
	return h
}

// ServeHTTP applies, in order: request logging (outermost), auth, body limit, routing.
func (h *handler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if h.cfg.Logger != nil {
		start := time.Now()
		sr := &statusRecorder{ResponseWriter: w, status: http.StatusOK}
		defer func() {
			h.cfg.Logger.Printf("%s %s %d %s", r.Method, r.URL.Path, sr.status, time.Since(start))
		}()
		w = sr
	}
	if h.authOn && !isHealth(r) && !h.authorized(r) {
		w.Header().Set("WWW-Authenticate", "Bearer")
		writeError(w, http.StatusUnauthorized, msgUnauthorized)
		return
	}
	if r.Body != nil {
		r.Body = http.MaxBytesReader(w, r.Body, h.cfg.MaxBodyBytes)
	}
	h.mux.ServeHTTP(w, r)
}

// isHealth reports whether r is GET or HEAD /health (the only unauthenticated route).
func isHealth(r *http.Request) bool {
	return r.URL.Path == "/health" && (r.Method == http.MethodGet || r.Method == http.MethodHead)
}

// authorized checks "Authorization: Bearer <token>" in constant time over SHA-256 digests.
func (h *handler) authorized(r *http.Request) bool {
	const prefix = "Bearer "
	auth := r.Header.Get("Authorization")
	if len(auth) < len(prefix) || !strings.EqualFold(auth[:len(prefix)], prefix) {
		return false
	}
	got := sha256.Sum256([]byte(auth[len(prefix):]))
	return subtle.ConstantTimeCompare(got[:], h.tokenSum[:]) == 1
}

// handleFallback is the catch-all "/" route. Because a method-less "/" pattern would
// otherwise swallow wrong-method requests on known paths, it re-probes the mux with
// other methods: if the path is known for some method => 405 with an Allow header,
// else 404 {"error":"not found"}.
func (h *handler) handleFallback(w http.ResponseWriter, r *http.Request) {
	var allow []string
	for _, m := range []string{http.MethodGet, http.MethodHead, http.MethodPut, http.MethodPost, http.MethodDelete} {
		if m == r.Method {
			continue
		}
		r2 := r.Clone(r.Context())
		r2.Method = m
		if _, pattern := h.mux.Handler(r2); pattern != "" && pattern != "/" {
			allow = append(allow, m)
		}
	}
	if len(allow) > 0 {
		w.Header().Set("Allow", strings.Join(allow, ", "))
		writeError(w, http.StatusMethodNotAllowed, msgMethodNotAllowed)
		return
	}
	writeError(w, http.StatusNotFound, msgNotFound)
}

// statusRecorder captures the response status for request logging.
type statusRecorder struct {
	http.ResponseWriter
	status      int
	wroteHeader bool
}

func (s *statusRecorder) WriteHeader(code int) {
	if !s.wroteHeader {
		s.status = code
		s.wroteHeader = true
	}
	s.ResponseWriter.WriteHeader(code)
}

func (s *statusRecorder) Write(p []byte) (int, error) {
	s.wroteHeader = true
	return s.ResponseWriter.Write(p)
}

// Unwrap lets http.ResponseController reach the underlying writer.
func (s *statusRecorder) Unwrap() http.ResponseWriter { return s.ResponseWriter }
