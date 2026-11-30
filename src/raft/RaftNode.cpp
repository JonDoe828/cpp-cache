#include "raft/RaftNode.h"

#include "storage/KvCodec.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace cppcache::raft {
namespace {

// Maximum AppendEntries/InstallSnapshot round trips to one peer per
// replicatePeer call; the next heartbeat continues from there.
constexpr int kMaxReplicationAttemptsPerPeer = 32;

std::int64_t nowMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

} // namespace

RaftNode::RaftNode(NodeId id, std::vector<NodeId> peers,
                   std::shared_ptr<IRaftStorage> raftStorage,
                   std::unique_ptr<storage::KvStateMachine> stateMachine,
                   RaftNodeOptions options)
    : id_(id), core_(id, std::move(peers), std::move(raftStorage)),
      stateMachine_(std::move(stateMachine)), options_(options),
      appliedIndex_(core_.snapshotIndex()),
      lastSnapshotAttemptIndex_(appliedIndex_),
      electionRandom_(
          static_cast<std::mt19937_64::result_type>(
              std::chrono::steady_clock::now().time_since_epoch().count()) ^
          static_cast<std::mt19937_64::result_type>(id)) {
  if (!stateMachine_)
    throw std::invalid_argument("raft state machine must not be null");
  if (options_.electionTimeout <= std::chrono::milliseconds::zero() ||
      options_.heartbeatInterval <= std::chrono::milliseconds::zero() ||
      options_.tickInterval <= std::chrono::milliseconds::zero())
    throw std::invalid_argument("raft timeouts must be positive");

  peerWorkers_.reserve(core_.peers().size());
  for (const NodeId peer : core_.peers())
    peerWorkers_.push_back({peer, {}, {}});

  const std::string persistedSnapshot = core_.snapshot();
  if (!persistedSnapshot.empty())
    stateMachine_->restore(storage::decodeSnapshot(persistedSnapshot));
  applyCommitted();
  resetElectionDeadline();
}

RaftNode::~RaftNode() { stop(); }

void RaftNode::setTransport(std::shared_ptr<IRaftTransport> transport) {
  if (!transport)
    throw std::invalid_argument("raft transport must not be null");
  std::lock_guard<std::mutex> lock(transportMutex_);
  transport_ = std::move(transport);
}

void RaftNode::start() {
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
  if (!transport())
    throw std::logic_error("raft transport must be configured before start");
  if (running_.load())
    return;
  joinWorkers();
  {
    std::lock_guard<std::mutex> failureLock(workerFailureMutex_);
    workerFailure_.reset();
  }
  resetElectionDeadline();
  {
    std::lock_guard<std::mutex> lock(replicationMutex_);
    pendingElection_.reset();
    running_.store(true);
  }
  try {
    for (auto &peer : peerWorkers_) {
      peer.replication = std::thread([this, &peer] { runReplication(peer); });
      peer.voting = std::thread([this, id = peer.id] { runVoting(id); });
    }
    worker_ = std::thread(&RaftNode::run, this);
    if (core_.usesAsyncStorage())
      applyWorker_ = std::thread(&RaftNode::runApply, this);
  } catch (...) {
    signalStop();
    joinWorkers();
    throw;
  }
}

void RaftNode::stop() {
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
  signalStop();
  joinWorkers();
}

void RaftNode::signalStop() {
  {
    std::lock_guard<std::mutex> lock(replicationMutex_);
    running_.store(false);
  }
  electionChanged_.notify_all();
  replicationChanged_.notify_all();
  appliedChanged_.notify_all();
}

void RaftNode::joinWorkers() {
  if (worker_.joinable())
    worker_.join();
  if (applyWorker_.joinable())
    applyWorker_.join();
  for (auto &peer : peerWorkers_) {
    if (peer.replication.joinable())
      peer.replication.join();
    if (peer.voting.joinable())
      peer.voting.join();
  }
  core_.drainStorage();
}

std::optional<std::string> RaftNode::workerFailure() const {
  std::lock_guard<std::mutex> lock(workerFailureMutex_);
  return workerFailure_;
}

RequestVoteResponse
RaftNode::handleRequestVote(const RequestVoteRequest &request) {
  const auto response = core_.handleRequestVote(request);
  if (response.voteGranted)
    resetElectionDeadline();
  return response;
}

