#include "raft/RaftNode.h"

#include "storage/KvCodec.h"

#include <algorithm>
#include <span>
#include <stdexcept>
#include <utility>

namespace cppcache::raft {
namespace {

// Maximum AppendEntries/InstallSnapshot round trips to one peer per
// replicatePeer call; the next heartbeat continues from there.
constexpr int kMaxReplicationAttemptsPerPeer = 32;
constexpr std::size_t kMaxQueuedAppendBytes = 64 * 1024 * 1024;
constexpr auto kGroupCommitWindow = std::chrono::milliseconds(1);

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
  if (persistedSnapshot.empty() && core_.snapshotIndex() != 0)
    throw std::runtime_error("missing KV snapshot for compacted Raft log");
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
    if (core_.usesAsyncStorage()) {
      applyWorker_ = std::thread(&RaftNode::runApply, this);
      groupWorker_ = std::thread(&RaftNode::runWriteGroups, this);
    }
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
    std::scoped_lock lock(replicationMutex_, appendMutex_, resultMutex_);
    running_.store(false);
    for (auto &request : appendQueue_)
      request->ready = true;
    appendQueue_.clear();
    queuedAppendBytes_ = 0;
  }
  electionChanged_.notify_all();
  replicationChanged_.notify_all();
  appliedChanged_.notify_all();
  appendQueued_.notify_one();
  appendCompleted_.notify_all();
}

void RaftNode::joinWorkers() {
  if (worker_.joinable())
    worker_.join();
  if (applyWorker_.joinable())
    applyWorker_.join();
  if (groupWorker_.joinable())
    groupWorker_.join();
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
  // Acknowledge durable replication without waiting for state-machine work.
  if (response.success && (!core_.usesAsyncStorage() || !running_.load()))
    applyCommitted();
  return response;
}

InstallSnapshotResponse
RaftNode::handleInstallSnapshot(const InstallSnapshotRequest &request) {
  std::optional<storage::KvSnapshot> decodedSnapshot;
  if (request.term >= core_.currentTerm() &&
      request.lastIncludedIndex > core_.snapshotIndex()) {
    decodedSnapshot = storage::decodeSnapshot(request.snapshot);
    storage::KvStateMachine::validateSnapshot(*decodedSnapshot);
  }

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
        std::lock_guard<std::mutex> resultLock(resultMutex_);
        appliedIndex_ = request.lastIncludedIndex;
        appliedChanged_.notify_all();
      }
      if (response.success)
        lastSnapshotAttemptIndex_ =
            std::max(lastSnapshotAttemptIndex_, request.lastIncludedIndex);
    } catch (...) {
      // The core may have installed a snapshot the store failed to restore;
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
  // A rejected command must never fail persistence for the rest of its group.
  core_.validateCommand(command);
  if (command.operation == storage::KvOperation::NoOp)
    throw std::invalid_argument("clients cannot submit Raft no-op commands");
  if (command.clientId.empty() || command.requestId == 0)
    throw std::invalid_argument("client id and request id are required");
  if (!running_.load())
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  std::optional<LogPosition> position;
  if (core_.usesAsyncStorage()) {
    const auto term = core_.leaderTerm();
    if (!term)
      return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
    position = enqueueAppend(command, *term, deadline);
    if (!position && core_.leaderTerm() == term)
      return {ClientStatus::Timeout, id_, std::nullopt};
  } else {
    std::lock_guard<std::mutex> applyLock(applyMutex_);
    if (std::chrono::steady_clock::now() >= deadline)
      return {core_.leaderTerm() ? ClientStatus::Timeout
                                : ClientStatus::NotLeader,
              core_.leaderId(), std::nullopt};
    position = core_.append(command);
    if (position) {
      std::lock_guard<std::mutex> resultLock(resultMutex_);
      pendingResults_.try_emplace({position->index, position->term});
    }
  }
  if (!position)
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
  return waitForResult(*position, deadline);
}

