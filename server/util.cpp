#include "server/util.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace cadicont {

namespace {

constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int B64Val(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

int HexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool Unescape(std::string_view in, bool plus_is_space, std::string* out) {
  out->clear();
  out->reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    char c = in[i];
    if (c == '%') {
      if (i + 2 >= in.size()) return false;
      int hi = HexVal(in[i + 1]), lo = HexVal(in[i + 2]);
      if (hi < 0 || lo < 0) return false;
      out->push_back(static_cast<char>(hi << 4 | lo));
      i += 2;
    } else if (c == '+' && plus_is_space) {
      out->push_back(' ');
    } else {
      out->push_back(c);
    }
  }
  return true;
}

}  // namespace

std::string Base64Encode(std::string_view in) {
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 3 <= in.size(); i += 3) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16 | static_cast<uint8_t>(in[i + 1]) << 8 |
                 static_cast<uint8_t>(in[i + 2]);
    out.push_back(kB64[v >> 18 & 63]);
    out.push_back(kB64[v >> 12 & 63]);
    out.push_back(kB64[v >> 6 & 63]);
    out.push_back(kB64[v & 63]);
  }
  size_t rest = in.size() - i;
  if (rest > 0) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16;
    if (rest == 2) v |= static_cast<uint8_t>(in[i + 1]) << 8;
    out.push_back(kB64[v >> 18 & 63]);
    out.push_back(kB64[v >> 12 & 63]);
    out.push_back(rest == 2 ? kB64[v >> 6 & 63] : '=');
    out.push_back('=');
  }
  return out;
}

bool Base64Decode(std::string_view in, std::string* out, std::string* err) {
  // Keep the original offset of every significant character for error messages.
  std::vector<size_t> pos;
  std::string s;
  s.reserve(in.size());
  for (size_t i = 0; i < in.size(); i++) {
    if (in[i] == '\r' || in[i] == '\n') continue;
    s.push_back(in[i]);
    pos.push_back(i);
  }
  auto fail = [&](size_t i) {
    *err = "illegal base64 data at input byte " + std::to_string(i < pos.size() ? pos[i] : in.size());
    return false;
  };
  out->clear();
  out->reserve(s.size() / 4 * 3);
  size_t i = 0;
  while (i < s.size()) {
    int v[4];
    int n = 0;
    for (; n < 4; n++) {
      if (i + n >= s.size()) {
        // Input ended mid-quantum: report the offset of the end of input
        // (or of the first character for a lone trailing character).
        return fail(n == 1 ? i : s.size());
      }
      char c = s[i + n];
      if (c == '=') break;
      v[n] = B64Val(static_cast<unsigned char>(c));
      if (v[n] < 0) return fail(i + n);
    }
    if (n == 4) {
      uint32_t x = v[0] << 18 | v[1] << 12 | v[2] << 6 | v[3];
      out->push_back(static_cast<char>(x >> 16));
      out->push_back(static_cast<char>(x >> 8));
      out->push_back(static_cast<char>(x));
      i += 4;
      continue;
    }
    // Padding at position n of the quantum.
    if (n < 2) return fail(i + n);
    size_t pad_end = i + 4;
    if (n == 2) {
      if (i + 3 >= s.size() || s[i + 3] != '=') return fail(std::min(i + 3, s.size()));
    }
    if (pad_end != s.size()) return fail(pad_end);
    uint32_t x = v[0] << 18 | v[1] << 12 | (n == 3 ? v[2] << 6 : 0);
    out->push_back(static_cast<char>(x >> 16));
    if (n == 3) out->push_back(static_cast<char>(x >> 8));
    i = pad_end;
  }
  return true;
}

bool PathUnescape(std::string_view in, std::string* out) { return Unescape(in, false, out); }
bool QueryUnescape(std::string_view in, std::string* out) { return Unescape(in, true, out); }

Query::Query(std::string_view raw) {
  while (!raw.empty()) {
    size_t amp = raw.find('&');
    std::string_view pair = raw.substr(0, amp);
    raw = amp == std::string_view::npos ? std::string_view() : raw.substr(amp + 1);
    if (pair.empty() || pair.find(';') != std::string_view::npos) continue;
    size_t eq = pair.find('=');
    std::string k, v;
    if (!QueryUnescape(pair.substr(0, eq), &k)) continue;
    if (eq != std::string_view::npos && !QueryUnescape(pair.substr(eq + 1), &v)) continue;
    values_[k].push_back(std::move(v));
  }
}

std::string Query::Get(const std::string& name) const {
  auto it = values_.find(name);
  return it == values_.end() || it->second.empty() ? std::string() : it->second.front();
}

// SHA-256 (FIPS 180-4).
std::array<uint8_t, 32> Sha256(std::string_view data) {
  static constexpr uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
      0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
      0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
      0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
      0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
      0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
      0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
      0xc67178f2};
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
  std::string msg(data);
  uint64_t bits = static_cast<uint64_t>(data.size()) * 8;
  msg.push_back(static_cast<char>(0x80));
  while (msg.size() % 64 != 56) msg.push_back('\0');
  for (int i = 7; i >= 0; i--) msg.push_back(static_cast<char>(bits >> (i * 8)));
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
      const auto* p = reinterpret_cast<const uint8_t*>(msg.data() + off + i * 4);
      w[i] = uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
    }
    for (int i = 16; i < 64; i++) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
      uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = hh + s1 + ch + k[i] + w[i];
      uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = s0 + maj;
      hh = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
    h[5] += f;
    h[6] += g;
    h[7] += hh;
  }
  std::array<uint8_t, 32> out;
  for (int i = 0; i < 8; i++) {
    out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
  return out;
}

