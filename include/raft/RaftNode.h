#pragma once

#include "raft/IRaftTransport.h"
#include "raft/RaftCore.h"
#include "raft/RaftTypes.h"
#include "storage/KvStateMachine.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace cppcache::raft {

struct RaftNodeOptions {
  std::chrono::milliseconds electionTimeout{300};
  std::chrono::milliseconds heartbeatInterval{50};
  std::chrono::milliseconds tickInterval{10};
  std::size_t snapshotThreshold{1000};
};

// Schedules elections and heartbeats on one worker. Each peer has independent
// vote and replication workers. Another worker applies durably committed logs.
class RaftNode {
public:
  // Most client writes one group commit carries.
  static constexpr std::size_t kMaxGroupCommitEntries = 16;

  RaftNode(NodeId id, std::vector<NodeId> peers,
           std::shared_ptr<IRaftStorage> raftStorage,
           std::unique_ptr<storage::KvStateMachine> stateMachine,
           RaftNodeOptions options = {});
  ~RaftNode();

  RaftNode(const RaftNode &) = delete;
  RaftNode &operator=(const RaftNode &) = delete;

  void setTransport(std::shared_ptr<IRaftTransport> transport);
  void start();
  void stop();
  std::optional<std::string> workerFailure() const;

  RequestVoteResponse handleRequestVote(const RequestVoteRequest &request);
  AppendEntriesResponse
  handleAppendEntries(const AppendEntriesRequest &request);
  InstallSnapshotResponse
  handleInstallSnapshot(const InstallSnapshotRequest &request);

  SubmitResult submit(const storage::KvCommand &command,
                      std::chrono::milliseconds timeout);
  ReadResult read(const std::string &key, std::chrono::milliseconds timeout);

  NodeId id() const { return id_; }
  Role role() const { return core_.role(); }
  Term currentTerm() const { return core_.currentTerm(); }
  std::optional<NodeId> leaderId() const { return core_.leaderId(); }
  LogIndex commitIndex() const { return core_.commitIndex(); }
  std::optional<std::string> localRead(const std::string &key);

private:
  struct PeerWorker {
    NodeId id;
    std::thread replication;
    std::thread voting;
    Term confirmedTerm{0};
    std::uint64_t confirmedGeneration{0};
  };

  struct PendingAppend {
    storage::KvCommand command;
    Term term;
    std::chrono::steady_clock::time_point deadline;
    std::optional<LogPosition> position;
    bool ready{false};
  };
  using WriteGroup = std::vector<std::shared_ptr<PendingAppend>>;

  void run();
  void runApply();
  void runWriteGroups();
  bool takeWriteGroup(WriteGroup &batch);
  void publishAppends(const WriteGroup &batch,
                      std::optional<LogPosition> first);
  std::optional<LogPosition>
  enqueueAppend(const storage::KvCommand &command, Term term,
                std::chrono::steady_clock::time_point deadline);
  SubmitResult waitForResult(LogPosition position,
                             std::chrono::steady_clock::time_point deadline);
  void runElection();
  void runVoting(NodeId peer);
  void runReplication(PeerWorker &peer);
  std::uint64_t requestReplication();
  void replicatePeer(PeerWorker &peer);
  bool installSnapshotIfNeeded(IRaftTransport &transport, NodeId peer,
                               Term term);
  bool recordReadConfirmation(PeerWorker &peer, Term term,
                              std::uint64_t generation);
  std::optional<LogIndex>
  confirmedReadIndexLocked(Term term, std::uint64_t generation) const;
  ReadResult readConfirmed(const std::string &key, Term term);
  void applyCommitted();
  void resetElectionDeadline();
  void recordWorkerFailure(std::string message);
  void signalStop();
  void joinWorkers();
  std::shared_ptr<IRaftTransport> transport() const;

  NodeId id_;
  RaftCore core_;
  std::unique_ptr<storage::KvStateMachine> stateMachine_;
  RaftNodeOptions options_;

  mutable std::mutex transportMutex_;
  std::shared_ptr<IRaftTransport> transport_;
  std::mutex lifecycleMutex_;
  std::atomic<bool> running_{false};
  std::thread worker_;
  std::thread applyWorker_;
  std::thread groupWorker_;
  std::mutex appendMutex_;
  std::condition_variable appendQueued_;
  std::condition_variable appendCompleted_;
  WriteGroup appendQueue_;
  std::size_t queuedAppendBytes_{0};
  mutable std::mutex workerFailureMutex_;
  std::optional<std::string> workerFailure_;
  std::atomic<std::int64_t> electionDeadlineMillis_{0};
  std::chrono::steady_clock::time_point lastHeartbeat_{};

  // Serializes election transitions, including their persistence.
  std::mutex electionMutex_;
  // Guards scheduling and read confirmations. Keep it out of disk waits.
  std::mutex replicationMutex_;
  std::condition_variable electionChanged_;
  std::condition_variable replicationChanged_;
  std::optional<RequestVoteRequest> pendingElection_;
  std::vector<PeerWorker> peerWorkers_;
  std::uint64_t replicationGeneration_{0};
  std::mutex applyMutex_;
  // Core may call into result registration. Release this lock before calling
  // back into Core, and keep it out of storage and state-machine work.
  std::mutex resultMutex_;
  std::condition_variable appliedChanged_;
  using SubmissionKey = std::pair<LogIndex, Term>;
  // Registered under resultMutex_ before the entry can be applied. An empty
  // result means the caller is still waiting for this (index, term).
  std::map<SubmissionKey, std::optional<storage::ApplyResult>> pendingResults_;
  std::atomic<LogIndex> appliedIndex_{0};
  LogIndex lastSnapshotAttemptIndex_{0};

  std::mutex electionRandomMutex_;
  std::mt19937_64 electionRandom_;
};

} // namespace cppcache::raft
