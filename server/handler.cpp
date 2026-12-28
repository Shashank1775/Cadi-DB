#include "server/handler.h"

#include <cctype>
#include <optional>

#include "server/json.h"
#include "server/util.h"

namespace cadicont {

namespace json = boost::json;

namespace {

// Canonical error messages.
constexpr char kMsgNotFound[] = "not found";
constexpr char kMsgUnauthorized[] = "unauthorized";
constexpr char kMsgEmptyKey[] = "empty key";
constexpr char kMsgKeyTooLarge[] = "key too large";
constexpr char kMsgValueTooLarge[] = "value too large";
constexpr char kMsgBatchTooLarge[] = "batch too large";
constexpr char kMsgBodyTooLarge[] = "request body too large";
constexpr char kMsgInvalidEncoding[] = "invalid encoding";
constexpr char kMsgDatabaseClosed[] = "database closed";
constexpr char kMsgMethodNotAllowed[] = "method not allowed";
constexpr char kPrefixInvalidJson[] = "invalid json: ";
constexpr char kPrefixInvalidBase64[] = "invalid base64: ";
constexpr char kPrefixInvalidParam[] = "invalid parameter: ";
constexpr char kPrefixInternal[] = "internal error: ";

enum class Route { kNone, kHealth, kKV, kMGet, kBatch, kScan, kStats, kFlush, kCompact, kBloom, kPurge };

Route PathRoute(const std::string& path) {
  if (path == "/health") return Route::kHealth;
  if (path == "/v1/kv" || path.rfind("/v1/kv/", 0) == 0) return Route::kKV;
  if (path == "/v1/mget") return Route::kMGet;
  if (path == "/v1/batch") return Route::kBatch;
  if (path == "/v1/purge") return Route::kPurge;
  if (path == "/v1/scan") return Route::kScan;
  if (path == "/v1/stats") return Route::kStats;
  if (path == "/v1/admin/flush") return Route::kFlush;
  if (path == "/v1/admin/compact") return Route::kCompact;
  if (path == "/v1/admin/bloom") return Route::kBloom;
  return Route::kNone;
}

// MethodAllowed reports whether route serves method. GET routes also serve HEAD.
bool MethodAllowed(Route r, const std::string& m) {
  switch (r) {
    case Route::kHealth:
    case Route::kScan:
    case Route::kStats:
      return m == "GET" || m == "HEAD";
    case Route::kKV:
      return m == "GET" || m == "HEAD" || m == "PUT" || m == "DELETE";
    case Route::kMGet:
    case Route::kBatch:
    case Route::kPurge:
    case Route::kFlush:
    case Route::kCompact:
    case Route::kBloom:
      return m == "POST";
    case Route::kNone:
      return false;
  }
  return false;
}

Response InvalidParam(const std::string& name) {
  return ErrorResponse(400, kPrefixInvalidParam + name);
}

// Encoding of keys and values in JSON bodies and scan parameters.
enum class Encoding { kUtf8, kBase64 };

bool ParseEncoding(const std::string& s, Encoding* e) {
  if (s.empty() || s == "utf8") {
    *e = Encoding::kUtf8;
    return true;
  }
  if (s == "base64") {
    *e = Encoding::kBase64;
    return true;
  }
  return false;
}

// Decode converts a request string to bytes; on a base64 error it fills *resp.
bool Decode(Encoding e, const std::string& s, std::string* out, Response* resp) {
  if (e == Encoding::kUtf8) {
    *out = s;
    return true;
  }
  std::string err;
  if (!Base64Decode(s, out, &err)) {
    *resp = ErrorResponse(400, kPrefixInvalidBase64 + err);
    return false;
  }
  return true;
}

std::string Encode(Encoding e, std::string_view b) {
  return e == Encoding::kBase64 ? Base64Encode(b) : std::string(b);
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

// ParseBody parses a JSON request body into an object (null => empty object). On
// failure it fills *resp with the 400 response.
bool ParseBody(const Request& req, const char* type_name, json::object* out, Response* resp) {
  bool blank = true;
  for (char c : req.body) {
    if (!IsSpace(c)) {
      blank = false;
      break;
    }
  }
  if (blank) {
    *resp = ErrorResponse(400, std::string(kPrefixInvalidJson) + "empty body");
    return false;
  }
  json::value v;
  std::string err;
  if (!ParseJsonBody(req.body, &v, &err)) {
    *resp = ErrorResponse(400, kPrefixInvalidJson + err);
    return false;
  }
  if (v.is_null()) {
    out->clear();
    return true;
  }
  if (!v.is_object()) {
    *resp = ErrorResponse(400, std::string(kPrefixInvalidJson) + "json: cannot unmarshal " +
                                   JsonKindName(v) + " into value of type " + type_name);
    return false;
  }
  *out = std::move(v.as_object());
  return true;
}

// TypeError is the decoder message for a JSON value of the wrong kind.
std::string TypeError(const json::value& v, const std::string& field, const std::string& type) {
  return std::string(kPrefixInvalidJson) + "json: cannot unmarshal " + JsonKindName(v) +
         " into field " + field + " of type " + type;
}

// StringField reads an optional string member (absent or null => ""). On a type error
// it records the first error in *err and returns false.
bool StringField(const json::object& o, const char* name, const std::string& field, std::string* out,
                 std::optional<std::string>* err) {
  out->clear();
  const json::value* v = FindField(o, name);
  if (v == nullptr || v->is_null()) return true;
  if (!v->is_string()) {
    if (!*err) *err = TypeError(*v, field, "string");
    return false;
  }
  *out = JsonString(*v);
  return true;
}

// ParseLimit reads the scan limit: absent => default; above the maximum (including
// integers too large to represent) => clamped; non-integers and values <= 0 invalid.
bool ParseLimit(const Query& q, int* limit) {
  if (!q.Has("limit")) {
    *limit = kDefaultScanLimit;
    return true;
  }
  std::string s = q.Get("limit");
  size_t i = 0;
  bool neg = false;
  if (!s.empty() && (s[0] == '+' || s[0] == '-')) {
    neg = s[0] == '-';
    i = 1;
  }
  if (i == s.size()) return false;
  uint64_t n = 0;
  bool overflow = false;
  for (; i < s.size(); i++) {
    if (s[i] < '0' || s[i] > '9') return false;
    if (n > (static_cast<uint64_t>(INT64_MAX) - (s[i] - '0')) / 10) {
      overflow = true;
    } else if (!overflow) {
      n = n * 10 + (s[i] - '0');
    }
  }
  if (neg) return false;  // zero, negative or a negative overflow
  if (overflow || n > static_cast<uint64_t>(kMaxScanLimit)) n = kMaxScanLimit;
  if (n == 0) return false;
  *limit = static_cast<int>(n);
  return true;
}

bool ParseBool(const std::string& s, bool* out) {
  if (s == "true" || s == "1") {
    *out = true;
    return true;
  }
  if (s.empty() || s == "false" || s == "0") {
    *out = false;
    return true;
  }
  return false;
}

Response OkResponse() { return JsonResponse(200, "{\"ok\":true}"); }

}  // namespace

void Response::SetHeader(const std::string& name, const std::string& value) {
  for (auto& h : headers) {
    if (h.first == name) {
      h.second = value;
      return;
    }
  }
  headers.emplace_back(name, value);
}

std::string Response::Header(const std::string& name) const {
  for (const auto& h : headers) {
    if (h.first == name) return h.second;
  }
  return {};
}

Response JsonResponse(int status, std::string body) {
  Response r;
  r.status = status;
  r.headers.emplace_back("Content-Type", "application/json");
  r.body = std::move(body);
  return r;
}

Response ErrorResponse(int status, const std::string& msg) {
  JsonWriter w;
  w.BeginObject().Key("error").String(msg).EndObject();
  return JsonResponse(status, w.Take());
}

Response StatusResponse(const lsm::Status& s) {
  switch (s.code()) {
    case lsm::Code::kNotFound:
      return ErrorResponse(404, kMsgNotFound);
    case lsm::Code::kEmptyKey:
      return ErrorResponse(400, kMsgEmptyKey);
    case lsm::Code::kKeyTooLarge:
      return ErrorResponse(400, kMsgKeyTooLarge);
    case lsm::Code::kValueTooLarge:
      return ErrorResponse(413, kMsgValueTooLarge);
    case lsm::Code::kBatchTooLarge:
      return ErrorResponse(413, kMsgBatchTooLarge);
    case lsm::Code::kClosed:
      return ErrorResponse(503, kMsgDatabaseClosed);
    default:
      return ErrorResponse(500, kPrefixInternal + s.ToString());
  }
}

std::string StatsJson(const lsm::Stats& s) {
  JsonWriter w;
  w.BeginObject();
  w.Key("memtable_bytes").Int(s.memtable_bytes);
  w.Key("memtable_entries").Int(s.memtable_entries);
  w.Key("immutable_memtables").Int(s.immutable_memtables);
  w.Key("tables").Int(s.tables);
  w.Key("tables_per_tier").BeginArray();
  for (int64_t n : s.tables_per_tier) w.Int(n);
  w.EndArray();
  w.Key("table_bytes").Int(s.table_bytes);
  w.Key("table_entries").Int(s.table_entries);
  w.Key("next_file_num").Uint(s.next_file_num);
  w.Key("bloom_enabled").Bool(s.bloom_enabled);
  w.Key("sync_mode").String(s.sync_mode);
  w.Key("auto_compaction").Bool(s.auto_compaction);
  w.Key("gets").Uint(s.gets);
  w.Key("puts").Uint(s.puts);
  w.Key("deletes").Uint(s.deletes);
  w.Key("batches").Uint(s.batches);
  w.Key("scans").Uint(s.scans);
  w.Key("write_groups").Uint(s.write_groups);
  w.Key("wal_syncs").Uint(s.wal_syncs);
  w.Key("wal_bytes").Uint(s.wal_bytes);
  w.Key("write_stalls").Uint(s.write_stalls);
  w.Key("flushes").Uint(s.flushes);
  w.Key("compactions").Uint(s.compactions);
  w.Key("compaction_bytes_written").Uint(s.compaction_bytes_written);
  w.Key("purges").Uint(s.purges);
  w.Key("table_probes").Uint(s.table_probes);
  w.Key("bloom_checks").Uint(s.bloom_checks);
  w.Key("bloom_negatives").Uint(s.bloom_negatives);
  w.Key("bloom_false_positives").Uint(s.bloom_false_positives);
  w.Key("table_block_reads").Uint(s.table_block_reads);
  w.EndObject();
  return w.Take();
}

std::string ReceiptJson(const lsm::PurgeReceipt& r) {
  JsonWriter w;
  w.BeginObject();
  w.Key("keys").Int(r.keys);
  w.Key("versions_removed").Int(r.versions_removed);
  w.Key("tables_checked").Int(r.tables_checked);
  w.Key("tables_ruled_out").Int(r.tables_ruled_out);
  w.Key("rewritten").BeginArray();
  for (const lsm::PurgedTable& t : r.rewritten) {
    w.BeginObject();
    w.Key("old_num").Uint(t.old_num);
    w.Key("new_num");
    if (t.new_num == 0) {
      w.Null();
    } else {
      w.Uint(t.new_num);
    }
    w.Key("tier").Int(t.tier);
    w.Key("old_bytes").Int(t.old_bytes);
    w.Key("new_bytes").Int(t.new_bytes);
    w.EndObject();
  }
  w.EndArray();
  w.Key("files_removed").BeginArray();
  for (const std::string& f : r.files_removed) w.String(f);
  w.EndArray();
  w.Key("bytes_read").Int(r.bytes_read);
  w.Key("bytes_written").Int(r.bytes_written);
  w.Key("live_bytes").Int(r.live_bytes);
  w.Key("elapsed_micros").Int(r.elapsed.count());
  w.EndObject();
  return w.Take();
}

Handler::Handler(Store* store, Config cfg) : store_(store), cfg_(std::move(cfg)) {
  if (cfg_.max_body_bytes <= 0) cfg_.max_body_bytes = kDefaultMaxBodyBytes;
  if (cfg_.version.empty()) cfg_.version = "dev";
  auth_on_ = !cfg_.token.empty();
  token_sum_ = Sha256(cfg_.token);
}

bool Handler::Authorized(const std::string& method, const std::string& path,
                         const std::string& authorization) const {
  if (!auth_on_) return true;
  if (path == "/health" && (method == "GET" || method == "HEAD")) return true;
  static constexpr std::string_view kPrefix = "Bearer ";
  if (authorization.size() < kPrefix.size()) return false;
  for (size_t i = 0; i < kPrefix.size(); i++) {
    if (std::tolower(static_cast<unsigned char>(authorization[i])) !=
        std::tolower(static_cast<unsigned char>(kPrefix[i]))) {
      return false;
    }
  }
  auto got = Sha256(std::string_view(authorization).substr(kPrefix.size()));
  uint8_t diff = 0;
  for (size_t i = 0; i < got.size(); i++) diff |= got[i] ^ token_sum_[i];
  return diff == 0;
}

bool Handler::ReadsBody(const std::string& method, const std::string& path) const {
  Route r = PathRoute(path);
  return (r == Route::kKV && method == "PUT") ||
         ((r == Route::kMGet || r == Route::kBatch || r == Route::kPurge) && method == "POST");
}

Response Handler::Serve(const Request& req) const {
  auto start = std::chrono::steady_clock::now();
  Response resp;
  if (!Authorized(req.method, req.path, req.authorization)) {
    resp = ErrorResponse(401, kMsgUnauthorized);
    resp.SetHeader("WWW-Authenticate", "Bearer");
  } else if (req.body_too_large && ReadsBody(req.method, req.path)) {
    resp = ErrorResponse(413, kMsgBodyTooLarge);
  } else {
    resp = Dispatch(req);
  }
  if (cfg_.logger) {
    auto d = std::chrono::steady_clock::now() - start;
    cfg_.logger(req.method + " " + req.path + " " + std::to_string(resp.status) + " " +
                FormatDuration(std::chrono::duration_cast<std::chrono::nanoseconds>(d)));
  }
  return resp;
}

Response Handler::Dispatch(const Request& req) const {
  Route r = PathRoute(req.path);
  const std::string& m = req.method;
  if (!MethodAllowed(r, m)) {
    std::string allow;
    for (const char* cand : {"GET", "HEAD", "PUT", "POST", "DELETE"}) {
      if (cand == m || !MethodAllowed(r, cand)) continue;
      if (!allow.empty()) allow += ", ";
      allow += cand;
    }
    if (allow.empty()) return ErrorResponse(404, kMsgNotFound);
    Response resp = ErrorResponse(405, kMsgMethodNotAllowed);
    resp.SetHeader("Allow", allow);
    return resp;
  }
  switch (r) {
    case Route::kHealth:
      return Health();
    case Route::kKV:
      if (m == "PUT") return KVPut(req);
      if (m == "DELETE") return KVDelete(req);
      return KVGet(req);
    case Route::kMGet:
      return MGet(req);
    case Route::kBatch:
      return Batch(req);
    case Route::kPurge:
      return Purge(req);
    case Route::kScan:
      return Scan(req);
    case Route::kStats:
      return Stats();
    case Route::kFlush:
      return Flush();
    case Route::kCompact:
      return Compact();
    case Route::kBloom:
      return Bloom(req);
    case Route::kNone:
      break;
  }
  return ErrorResponse(404, kMsgNotFound);
}

namespace {

// KVKey resolves the key of a /v1/kv request: the path form wins when non-empty,
// otherwise the ?key= query parameter.
std::string KVKey(const Request& req) {
  if (req.path.size() > 7) return req.path.substr(7);  // after "/v1/kv/"
  return Query(req.raw_query).Get("key");
}

}  // namespace

Response Handler::Health() const {
  JsonWriter w;
  w.BeginObject().Key("status").String("ok").Key("version").String(cfg_.version).EndObject();
  return JsonResponse(200, w.Take());
}

Response Handler::KVGet(const Request& req) const {
  std::string key = KVKey(req);
  if (key.empty()) return ErrorResponse(400, kMsgEmptyKey);
  Response resp;
  lsm::Status s = store_->Get(key, &resp.body);
  if (!s.ok()) return StatusResponse(s);
  resp.status = 200;
  resp.headers.emplace_back("Content-Type", "application/octet-stream");
  return resp;
}

Response Handler::KVPut(const Request& req) const {
  std::string key = KVKey(req);
  if (key.empty()) return ErrorResponse(400, kMsgEmptyKey);
  lsm::Status s = store_->Put(key, req.body);
  if (!s.ok()) return StatusResponse(s);
  Response resp;
  resp.status = 204;
  return resp;
}

Response Handler::KVDelete(const Request& req) const {
  std::string key = KVKey(req);
  if (key.empty()) return ErrorResponse(400, kMsgEmptyKey);
  lsm::Status s = store_->Delete(key);
  if (!s.ok()) return StatusResponse(s);
  Response resp;
  resp.status = 204;
  return resp;
}

Response Handler::MGet(const Request& req) const {
  json::object o;
  Response err_resp;
  if (!ParseBody(req, "mgetRequest", &o, &err_resp)) return err_resp;

  std::optional<std::string> type_err;
  std::string enc_name;
  StringField(o, "encoding", "mgetRequest.encoding", &enc_name, &type_err);
  bool have_keys = false;
  std::vector<std::string> raw_keys;
  if (const json::value* kv = FindField(o, "keys"); kv != nullptr && !kv->is_null()) {
    if (!kv->is_array()) {
      if (!type_err) type_err = TypeError(*kv, "mgetRequest.keys", "[]string");
    } else {
      have_keys = true;
      for (const json::value& e : kv->as_array()) {
        if (e.is_string()) {
          raw_keys.push_back(JsonString(e));
        } else {
          if (!e.is_null() && !type_err) type_err = TypeError(e, "mgetRequest.keys", "string");
          raw_keys.emplace_back();
        }
      }
    }
  }
  if (type_err) return ErrorResponse(400, *type_err);

  Encoding enc;
  if (!ParseEncoding(enc_name, &enc)) return ErrorResponse(400, kMsgInvalidEncoding);
  if (!have_keys || raw_keys.size() > kMaxMGetKeys) return InvalidParam("keys");

  // Decode every key before touching the store so a bad key fails the whole request.
  std::vector<std::string> keys(raw_keys.size());
  for (size_t i = 0; i < raw_keys.size(); i++) {
    if (!Decode(enc, raw_keys[i], &keys[i], &err_resp)) return err_resp;
  }

  JsonWriter w;
  w.BeginObject().Key("values").BeginArray();
  std::string v;
  for (const std::string& k : keys) {
    lsm::Status s = store_->Get(k, &v);
    if (s.Is(lsm::Code::kNotFound)) {
      w.Null();
      continue;
    }
    if (!s.ok()) return StatusResponse(s);
    w.String(Encode(enc, v));
  }
  w.EndArray().EndObject();
  return JsonResponse(200, w.Take());
}

Response Handler::Batch(const Request& req) const {
  json::object o;
  Response err_resp;
  if (!ParseBody(req, "batchRequest", &o, &err_resp)) return err_resp;

  struct Op {
    std::string op, key;
    const json::value* value = nullptr;
  };
  std::optional<std::string> type_err;
  std::string enc_name;
  StringField(o, "encoding", "batchRequest.encoding", &enc_name, &type_err);
  bool have_ops = false;
  std::vector<Op> ops;
  if (const json::value* ov = FindField(o, "ops"); ov != nullptr && !ov->is_null()) {
    if (!ov->is_array()) {
      if (!type_err) type_err = TypeError(*ov, "batchRequest.ops", "[]batchOp");
    } else {
      have_ops = true;
      for (const json::value& e : ov->as_array()) {
        Op op;
        if (e.is_object()) {
          const json::object& eo = e.as_object();
          StringField(eo, "op", "batchRequest.ops.op", &op.op, &type_err);
          StringField(eo, "key", "batchRequest.ops.key", &op.key, &type_err);
          op.value = FindField(eo, "value");
        } else if (!e.is_null() && !type_err) {
          type_err = TypeError(e, "batchRequest.ops", "batchOp");
        }
        ops.push_back(std::move(op));
      }
    }
  }
  if (type_err) return ErrorResponse(400, *type_err);

  Encoding enc;
  if (!ParseEncoding(enc_name, &enc)) return ErrorResponse(400, kMsgInvalidEncoding);
  if (!have_ops || ops.size() > kMaxBatchOps) return InvalidParam("ops");

  lsm::Batch b;
  std::string kb, vb;
  for (const Op& op : ops) {
    if (op.op == "put") {
      if (!Decode(enc, op.key, &kb, &err_resp)) return err_resp;
      if (op.value == nullptr || !op.value->is_string()) return InvalidParam("value");
      if (!Decode(enc, JsonString(*op.value), &vb, &err_resp)) return err_resp;
      b.Put(kb, vb);
    } else if (op.op == "delete") {
      if (!Decode(enc, op.key, &kb, &err_resp)) return err_resp;
      b.Delete(kb);
    } else {
      return InvalidParam("op");
    }
  }
  // Always call Write, even for zero ops: the engine validates every entry first.
  lsm::Status s = store_->Write(b);
  if (!s.ok()) return StatusResponse(s);
  JsonWriter w;
  w.BeginObject().Key("applied").Uint(ops.size()).EndObject();
  return JsonResponse(200, w.Take());
}

Response Handler::Scan(const Request& req) const {
  Query q(req.raw_query);
  Encoding enc;
  if (!ParseEncoding(q.Get("encoding"), &enc)) return ErrorResponse(400, kMsgInvalidEncoding);
  lsm::ScanOptions opts;
  Response err_resp;
  std::string* bounds[3] = {&opts.prefix, &opts.start, &opts.end};
  const char* names[3] = {"prefix", "start", "end"};
  for (int i = 0; i < 3; i++) {
    std::string s = q.Get(names[i]);
    if (s.empty()) continue;
    if (!Decode(enc, s, bounds[i], &err_resp)) return err_resp;
  }
  if (!ParseLimit(q, &opts.limit)) return InvalidParam("limit");
  if (!ParseBool(q.Get("keys_only"), &opts.keys_only)) return InvalidParam("keys_only");

  lsm::ScanResult res;
  lsm::Status s = store_->Scan(opts, &res);
  if (!s.ok()) return StatusResponse(s);

  JsonWriter w;
  w.BeginObject().Key("items").BeginArray();
  for (const lsm::KV& kv : res.items) {
    w.BeginObject().Key("key").String(Encode(enc, kv.key));
    if (!opts.keys_only) w.Key("value").String(Encode(enc, kv.value));
    w.EndObject();
  }
  w.EndArray().Key("next");
  if (res.has_next) {
    w.String(Encode(enc, res.next));
  } else {
    w.Null();
  }
  w.EndObject();
  return JsonResponse(200, w.Take());
}

Response Handler::Stats() const { return JsonResponse(200, StatsJson(store_->GetStats())); }

Response Handler::Flush() const {
  lsm::Status s = store_->Flush();
  return s.ok() ? OkResponse() : StatusResponse(s);
}

Response Handler::Compact() const {
  lsm::Status s = store_->Compact();
  return s.ok() ? OkResponse() : StatusResponse(s);
}

Response Handler::Purge(const Request& req) const {
  json::object o;
  Response err_resp;
  if (!ParseBody(req, "purgeRequest", &o, &err_resp)) return err_resp;

  std::optional<std::string> type_err;
  std::string enc_name;
  StringField(o, "encoding", "purgeRequest.encoding", &enc_name, &type_err);
  bool have_keys = false;
  std::vector<std::string> raw_keys;
  if (const json::value* kv = FindField(o, "keys"); kv != nullptr && !kv->is_null()) {
    if (!kv->is_array()) {
      if (!type_err) type_err = TypeError(*kv, "purgeRequest.keys", "[]string");
    } else {
      have_keys = true;
      for (const json::value& e : kv->as_array()) {
        if (e.is_string()) {
          raw_keys.push_back(JsonString(e));
        } else {
          if (!e.is_null() && !type_err) type_err = TypeError(e, "purgeRequest.keys", "string");
          raw_keys.emplace_back();
        }
      }
    }
  }
  if (type_err) return ErrorResponse(400, *type_err);

  Encoding enc;
  if (!ParseEncoding(enc_name, &enc)) return ErrorResponse(400, kMsgInvalidEncoding);
  if (!have_keys || raw_keys.size() > kMaxPurgeKeys) return InvalidParam("keys");

  // Decode and validate every key before touching the store: a purge is all or nothing.
  std::vector<std::string> keys(raw_keys.size());
  for (size_t i = 0; i < raw_keys.size(); i++) {
    if (!Decode(enc, raw_keys[i], &keys[i], &err_resp)) return err_resp;
  }

  lsm::PurgeReceipt receipt;
  lsm::Status s = store_->Purge(keys, &receipt);
  if (!s.ok()) return StatusResponse(s);
  return JsonResponse(200, ReceiptJson(receipt));
}

Response Handler::Bloom(const Request& req) const {
  std::string v = Query(req.raw_query).Get("enabled");
  bool on;
  if (v == "true" || v == "1") {
    on = true;
  } else if (v == "false" || v == "0") {
    on = false;
  } else {
    return InvalidParam("enabled");
  }
  store_->SetBloomEnabled(on);
  JsonWriter w;
  w.BeginObject().Key("bloom_enabled").Bool(store_->BloomEnabled()).EndObject();
  return JsonResponse(200, w.Take());
}

}  // namespace cadicont
