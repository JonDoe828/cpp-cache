#include "raft/RaftCore.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace cppcache::raft {
namespace {

// Wire size of an entry: term (8), operation (1), three length-prefixed
// strings (4 each), and request id (8).
std::size_t encodedSizeEstimate(const LogEntry &entry) {
  const auto &command = entry.command;
  return 29 + command.key.size() + command.value.size() +
         command.clientId.size();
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

  PersistedRaftState state = storage_->load();
  currentTerm_ = state.currentTerm;
  votedFor_ = state.votedFor;
  log_ = std::move(state.log);
  snapshotIndex_ = state.snapshotIndex;
  snapshotTerm_ = state.snapshotTerm;
  snapshot_ = std::move(state.snapshot);
  commitIndex_ =
      std::max(snapshotIndex_,
               std::min(state.commitIndex, snapshotIndex_ + log_.size()));
  lastApplied_ = snapshotIndex_;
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
  currentTerm_ = std::max(currentTerm_, observedTerm_) + 1;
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
  const bool canVote = !votedFor_ || *votedFor_ == request.candidateId;
  const bool grant = canVote && candidateIsCurrent;
  if (grant) {
    persistentStateChanged = persistentStateChanged || !votedFor_ ||
                             *votedFor_ != request.candidateId;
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

std::optional<AppendEntriesRequest>
RaftCore::makeAppendEntries(NodeId peer) const {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader || currentTerm_ != durableTerm_ ||
      currentTerm_ < observedTerm_)
    return std::nullopt;

  auto nextIt = nextIndex_.find(peer);
  if (nextIt == nextIndex_.end())
    throw std::invalid_argument("unknown raft peer");
  const LogIndex next =
      std::clamp(nextIt->second, snapshotIndex_ + 1, durableLastIndex_ + 1);
  const LogIndex previous = next - 1;

  std::vector<LogEntry> entries;
  std::size_t batchBytes = 0;
  const auto durableSize =
      static_cast<std::size_t>(durableLastIndex_ - snapshotIndex_);
  for (std::size_t offset = offsetOf(next);
       offset < durableSize && entries.size() < kMaxAppendEntriesPerRequest;
       ++offset) {
    const LogEntry &entry = log_[offset];
    const std::size_t entryBytes = encodedSizeEstimate(entry);
    if (!entries.empty() && batchBytes + entryBytes > kMaxAppendBytesPerRequest)
      break;
    entries.push_back(entry);
    batchBytes += entryBytes;
  }
  return AppendEntriesRequest{currentTerm_,       id_,
                              previous,           termAt(previous),
                              std::move(entries), durableCommitIndex_};
}

AppendEntriesResponse
RaftCore::handleAppendEntries(const AppendEntriesRequest &request) {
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

  if (request.previousLogIndex < snapshotIndex_) {
    if (persistentStateChanged)
      persistLocked(lock);
    return {currentTerm_, false, 0, snapshotIndex_ + 1};
  }
  if (request.previousLogIndex > lastLogIndexLocked()) {
    if (persistentStateChanged)
      persistLocked(lock);
    return {currentTerm_, false, 0, lastLogIndexLocked() + 1};
  }
  if (termAt(request.previousLogIndex) != request.previousLogTerm) {
    const Term conflictTerm = termAt(request.previousLogIndex);
    LogIndex hint = request.previousLogIndex;
    while (hint - snapshotIndex_ > 1 && termAt(hint - 1) == conflictTerm)
      --hint;
    if (persistentStateChanged)
      persistLocked(lock);
    return {currentTerm_, false, 0, hint};
  }

  LogIndex index = request.previousLogIndex + 1;
  std::size_t incoming = 0;
  while (incoming < request.entries.size() && index <= lastLogIndexLocked()) {
    if (termAt(index) != request.entries[incoming].term) {
      log_.resize(offsetOf(index));
      persistentStateChanged = true;
      break;
    }
    ++index;
    ++incoming;
  }
  if (incoming < request.entries.size()) {
    log_.insert(log_.end(),
                request.entries.begin() + static_cast<std::ptrdiff_t>(incoming),
                request.entries.end());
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

  if (response.success) {
    const LogIndex previousCommit = commitIndex_;
    matchIndex_[peer] = std::max(matchIndex_[peer], response.matchIndex);
    nextIndex_[peer] = matchIndex_[peer] + 1;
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
    nextIndex_[peer] = std::max<LogIndex>(1, response.nextIndexHint);
  }
  return false;
}

std::optional<InstallSnapshotRequest>
RaftCore::makeInstallSnapshot(NodeId peer) const {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader || currentTerm_ != durableTerm_ ||
      currentTerm_ < observedTerm_ ||
      snapshotIndex_ > durableSnapshotIndex_)
    return std::nullopt;
  auto nextIt = nextIndex_.find(peer);
  if (nextIt == nextIndex_.end())
    throw std::invalid_argument("unknown raft peer");
  if (nextIt->second > snapshotIndex_)
    return std::nullopt;
  return InstallSnapshotRequest{currentTerm_, id_, snapshotIndex_,
                                snapshotTerm_, snapshot_};
}

InstallSnapshotResponse
RaftCore::handleInstallSnapshot(const InstallSnapshotRequest &request) {
  observeTerm(request.term);
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (request.term < currentTerm_)
    return {currentTerm_, false};

  bool persistentStateChanged = request.term > currentTerm_;
  stepDownLocked(request.term, request.leaderId);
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
    lastApplied_ = std::max(lastApplied_, snapshotIndex_);
    persistentStateChanged = true;
  }
  if (persistentStateChanged)
    persistLocked(lock);
  return {currentTerm_, true};
}

void RaftCore::recordInstallSnapshotResponse(
    NodeId peer, const InstallSnapshotRequest &request,
    const InstallSnapshotResponse &response) {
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
      response.term == currentTerm_ && response.success) {
    matchIndex_[peer] = std::max(matchIndex_[peer], request.lastIncludedIndex);
    nextIndex_[peer] = matchIndex_[peer] + 1;
  }
}

