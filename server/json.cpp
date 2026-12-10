#include "server/json.h"

#include <cctype>
#include <charconv>
#include <cmath>

#include <boost/json/parse.hpp>
#include <boost/version.hpp>

#include "server/util.h"

namespace cadicont {

namespace json = boost::json;

void AppendJsonString(std::string* out, std::string_view s) {
  static constexpr char kHex[] = "0123456789abcdef";
  out->push_back('"');
  size_t i = 0;
  while (i < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      switch (c) {
        case '"':
          out->append("\\\"");
          break;
        case '\\':
          out->append("\\\\");
          break;
        case '\n':
          out->append("\\n");
          break;
        case '\r':
          out->append("\\r");
          break;
        case '\t':
          out->append("\\t");
          break;
        case '\b':
          out->append("\\b");
          break;
        case '\f':
          out->append("\\f");
          break;
        case '<':
        case '>':
        case '&':
          out->append("\\u00");
          out->push_back(kHex[c >> 4]);
          out->push_back(kHex[c & 15]);
          break;
        default:
          if (c < 0x20) {
            out->append("\\u00");
            out->push_back(kHex[c >> 4]);
            out->push_back(kHex[c & 15]);
          } else {
            out->push_back(static_cast<char>(c));
          }
      }
      i++;
      continue;
    }
    auto [r, n] = DecodeRune(s.substr(i));
    if (r == 0xFFFD && n == 1) {
      out->append("\\ufffd");
    } else if (r == 0x2028 || r == 0x2029) {
      out->append(r == 0x2028 ? "\\u2028" : "\\u2029");
    } else {
      out->append(s.substr(i, n));
    }
    i += n;
  }
  out->push_back('"');
}

std::string FormatJsonDouble(double v) {
  if (std::isnan(v) || std::isinf(v)) return "null";  // not valid JSON; never produced here
  if (v == 0) return "0";
  char buf[64];
  double a = std::fabs(v);
  std::to_chars_result r;
  bool sci = a < 1e-6 || a >= 1e21;
  if (sci) {
    r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific);
  } else {
    r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed);
  }
  std::string s(buf, r.ptr);
  if (sci) {
    // Exponents carry no leading zero: e-7, not e-07.
    size_t n = s.size();
    if (n >= 4 && s[n - 4] == 'e' && s[n - 3] == '-' && s[n - 2] == '0') s.erase(n - 2, 1);
  }
  return s;
}

void JsonWriter::Newline() {
  out_.push_back('\n');
  out_.append(stack_.size() * 2, ' ');
}

void JsonWriter::BeforeValue() {
  if (after_key_) {
    after_key_ = false;
    return;
  }
  if (stack_.empty()) return;
  Level& l = stack_.back();
  if (l.count > 0) out_.push_back(',');
  if (indent_) Newline();
  l.count++;
}

JsonWriter& JsonWriter::BeginObject() {
  BeforeValue();
  out_.push_back('{');
  stack_.push_back({false, 0});
  return *this;
}

JsonWriter& JsonWriter::EndObject() {
  int count = stack_.back().count;
  stack_.pop_back();
  if (indent_ && count > 0) Newline();
  out_.push_back('}');
  return *this;
}

JsonWriter& JsonWriter::BeginArray() {
  BeforeValue();
  out_.push_back('[');
  stack_.push_back({true, 0});
  return *this;
}

JsonWriter& JsonWriter::EndArray() {
  int count = stack_.back().count;
  stack_.pop_back();
  if (indent_ && count > 0) Newline();
  out_.push_back(']');
  return *this;
}

JsonWriter& JsonWriter::Key(std::string_view k) {
  BeforeValue();
  AppendJsonString(&out_, k);
  out_.append(indent_ ? ": " : ":");
  after_key_ = true;
  return *this;
}

JsonWriter& JsonWriter::String(std::string_view s) {
  BeforeValue();
  AppendJsonString(&out_, s);
  return *this;
}

JsonWriter& JsonWriter::Null() {
  BeforeValue();
  out_.append("null");
  return *this;
}

JsonWriter& JsonWriter::Bool(bool b) {
  BeforeValue();
  out_.append(b ? "true" : "false");
  return *this;
}

JsonWriter& JsonWriter::Int(int64_t v) {
  BeforeValue();
  out_.append(std::to_string(v));
  return *this;
}

JsonWriter& JsonWriter::Uint(uint64_t v) {
  BeforeValue();
  out_.append(std::to_string(v));
  return *this;
}

JsonWriter& JsonWriter::Double(double v) {
  BeforeValue();
  out_.append(FormatJsonDouble(v));
  return *this;
}

bool ParseJsonBody(std::string_view body, json::value* out, std::string* err) {
  json::parse_options opts;
  opts.allow_invalid_utf8 = true;
#if BOOST_VERSION >= 108300
  opts.allow_invalid_utf16 = true;  // lone surrogate escapes become U+FFFD
#endif
  boost::system::error_code ec;
  *out = json::parse(body, ec, json::storage_ptr(), opts);
  if (ec) {
    *err = ec.message();
    return false;
  }
  return true;
}

const char* JsonKindName(const json::value& v) {
  switch (v.kind()) {
    case json::kind::null:
      return "null";
    case json::kind::bool_:
      return "bool";
    case json::kind::int64:
    case json::kind::uint64:
    case json::kind::double_:
      return "number";
    case json::kind::string:
      return "string";
    case json::kind::array:
      return "array";
    case json::kind::object:
      return "object";
  }
  return "value";
}

const json::value* FindField(const json::object& o, std::string_view name) {
  const json::value* found = nullptr;
  for (const auto& kv : o) {
    std::string_view k = kv.key();
    if (k.size() != name.size()) continue;
    bool eq = true;
    for (size_t i = 0; i < k.size(); i++) {
      if (std::tolower(static_cast<unsigned char>(k[i])) !=
          std::tolower(static_cast<unsigned char>(name[i]))) {
        eq = false;
        break;
      }
    }
    if (eq) found = &kv.value();
  }
  return found;
}

std::string JsonString(const json::value& v) {
  const json::string& s = v.as_string();
  return ValidUtf8(std::string_view(s.data(), s.size()));
}

}  // namespace cadicont
