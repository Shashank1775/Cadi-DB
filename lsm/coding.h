// Byte-level helpers shared by the WAL, memtable and SSTables (see docs/FORMAT.md).
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace lsm {

// Entry kinds.
inline constexpr uint8_t kKindDelete = 0;
inline constexpr uint8_t kKindPut = 1;
// A purge mark appears only in WAL payloads, encoded like a delete. The memtable turns it
// into a tombstone; SSTables never contain it (see docs/FORMAT.md).
inline constexpr uint8_t kKindPurge = 2;

inline void PutFixed32(char* dst, uint32_t v) {
  for (int i = 0; i < 4; i++) dst[i] = static_cast<char>(v >> (8 * i));
}
inline void PutFixed64(char* dst, uint64_t v) {
  for (int i = 0; i < 8; i++) dst[i] = static_cast<char>(v >> (8 * i));
}
inline uint32_t GetFixed32(const char* p) {
  uint32_t v = 0;
  for (int i = 0; i < 4; i++) v |= uint32_t{static_cast<uint8_t>(p[i])} << (8 * i);
  return v;
}
inline uint64_t GetFixed64(const char* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v |= uint64_t{static_cast<uint8_t>(p[i])} << (8 * i);
  return v;
}

// UvarintLen returns the encoded length of x as a uvarint.
inline int UvarintLen(uint64_t x) {
  int n = 1;
  while (x >= 0x80) {
    x >>= 7;
    n++;
  }
  return n;
}

inline void AppendUvarint(std::string* dst, uint64_t x) {
  char buf[10];
  int n = 0;
  while (x >= 0x80) {
    buf[n++] = static_cast<char>(x | 0x80);
    x >>= 7;
  }
  buf[n++] = static_cast<char>(x);
  dst->append(buf, n);
}

// GetUvarint decodes a uvarint starting at *p (not past end) and advances *p. It
// returns false for a truncated value or one that overflows 64 bits (more than 10
// bytes, or a 10th byte above 1).
inline bool GetUvarint(const char** p, const char* end, uint64_t* out) {
  uint64_t x = 0;
  unsigned shift = 0;
  const char* q = *p;
  for (int i = 0; i < 10; i++) {
    if (q == end) return false;
    uint8_t b = static_cast<uint8_t>(*q++);
    if (b < 0x80) {
      if (i == 9 && b > 1) return false;
      *out = x | (uint64_t{b} << shift);
      *p = q;
      return true;
    }
    x |= static_cast<uint64_t>(b & 0x7f) << shift;
    shift += 7;
  }
  return false;
}

// EntryLen returns the encoded size of one entry.
inline size_t EntryLen(std::string_view key, std::string_view value) {
  return 1 + UvarintLen(key.size()) + UvarintLen(value.size()) + key.size() + value.size();
}

// AppendEntry appends kind|uvarint(len(key))|uvarint(len(value))|key|value. For a
// delete or purge mark the value is ignored (encoded with length 0).
inline void AppendEntry(std::string* dst, uint8_t kind, std::string_view key,
                        std::string_view value) {
  if (kind != kKindPut) value = {};
  dst->push_back(static_cast<char>(kind));
  AppendUvarint(dst, key.size());
  AppendUvarint(dst, value.size());
  dst->append(key);
  dst->append(value);
}

// DecodedEntry is one entry decoded in place; key and value point into the input.
struct DecodedEntry {
  uint8_t kind = 0;
  std::string_view key;
  std::string_view value;
};

// DecodeEntry decodes the entry at *p and advances *p. It returns false if the bytes
// are malformed: empty, unknown kind, bad uvarint, a delete or purge mark with a non-zero
// value length, or lengths running past end.
inline bool DecodeEntry(const char** p, const char* end, DecodedEntry* e) {
  const char* q = *p;
  if (q >= end) return false;
  uint8_t kind = static_cast<uint8_t>(*q++);
  if (kind != kKindDelete && kind != kKindPut && kind != kKindPurge) return false;
  uint64_t klen, vlen;
  if (!GetUvarint(&q, end, &klen) || !GetUvarint(&q, end, &vlen)) return false;
  if (kind != kKindPut && vlen != 0) return false;
  uint64_t rem = static_cast<uint64_t>(end - q);
  if (klen > rem || vlen > rem - klen) return false;
  e->kind = kind;
  e->key = std::string_view(q, klen);
  e->value = std::string_view(q + klen, vlen);
  *p = q + klen + vlen;
  return true;
}

// ValidBatchPayload reports whether p is a non-empty sequence of well-formed entries
// that decodes completely (used by WAL replay and memtable apply).
inline bool ValidBatchPayload(std::string_view p) {
  if (p.empty()) return false;
  const char* q = p.data();
  const char* end = q + p.size();
  DecodedEntry e;
  while (q < end) {
    if (!DecodeEntry(&q, end, &e)) return false;
  }
  return true;
}

// Compare is the key order: unsigned lexicographic.
inline int Compare(std::string_view a, std::string_view b) { return a.compare(b); }

}  // namespace lsm
