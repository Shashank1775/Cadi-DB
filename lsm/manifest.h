// MANIFEST: the JSON list of live tables (see docs/FORMAT.md).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "lsm/status.h"

namespace lsm {

struct ManifestTable {
  uint64_t num = 0;
  uint64_t seq = 0;
  int tier = 0;
  bool operator==(const ManifestTable&) const = default;
};

struct Manifest {
  int version = 1;  // always 1
  uint64_t next_file_num = 0;
  std::vector<ManifestTable> tables;  // seq descending
};

// EncodeManifest returns the exact MANIFEST bytes, e.g.
// {"version":1,"next_file_num":42,"tables":[{"num":40,"seq":40,"tier":0}]}
std::string EncodeManifest(const Manifest& m);

// ReadManifest loads dir/MANIFEST. A missing file sets *found = false and returns OK.
// Malformed JSON or an unsupported version returns kCorrupt.
Status ReadManifest(const std::string& dir, Manifest* m, bool* found);

// WriteManifest atomically replaces dir/MANIFEST: write MANIFEST.tmp, fsync, close,
// rename, then fsync the directory.
Status WriteManifest(const std::string& dir, const Manifest& m);

}  // namespace lsm