std::optional<LogPosition> RaftCore::append(const storage::KvCommand &command) {
  auto entry = command;
  return appendBatch(std::span(&entry, 1));
}

std::optional<LogPosition>
RaftCore::appendBatch(std::span<storage::KvCommand> commands,
                      std::optional<Term> expectedTerm,
                      const std::function<void(LogPosition)> &onAppended) {
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (commands.empty() || role_ != Role::Leader || currentTerm_ < observedTerm_ ||
      (expectedTerm && currentTerm_ != *expectedTerm))
    return std::nullopt;
  const LogPosition first{lastLogIndexLocked() + 1, currentTerm_};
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

bool RaftCore::waitForCommitted(std::chrono::milliseconds timeout) {
  StateLock lock(mutex_);
  persistenceChanged_.wait_for(lock, timeout, [this] {
    return halted_ || durableCommitIndex_ > lastApplied_;
  });
  requireUsableLocked();
  return durableCommitIndex_ > lastApplied_;
}

void RaftCore::drainStorage() {
  StateLock lock(mutex_);
  persistenceChanged_.wait(lock, [this] { return !persistencePending_; });
}

std::vector<CommittedEntry> RaftCore::takeCommitted() {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  std::vector<CommittedEntry> committed;
  LogIndex applied = lastApplied_;
  while (applied < durableCommitIndex_) {
    ++applied;
    if (applied > snapshotIndex_)
      committed.push_back({applied, log_[offsetOf(applied)].term,
                           log_[offsetOf(applied)].command});
  }
  lastApplied_ = applied;
  return committed;
}

void RaftCore::compact(LogIndex lastIncludedIndex,
                       const std::string &snapshot) {
  std::lock_guard<std::mutex> operation(mutationMutex_);
  StateLock lock(mutex_);
  waitForPersistence(lock);
  if (lastIncludedIndex <= snapshotIndex_)
    return;
  if (lastIncludedIndex > lastApplied_ ||
      lastIncludedIndex > lastLogIndexLocked())
    throw std::invalid_argument("snapshot index has not been applied");

  const Term includedTerm = termAt(lastIncludedIndex);
  const std::size_t eraseCount = offsetOf(lastIncludedIndex) + 1;
  log_.erase(log_.begin(),
             log_.begin() + static_cast<std::ptrdiff_t>(eraseCount));
  snapshotIndex_ = lastIncludedIndex;
  snapshotTerm_ = includedTerm;
  snapshot_ = snapshot;
  persistLocked(lock);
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

Role RaftCore::role() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return currentTerm_ < observedTerm_ ? Role::Follower : role_;
}

Term RaftCore::currentTerm() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return currentTerm_;
}

std::optional<NodeId> RaftCore::leaderId() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return leaderId_;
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

void RaftCore::observeTerm(Term term) {
  if (!usesAsyncStorage())
    return;
  std::lock_guard<std::mutex> lock(mutex_);
  observedTerm_ = std::max(observedTerm_, term);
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

std::optional<LogIndex> RaftCore::committedReadIndex(Term term) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (halted_ || role_ != Role::Leader || term < observedTerm_ ||
      term != currentTerm_ || term != durableTerm_ ||
      termAt(durableCommitIndex_) != term)
    return std::nullopt;
  return durableCommitIndex_;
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
  role_ = Role::Leader;
  leaderId_ = id_;
  log_.push_back({currentTerm_, {storage::KvOperation::NoOp, "", "", "", 0}});
  const LogIndex next = lastLogIndexLocked() + 1;
  nextIndex_.clear();
  matchIndex_.clear();
  for (const NodeId peer : peers_) {
    nextIndex_[peer] = next;
    matchIndex_[peer] = 0;
  }
  advanceCommitIndexLocked();
  persistLocked(lock);
}

void RaftCore::advanceCommitIndexLocked() {
  for (LogIndex index = lastLogIndexLocked(); index > commitIndex_; --index) {
    if (termAt(index) != currentTerm_)
      continue;
    std::size_t replicated = 1;
    for (const NodeId peer : peers_) {
      auto it = matchIndex_.find(peer);
      if (it != matchIndex_.end() && it->second >= index)
        ++replicated;
    }
    if (hasMajority(replicated)) {
      commitIndex_ = index;
      break;
    }
  }
}

bool RaftCore::hasMajority(std::size_t memberCount) const noexcept {
  const std::size_t clusterSize = peers_.size() + 1;
  return memberCount >= clusterSize / 2 + 1;
}

} // namespace cppcache::raft
