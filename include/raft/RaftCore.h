#pragma once

#include "raft/IRaftStorage.h"
#include "raft/RaftTypes.h"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cppcache::raft {

// Raft protocol state machine. A single writer persists full state images in
// order. Protocol replies and application wait for the required durable state.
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
  ~RaftCore();

  RequestVoteRequest startElection();
  std::optional<RequestVoteRequest>
  tryStartElection(const std::function<bool()> &deadlineElapsed);
  RequestVoteResponse handleRequestVote(const RequestVoteRequest &request);
  bool recordVote(NodeId peer, const RequestVoteResponse &response,
                  std::optional<Term> requestTerm = std::nullopt);

  std::optional<AppendEntriesRequest> makeAppendEntries(NodeId peer) const;
  AppendEntriesResponse
  handleAppendEntries(const AppendEntriesRequest &request);
  bool canRefreshElectionDeadline(const AppendEntriesRequest &request) const;
  // Returns true if this reply advanced the commit index.
  bool recordAppendEntriesResponse(NodeId peer,
                                   const AppendEntriesRequest &request,
                                   const AppendEntriesResponse &response,
                                   bool deferPersistence = false);

  std::optional<InstallSnapshotRequest> makeInstallSnapshot(NodeId peer) const;
  InstallSnapshotResponse
  handleInstallSnapshot(const InstallSnapshotRequest &request);
  void recordInstallSnapshotResponse(NodeId peer,
                                     const InstallSnapshotRequest &request,
                                     const InstallSnapshotResponse &response);

  std::optional<LogPosition> append(const storage::KvCommand &command);
  // Moves the commands into a contiguous range. The callback runs under the
  // Core lock, before persistence starts, and must not call back into Core.
  std::optional<LogPosition>
  appendBatch(std::span<storage::KvCommand> commands,
              std::optional<Term> expectedTerm = std::nullopt,
              const std::function<void(LogPosition)> &onAppended = {});
  bool usesAsyncStorage() const noexcept { return storageWorker_.joinable(); }
  void drainStorage();
  bool waitForCommitted(std::chrono::milliseconds timeout);
  std::vector<CommittedEntry> takeCommitted();
  // The caller supplies a snapshot of the state applied through this index.
  void compact(LogIndex lastIncludedIndex, std::string snapshot);

  // Fail-stop: every later call throws until the node is restarted.
  void halt();
  std::optional<LogIndex> committedReadIndex(Term term) const;

  void becomeFollower(Term term, std::optional<NodeId> leader = std::nullopt);
  Role role() const;
  Term currentTerm() const;
  std::optional<Term> leaderTerm() const;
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
  friend class RaftNode;

  using StateLock = std::unique_lock<std::mutex>;
  void validateCommand(const storage::KvCommand &command) const;
  LogIndex conflictHintLocked(LogIndex index, Term conflictTerm) const;
  // Prepare only after obtaining mutation access. Neither callback may
  // reenter the Core.
  std::optional<LogPosition> appendPreparedBatch(
      std::optional<Term> expectedTerm,
      const std::function<std::span<storage::KvCommand>()> &prepare,
      const std::function<void(LogPosition)> &onAppended);
  bool isPeer(NodeId peer) const noexcept;
  Term termAt(LogIndex index) const;
  std::size_t offsetOf(LogIndex index) const;
  LogIndex lastLogIndexLocked() const;
  Term lastLogTermLocked() const;
  void runStorage();
  PersistedRaftState captureStateLocked() const;
  void markDurableLocked(const PersistedRaftState &state);
  void schedulePersistenceLocked();
  void waitForPersistence(StateLock &lock);
  void persistLocked(StateLock &lock);
  void observeTerm(Term term);
  RequestVoteRequest startElectionLocked(StateLock &lock);
  void requireUsableLocked() const;
  void stepDownLocked(Term term, std::optional<NodeId> leader);
  void becomeLeaderLocked(StateLock &lock);
  void advanceCommitIndexLocked();

  NodeId id_;
  std::vector<NodeId> peers_;
  std::shared_ptr<IRaftStorage> storage_;

  mutable std::mutex mutex_;
  // A mutation may wait for disk with mutex_ released. Keep other persistent
  // mutations out until its reply has been constructed.
  std::mutex mutationMutex_;
  std::condition_variable persistenceChanged_;
  std::thread storageWorker_;
  bool storageStopping_{false};
  bool persistencePending_{false};
  std::exception_ptr storageFailure_;
  Term durableTerm_{0};
  Term observedTerm_{0};
  LogIndex durableLastIndex_{0};
  LogIndex durableCommitIndex_{0};
  LogIndex durableSnapshotIndex_{0};
  Term currentTerm_{0};
  std::optional<NodeId> votedFor_;
  Role role_{Role::Follower};
  std::optional<NodeId> leaderId_;
  std::vector<LogEntry> log_;
  LogIndex snapshotIndex_{0};
  Term snapshotTerm_{0};
  std::string snapshot_;
  LogIndex commitIndex_{0};
  // Highest index handed off for application or covered by a snapshot.
  LogIndex deliveredIndex_{0};
  bool halted_{false};

  std::unordered_set<NodeId> votes_;
  struct PeerProgress {
    LogIndex nextIndex{0};
    LogIndex matchIndex{0};
  };
  std::unordered_map<NodeId, PeerProgress> peerProgress_;
  // Reused under mutex_ when selecting the majority's match index.
  std::vector<LogIndex> quorumMatches_;
};

} // namespace cppcache::raft
