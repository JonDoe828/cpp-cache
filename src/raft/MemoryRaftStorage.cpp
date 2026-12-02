#include "raft/MemoryRaftStorage.h"

#include <utility>

namespace cppcache::raft {

PersistedRaftState MemoryRaftStorage::load() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return state_;
}

void MemoryRaftStorage::save(const PersistedRaftState &state) {
  auto replacement = state;
  std::lock_guard<std::mutex> lock(mutex_);
  state_ = std::move(replacement);
}

} // namespace cppcache::raft
