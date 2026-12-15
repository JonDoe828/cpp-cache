#include "raft/RaftCore.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <utility>

namespace cppcache::raft {
namespace {

// Wire size of an entry: term (8), operation (1), three length-prefixed
// strings (4 each), and request id (8).
std::size_t encodedSizeEstimate(const LogEntry &entry) {
  return 29 + entry.command.stringBytes();
}

} // namespace

RaftCore::RaftCore(NodeId id, std::vector<NodeId> peers,
                   std::shared_ptr<IRaftStorage> storage)
    : id_(id), storage_(std::move(storage)) {
  if (!storage_)
    throw std::invalid_argument("raft storage must not be null");

  std::unordered_set<NodeId> uniquePeers;
  for (const NodeId peer : peers) {
    if (peer != id_ && uniquePeers.insert(peer).second)
      peers_.push_back(peer);
  }
  quorumMatches_.reserve(peers_.size());

  PersistedRaftState state = storage_->load();
  if (!hasValidRaftProgress(state))
    throw std::invalid_argument("invalid persisted Raft progress");
  Term previousTerm = state.snapshotTerm;
  for (const auto &entry : state.log) {
    if (entry.term < previousTerm)
      throw std::invalid_argument("persisted Raft log terms decrease");
    previousTerm = entry.term;
  }
  if (previousTerm > state.currentTerm)
    throw std::invalid_argument("persisted Raft log exceeds current term");

  currentTerm_ = state.currentTerm;
  votedFor_ = state.votedFor;
  log_ = std::move(state.log);
  snapshotIndex_ = state.snapshotIndex;
  snapshotTerm_ = state.snapshotTerm;
  snapshot_ = std::move(state.snapshot);
  commitIndex_ = state.commitIndex;
  deliveredIndex_ = snapshotIndex_;
  durableTerm_ = currentTerm_;
  durableLastIndex_ = lastLogIndexLocked();
  durableCommitIndex_ = commitIndex_;
  durableSnapshotIndex_ = snapshotIndex_;
  if (storage_->requiresBackgroundWriter())
    storageWorker_ = std::thread(&RaftCore::runStorage, this);
}

RaftCore::~RaftCore() {
  if (!usesAsyncStorage())
    return;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    storageStopping_ = true;
  }
  persistenceChanged_.notify_all();
  storageWorker_.join();
}

// Elections and term changes.
RequestVoteRequest RaftCore::startElection() {
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  return startElectionLocked(lock);
}

std::optional<RequestVoteRequest> RaftCore::tryStartElection(
    const std::function<bool()> &deadlineElapsed) {
  StateLock operation(mutationMutex_, std::try_to_lock);
  if (!operation.owns_lock())
    return std::nullopt;
  StateLock lock(mutex_);
  requireUsableLocked();
  if (persistencePending_ || currentTerm_ < observedTerm_ ||
      role_ == Role::Leader || !deadlineElapsed())
    return std::nullopt;
  return startElectionLocked(lock);
}

RequestVoteRequest RaftCore::startElectionLocked(StateLock &lock) {
  const Term latestTerm = std::max(currentTerm_, observedTerm_);
  if (latestTerm == std::numeric_limits<Term>::max())
    throw std::overflow_error("Raft term exhausted");
  // Any election win needs one slot for the new leader's no-op.
  if (lastLogIndexLocked() == std::numeric_limits<LogIndex>::max() - 1)
    throw std::overflow_error("Raft log index exhausted");
  currentTerm_ = latestTerm + 1;
  role_ = Role::Candidate;
  leaderId_.reset();
  votedFor_ = id_;
  votes_.clear();
  votes_.insert(id_);
  persistLocked(lock);

  if (hasMajority(votes_.size()))
    becomeLeaderLocked(lock);

  return {currentTerm_, id_, lastLogIndexLocked(), lastLogTermLocked()};
}

