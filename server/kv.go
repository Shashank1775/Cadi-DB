package server

import (
	"net/http"
	"strconv"
)

// kvKey resolves the key for the /v1/kv routes: the path form wins when
// non-empty, otherwise the ?key= query parameter. An empty result is a 400 for the caller.
func kvKey(r *http.Request) string {
	key := r.PathValue("key")
	if key == "" {
		key = r.URL.Query().Get("key")
	}
	return key
}

// handleHealth serves GET and HEAD /health (unauthenticated).
func (h *handler) handleHealth(w http.ResponseWriter, r *http.Request) {
	writeJSON(w, http.StatusOK, struct {
		Status  string `json:"status"`
		Version string `json:"version"`
	}{"ok", h.cfg.Version})
}

// handleKVGet serves GET and HEAD on /v1/kv. A missing key is 404; an empty value is a hit.
func (h *handler) handleKVGet(w http.ResponseWriter, r *http.Request) {
	key := kvKey(r)
	if key == "" {
		writeError(w, http.StatusBadRequest, msgEmptyKey)
		return
	}
	v, err := h.db.Get([]byte(key))
	if err != nil {
		writeStoreError(w, err)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Header().Set("Content-Length", strconv.Itoa(len(v)))
	w.WriteHeader(http.StatusOK)
	if r.Method != http.MethodHead {
		_, _ = w.Write(v)
	}
}

// handleKVPut stores the raw request body as the value. An empty body is an empty value.
func (h *handler) handleKVPut(w http.ResponseWriter, r *http.Request) {
	key := kvKey(r)
	if key == "" {
		writeError(w, http.StatusBadRequest, msgEmptyKey)
		return
	}
	body, ok := readBody(w, r)
	if !ok {
		return
	}
	if body == nil {
		body = []byte{}
	}
	if err := h.db.Put([]byte(key), body); err != nil {
		writeStoreError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

// handleKVDelete removes the key. Deleting a missing key is also 204.
func (h *handler) handleKVDelete(w http.ResponseWriter, r *http.Request) {
	key := kvKey(r)
	if key == "" {
		writeError(w, http.StatusBadRequest, msgEmptyKey)
		return
	}
	if err := h.db.Delete([]byte(key)); err != nil {
		writeStoreError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}
