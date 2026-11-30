package server

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"errors"
	"io"
	"net/http"

	"cadicont/lsm"
)

// Canonical error messages. Use these constants, never ad-hoc strings.
const (
	msgNotFound         = "not found"
	msgUnauthorized     = "unauthorized"
	msgEmptyKey         = "empty key"
	msgKeyTooLarge      = "key too large"
	msgValueTooLarge    = "value too large"
	msgBatchTooLarge    = "batch too large"
	msgBodyTooLarge     = "request body too large"
	msgInvalidEncoding  = "invalid encoding"
	msgDatabaseClosed   = "database closed"
	msgMethodNotAllowed = "method not allowed"

	prefixInvalidJSON   = "invalid json: "      // + detail
	prefixInvalidBase64 = "invalid base64: "    // + detail
	prefixInvalidParam  = "invalid parameter: " // + parameter name
	prefixInternal      = "internal error: "    // + err.Error()
)

// errorBody is the JSON error envelope {"error":"..."}.
type errorBody struct {
	Error string `json:"error"`
}

// writeJSON writes v as compact JSON with Content-Type application/json and the given status.
// If v cannot be marshalled it writes 500 {"error":"internal error: ..."} instead.
func writeJSON(w http.ResponseWriter, status int, v any) {
	data, err := json.Marshal(v)
	if err != nil {
		status = http.StatusInternalServerError
		data, _ = json.Marshal(errorBody{Error: prefixInternal + err.Error()})
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_, _ = w.Write(data)
}

// writeError writes {"error":msg} with the given status.
func writeError(w http.ResponseWriter, status int, msg string) {
	writeJSON(w, status, errorBody{Error: msg})
}

// errorStatus maps an error to (status, message).
func errorStatus(err error) (int, string) {
	var mbe *http.MaxBytesError
	switch {
	case errors.Is(err, lsm.ErrNotFound):
		return http.StatusNotFound, msgNotFound
	case errors.Is(err, lsm.ErrEmptyKey):
		return http.StatusBadRequest, msgEmptyKey
	case errors.Is(err, lsm.ErrKeyTooLarge):
		return http.StatusBadRequest, msgKeyTooLarge
	case errors.Is(err, lsm.ErrValueTooLarge):
		return http.StatusRequestEntityTooLarge, msgValueTooLarge
	case errors.Is(err, lsm.ErrBatchTooLarge):
		return http.StatusRequestEntityTooLarge, msgBatchTooLarge
	case errors.As(err, &mbe):
		return http.StatusRequestEntityTooLarge, msgBodyTooLarge
	case errors.Is(err, lsm.ErrClosed):
		return http.StatusServiceUnavailable, msgDatabaseClosed
	default:
		return http.StatusInternalServerError, prefixInternal + err.Error()
	}
}

// writeStoreError writes the error response for err (from the Store or from reading the body).
func writeStoreError(w http.ResponseWriter, err error) {
	status, msg := errorStatus(err)
	writeError(w, status, msg)
}

// readBody reads the whole (already MaxBytesReader-wrapped) request body.
// On failure it writes the error response via writeStoreError (413 request body too large for
// *http.MaxBytesError, 500 internal error for any other read error) and returns ok=false.
func readBody(w http.ResponseWriter, r *http.Request) (data []byte, ok bool) {
	if r.Body == nil {
		return nil, true
	}
	data, err := io.ReadAll(r.Body)
	if err != nil {
		writeStoreError(w, err)
		return nil, false
	}
	return data, true
}

// decodeJSONBody reads the request body and json.Unmarshals it into v.
// Unknown fields are ignored. On failure it writes the response and returns false:
//   - body over the limit           => 413 request body too large
//   - empty / whitespace-only body  => 400 invalid json: empty body
//   - malformed JSON / wrong types  => 400 invalid json: <json error>
func decodeJSONBody(w http.ResponseWriter, r *http.Request, v any) bool {
	data, ok := readBody(w, r)
	if !ok {
		return false
	}
	if len(bytes.TrimSpace(data)) == 0 {
		writeError(w, http.StatusBadRequest, prefixInvalidJSON+"empty body")
		return false
	}
	if err := json.Unmarshal(data, v); err != nil {
		writeError(w, http.StatusBadRequest, prefixInvalidJSON+err.Error())
		return false
	}
	return true
}

// encoding is the key/value encoding of JSON bodies and scan parameters.
type encoding int

const (
	encUTF8   encoding = iota // default
	encBase64                 // base64.StdEncoding (with padding)
)

// parseEncoding parses "" / "utf8" => encUTF8, "base64" => encBase64 (exact, case-sensitive).
// Anything else returns ok=false; the caller must respond 400 {"error":"invalid encoding"}.
func parseEncoding(s string) (enc encoding, ok bool) {
	switch s {
	case "", "utf8":
		return encUTF8, true
	case "base64":
		return encBase64, true
	default:
		return encUTF8, false
	}
}

// decode converts a request string to bytes. utf8: []byte(s) (never fails).
// base64: StdEncoding decode; on error the caller must respond
// 400 {"error": prefixInvalidBase64 + err.Error()}.
// The returned slice is non-nil even for "" (so callers can rely on len()).
func (e encoding) decode(s string) ([]byte, error) {
	if e == encBase64 {
		b, err := base64.StdEncoding.DecodeString(s)
		if err != nil {
			return nil, err
		}
		if b == nil {
			b = []byte{}
		}
		return b, nil
	}
	return []byte(s), nil
}

// encode converts response bytes to a JSON string value. utf8: string(b); base64: StdEncoding.
func (e encoding) encode(b []byte) string {
	if e == encBase64 {
		return base64.StdEncoding.EncodeToString(b)
	}
	return string(b)
}

// writeDecodeError writes 400 {"error":"invalid base64: <detail>"} for an encoding.decode error.
func writeDecodeError(w http.ResponseWriter, err error) {
	writeError(w, http.StatusBadRequest, prefixInvalidBase64+err.Error())
}

// writeInvalidParam writes 400 {"error":"invalid parameter: <name>"}.
func writeInvalidParam(w http.ResponseWriter, name string) {
	writeError(w, http.StatusBadRequest, prefixInvalidParam+name)
}
