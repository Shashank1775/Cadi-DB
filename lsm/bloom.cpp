#include "lsm/bloom.h"

#include <algorithm>
#include <cmath>

namespace lsm {

uint64_t Fnv1a64(std::string_view b) {
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : b) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

uint64_t Fmix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdull;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ull;
  x ^= x >> 33;
  return x;
}

int BloomK(int bits_per_key) {
  int k = static_cast<int>(std::round(static_cast<double>(bits_per_key) * 0.69));
  return std::clamp(k, 1, 30);
}

std::string BuildBloom(const std::vector<uint64_t>& hashes, int bits_per_key) {
  size_t nbits = std::max<size_t>(64, hashes.size() * static_cast<size_t>(bits_per_key));
  nbits = (nbits + 7) / 8 * 8;
  size_t nbytes = nbits / 8;
  std::string arr(nbytes + 1, '\0');
  const uint32_t k = static_cast<uint32_t>(BloomK(bits_per_key));
  const uint32_t mod = static_cast<uint32_t>(nbits);
  for (uint64_t h : hashes) {
    uint32_t h1 = static_cast<uint32_t>(h);
    uint32_t h2 = static_cast<uint32_t>(h >> 32);
    for (uint32_t i = 0; i < k; i++) {
      uint32_t bit = (h1 + i * h2) % mod;
      arr[bit / 8] = static_cast<char>(arr[bit / 8] | (1 << (bit % 8)));
    }
  }
  arr[nbytes] = static_cast<char>(k);
  return arr;
}

bool BloomMayContain(std::string_view filter, uint64_t h) {
  if (filter.size() < 2) return true;
  uint32_t k = static_cast<uint8_t>(filter.back());
  if (k < 1 || k > 30) return true;
  const uint32_t nbits = static_cast<uint32_t>((filter.size() - 1) * 8);
  uint32_t h1 = static_cast<uint32_t>(h);
  uint32_t h2 = static_cast<uint32_t>(h >> 32);
  for (uint32_t i = 0; i < k; i++) {
    uint32_t bit = (h1 + i * h2) % nbits;
    if ((static_cast<uint8_t>(filter[bit / 8]) & (1u << (bit % 8))) == 0) return false;
  }
  return true;
}

}  // namespace lsm
