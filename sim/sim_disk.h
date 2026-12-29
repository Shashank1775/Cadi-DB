// SimDisk models what a power cut leaves on disk.
//
// It watches the engine's file operations and keeps, for every file, how many of its bytes
// have been fsynced, and for the directory, which creates, renames and removes have been
// fsynced. From that it can build the set of files that a crash after any single operation
// could leave behind. Tests open the engine on those files and check what it recovers.
//
// Two facts keep the model small: the engine only ever appends to a file, so "which bytes
// are durable" is one length per file; and journaling file systems apply directory
// operations in order, so "which names are durable" is one position in a list.
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/file.h"

namespace sim {

struct DiskEvent {
  enum class Op { kCreate, kAppend, kSync, kRename, kRemove, kSyncDir };
  Op op;
  std::string name;    // file name without the directory; empty for kSyncDir
  std::string to;      // kRename only
  uint64_t bytes = 0;  // kAppend only: how many bytes were appended

  bool operator==(const DiskEvent&) const = default;
};

// OpName returns "create", "append", "sync", "rename", "remove" or "syncdir".
const char* OpName(DiskEvent::Op op);

// Survival says what happens to changes that were not yet fsynced when the power went out.
// Fsynced changes always survive.
enum class Survival {
  kSyncedOnly = 0,  // nothing unsynced survives
  kNamesOnly,       // directory changes survive, unsynced file contents do not
  kTorn,            // directory changes survive, and half of each file's unsynced bytes
  kEverything,      // everything survives: the process died, the machine did not
};
inline constexpr int kSurvivalModes = 4;

// DiskImage is the contents of a database directory: file name -> bytes.
using DiskImage = std::map<std::string, std::string>;

// SimDisk records operations on files directly inside one directory and ignores all others.
// Install it with lsm::SetFileObserver before opening the database. Safe to call from
// multiple threads. Files already in the directory when the SimDisk is constructed (except
// LOCK) are taken to be fully durable.
class SimDisk : public lsm::FileObserver {
 public:
  explicit SimDisk(std::string dir);
  ~SimDisk() override;

  void OnCreate(const std::string& path) override;
  void OnAppend(const std::string& path, std::string_view data) override;
  void OnSync(const std::string& path) override;
  void OnRename(const std::string& from, const std::string& to) override;
  void OnRemove(const std::string& path) override;
  void OnSyncDir(const std::string& dir) override;

  // BeginTrace makes the current state the starting point and forgets earlier events.
  void BeginTrace();

  // Events returns the operations since BeginTrace (or since construction).
  std::vector<DiskEvent> Events() const;

  // ImageAfter returns the files a power cut would leave right after the first n events of
  // the trace, 0 <= n <= Events().size().
  DiskImage ImageAfter(size_t n, Survival s) const;

  // SyncedBytes returns how many bytes of a live file are durable, 0 if it is unknown.
  uint64_t SyncedBytes(const std::string& name) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// WriteImage creates dir if needed, deletes the files in it and writes image's files. It does
// not report anything to the installed FileObserver.
lsm::Status WriteImage(const DiskImage& image, const std::string& dir);

}  // namespace sim