SubmitResult
RaftNode::waitForResult(LogPosition position,
                        std::chrono::steady_clock::time_point deadline) {
  const SubmissionKey key{position.index, position.term};
  struct PendingResultCleanup {
    RaftNode &node;
    SubmissionKey key;

    ~PendingResultCleanup() {
      std::lock_guard<std::mutex> lock(node.resultMutex_);
      node.pendingResults_.erase(key);
    }
  } cleanup{*this, key};

  if (!core_.usesAsyncStorage()) {
    requestReplication();
    if (core_.hasMajority(1))
      applyCommitted();
  }

  while (true) {
    const bool sameLeader = core_.leaderTerm() == position.term;
    std::unique_lock<std::mutex> resultLock(resultMutex_);
    auto &result = pendingResults_.at(key);
    if (result)
      return {ClientStatus::Committed, id_, std::move(result)};
    // The slot was applied, or covered by a snapshot, without this entry.
    if (appliedIndex_ >= position.index || !sameLeader) {
      resultLock.unlock();
      return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || !running_.load()) {
      resultLock.unlock();
      return {ClientStatus::Timeout, core_.leaderId(), std::nullopt};
    }
    const auto retryAt = std::min(deadline, now + options_.tickInterval);
    if (appliedChanged_.wait_until(resultLock, retryAt) ==
            std::cv_status::timeout &&
        retryAt < deadline) {
      resultLock.unlock();
      // The coordinator kicks replication once a new batch is durable.
      if (core_.lastLogIndex() >= position.index)
        requestReplication();
    }
  }
}

std::optional<LogPosition> RaftNode::enqueueAppend(
    const storage::KvCommand &command, Term term,
    std::chrono::steady_clock::time_point deadline) {
  const auto bytes = command.stringBytes();
  std::unique_lock<std::mutex> lock(appendMutex_);
  // Allow a large command on its own, as with replication batches.
  if (!running_.load() || std::chrono::steady_clock::now() >= deadline ||
      appendQueue_.size() >= kMaxGroupCommitEntries ||
      (!appendQueue_.empty() &&
       (queuedAppendBytes_ >= kMaxQueuedAppendBytes ||
        bytes > kMaxQueuedAppendBytes - queuedAppendBytes_)))
    return std::nullopt;

  auto request = std::make_shared<PendingAppend>(
      PendingAppend{command, term, deadline, std::nullopt});
  appendQueue_.push_back(request);
  queuedAppendBytes_ += bytes;
  appendQueued_.notify_one();
  appendCompleted_.wait_until(lock, deadline, [&] {
    return request->ready || !running_.load();
  });
  if (!request->ready && std::erase(appendQueue_, request) != 0)
    queuedAppendBytes_ -= bytes;
  return request->position;
}

bool RaftNode::takeWriteGroup(WriteGroup &batch) {
  batch.clear();
  std::unique_lock<std::mutex> lock(appendMutex_);
  appendQueued_.wait(
      lock, [this] { return !running_.load() || !appendQueue_.empty(); });
  if (!running_.load())
    return false;
  if (appendQueue_.size() == 1 && queuedAppendBytes_ < kMaxQueuedAppendBytes) {
    const auto until =
        std::min(appendQueue_.front()->deadline,
                 std::chrono::steady_clock::now() + kGroupCommitWindow);
    appendQueued_.wait_until(lock, until, [this] {
      return !running_.load() || appendQueue_.size() > 1;
    });
  }
  if (!running_.load())
    return false;
  batch.swap(appendQueue_);
  queuedAppendBytes_ = 0;
  return true;
}

