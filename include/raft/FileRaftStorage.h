#pragma once

#include "raft/IRaftStorage.h"

#include <filesystem>
#include <mutex>
#include <vector>

namespace cppcache::raft {

// IRaftStorage backed by a single file. save() writes a temporary file, fsyncs
// it, renames it over the target and fsyncs the directory; calls are
// serialized by a mutex.
class FileRaftStorage final : public IRaftStorage {
public:
  explicit FileRaftStorage(std::filesystem::path path);

  bool supportsCommandSize(
      const storage::KvCommand &command) const noexcept override;
  PersistedRaftState load() const override;
  void save(const PersistedRaftState &state) override;

private:
  void validateForSave(const PersistedRaftState &state) const;

  std::filesystem::path path_;
  mutable std::mutex mutex_;
  std::vector<std::filesystem::path> pendingDirectorySyncs_;
};

} // namespace cppcache::raft
