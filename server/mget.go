package server

import (
	"errors"
	"net/http"

	"cadicont/lsm"
)

// mgetRequest is the body of POST /v1/mget.
type mgetRequest struct {
	Keys     []string `json:"keys"`
	Encoding string   `json:"encoding"`
}

// mgetResponse is the body of a successful POST /v1/mget. Misses are JSON null.
type mgetResponse struct {
	Values []*string `json:"values"`
}

// handleMGet serves POST /v1/mget: a batch point lookup returning one value (or null) per key,
// in request order.
func (h *handler) handleMGet(w http.ResponseWriter, r *http.Request) {
	var req mgetRequest
	if !decodeJSONBody(w, r, &req) {
		return
	}
	enc, ok := parseEncoding(req.Encoding)
	if !ok {
		writeError(w, http.StatusBadRequest, msgInvalidEncoding)
		return
	}
	if req.Keys == nil {
		writeInvalidParam(w, "keys")
		return
	}
	if len(req.Keys) > maxMGetKeys {
		writeInvalidParam(w, "keys")
		return
	}

	// Decode every key before touching the store so a bad key fails the whole request.
	keys := make([][]byte, len(req.Keys))
	for i, s := range req.Keys {
		k, err := enc.decode(s)
		if err != nil {
			writeDecodeError(w, err)
			return
		}
		keys[i] = k
	}

	// Non-nil even when empty so an empty request encodes as [] rather than null.
	values := make([]*string, len(keys))
	for i, k := range keys {
		v, err := h.db.Get(k)
		if errors.Is(err, lsm.ErrNotFound) {
			continue
		}
		if err != nil {
			writeStoreError(w, err)
			return
		}
		s := enc.encode(v)
		values[i] = &s
	}
	writeJSON(w, http.StatusOK, mgetResponse{Values: values})
}