void RaftNode::runWriteGroups() {
  WriteGroup batch;
  try {
    std::vector<storage::KvCommand> commands;
    commands.reserve(kMaxGroupCommitEntries);
    while (true) {
      commands.clear();
      if (!takeWriteGroup(batch))
        return;

      const Term term = core_.currentTerm();
      const auto first = core_.appendPreparedBatch(
          term,
          [&]() -> std::span<storage::KvCommand> {
            // Recheck expiry after earlier persistent work has finished.
            std::lock_guard<std::mutex> appendLock(appendMutex_);
            const auto now = std::chrono::steady_clock::now();
            const auto rejected = std::erase_if(batch, [&](const auto &request) {
              if (running_.load() && request->term == term &&
                  request->deadline > now)
                return false;
              request->ready = true;
              return true;
            });
            if (rejected)
              appendCompleted_.notify_all();
            for (auto &request : batch)
              commands.push_back(std::move(request->command));
            return commands;
          },
          [&](LogPosition position) { publishAppends(batch, position); });
      if (first)
        requestReplication();
      else if (!batch.empty())
        publishAppends(batch, std::nullopt);
    }
  } catch (const std::exception &error) {
    publishAppends(batch, std::nullopt);
    recordWorkerFailure(error.what());
  } catch (...) {
    publishAppends(batch, std::nullopt);
    recordWorkerFailure("unknown error");
  }
}

void RaftNode::publishAppends(const WriteGroup &batch,
                              std::optional<LogPosition> first) {
  {
    std::scoped_lock lock(appendMutex_, resultMutex_);
    if (first && running_.load()) {
      const auto now = std::chrono::steady_clock::now();
      try {
        for (std::size_t offset = 0; offset < batch.size(); ++offset) {
          auto &request = batch[offset];
          if (request->deadline <= now)
            continue;
          const LogPosition position{first->index + offset, first->term};
          if (!pendingResults_.try_emplace({position.index, position.term})
                   .second)
            throw std::logic_error("duplicate Raft submission position");
          request->position = position;
        }
      } catch (...) {
        for (auto &request : batch) {
          if (request->position) {
            pendingResults_.erase(
                {request->position->index, request->position->term});
            request->position.reset();
          }
        }
        throw;
      }
    }
    for (auto &request : batch)
      request->ready = true;
  }
  appendCompleted_.notify_all();
}

std::optional<LogIndex>
RaftNode::confirmedReadIndexLocked(Term term, std::uint64_t generation) const {
  std::size_t confirmations = 1;
  for (const auto &peer : peerWorkers_) {
    if (peer.confirmedTerm == term && peer.confirmedGeneration >= generation)
      ++confirmations;
  }
  if (!core_.hasMajority(confirmations))
    return std::nullopt;
  return core_.committedReadIndex(term);
}

ReadResult RaftNode::read(const std::string &key,
                          std::chrono::milliseconds timeout) {
  const auto activeTerm = running_.load() ? core_.leaderTerm() : std::nullopt;
  if (!activeTerm)
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

  const Term term = *activeTerm;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  const bool asyncStorage = core_.usesAsyncStorage();
  // A peer must start its confirming RPC after this read requests a round.
  const auto generation = requestReplication();
  std::unique_lock<std::mutex> lock(replicationMutex_);
  std::optional<LogIndex> readIndex;
  while (true) {
    if (core_.leaderTerm() != term)
      return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};

    if (!readIndex)
      readIndex = confirmedReadIndexLocked(term, generation);
    if (readIndex && (!asyncStorage || appliedIndex_.load() >= *readIndex)) {
      lock.unlock();
      return readConfirmed(key, term);
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline || !running_.load())
      return {ClientStatus::Timeout, core_.leaderId(), std::nullopt};
    const auto retryAt = std::min(deadline, now + options_.tickInterval);
    if (replicationChanged_.wait_until(lock, retryAt) ==
            std::cv_status::timeout &&
        retryAt < deadline && !readIndex) {
      ++replicationGeneration_;
      replicationChanged_.notify_all();
    }
  }
}