AppendEntriesResponse
RaftNode::handleAppendEntries(const AppendEntriesRequest &request) {
  // A current leader can renew the deadline while this RPC waits for disk.
  if (core_.canRefreshElectionDeadline(request))
    resetElectionDeadline();
  auto response = core_.handleAppendEntries(request);
  if (request.term == response.term)
    resetElectionDeadline();
  if (response.success)
    applyCommitted();
  return response;
}

InstallSnapshotResponse
RaftNode::handleInstallSnapshot(const InstallSnapshotRequest &request) {
  std::optional<storage::KvSnapshot> decodedSnapshot;
  if (request.term >= core_.currentTerm() &&
      request.lastIncludedIndex > core_.snapshotIndex())
    decodedSnapshot = storage::decodeSnapshot(request.snapshot);

  InstallSnapshotResponse response;
  {
    std::lock_guard<std::mutex> lock(applyMutex_);
    try {
      response = core_.handleInstallSnapshot(request);
      if (response.success && request.lastIncludedIndex > appliedIndex_) {
        if (!decodedSnapshot)
          throw std::logic_error(
              "snapshot was not validated before installation");
        stateMachine_->restore(*decodedSnapshot);
        appliedIndex_ = request.lastIncludedIndex;
        appliedChanged_.notify_all();
      }
      if (response.success)
        lastSnapshotAttemptIndex_ =
            std::max(lastSnapshotAttemptIndex_, request.lastIncludedIndex);
    } catch (...) {
      // The core may have installed a snapshot the state machine rejected;
      // stop answering rather than continue with a diverged state.
      core_.halt();
      throw;
    }
  }
  if (request.term >= core_.currentTerm())
    resetElectionDeadline();
  return response;
}

SubmitResult RaftNode::submit(const storage::KvCommand &command,
                              std::chrono::milliseconds timeout) {
  if (command.operation == storage::KvOperation::NoOp)
    throw std::invalid_argument("clients cannot submit Raft no-op commands");
  if (command.clientId.empty() || command.requestId == 0)
    throw std::invalid_argument("client id and request id are required");
  if (!running_.load())
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

  std::optional<LogPosition> position;
  {
    std::lock_guard<std::mutex> applyLock(applyMutex_);
    position = core_.append(command);
    if (position)
      pendingResults_.try_emplace({position->index, position->term});
  }
  if (!position)
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
  const SubmissionKey key{position->index, position->term};

  struct PendingResultCleanup {
    RaftNode &node;
    SubmissionKey key;

    ~PendingResultCleanup() {
      std::lock_guard<std::mutex> lock(node.applyMutex_);
      node.pendingResults_.erase(key);
    }
  } cleanup{*this, key};

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  requestReplication();
  if (core_.hasMajority(1))
    applyCommitted();

  std::unique_lock<std::mutex> applyLock(applyMutex_);
  while (true) {
    auto &result = pendingResults_.at(key);
    if (result)
      return {ClientStatus::Committed, id_, std::move(result)};
    // The slot was applied, or covered by a snapshot, without this entry.
    if (appliedIndex_ >= position->index || core_.role() != Role::Leader)
      return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || !running_.load())
      return {ClientStatus::Timeout, core_.leaderId(), std::nullopt};
    const auto retryAt = std::min(deadline, now + options_.tickInterval);
    if (appliedChanged_.wait_until(applyLock, retryAt) ==
            std::cv_status::timeout &&
        retryAt < deadline) {
      applyLock.unlock();
      requestReplication();
      applyLock.lock();
    }
  }
}

ReadResult RaftNode::read(const std::string &key,
                          std::chrono::milliseconds timeout) {
  if (!running_.load() || core_.role() != Role::Leader)
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

  const Term term = core_.currentTerm();
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  // A peer must start its confirming RPC after this read requests a round.
  const auto generation = requestReplication();
  std::unique_lock<std::mutex> lock(replicationMutex_);
  while (true) {
    if (core_.role() != Role::Leader || core_.currentTerm() != term)
      return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

    std::size_t confirmations = 1;
    for (const auto &peer : peerWorkers_) {
      if (peer.confirmedTerm == term && peer.confirmedGeneration >= generation)
        ++confirmations;
    }
    if (core_.hasMajority(confirmations) &&
        core_.hasCommittedCurrentTermEntry(term)) {
      lock.unlock();
      applyCommitted();
      return {ClientStatus::Committed, id_, stateMachine_->get(key)};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || !running_.load())
      return {ClientStatus::Timeout, core_.leaderId(), std::nullopt};
    const auto retryAt = std::min(deadline, now + options_.tickInterval);
    if (replicationChanged_.wait_until(lock, retryAt) ==
            std::cv_status::timeout &&
        retryAt < deadline) {
      ++replicationGeneration_;
      replicationChanged_.notify_all();
    }
  }
}