namespace {

// FormatFrac formats v/10^prec with trailing zeros (and a bare '.') removed.
std::string FormatFrac(uint64_t v, int prec) {
  std::string digits = std::to_string(v);
  if (prec == 0) return digits;
  while (static_cast<int>(digits.size()) <= prec) digits.insert(digits.begin(), '0');
  std::string ip = digits.substr(0, digits.size() - prec);
  std::string fp = digits.substr(digits.size() - prec);
  while (!fp.empty() && fp.back() == '0') fp.pop_back();
  return fp.empty() ? ip : ip + "." + fp;
}

}  // namespace

std::string FormatDuration(std::chrono::nanoseconds d) {
  int64_t n = d.count();
  if (n == 0) return "0s";
  bool neg = n < 0;
  uint64_t u = neg ? 0 - static_cast<uint64_t>(n) : static_cast<uint64_t>(n);
  std::string out;
  if (u < 1000000000ull) {
    if (u < 1000) {
      out = std::to_string(u) + "ns";
    } else if (u < 1000000) {
      out = FormatFrac(u, 3) + "\xc2\xb5s";  // micro sign + s
    } else {
      out = FormatFrac(u, 6) + "ms";
    }
  } else {
    uint64_t secs = u / 1000000000ull, frac = u % 1000000000ull;
    uint64_t h = secs / 3600, m = secs / 60 % 60, s = secs % 60;
    std::string sec = FormatFrac(s * 1000000000ull + frac, 9) + "s";
    if (h > 0) {
      out = std::to_string(h) + "h" + std::to_string(m) + "m" + sec;
    } else if (m > 0) {
      out = std::to_string(m) + "m" + sec;
    } else {
      out = sec;
    }
  }
  return neg ? "-" + out : out;
}

bool ParseDuration(std::string_view s, std::chrono::nanoseconds* d, std::string* err) {
  std::string orig(s);
  auto fail = [&] {
    *err = "time: invalid duration \"" + orig + "\"";
    return false;
  };
  bool neg = false;
  if (!s.empty() && (s[0] == '-' || s[0] == '+')) {
    neg = s[0] == '-';
    s.remove_prefix(1);
  }
  if (s == "0") {
    *d = std::chrono::nanoseconds(0);
    return true;
  }
  if (s.empty()) return fail();
  long double total = 0;
  while (!s.empty()) {
    size_t i = 0;
    bool digits = false;
    long double v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
      v = v * 10 + (s[i] - '0');
      i++;
      digits = true;
    }
    if (i < s.size() && s[i] == '.') {
      i++;
      long double scale = 0.1L;
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
        v += (s[i] - '0') * scale;
        scale /= 10;
        i++;
        digits = true;
      }
    }
    if (!digits) return fail();
    size_t j = i;
    while (j < s.size() && s[j] != '.' && (s[j] < '0' || s[j] > '9')) j++;
    std::string_view unit = s.substr(i, j - i);
    long double mul;
    if (unit == "ns") {
      mul = 1;
    } else if (unit == "us" || unit == "\xc2\xb5s" || unit == "\xce\xbcs") {
      mul = 1e3L;
    } else if (unit == "ms") {
      mul = 1e6L;
    } else if (unit == "s") {
      mul = 1e9L;
    } else if (unit == "m") {
      mul = 60e9L;
    } else if (unit == "h") {
      mul = 3600e9L;
    } else {
      if (unit.empty()) {
        *err = "time: missing unit in duration \"" + orig + "\"";
      } else {
        *err = "time: unknown unit \"" + std::string(unit) + "\" in duration \"" + orig + "\"";
      }
      return false;
    }
    total += v * mul;
    s.remove_prefix(j);
  }
  if (total > static_cast<long double>(std::numeric_limits<int64_t>::max())) return fail();
  int64_t n = static_cast<int64_t>(std::llround(total));
  *d = std::chrono::nanoseconds(neg ? -n : n);
  return true;
}

std::pair<uint32_t, int> DecodeRune(std::string_view s) {
  const auto* p = reinterpret_cast<const uint8_t*>(s.data());
  size_t n = s.size();
  uint8_t c = p[0];
  if (c < 0x80) return {c, 1};
  auto cont = [&](size_t i) { return i < n && (p[i] & 0xC0) == 0x80; };
  if (c >= 0xC2 && c <= 0xDF) {
    if (cont(1)) return {(c & 0x1Fu) << 6 | (p[1] & 0x3Fu), 2};
  } else if (c >= 0xE0 && c <= 0xEF) {
    if (cont(1) && cont(2)) {
      uint32_t r = (c & 0x0Fu) << 12 | (p[1] & 0x3Fu) << 6 | (p[2] & 0x3Fu);
      if (r >= 0x800 && (r < 0xD800 || r > 0xDFFF)) return {r, 3};
    }
  } else if (c >= 0xF0 && c <= 0xF4) {
    if (cont(1) && cont(2) && cont(3)) {
      uint32_t r = (c & 0x07u) << 18 | (p[1] & 0x3Fu) << 12 | (p[2] & 0x3Fu) << 6 | (p[3] & 0x3Fu);
      if (r >= 0x10000 && r <= 0x10FFFF) return {r, 4};
    }
  }
  return {0xFFFD, 1};
}

std::string ValidUtf8(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    auto [r, n] = DecodeRune(s.substr(i));
    if (r == 0xFFFD && n == 1) {
      out += "\xef\xbf\xbd";
    } else {
      out.append(s.substr(i, n));
    }
    i += n;
  }
  return out;
}

}  // namespace cadicont
