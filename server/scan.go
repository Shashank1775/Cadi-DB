package server

import (
	"errors"
	"net/http"
	"strconv"
	"strings"

	"cadicont/lsm"
)

// scanItem is one entry of GET /v1/scan. Value is omitted entirely when keys_only is set.
type scanItem struct {
	Key   string  `json:"key"`
	Value *string `json:"value,omitempty"`
}

// scanResponse is the body of GET /v1/scan. Next is JSON null on the last page.
type scanResponse struct {
	Items []scanItem `json:"items"`
	Next  *string    `json:"next"`
}

// handleScan serves GET /v1/scan: one page of an ordered range scan.
func (h *handler) handleScan(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()

	enc, ok := parseEncoding(q.Get("encoding"))
	if !ok {
		writeError(w, http.StatusBadRequest, msgInvalidEncoding)
		return
	}

	var bounds [3][]byte // prefix, start, end
	for i, name := range [3]string{"prefix", "start", "end"} {
		s := q.Get(name)
		if s == "" {
			continue
		}
		b, err := enc.decode(s)
		if err != nil {
			writeDecodeError(w, err)
			return
		}
		bounds[i] = b
	}
	prefix, start, end := bounds[0], bounds[1], bounds[2]

	limit, ok := scanParseLimit(q)
	if !ok {
		writeInvalidParam(w, "limit")
		return
	}

	keysOnly, ok := scanParseBool(q.Get("keys_only"))
	if !ok {
		writeInvalidParam(w, "keys_only")
		return
	}

	items, next, err := h.db.Scan(lsm.ScanOptions{
		Start:    start,
		End:      end,
		Prefix:   prefix,
		Limit:    limit,
		KeysOnly: keysOnly,
	})
	if err != nil {
		writeStoreError(w, err)
		return
	}

	resp := scanResponse{Items: make([]scanItem, 0, len(items))}
	for _, kv := range items {
		it := scanItem{Key: enc.encode(kv.Key)}
		if !keysOnly {
			v := enc.encode(kv.Value)
			it.Value = &v
		}
		resp.Items = append(resp.Items, it)
	}
	if next != nil {
		s := enc.encode(next)
		resp.Next = &s
	}
	writeJSON(w, http.StatusOK, resp)
}

// scanParseLimit reads the limit query parameter. Absent => defaultScanLimit; values above
// maxScanLimit (including integers too large for int) are clamped; non-integers and values
// <= 0 are invalid.
func scanParseLimit(q map[string][]string) (int, bool) {
	vals, present := q["limit"]
	if !present {
		return defaultScanLimit, true
	}
	s := vals[0]
	n, err := strconv.Atoi(s)
	if err != nil {
		var ne *strconv.NumError
		if errors.As(err, &ne) && ne.Err == strconv.ErrRange && !strings.HasPrefix(s, "-") {
			n = maxScanLimit
		} else {
			return 0, false
		}
	}
	if n <= 0 {
		return 0, false
	}
	if n > maxScanLimit {
		n = maxScanLimit
	}
	return n, true
}

// scanParseBool reads the keys_only query parameter: "true"/"1" => true; ""/"false"/"0" =>
// false; anything else is invalid.
func scanParseBool(s string) (value bool, ok bool) {
	switch s {
	case "true", "1":
		return true, true
	case "", "false", "0":
		return false, true
	default:
		return false, false
	}
}
