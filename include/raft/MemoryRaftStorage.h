#pragma once

#include "raft/IRaftStorage.h"

#include <mutex>

namespace cppcache::raft {

// IRaftStorage that keeps the state in memory behind a mutex; nothing
// survives a restart.
class MemoryRaftStorage final : public IRaftStorage {
public:
  bool requiresBackgroundWriter() const noexcept override { return false; }
  PersistedRaftState load() const override;
  void save(const PersistedRaftState &state) override;

private:
  mutable std::mutex mutex_;
  PersistedRaftState state_;
};

} // namespace cppcache::raft