RequestVoteResponse
RaftCore::handleRequestVote(const RequestVoteRequest &request) {
  observeTerm(request.term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (request.term < currentTerm_)
    return {currentTerm_, false};

  bool persistentStateChanged = request.term > currentTerm_;
  if (persistentStateChanged)
    stepDownLocked(request.term, std::nullopt);

  const bool candidateIsCurrent =
      request.lastLogTerm > lastLogTermLocked() ||
      (request.lastLogTerm == lastLogTermLocked() &&
       request.lastLogIndex >= lastLogIndexLocked());
  const bool canVote = !votedFor_ || votedFor_ == request.candidateId;
  const bool grant = canVote && candidateIsCurrent;
  if (grant) {
    persistentStateChanged =
        persistentStateChanged || votedFor_ != request.candidateId;
    votedFor_ = request.candidateId;
    role_ = Role::Follower;
    leaderId_.reset();
  }
  if (persistentStateChanged)
    persistLocked(lock);
  return {currentTerm_, grant};
}

bool RaftCore::recordVote(NodeId peer, const RequestVoteResponse &response,
                          std::optional<Term> requestTerm) {
  if (!isPeer(peer))
    return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    requireUsableLocked();
    // A delayed vote for an established leader changes no state. In
    // particular, it must not hold up replication behind a busy writer.
    if (response.term <= currentTerm_ && role_ != Role::Candidate)
      return role_ == Role::Leader && currentTerm_ >= observedTerm_;
  }
  observeTerm(response.term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (response.term > currentTerm_) {
    stepDownLocked(response.term, std::nullopt);
    persistLocked(lock);
    return false;
  }
  if (role_ != Role::Candidate || currentTerm_ < observedTerm_ ||
      response.term != currentTerm_ ||
      (requestTerm && *requestTerm != currentTerm_) || !response.voteGranted)
    return role_ == Role::Leader && currentTerm_ >= observedTerm_;

  votes_.insert(peer);
  if (hasMajority(votes_.size()))
    becomeLeaderLocked(lock);
  return role_ == Role::Leader && currentTerm_ >= observedTerm_;
}

void RaftCore::becomeFollower(Term term, std::optional<NodeId> leader) {
  observeTerm(term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (term < currentTerm_)
    return;
  stepDownLocked(term, leader);
  persistLocked(lock);
}

void RaftCore::observeTerm(Term term) {
  if (!usesAsyncStorage())
    return;
  std::lock_guard<std::mutex> lock(mutex_);
  observedTerm_ = std::max(observedTerm_, term);
}

void RaftCore::stepDownLocked(Term term, std::optional<NodeId> leader) {
  if (term > currentTerm_) {
    currentTerm_ = term;
    votedFor_.reset();
  }
  role_ = Role::Follower;
  leaderId_ = leader;
  votes_.clear();
}

void RaftCore::becomeLeaderLocked(StateLock &lock) {
  log_.push_back({currentTerm_, {storage::KvOperation::NoOp, "", "", "", 0}});
  const LogIndex next = lastLogIndexLocked() + 1;
  peerProgress_.clear();
  for (const NodeId peer : peers_)
    peerProgress_.emplace(peer, PeerProgress{next, 0});
  advanceCommitIndexLocked();
  persistLocked(lock);

  // A higher term may arrive while the new leader's no-op is being saved.
  if (currentTerm_ < observedTerm_)
    return;
  role_ = Role::Leader;
  leaderId_ = id_;
}

// Log append and replication.
void RaftCore::validateCommand(const storage::KvCommand &command) const {
  if (!storage::isValidKvOperation(command.operation))
    throw std::invalid_argument("invalid KV operation");
  if (!storage_->supportsCommandSize(command))
    throw std::invalid_argument("raft command exceeds storage size limit");
}

std::optional<LogPosition> RaftCore::append(const storage::KvCommand &command) {
  auto entry = command;
  return appendBatch(std::span(&entry, 1));
}

std::optional<LogPosition>
RaftCore::appendBatch(std::span<storage::KvCommand> commands,
                      std::optional<Term> expectedTerm,
                      const std::function<void(LogPosition)> &onAppended) {
  for (const auto &command : commands)
    validateCommand(command);
  return appendPreparedBatch(expectedTerm, [commands] { return commands; },
                             onAppended);
}

std::optional<LogPosition> RaftCore::appendPreparedBatch(
    std::optional<Term> expectedTerm,
    const std::function<std::span<storage::KvCommand>()> &prepare,
    const std::function<void(LogPosition)> &onAppended) {
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (role_ != Role::Leader || currentTerm_ < observedTerm_ ||
      (expectedTerm && currentTerm_ != *expectedTerm))
    return std::nullopt;
  const auto commands = prepare();
  if (commands.empty())
    return std::nullopt;
  const auto lastIndex = lastLogIndexLocked();
  if (commands.size() >= std::numeric_limits<LogIndex>::max() - lastIndex)
    throw std::overflow_error("Raft log index exhausted");
  const LogPosition first{lastIndex + 1, currentTerm_};
  const auto oldSize = log_.size();
  try {
    for (auto &command : commands)
      log_.push_back({currentTerm_, std::move(command)});
    if (onAppended)
      onAppended(first);
  } catch (...) {
    log_.resize(oldSize);
    throw;
  }
  advanceCommitIndexLocked();
  persistLocked(lock);
  return first;
}

std::optional<AppendEntriesRequest>
RaftCore::makeAppendEntries(NodeId peer) const {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader || currentTerm_ != durableTerm_ ||
      currentTerm_ < observedTerm_)
    return std::nullopt;

  const auto progress = peerProgress_.find(peer);
  if (progress == peerProgress_.end())
    throw std::invalid_argument("unknown raft peer");
  const LogIndex next = std::clamp(progress->second.nextIndex,
                                   snapshotIndex_ + 1, durableLastIndex_ + 1);
  const LogIndex previous = next - 1;

  const auto durableSize =
      static_cast<std::size_t>(durableLastIndex_ - snapshotIndex_);
  const auto first = offsetOf(next);
  const auto limit = std::min(durableSize, first + kMaxAppendEntriesPerRequest);
  std::size_t batchBytes = 0;
  auto end = first;
  for (; end < limit; ++end) {
    const auto entryBytes = encodedSizeEstimate(log_[end]);
    if (end != first && batchBytes + entryBytes > kMaxAppendBytesPerRequest)
      break;
    batchBytes += entryBytes;
  }
  std::vector<LogEntry> entries(log_.begin() + first, log_.begin() + end);
  return AppendEntriesRequest{currentTerm_,       id_,
                              previous,           termAt(previous),
                              std::move(entries), durableCommitIndex_};
}

LogIndex RaftCore::conflictHintLocked(LogIndex index, Term conflictTerm) const {
  if (index - snapshotIndex_ <= 1 || termAt(index - 1) != conflictTerm)
    return index;

  // Terms are nondecreasing. Search only the retained prefix, excluding the
  // snapshot even when its term matches the first retained entry.
  LogIndex first = snapshotIndex_ + 1;
  LogIndex last = index - 1;
  while (first < last) {
    const LogIndex middle = first + (last - first) / 2;
    if (termAt(middle) == conflictTerm)
      last = middle;
    else
      first = middle + 1;
  }
  return first;
}

AppendEntriesResponse
RaftCore::handleAppendEntries(const AppendEntriesRequest &request) {
  // A successful response also returns the index following this batch.
  if (request.entries.size() >=
      std::numeric_limits<LogIndex>::max() - request.previousLogIndex)
    throw std::invalid_argument("AppendEntries index out of range");

  observeTerm(request.term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (request.term < currentTerm_)
    return {currentTerm_, false, 0, lastLogIndexLocked() + 1};

  bool persistentStateChanged = request.term > currentTerm_;
  if (persistentStateChanged || role_ != Role::Follower)
    stepDownLocked(request.term, request.leaderId);
  else
    leaderId_ = request.leaderId;

  const auto rejectWithHint = [&](LogIndex hint) {
    if (persistentStateChanged)
      persistLocked(lock);
    return AppendEntriesResponse{currentTerm_, false, 0, hint};
  };
  if (request.previousLogIndex < snapshotIndex_)
    return rejectWithHint(snapshotIndex_ + 1);
  if (request.previousLogIndex > lastLogIndexLocked())
    return rejectWithHint(lastLogIndexLocked() + 1);
  const Term localTerm = termAt(request.previousLogIndex);
  if (localTerm != request.previousLogTerm)
    return rejectWithHint(
        conflictHintLocked(request.previousLogIndex, localTerm));

  const auto localStart =
      log_.begin() + (request.previousLogIndex - snapshotIndex_);
  const auto [local, incoming] = std::mismatch(
      localStart, log_.end(), request.entries.begin(), request.entries.end(),
      [](const LogEntry &left, const LogEntry &right) {
        return left.term == right.term;
      });
  if (incoming != request.entries.end()) {
    const auto conflictIndex = snapshotIndex_ + 1 +
                               static_cast<LogIndex>(local - log_.begin());
    if (conflictIndex <= commitIndex_)
      return rejectWithHint(conflictIndex);
    // A peer may use a different storage backend. Honor its term, but check
    // the whole replacement suffix before discarding any local entries.
    Term previousTerm = termAt(conflictIndex - 1);
    for (auto entry = incoming; entry != request.entries.end(); ++entry) {
      if (entry->term < previousTerm || entry->term > request.term ||
          !storage::isValidKvOperation(entry->command.operation) ||
          !storage_->supportsCommandSize(entry->command))
        return rejectWithHint(conflictIndex);
      previousTerm = entry->term;
    }
    log_.erase(local, log_.end());
    log_.insert(log_.end(), incoming, request.entries.end());
    persistentStateChanged = true;
  }

  // Entries past this index were not checked against the leader's log and may
  // still conflict, so they must not be committed yet.
  const LogIndex lastVerifiedIndex =
      request.previousLogIndex + request.entries.size();
  const LogIndex newCommitIndex =
      std::min(request.leaderCommit, lastVerifiedIndex);
  if (newCommitIndex > commitIndex_) {
    commitIndex_ = newCommitIndex;
    persistentStateChanged = true;
  }
  if (persistentStateChanged)
    persistLocked(lock);
  return {currentTerm_, true, lastVerifiedIndex, lastVerifiedIndex + 1};
}

bool RaftCore::canRefreshElectionDeadline(
    const AppendEntriesRequest &request) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return !halted_ && request.term >= observedTerm_ &&
         (request.term > currentTerm_ ||
          (request.term == currentTerm_ && leaderId_ == request.leaderId));
}

bool RaftCore::recordAppendEntriesResponse(
    NodeId peer, const AppendEntriesRequest &request,
    const AppendEntriesResponse &response, bool deferPersistence) {
  if (!isPeer(peer))
    return false;
  deferPersistence = deferPersistence && usesAsyncStorage();
  StateLock operation(mutationMutex_, std::defer_lock);
  if (!deferPersistence) {
    observeTerm(response.term);
    operation.lock();
  }
  StateLock lock(mutex_);
  if (deferPersistence && response.term > currentTerm_) {
    // Fence the old leader while the durable term change waits its turn.
    observedTerm_ = std::max(observedTerm_, response.term);
    lock.unlock();
    operation.lock();
    lock.lock();
  }
  if (operation.owns_lock())
    waitForPersistence(lock);
  else
    requireUsableLocked();
  if (response.term > currentTerm_) {
    stepDownLocked(response.term, std::nullopt);
    persistLocked(lock);
    return false;
  }
  // A delayed request can be rejected with the follower's newer term.
  if (role_ != Role::Leader || currentTerm_ < observedTerm_ ||
      request.term != currentTerm_ ||
      response.term != currentTerm_)
    return false;

  auto &progress = peerProgress_.at(peer);
  if (response.success) {
    if (!response.acknowledges(request) ||
        response.matchIndex > durableLastIndex_)
      return false;
    const LogIndex previousCommit = commitIndex_;
    progress.matchIndex = std::max(progress.matchIndex, response.matchIndex);
    progress.nextIndex = progress.matchIndex + 1;
    // Keep replication progress. The writer checks the quorum when this
    // image becomes durable, before it admits another persistent mutation.
    if (persistencePending_)
      return false;
    advanceCommitIndexLocked();
    if (commitIndex_ != previousCommit) {
      if (deferPersistence)
        schedulePersistenceLocked();
      else
        persistLocked(lock);
      return true;
    }
  } else {
    progress.nextIndex =
        std::clamp(response.nextIndexHint, progress.matchIndex + 1,
                   durableLastIndex_ + 1);
  }
  return false;
}

// Commit, application, and read progress.
void RaftCore::advanceCommitIndexLocked() {
  LogIndex candidate = lastLogIndexLocked();
  if (candidate <= commitIndex_)
    return;

  if (!peers_.empty()) {
    quorumMatches_.clear();
    for (const NodeId peer : peers_) {
      const auto progress = peerProgress_.find(peer);
      quorumMatches_.push_back(
          progress == peerProgress_.end() ? 0 : progress->second.matchIndex);
    }
    // Counting the leader, a quorum needs ceil(peers / 2) followers.
    const auto majorityMatch =
        quorumMatches_.begin() + quorumMatches_.size() / 2;
    std::nth_element(quorumMatches_.begin(), majorityMatch,
                     quorumMatches_.end());
    candidate = std::min(candidate, *majorityMatch);
  }

  // If the majority match is from an older term, so is every earlier entry.
  if (candidate > commitIndex_ && termAt(candidate) == currentTerm_)
    commitIndex_ = candidate;
}

bool RaftCore::waitForCommitted(std::chrono::milliseconds timeout) {
  StateLock lock(mutex_);
  persistenceChanged_.wait_for(lock, timeout, [this] {
    return halted_ || durableCommitIndex_ > deliveredIndex_;
  });
  requireUsableLocked();
  return durableCommitIndex_ > deliveredIndex_;
}

std::vector<CommittedEntry> RaftCore::takeCommitted() {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (durableCommitIndex_ <= deliveredIndex_)
    return {};

  std::vector<CommittedEntry> committed;
  committed.reserve(durableCommitIndex_ - deliveredIndex_);
  LogIndex index = deliveredIndex_;
  while (index < durableCommitIndex_) {
    ++index;
    const auto &entry = log_[offsetOf(index)];
    committed.push_back({index, entry.term, entry.command});
  }
  deliveredIndex_ = index;
  return committed;
}

std::optional<LogIndex> RaftCore::committedReadIndex(Term term) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (halted_ || role_ != Role::Leader || term < observedTerm_ ||
      term != currentTerm_ || term != durableTerm_ ||
      termAt(durableCommitIndex_) != term)
    return std::nullopt;
  return durableCommitIndex_;
}

