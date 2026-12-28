// Purge: removing a key from every file (see docs/PURGE.md).

#include "lsm/db_impl.h"

namespace lsm {

Status DB::Impl::Purge(const std::vector<std::string>& keys, PurgeReceipt* receipt) {
  return Status::InvalidArgument("lsm: purge is not implemented yet");
}

}  // namespace lsm
