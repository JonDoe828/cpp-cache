#pragma once

#include "raft/RaftTypes.h"

namespace cppcache::raft {

// Durable store for the persistent Raft state: term, vote, snapshot, commit
// index and log. Every save() receives the complete state and returns only
// after it is durable.
class IRaftStorage {
public:
  virtual ~IRaftStorage() = default;
  virtual bool requiresBackgroundWriter() const noexcept { return true; }
  // Checked before queueing or mutating the log. May run concurrently with
  // save().
  virtual bool supportsCommandSize(const storage::KvCommand &) const noexcept {
    return true;
  }
  virtual PersistedRaftState load() const = 0;
  virtual void save(const PersistedRaftState &state) = 0;
};

} // namespace cppcache::raft
