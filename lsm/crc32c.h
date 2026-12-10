// CRC-32C (Castagnoli), the checksum used by WAL records and SSTable blocks.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lsm {

// Crc32c returns the CRC-32C of data. It uses the CPU's CRC instructions when the
// build targets them (ARMv8 CRC, x86 SSE4.2) and a table otherwise.
uint32_t Crc32c(const char* data, size_t n);
inline uint32_t Crc32c(std::string_view s) { return Crc32c(s.data(), s.size()); }

}  // namespace lsm
