#pragma once

#include "raft/RaftTypes.h"

namespace cppcache::raft {

// Durable store for the persistent Raft state: term, vote, snapshot, commit
// index and log. Every save() receives the complete state, and RaftCore saves
// before it answers a call that changed any of it.
class IRaftStorage {
public:
  virtual ~IRaftStorage() = default;
  virtual PersistedRaftState load() const = 0;
  virtual void save(const PersistedRaftState &state) = 0;
};

} // namespace cppcache::raft
