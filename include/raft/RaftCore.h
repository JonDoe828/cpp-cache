#pragma once

#include "raft/IRaftStorage.h"
#include "raft/RaftTypes.h"

#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cppcache::raft {

// Raft protocol state machine with no threads, timers or network. All state is
// guarded by one mutex, and persistent state is saved through IRaftStorage
// before a call returns.
class RaftCore {
public:
  // Upper bounds for one AppendEntries request, so a lagging follower is
  // caught up in several frames instead of one request that exceeds the
  // transport's entry-count or frame-size limits. A single entry larger than
  // the byte budget is still sent on its own.
  static constexpr std::size_t kMaxAppendEntriesPerRequest = 1000;
  static constexpr std::size_t kMaxAppendBytesPerRequest = 4 * 1024 * 1024;

  RaftCore(NodeId id, std::vector<NodeId> peers,
           std::shared_ptr<IRaftStorage> storage);

  RequestVoteRequest startElection();
  RequestVoteResponse handleRequestVote(const RequestVoteRequest &request);
  bool recordVote(NodeId peer, const RequestVoteResponse &response,
                  std::optional<Term> requestTerm = std::nullopt);

  std::optional<AppendEntriesRequest> makeAppendEntries(NodeId peer) const;
  AppendEntriesResponse
  handleAppendEntries(const AppendEntriesRequest &request);
  // Returns true if this reply advanced the commit index.
  bool recordAppendEntriesResponse(NodeId peer,
                                   const AppendEntriesRequest &request,
                                   const AppendEntriesResponse &response);

  std::optional<InstallSnapshotRequest> makeInstallSnapshot(NodeId peer) const;
  InstallSnapshotResponse
  handleInstallSnapshot(const InstallSnapshotRequest &request);
  void recordInstallSnapshotResponse(NodeId peer,
                                     const InstallSnapshotRequest &request,
                                     const InstallSnapshotResponse &response);

  std::optional<LogPosition> append(const storage::KvCommand &command);
  std::vector<CommittedEntry> takeCommitted();
  void compact(LogIndex lastIncludedIndex, const std::string &snapshot);

  // Fail-stop: every later call throws until the node is restarted.
  void halt();
  bool hasCommittedCurrentTermEntry(
      std::optional<Term> expectedTerm = std::nullopt) const;

  void becomeFollower(Term term, std::optional<NodeId> leader = std::nullopt);
  Role role() const;
  Term currentTerm() const;
  std::optional<NodeId> leaderId() const;
  // Static membership, normalized during construction.
  const std::vector<NodeId> &peers() const noexcept { return peers_; }
  // memberCount counts distinct members, including this node when applicable.
  bool hasMajority(std::size_t memberCount) const noexcept;
  LogIndex commitIndex() const;
  LogIndex lastLogIndex() const;
  LogIndex snapshotIndex() const;
  std::string snapshot() const;

private:
  Term termAt(LogIndex index) const;
  std::size_t offsetOf(LogIndex index) const;
  LogIndex lastLogIndexLocked() const;
  Term lastLogTermLocked() const;
  void persistLocked();
  void requireUsableLocked() const;
  void stepDownLocked(Term term, std::optional<NodeId> leader);
  void becomeLeaderLocked();
  void advanceCommitIndexLocked();

  NodeId id_;
  std::vector<NodeId> peers_;
  std::shared_ptr<IRaftStorage> storage_;

  mutable std::mutex mutex_;
  Term currentTerm_{0};
  std::optional<NodeId> votedFor_;
  Role role_{Role::Follower};
  std::optional<NodeId> leaderId_;
  std::vector<LogEntry> log_;
  LogIndex snapshotIndex_{0};
  Term snapshotTerm_{0};
  std::string snapshot_;
  LogIndex commitIndex_{0};
  LogIndex lastApplied_{0};
  bool halted_{false};

  std::unordered_set<NodeId> votes_;
  std::unordered_map<NodeId, LogIndex> nextIndex_;
  std::unordered_map<NodeId, LogIndex> matchIndex_;
};

} // namespace cppcache::raft
