package server

import "net/http"

// handleStats serves GET /v1/stats: the lsm.Stats object.
func (h *handler) handleStats(w http.ResponseWriter, r *http.Request) {
	st := h.db.Stats()
	if st.TablesPerTier == nil {
		st.TablesPerTier = []int{}
	}
	writeJSON(w, http.StatusOK, st)
}

// handleFlush serves POST /v1/admin/flush and returns after the flush completes.
func (h *handler) handleFlush(w http.ResponseWriter, r *http.Request) {
	if err := h.db.Flush(); err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, struct {
		OK bool `json:"ok"`
	}{true})
}

// handleCompact serves POST /v1/admin/compact and returns after the compaction completes.
func (h *handler) handleCompact(w http.ResponseWriter, r *http.Request) {
	if err := h.db.Compact(); err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, struct {
		OK bool `json:"ok"`
	}{true})
}

// handleBloom serves POST /v1/admin/bloom?enabled=true|false|1|0 and reports the resulting state.
func (h *handler) handleBloom(w http.ResponseWriter, r *http.Request) {
	var on bool
	switch r.URL.Query().Get("enabled") {
	case "true", "1":
		on = true
	case "false", "0":
		on = false
	default:
		writeInvalidParam(w, "enabled")
		return
	}
	h.db.SetBloomEnabled(on)
	writeJSON(w, http.StatusOK, struct {
		BloomEnabled bool `json:"bloom_enabled"`
	}{h.db.BloomEnabled()})
}
