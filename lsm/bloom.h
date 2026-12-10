// Bloom filters for SSTables (see docs/FORMAT.md for the exact layout and hash).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lsm {

// Fnv1a64 is the 64-bit FNV-1a hash.
uint64_t Fnv1a64(std::string_view b);

// Fmix64 is the MurmurHash3 64-bit finalizer.
uint64_t Fmix64(uint64_t x);

// BloomHash is the filter hash of a key: Fmix64(Fnv1a64(key)).
inline uint64_t BloomHash(std::string_view key) { return Fmix64(Fnv1a64(key)); }

// BloomK returns the number of probes: round(bits_per_key * 0.69) clamped to [1, 30].
int BloomK(int bits_per_key);

// BuildBloom builds a bloom block (bitArray | k:u8) without the trailing CRC.
std::string BuildBloom(const std::vector<uint64_t>& hashes, int bits_per_key);

// BloomMayContain reports whether the key with hash h may be present. Malformed
// filters (too short or an out-of-range k byte) answer "maybe".
bool BloomMayContain(std::string_view filter, uint64_t h);

}  // namespace lsm
