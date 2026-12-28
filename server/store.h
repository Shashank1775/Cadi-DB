// Store is the subset of lsm::DB the HTTP handler uses. Tests may supply a fake.
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "lsm/db.h"

namespace cadicont {

class Store {
 public:
  virtual ~Store() = default;
  virtual lsm::Status Get(std::string_view key, std::string* value) = 0;
  virtual lsm::Status Put(std::string_view key, std::string_view value) = 0;
  virtual lsm::Status Delete(std::string_view key) = 0;
  virtual lsm::Status Write(const lsm::Batch& b) = 0;
  virtual lsm::Status Scan(const lsm::ScanOptions& opts, lsm::ScanResult* out) = 0;
  virtual lsm::Status Flush() = 0;
  virtual lsm::Status Compact() = 0;
  virtual lsm::Status Purge(const std::vector<std::string>& keys, lsm::PurgeReceipt* receipt) = 0;
  virtual void SetBloomEnabled(bool enabled) = 0;
  virtual bool BloomEnabled() const = 0;
  virtual lsm::Stats GetStats() const = 0;
};

// DBStore adapts an lsm::DB (not owned) to Store.
class DBStore : public Store {
 public:
  explicit DBStore(lsm::DB* db) : db_(db) {}
  lsm::Status Get(std::string_view key, std::string* value) override { return db_->Get(key, value); }
  lsm::Status Put(std::string_view key, std::string_view value) override { return db_->Put(key, value); }
  lsm::Status Delete(std::string_view key) override { return db_->Delete(key); }
  lsm::Status Write(const lsm::Batch& b) override { return db_->Write(b); }
  lsm::Status Scan(const lsm::ScanOptions& opts, lsm::ScanResult* out) override {
    return db_->Scan(opts, out);
  }
  lsm::Status Flush() override { return db_->Flush(); }
  lsm::Status Compact() override { return db_->Compact(); }
  lsm::Status Purge(const std::vector<std::string>& keys, lsm::PurgeReceipt* receipt) override {
    return db_->Purge(keys, receipt);
  }
  void SetBloomEnabled(bool enabled) override { db_->SetBloomEnabled(enabled); }
  bool BloomEnabled() const override { return db_->BloomEnabled(); }
  lsm::Stats GetStats() const override { return db_->GetStats(); }

 private:
  lsm::DB* db_;
};

}  // namespace cadicont
