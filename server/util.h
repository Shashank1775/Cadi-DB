// Small helpers shared by the server and the tools: base64, URL decoding, SHA-256
// and durations such as "100ms" or "1m30s".
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace cadicont {

// Base64Encode encodes with the standard alphabet and padding.
std::string Base64Encode(std::string_view in);

// Base64Decode decodes standard base64 with padding. CR and LF are ignored. On failure
// it returns false and sets *err to "illegal base64 data at input byte N".
bool Base64Decode(std::string_view in, std::string* out, std::string* err);

// PathUnescape decodes %XX escapes ('+' stays literal). Returns false on a bad escape.
bool PathUnescape(std::string_view in, std::string* out);

// QueryUnescape decodes %XX escapes and '+' as a space. Returns false on a bad escape.
bool QueryUnescape(std::string_view in, std::string* out);

// Query holds parsed query parameters: name -> values in order. Pairs with a bad escape
// or a ';' are skipped.
class Query {
 public:
  explicit Query(std::string_view raw);
  bool Has(const std::string& name) const { return values_.count(name) > 0; }
  // Get returns the first value of name, or "" when absent.
  std::string Get(const std::string& name) const;

 private:
  std::map<std::string, std::vector<std::string>> values_;
};

// Sha256 returns the SHA-256 digest of data.
std::array<uint8_t, 32> Sha256(std::string_view data);

// FormatDuration formats d with the largest fitting units, e.g. "1.5ms", "2m3s", "0s".
std::string FormatDuration(std::chrono::nanoseconds d);

// ParseDuration parses a duration such as "100ms", "1h30m" or "1.5s" (units ns, us,
// ms, s, m, h; an optional sign; several parts may follow each other). On failure it
// returns false and sets *err.
bool ParseDuration(std::string_view s, std::chrono::nanoseconds* d, std::string* err);

// ValidUtf8 replaces every byte that is not part of a valid UTF-8 sequence with U+FFFD.
std::string ValidUtf8(std::string_view s);

// DecodeRune decodes one UTF-8 sequence at s[0..]: an invalid, overlong or
// truncated sequence yields (0xFFFD, 1). s must not be empty.
std::pair<uint32_t, int> DecodeRune(std::string_view s);

}  // namespace cadicont
