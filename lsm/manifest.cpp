#include "lsm/manifest.h"

#include <boost/json.hpp>

#include <algorithm>
#include <map>

#include "lsm/file.h"

namespace lsm {

namespace json = boost::json;

std::string EncodeManifest(const Manifest& m) {
  std::string out = "{\"version\":" + std::to_string(m.version) +
                    ",\"next_file_num\":" + std::to_string(m.next_file_num) + ",\"tables\":[";
  for (size_t i = 0; i < m.tables.size(); i++) {
    const ManifestTable& t = m.tables[i];
    if (i > 0) out += ',';
    out += "{\"num\":" + std::to_string(t.num) + ",\"seq\":" + std::to_string(t.seq) +
           ",\"tier\":" + std::to_string(t.tier) + "}";
  }
  out += "]";
  if (!m.purges.empty()) {
    static const char kHex[] = "0123456789abcdef";
    out += ",\"purges\":[";
    for (size_t i = 0; i < m.purges.size(); i++) {
      if (i > 0) out += ',';
      out += "{\"key\":\"";
      for (char c : m.purges[i].key) {
        out += kHex[static_cast<uint8_t>(c) >> 4];
        out += kHex[static_cast<uint8_t>(c) & 15];
      }
      out += "\",\"seq\":" + std::to_string(m.purges[i].seq) + "}";
    }
    out += "]";
  }
  out += "}";
  return out;
}

namespace {

bool GetUint(const json::object& o, const char* name, uint64_t* out) {
  const json::value* v = o.if_contains(name);
  if (v == nullptr || v->is_null()) {
    *out = 0;
    return true;
  }
  if (v->is_uint64()) {
    *out = v->as_uint64();
    return true;
  }
  if (v->is_int64() && v->as_int64() >= 0) {
    *out = static_cast<uint64_t>(v->as_int64());
    return true;
  }
  return false;
}

// UnhexKey decodes lowercase hex; it rejects odd lengths, other characters and empty keys.
bool UnhexKey(std::string_view hex, std::string* out) {
  if (hex.empty() || hex.size() % 2 != 0) return false;
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  out->clear();
  for (size_t i = 0; i < hex.size(); i += 2) {
    int hi = nibble(hex[i]), lo = nibble(hex[i + 1]);
    if (hi < 0 || lo < 0) return false;
    out->push_back(static_cast<char>(hi << 4 | lo));
  }
  return true;
}

}  // namespace

Status ReadManifest(const std::string& dir, Manifest* m, bool* found) {
  *found = false;
  std::string data;
  Status s = ReadFileToString(JoinPath(dir, kManifestFileName), &data);
  if (s.Is(Code::kNotFound)) return Status::OK();
  if (!s.ok()) return s;
  boost::system::error_code ec;
  json::value root = json::parse(data, ec);
  if (ec) return Status::Corrupt("manifest: " + ec.message());
  if (!root.is_object()) return Status::Corrupt("manifest: not a JSON object");
  const json::object& o = root.as_object();
  uint64_t version = 0;
  if (!GetUint(o, "version", &version)) return Status::Corrupt("manifest: bad version");
  if (version != 1) {
    return Status::Corrupt("manifest: unsupported version " + std::to_string(version));
  }
  Manifest out;
  if (!GetUint(o, "next_file_num", &out.next_file_num)) {
    return Status::Corrupt("manifest: bad next_file_num");
  }
  if (const json::value* tv = o.if_contains("tables"); tv != nullptr && !tv->is_null()) {
    if (!tv->is_array()) return Status::Corrupt("manifest: tables is not an array");
    for (const json::value& e : tv->as_array()) {
      if (!e.is_object()) return Status::Corrupt("manifest: table is not an object");
      ManifestTable t;
      uint64_t tier = 0;
      if (!GetUint(e.as_object(), "num", &t.num) || !GetUint(e.as_object(), "seq", &t.seq) ||
          !GetUint(e.as_object(), "tier", &tier) || tier > 1000) {
        return Status::Corrupt("manifest: bad table entry");
      }
      t.tier = static_cast<int>(tier);
      out.tables.push_back(t);
    }
  }
  if (const json::value* pv = o.if_contains("purges"); pv != nullptr && !pv->is_null()) {
    if (!pv->is_array()) return Status::Corrupt("manifest: purges is not an array");
    std::map<std::string, uint64_t> by_key;
    for (const json::value& e : pv->as_array()) {
      const json::value* kv = e.is_object() ? e.as_object().if_contains("key") : nullptr;
      ManifestPurge p;
      if (kv == nullptr || !kv->is_string() || !UnhexKey(kv->as_string(), &p.key) ||
          e.as_object().if_contains("seq") == nullptr ||
          !GetUint(e.as_object(), "seq", &p.seq)) {
        return Status::Corrupt("manifest: bad purge entry");
      }
      uint64_t& seq = by_key[p.key];
      seq = std::max(seq, p.seq);
    }
    for (auto& [key, seq] : by_key) out.purges.push_back({key, seq});
  }
  *m = std::move(out);
  *found = true;
  return Status::OK();
}

Status WriteManifest(const std::string& dir, const Manifest& m) {
  std::string tmp = JoinPath(dir, kManifestTmpFileName);
  std::unique_ptr<WritableFile> f;
  Status s = WritableFile::Create(tmp, 64 << 10, &f);
  if (!s.ok()) return s;
  s = f->Append(EncodeManifest(m));
  if (s.ok()) s = f->Flush();
  if (s.ok()) s = f->Sync();
  Status cs = f->Close();
  if (s.ok()) s = cs;
  if (s.ok()) s = RenameFile(tmp, JoinPath(dir, kManifestFileName));
  if (!s.ok()) {
    (void)RemoveFile(tmp);
    return s;
  }
  return SyncDir(dir);
}

}  // namespace lsm
