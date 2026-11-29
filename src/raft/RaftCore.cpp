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
}

RequestVoteRequest RaftCore::startElection() {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  ++currentTerm_;
  role_ = Role::Candidate;
  leaderId_.reset();
  votedFor_ = id_;
  votes_.clear();
  votes_.insert(id_);
  persistLocked();

  if (hasMajority(votes_.size()))
    becomeLeaderLocked();

  return {currentTerm_, id_, lastLogIndexLocked(), lastLogTermLocked()};
}

RequestVoteResponse
RaftCore::handleRequestVote(const RequestVoteRequest &request) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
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
    persistLocked();
  return {currentTerm_, grant};
}

bool RaftCore::recordVote(NodeId peer, const RequestVoteResponse &response,
                          std::optional<Term> requestTerm) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (response.term > currentTerm_) {
    stepDownLocked(response.term, std::nullopt);
    persistLocked();
    return false;
  }
  if (role_ != Role::Candidate || response.term != currentTerm_ ||
      (requestTerm && *requestTerm != currentTerm_) || !response.voteGranted)
    return role_ == Role::Leader;

  votes_.insert(peer);
  if (hasMajority(votes_.size()))
    becomeLeaderLocked();
  return role_ == Role::Leader;
}

std::optional<AppendEntriesRequest>
RaftCore::makeAppendEntries(NodeId peer) const {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader)
    return std::nullopt;

  auto nextIt = nextIndex_.find(peer);
  if (nextIt == nextIndex_.end())
    throw std::invalid_argument("unknown raft peer");
  const LogIndex next = std::max(nextIt->second, snapshotIndex_ + 1);
  const LogIndex previous = next - 1;

  std::vector<LogEntry> entries;
  std::size_t batchBytes = 0;
  for (std::size_t offset = next <= lastLogIndexLocked() ? offsetOf(next)
                                                         : log_.size();
       offset < log_.size() && entries.size() < kMaxAppendEntriesPerRequest;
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
                              std::move(entries), commitIndex_};
}

AppendEntriesResponse
RaftCore::handleAppendEntries(const AppendEntriesRequest &request) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (request.term < currentTerm_)
    return {currentTerm_, false, 0, lastLogIndexLocked() + 1};

  bool persistentStateChanged = request.term > currentTerm_;
  if (persistentStateChanged || role_ != Role::Follower)
    stepDownLocked(request.term, request.leaderId);
  else
    leaderId_ = request.leaderId;

  if (request.previousLogIndex < snapshotIndex_) {
    if (persistentStateChanged)
      persistLocked();
    return {currentTerm_, false, 0, snapshotIndex_ + 1};
  }
  if (request.previousLogIndex > lastLogIndexLocked()) {
    if (persistentStateChanged)
      persistLocked();
    return {currentTerm_, false, 0, lastLogIndexLocked() + 1};
  }
  if (termAt(request.previousLogIndex) != request.previousLogTerm) {
    const Term conflictTerm = termAt(request.previousLogIndex);
    LogIndex hint = request.previousLogIndex;
    while (hint - snapshotIndex_ > 1 && termAt(hint - 1) == conflictTerm)
      --hint;
    if (persistentStateChanged)
      persistLocked();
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
    persistLocked();
  return {currentTerm_, true, lastVerifiedIndex, lastVerifiedIndex + 1};
}

bool RaftCore::recordAppendEntriesResponse(
    NodeId peer, const AppendEntriesRequest &request,
    const AppendEntriesResponse &response) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (response.term > currentTerm_) {
    stepDownLocked(response.term, std::nullopt);
    persistLocked();
    return false;
  }
  // A delayed request can be rejected with the follower's newer term.
  if (role_ != Role::Leader || request.term != currentTerm_ ||
      response.term != currentTerm_)
    return false;

  if (response.success) {
    const LogIndex previousCommit = commitIndex_;
    matchIndex_[peer] = std::max(matchIndex_[peer], response.matchIndex);
    nextIndex_[peer] = matchIndex_[peer] + 1;
    advanceCommitIndexLocked();
    if (commitIndex_ != previousCommit) {
      persistLocked();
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
  if (role_ != Role::Leader)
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
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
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
    persistLocked();
  return {currentTerm_, true};
}

void RaftCore::recordInstallSnapshotResponse(
    NodeId peer, const InstallSnapshotRequest &request,
    const InstallSnapshotResponse &response) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (response.term > currentTerm_) {
    stepDownLocked(response.term, std::nullopt);
    persistLocked();
    return;
  }
  if (role_ == Role::Leader && request.term == currentTerm_ &&
      response.term == currentTerm_ && response.success) {
    matchIndex_[peer] = std::max(matchIndex_[peer], request.lastIncludedIndex);
    nextIndex_[peer] = matchIndex_[peer] + 1;
  }
}

std::optional<LogPosition> RaftCore::append(const storage::KvCommand &command) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (role_ != Role::Leader)
    return std::nullopt;
  log_.push_back({currentTerm_, command});
  const LogIndex index = lastLogIndexLocked();
  matchIndex_[id_] = index;
  advanceCommitIndexLocked();
  persistLocked();
  return LogPosition{index, currentTerm_};
}

std::vector<CommittedEntry> RaftCore::takeCommitted() {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  std::vector<CommittedEntry> committed;
  LogIndex applied = lastApplied_;
  while (applied < commitIndex_) {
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
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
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
  persistLocked();
}

void RaftCore::becomeFollower(Term term, std::optional<NodeId> leader) {
  std::lock_guard<std::mutex> lock(mutex_);
  requireUsableLocked();
  if (term < currentTerm_)
    return;
  stepDownLocked(term, leader);
  persistLocked();
}

Role RaftCore::role() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return role_;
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
  return commitIndex_;
}

LogIndex RaftCore::lastLogIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return lastLogIndexLocked();
}

LogIndex RaftCore::snapshotIndex() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return snapshotIndex_;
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

// After a failed save the in-memory state may be ahead of disk, so the node
// stops answering instead of acknowledging state that is not durable.
void RaftCore::persistLocked() {
  try {
    storage_->save({currentTerm_, votedFor_, snapshotIndex_, snapshotTerm_,
                    snapshot_, commitIndex_, log_});
  } catch (...) {
    halted_ = true;
    throw;
  }
}

void RaftCore::requireUsableLocked() const {
  if (halted_)
    throw std::runtime_error(
        "raft node halted after a failure; restart the node");
}

void RaftCore::halt() {
  std::lock_guard<std::mutex> lock(mutex_);
  halted_ = true;
}

bool RaftCore::hasCommittedCurrentTermEntry(
    std::optional<Term> expectedTerm) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return role_ == Role::Leader &&
         (!expectedTerm || currentTerm_ == *expectedTerm) &&
         termAt(commitIndex_) == currentTerm_;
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

void RaftCore::becomeLeaderLocked() {
  role_ = Role::Leader;
  leaderId_ = id_;
  log_.push_back({currentTerm_, {storage::KvOperation::NoOp, "", "", "", 0}});
  const LogIndex next = lastLogIndexLocked() + 1;
  nextIndex_.clear();
  matchIndex_.clear();
  matchIndex_[id_] = lastLogIndexLocked();
  for (const NodeId peer : peers_) {
    nextIndex_[peer] = next;
    matchIndex_[peer] = 0;
  }
  advanceCommitIndexLocked();
  persistLocked();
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