std::optional<std::string> RaftNode::localRead(const std::string &key) {
  return stateMachine_->get(key);
}

void RaftNode::run() {
  try {
    lastHeartbeat_ = std::chrono::steady_clock::now();
    while (running_.load()) {
      const auto now = std::chrono::steady_clock::now();
      if (core_.role() == Role::Leader) {
        if (now - lastHeartbeat_ >= options_.heartbeatInterval) {
          requestReplication();
          lastHeartbeat_ = now;
        }
      } else if (nowMillis() >= electionDeadlineMillis_.load()) {
        runElection();
      }
      std::this_thread::sleep_for(options_.tickInterval);
    }
  } catch (const std::exception &error) {
    recordWorkerFailure(error.what());
  } catch (...) {
    recordWorkerFailure("unknown error");
  }
}

void RaftNode::runApply() {
  try {
    while (running_.load()) {
      if (core_.waitForCommitted(options_.tickInterval) && running_.load()) {
        applyCommitted();
        replicationChanged_.notify_all();
      }
    }
  } catch (const std::exception &error) {
    recordWorkerFailure(error.what());
  } catch (...) {
    recordWorkerFailure("unknown error");
  }
}

void RaftNode::recordWorkerFailure(std::string message) {
  std::lock_guard<std::mutex> lock(workerFailureMutex_);
  if (!workerFailure_)
    workerFailure_ = std::move(message);
  signalStop();
}

void RaftNode::runElection() {
  {
    std::lock_guard<std::mutex> lock(replicationMutex_);
    // A heartbeat may have refreshed the deadline after the timer fired.
    auto request = core_.tryStartElection([this] {
      return running_.load() && nowMillis() >= electionDeadlineMillis_.load();
    });
    if (!request)
      return;
    resetElectionDeadline();
    pendingElection_ = std::move(request);
  }
  electionChanged_.notify_all();
  if (core_.hasMajority(1)) {
    lastHeartbeat_ = std::chrono::steady_clock::now();
    applyCommitted();
  }
}

void RaftNode::runVoting(NodeId peer) {
  try {
    Term lastRequestedTerm = 0;
    while (true) {
      RequestVoteRequest request;
      {
        std::unique_lock<std::mutex> lock(replicationMutex_);
        electionChanged_.wait(lock, [&] {
          return !running_.load() ||
                 (pendingElection_ &&
                  pendingElection_->term != lastRequestedTerm);
        });
        if (!running_.load())
          return;
        request = *pendingElection_;
        lastRequestedTerm = request.term;
      }

      if (!running_.load() || core_.role() != Role::Candidate ||
          core_.currentTerm() != request.term)
        continue;
      const auto response = transport()->requestVote(peer, request);
      if (!response)
        continue;

      std::lock_guard<std::mutex> lock(replicationMutex_);
      if (!running_.load())
        return;
      if (response->term > core_.currentTerm())
        resetElectionDeadline();
      if (core_.recordVote(peer, *response, request.term) && pendingElection_ &&
          pendingElection_->term == request.term) {
        pendingElection_.reset();
        ++replicationGeneration_;
        replicationChanged_.notify_all();
      }
    }
  } catch (const std::exception &error) {
    recordWorkerFailure(error.what());
  } catch (...) {
    recordWorkerFailure("unknown error");
  }
}

std::uint64_t RaftNode::requestReplication() {
  std::uint64_t generation;
  {
    std::lock_guard<std::mutex> lock(replicationMutex_);
    generation = ++replicationGeneration_;
  }
  replicationChanged_.notify_all();
  return generation;
}