// Snapshot installation and compaction.
std::optional<InstallSnapshotRequest>
RaftCore::makeInstallSnapshot(NodeId peer) const {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader || currentTerm_ != durableTerm_ ||
      currentTerm_ < observedTerm_ ||
      snapshotIndex_ > durableSnapshotIndex_)
    return std::nullopt;
  const auto progress = peerProgress_.find(peer);
  if (progress == peerProgress_.end())
    throw std::invalid_argument("unknown raft peer");
  if (progress->second.nextIndex > snapshotIndex_)
    return std::nullopt;
  return InstallSnapshotRequest{currentTerm_, id_, snapshotIndex_,
                                snapshotTerm_, snapshot_};
}

InstallSnapshotResponse
RaftCore::handleInstallSnapshot(const InstallSnapshotRequest &request) {
  if (request.lastIncludedIndex == std::numeric_limits<LogIndex>::max())
    return {currentTerm(), false};
  observeTerm(request.term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (request.term < currentTerm_)
    return {currentTerm_, false};

  bool persistentStateChanged = request.term > currentTerm_;
  stepDownLocked(request.term, request.leaderId);
  // A newer snapshot may replace the uncommitted suffix with an older term.
  const bool conflictsWithCommit =
      request.lastIncludedIndex >= snapshotIndex_ &&
      request.lastIncludedIndex <= commitIndex_ &&
      termAt(request.lastIncludedIndex) != request.lastIncludedTerm;
  if (request.lastIncludedTerm > request.term || conflictsWithCommit ||
      (request.lastIncludedIndex > commitIndex_ &&
       request.lastIncludedTerm < termAt(commitIndex_))) {
    if (persistentStateChanged)
      persistLocked(lock);
    return {currentTerm_, false};
  }
  if (request.lastIncludedIndex > snapshotIndex_) {
    if (request.lastIncludedIndex <= lastLogIndexLocked() &&
        termAt(request.lastIncludedIndex) == request.lastIncludedTerm) {
      const std::size_t retainedOffset =
          offsetOf(request.lastIncludedIndex) + 1;
      log_.erase(log_.begin(),
                 log_.begin() + static_cast<std::ptrdiff_t>(retainedOffset));
    } else {
      log_.clear();
    }
    snapshotIndex_ = request.lastIncludedIndex;
    snapshotTerm_ = request.lastIncludedTerm;
    snapshot_ = request.snapshot;
    commitIndex_ = std::max(commitIndex_, snapshotIndex_);
    deliveredIndex_ = std::max(deliveredIndex_, snapshotIndex_);
    persistentStateChanged = true;
  }
  if (persistentStateChanged)
    persistLocked(lock);
  return {currentTerm_, true};
}

void RaftCore::recordInstallSnapshotResponse(
    NodeId peer, const InstallSnapshotRequest &request,
    const InstallSnapshotResponse &response) {
  if (!isPeer(peer))
    return;
  StateLock operation(mutationMutex_, std::defer_lock);
  StateLock lock(mutex_);
  if (response.term > currentTerm_) {
    observedTerm_ = std::max(observedTerm_, response.term);
    lock.unlock();
    operation.lock();
    lock.lock();
    waitForPersistence(lock);
    if (response.term > currentTerm_) {
      stepDownLocked(response.term, std::nullopt);
      persistLocked(lock);
    }
    return;
  }
  requireUsableLocked();
  if (role_ == Role::Leader && currentTerm_ >= observedTerm_ &&
      request.term == currentTerm_ &&
      response.term == currentTerm_ && response.success &&
      request.lastIncludedIndex <= durableSnapshotIndex_) {
    auto &progress = peerProgress_.at(peer);
    progress.matchIndex =
        std::max(progress.matchIndex, request.lastIncludedIndex);
    progress.nextIndex = progress.matchIndex + 1;
  }
}

void RaftCore::compact(LogIndex lastIncludedIndex, std::string snapshot) {
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (lastIncludedIndex <= snapshotIndex_)
    return;
  if (lastIncludedIndex > deliveredIndex_ ||
      lastIncludedIndex > lastLogIndexLocked())
    throw std::invalid_argument("snapshot index exceeds delivered log");

  const Term includedTerm = termAt(lastIncludedIndex);
  const std::size_t eraseCount = offsetOf(lastIncludedIndex) + 1;
  log_.erase(log_.begin(),
             log_.begin() + static_cast<std::ptrdiff_t>(eraseCount));
  snapshotIndex_ = lastIncludedIndex;
  snapshotTerm_ = includedTerm;
  snapshot_ = std::move(snapshot);
  persistLocked(lock);
}

// Persistence and durability.
void RaftCore::drainStorage() {
  StateLock lock(mutex_);
  persistenceChanged_.wait(lock, [this] { return !persistencePending_; });
}

void RaftCore::runStorage() {
  StateLock lock(mutex_);
  for (;;) {
    persistenceChanged_.wait(lock, [this] {
      return persistencePending_ || storageStopping_;
    });
    if (!persistencePending_)
      return;
    try {
      const auto state = captureStateLocked();
      lock.unlock();
      storage_->save(state);
      lock.lock();
      markDurableLocked(state);
    } catch (...) {
      if (!lock.owns_lock())
        lock.lock();
      // Refuse further protocol work after a failed save.
      storageFailure_ = std::current_exception();
      halted_ = true;
    }
    persistencePending_ = false;
    if (!halted_ && !storageStopping_ && role_ == Role::Leader &&
        currentTerm_ >= observedTerm_ && commitIndex_ < durableLastIndex_) {
      advanceCommitIndexLocked();
      persistencePending_ = commitIndex_ > durableCommitIndex_;
    }
    persistenceChanged_.notify_all();
  }
}

PersistedRaftState RaftCore::captureStateLocked() const {
  return {currentTerm_, votedFor_, snapshotIndex_, snapshotTerm_, snapshot_,
          commitIndex_, log_};
}

void RaftCore::markDurableLocked(const PersistedRaftState &state) {
  durableTerm_ = state.currentTerm;
  durableLastIndex_ = state.snapshotIndex + state.log.size();
  durableCommitIndex_ = state.commitIndex;
  durableSnapshotIndex_ = state.snapshotIndex;
}

void RaftCore::schedulePersistenceLocked() {
  persistencePending_ = true;
  persistenceChanged_.notify_all();
}

void RaftCore::waitForPersistence(StateLock &lock) {
  persistenceChanged_.wait(lock, [this] {
    return !persistencePending_ || halted_;
  });
  requireUsableLocked();
}

void RaftCore::persistLocked(StateLock &lock) {
  if (usesAsyncStorage()) {
    schedulePersistenceLocked();
    waitForPersistence(lock);
    return;
  }
  try {
    const auto state = captureStateLocked();
    storage_->save(state);
    markDurableLocked(state);
  } catch (...) {
    halted_ = true;
    throw;
  }
}

void RaftCore::requireUsableLocked() const {
  if (storageFailure_)
    std::rethrow_exception(storageFailure_);
  if (halted_)
    throw std::runtime_error(
        "raft node halted after a failure; restart the node");
}

void RaftCore::halt() {
  std::lock_guard<std::mutex> lock(mutex_);
  halted_ = true;
  persistenceChanged_.notify_all();
}

// State queries and log indexing.
Role RaftCore::role() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return currentTerm_ < observedTerm_ ? Role::Follower : role_;
}