ReadResult RaftNode::readConfirmed(const std::string &key, Term term) {
  const bool asyncStorage = core_.usesAsyncStorage();
  if (!asyncStorage)
    applyCommitted();
  auto value = stateMachine_->get(key);
  // A background apply or save may have failed after the read was confirmed.
  if (asyncStorage && (!running_.load() || !core_.committedReadIndex(term)))
    return {ClientStatus::NotLeader, core_.leaderId(), std::nullopt};
  return {ClientStatus::Committed, id_, std::move(value)};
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
    std::lock_guard<std::mutex> electionLock(electionMutex_);
    // A heartbeat may have refreshed the deadline after the timer fired.
    auto request = core_.tryStartElection([this] {
      return running_.load() && nowMillis() >= electionDeadlineMillis_.load();
    });
    if (!request)
      return;
    std::lock_guard<std::mutex> lock(replicationMutex_);
    if (!running_.load())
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

      if (!running_.load())
        return;
      if (response->term > core_.currentTerm()) {
        resetElectionDeadline();
        // Observe the newer term without waiting for a local election.
        core_.recordVote(peer, *response, request.term);
        continue;
      }

      std::lock_guard<std::mutex> electionLock(electionMutex_);
      if (!running_.load())
        return;
      if (!core_.recordVote(peer, *response, request.term))
        continue;
      std::lock_guard<std::mutex> lock(replicationMutex_);
      if (!running_.load())
        return;
      if (!pendingElection_ || pendingElection_->term != request.term)
        continue;
      pendingElection_.reset();
      ++replicationGeneration_;
      replicationChanged_.notify_all();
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

bool RaftNode::installSnapshotIfNeeded(IRaftTransport &transport, NodeId peer,
                                       Term term) {
  const auto request = core_.makeInstallSnapshot(peer);
  if (!request)
    return true;
  if (request->term != term)
    return false;
  const auto response = transport.installSnapshot(peer, *request);
  if (!response)
    return false;
  core_.recordInstallSnapshotResponse(peer, *request, *response);
  return response->success;
}

bool RaftNode::recordReadConfirmation(PeerWorker &peer, Term term,
                                      std::uint64_t generation) {
  std::lock_guard<std::mutex> lock(replicationMutex_);
  if (peer.confirmedTerm == term && peer.confirmedGeneration >= generation)
    return false;
  peer.confirmedTerm = term;
  peer.confirmedGeneration = generation;
  return true;
}

// Each peer keeps one replication RPC in flight, including snapshot transfers.
void RaftNode::replicatePeer(PeerWorker &peer) {
  auto activeTransport = transport();
  const Term term = core_.currentTerm();
  for (int attempt = 0;
       attempt < kMaxReplicationAttemptsPerPeer && running_.load(); ++attempt) {
    if (!installSnapshotIfNeeded(*activeTransport, peer.id, term))
      return;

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
    if (response->term != term || !response->acknowledges(*request))
      continue;

    const bool confirmationAdvanced =
        recordReadConfirmation(peer, term, generation);
    const bool applyNow = commitAdvanced && !asyncStorage;
    if (confirmationAdvanced || applyNow)
      replicationChanged_.notify_all();
    if (applyNow)
      applyCommitted();
    if (response->matchIndex >= core_.lastLogIndex())
      return;
  }
}

void RaftNode::applyCommitted() {
  std::lock_guard<std::mutex> lock(applyMutex_);
  try {
    const auto entries = core_.takeCommitted();
    for (const auto &entry : entries) {
      auto result = stateMachine_->apply(entry.command);
      std::lock_guard<std::mutex> resultLock(resultMutex_);
      auto pending = pendingResults_.find({entry.index, entry.term});
      if (pending != pendingResults_.end()) {
        pending->second.emplace(std::move(result));
        appliedChanged_.notify_all();
      }
      appliedIndex_ = entry.index;
    }
    if (!entries.empty())
      appliedChanged_.notify_all();

    if (options_.snapshotThreshold > 0 &&
        appliedIndex_ - lastSnapshotAttemptIndex_ >=
            options_.snapshotThreshold) {
      auto snapshot = storage::encodeSnapshot(stateMachine_->snapshot());
      // Keep the durable log available when the current state cannot fit.
      // Wait for another interval before attempting compaction again.
      if (snapshot.size() <= kMaxSnapshotBytes)
        core_.compact(appliedIndex_, std::move(snapshot));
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