void RaftNode::runReplication(PeerWorker &peer) {
  try {
    std::uint64_t generation = 0;
    while (true) {
      {
        std::unique_lock<std::mutex> lock(replicationMutex_);
        replicationChanged_.wait(lock, [&] {
          return !running_.load() || replicationGeneration_ != generation;
        });
        if (!running_.load())
          return;
        generation = replicationGeneration_;
      }
      replicatePeer(peer);
    }
  } catch (const std::exception &error) {
    recordWorkerFailure(error.what());
  } catch (...) {
    recordWorkerFailure("unknown error");
  }
}

// Each peer keeps one replication RPC in flight, including snapshot transfers.
void RaftNode::replicatePeer(PeerWorker &peer) {
  auto activeTransport = transport();
  const Term term = core_.currentTerm();
  for (int attempt = 0;
       attempt < kMaxReplicationAttemptsPerPeer && running_.load(); ++attempt) {
    const auto snapshotRequest = core_.makeInstallSnapshot(peer.id);
    if (snapshotRequest) {
      if (snapshotRequest->term != term)
        return;
      const auto response =
          activeTransport->installSnapshot(peer.id, *snapshotRequest);
      if (!response)
        return;
      core_.recordInstallSnapshotResponse(peer.id, *snapshotRequest, *response);
      if (!response->success)
        return;
    }

    const auto request = core_.makeAppendEntries(peer.id);
    if (!request || request->term != term || !running_.load())
      return;
    // A read can start between two RPCs in the same catch-up batch.
    std::uint64_t generation;
    {
      std::lock_guard<std::mutex> lock(replicationMutex_);
      generation = replicationGeneration_;
    }
    const auto response = activeTransport->appendEntries(peer.id, *request);
    if (!response)
      return;
    const bool asyncStorage = core_.usesAsyncStorage();
    const bool commitAdvanced =
        core_.recordAppendEntriesResponse(peer.id, *request, *response,
                                          asyncStorage);
    if (response->success && response->term == term) {
      bool notifyReaders = commitAdvanced && !asyncStorage;
      {
        std::lock_guard<std::mutex> lock(replicationMutex_);
        if (peer.confirmedTerm != term ||
            peer.confirmedGeneration < generation) {
          peer.confirmedTerm = term;
          peer.confirmedGeneration = generation;
          notifyReaders = true;
        }
      }
      if (notifyReaders)
        replicationChanged_.notify_all();
      if (commitAdvanced && !asyncStorage)
        applyCommitted();
      if (response->matchIndex >= core_.lastLogIndex())
        return;
    }
  }
}

void RaftNode::applyCommitted() {
  std::lock_guard<std::mutex> lock(applyMutex_);
  try {
    const auto entries = core_.takeCommitted();
    for (const auto &entry : entries) {
      auto result = stateMachine_->apply(entry.command);
      auto pending = pendingResults_.find({entry.index, entry.term});
      if (pending != pendingResults_.end())
        pending->second.emplace(std::move(result));
      appliedIndex_ = entry.index;
    }
    if (!entries.empty())
      appliedChanged_.notify_all();

    if (options_.snapshotThreshold > 0 &&
        appliedIndex_ - lastSnapshotAttemptIndex_ >=
            options_.snapshotThreshold) {
      const auto snapshot = storage::encodeSnapshot(stateMachine_->snapshot());
      // Keep the durable log available when the current state cannot fit.
      // Wait for another interval before attempting compaction again.
      if (snapshot.size() <= kMaxSnapshotBytes)
        core_.compact(appliedIndex_, snapshot);
      lastSnapshotAttemptIndex_ = appliedIndex_;
    }
  } catch (...) {
    // The state machine may have missed committed entries; stop answering
    // rather than continue with a diverged state.
    core_.halt();
    throw;
  }
}

void RaftNode::resetElectionDeadline() {
  std::chrono::milliseconds jitter;
  {
    std::lock_guard<std::mutex> lock(electionRandomMutex_);
    std::uniform_int_distribution<std::int64_t> distribution(
        0, options_.electionTimeout.count());
    jitter = std::chrono::milliseconds(distribution(electionRandom_));
  }
  electionDeadlineMillis_.store(nowMillis() +
                                (options_.electionTimeout + jitter).count());
}

std::shared_ptr<IRaftTransport> RaftNode::transport() const {
  std::lock_guard<std::mutex> lock(transportMutex_);
  return transport_;
}

} // namespace cppcache::raft
