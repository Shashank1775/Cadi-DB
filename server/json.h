// JSON output in the exact format of the HTTP API, and helpers for reading request
// bodies parsed by Boost.JSON.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json/value.hpp>

namespace cadicont {

// JsonWriter builds a JSON document. Strings are escaped for safe embedding in HTML:
// <, > and & become \u003c, \u003e and \u0026, U+2028 and U+2029 are escaped, and
// invalid UTF-8 becomes \ufffd. With indent = true every member and element goes on
// its own line, indented by two spaces per level.
class JsonWriter {
 public:
  explicit JsonWriter(bool indent = false) : indent_(indent) {}

  JsonWriter& BeginObject();
  JsonWriter& EndObject();
  JsonWriter& BeginArray();
  JsonWriter& EndArray();
  JsonWriter& Key(std::string_view k);
  JsonWriter& String(std::string_view s);
  JsonWriter& Null();
  JsonWriter& Bool(bool b);
  JsonWriter& Int(int64_t v);
  JsonWriter& Uint(uint64_t v);
  JsonWriter& Double(double v);  // shortest round-trip form (FormatJsonDouble)

  const std::string& str() const { return out_; }
  std::string Take() { return std::move(out_); }

 private:
  void BeforeValue();
  void Newline();

  struct Level {
    bool array;
    int count;
  };
  bool indent_;
  bool after_key_ = false;
  std::vector<Level> stack_;
  std::string out_;
};

// AppendJsonString appends s as a quoted JSON string, escaped as described above.
void AppendJsonString(std::string* out, std::string_view s);

// FormatJsonDouble formats v with the fewest digits that round-trip, switching to
// exponent form below 1e-6 and at or above 1e21.
std::string FormatJsonDouble(double v);

// ParseJsonBody parses a request body. Invalid UTF-8 in strings is accepted (and later
// replaced with U+FFFD by JsonString). On failure it returns false and sets *err.
bool ParseJsonBody(std::string_view body, boost::json::value* out, std::string* err);

// JsonKindName names the JSON kind of v for error messages ("number", "array", ...).
const char* JsonKindName(const boost::json::value& v);

// FindField returns the member of o whose name matches name, ignoring ASCII case; the
// last match wins, as fields are assigned in input order. nullptr if absent.
const boost::json::value* FindField(const boost::json::object& o, std::string_view name);

// JsonString converts a JSON string to bytes with invalid UTF-8 replaced by U+FFFD.
std::string JsonString(const boost::json::value& v);

}  // namespace cadicont
