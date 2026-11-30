package server

import (
	"bytes"
	"encoding/json"
	"net/http"

	"cadicont/lsm"
)

// batchRequest is the body of POST /v1/batch.
type batchRequest struct {
	Ops      []batchOp `json:"ops"`
	Encoding string    `json:"encoding"`
}

// batchOp is one put or delete. Value is kept raw so that a missing, null or non-string
// value can be told apart and rejected for put operations.
type batchOp struct {
	Op    string          `json:"op"`
	Key   string          `json:"key"`
	Value json.RawMessage `json:"value"`
}

// batchResponse is the body of a successful POST /v1/batch.
type batchResponse struct {
	Applied int `json:"applied"`
}

// handleBatch serves POST /v1/batch: validates every op, then applies all of them atomically
// through a single lsm.Batch and Write. Nothing is written if any op is invalid.
func (h *handler) handleBatch(w http.ResponseWriter, r *http.Request) {
	var req batchRequest
	if !decodeJSONBody(w, r, &req) {
		return
	}
	enc, ok := parseEncoding(req.Encoding)
	if !ok {
		writeError(w, http.StatusBadRequest, msgInvalidEncoding)
		return
	}
	if req.Ops == nil || len(req.Ops) > maxBatchOps {
		writeInvalidParam(w, "ops")
		return
	}

	b := lsm.NewBatch()
	for _, op := range req.Ops {
		switch op.Op {
		case "put":
			kb, err := enc.decode(op.Key)
			if err != nil {
				writeDecodeError(w, err)
				return
			}
			raw := bytes.TrimSpace(op.Value)
			if len(raw) == 0 || string(raw) == "null" {
				writeInvalidParam(w, "value")
				return
			}
			var s string
			if json.Unmarshal(raw, &s) != nil {
				writeInvalidParam(w, "value")
				return
			}
			vb, err := enc.decode(s)
			if err != nil {
				writeDecodeError(w, err)
				return
			}
			b.Put(kb, vb)
		case "delete":
			kb, err := enc.decode(op.Key)
			if err != nil {
				writeDecodeError(w, err)
				return
			}
			b.Delete(kb)
		default:
			writeInvalidParam(w, "op")
			return
		}
	}

	// Always call Write, even for zero ops: the engine validates every entry (empty key,
	// key/value size, batch size) before applying any of them.
	if err := h.db.Write(b); err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, batchResponse{Applied: len(req.Ops)})
}