Term RaftCore::currentTerm() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return currentTerm_;
}

std::optional<Term> RaftCore::leaderTerm() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (role_ != Role::Leader || currentTerm_ < observedTerm_)
    return std::nullopt;
  return currentTerm_;
}

std::optional<NodeId> RaftCore::leaderId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return leaderId_;
}

bool RaftCore::isPeer(NodeId peer) const noexcept {
  return std::find(peers_.begin(), peers_.end(), peer) != peers_.end();
}

bool RaftCore::hasMajority(std::size_t memberCount) const noexcept {
  const std::size_t clusterSize = peers_.size() + 1;
  return memberCount >= clusterSize / 2 + 1;
}

LogIndex RaftCore::commitIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return durableCommitIndex_;
}

LogIndex RaftCore::lastLogIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return durableLastIndex_;
}

LogIndex RaftCore::snapshotIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return durableSnapshotIndex_;
}

std::string RaftCore::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return snapshot_;
}

Term RaftCore::termAt(LogIndex index) const {
  if (index == snapshotIndex_)
    return snapshotTerm_;
  if (index < snapshotIndex_ || index > lastLogIndexLocked())
    throw std::out_of_range("raft log index is unavailable");
  return log_[offsetOf(index)].term;
}

std::size_t RaftCore::offsetOf(LogIndex index) const {
  return static_cast<std::size_t>(index - snapshotIndex_ - 1);
}

LogIndex RaftCore::lastLogIndexLocked() const {
  return snapshotIndex_ + log_.size();
}

Term RaftCore::lastLogTermLocked() const {
  return log_.empty() ? snapshotTerm_ : log_.back().term;
}

} // namespace cppcache::raft
