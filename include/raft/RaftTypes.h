#pragma once

#include "storage/KvCommand.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace cppcache::raft {

using NodeId = std::uint32_t;
using Term = std::uint64_t;
using LogIndex = std::uint64_t;

inline constexpr std::size_t kMaxSnapshotBytes = 64 * 1024 * 1024;

enum class Role { Follower, Candidate, Leader };

enum class ClientStatus { Committed, NotLeader, Timeout };

struct SubmitResult {
  ClientStatus status{ClientStatus::Timeout};
  std::optional<NodeId> leaderId;
  std::optional<storage::ApplyResult> result;
};

struct ReadResult {
  ClientStatus status{ClientStatus::Timeout};
  std::optional<NodeId> leaderId;
  std::optional<std::string> value;
};

struct LogEntry {
  Term term{0};
  storage::KvCommand command{};
};

struct RequestVoteRequest {
  Term term{0};
  NodeId candidateId{0};
  LogIndex lastLogIndex{0};
  Term lastLogTerm{0};
};

struct RequestVoteResponse {
  Term term{0};
  bool voteGranted{false};
};

struct AppendEntriesRequest {
  Term term{0};
  NodeId leaderId{0};
  LogIndex previousLogIndex{0};
  Term previousLogTerm{0};
  std::vector<LogEntry> entries;
  LogIndex leaderCommit{0};
};

struct AppendEntriesResponse {
  Term term{0};
  bool success{false};
  LogIndex matchIndex{0};
  LogIndex nextIndexHint{1};

  bool acknowledges(const AppendEntriesRequest &request) const noexcept {
    return success && term == request.term &&
           matchIndex < std::numeric_limits<LogIndex>::max() &&
           matchIndex >= request.previousLogIndex &&
           matchIndex - request.previousLogIndex == request.entries.size();
  }
};

struct InstallSnapshotRequest {
  Term term{0};
  NodeId leaderId{0};
  LogIndex lastIncludedIndex{0};
  Term lastIncludedTerm{0};
  std::string snapshot;
};

struct InstallSnapshotResponse {
  Term term{0};
  bool success{false};
};

struct PersistedRaftState {
  Term currentTerm{0};
  std::optional<NodeId> votedFor;
  LogIndex snapshotIndex{0};
  Term snapshotTerm{0};
  std::string snapshot;
  LogIndex commitIndex{0};
  std::vector<LogEntry> log;
};

inline bool hasValidRaftProgress(const PersistedRaftState &state) noexcept {
  // Keep one index available for a peer's next index, even at the end.
  return state.log.size() <
             std::numeric_limits<LogIndex>::max() - state.snapshotIndex &&
         state.commitIndex >= state.snapshotIndex &&
         state.commitIndex - state.snapshotIndex <= state.log.size();
}

struct LogPosition {
  LogIndex index{0};
  Term term{0};
};

struct CommittedEntry {
  LogIndex index{0};
  Term term{0};
  storage::KvCommand command;
};

} // namespace cppcache::raft
