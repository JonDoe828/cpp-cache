#include <catch2/catch_test_macros.hpp>

#include "raft/FileRaftStorage.h"
#include "raft/IRaftStorage.h"
#include "raft/InProcessTransport.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftNode.h"
#include "storage/CachedKvStore.h"
#include "storage/InMemoryKvStore.h"
#include "storage/KvCodec.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using cppcache::raft::ClientStatus;
using cppcache::raft::InProcessTransport;
using cppcache::raft::LogIndex;
using cppcache::raft::MemoryRaftStorage;
using cppcache::raft::NodeId;
using cppcache::raft::RaftCore;
using cppcache::raft::RaftNode;
using cppcache::raft::RaftNodeOptions;
using cppcache::raft::Role;
using cppcache::storage::CachedKvStore;
using cppcache::storage::InMemoryKvStore;
using cppcache::storage::KvCommand;
using cppcache::storage::KvOperation;
using cppcache::storage::KvStateMachine;

namespace {

bool waitUntil(const std::function<bool()> &condition,
               std::chrono::milliseconds timeout = 3s) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition())
      return true;
    std::this_thread::sleep_for(10ms);
  }
  return condition();
}

class ThreeNodeCluster {
public:
  explicit ThreeNodeCluster(std::size_t snapshotThreshold = 1000)
      : transport(std::make_shared<InProcessTransport>()) {
    RaftNodeOptions options;
    options.electionTimeout = 150ms;
    options.heartbeatInterval = 30ms;
    options.tickInterval = 5ms;
    options.snapshotThreshold = snapshotThreshold;

    for (NodeId id = 1; id <= 3; ++id) {
      std::vector<NodeId> peers;
      for (NodeId peer = 1; peer <= 3; ++peer) {
        if (peer != id)
          peers.push_back(peer);
      }
      auto storage = std::make_shared<MemoryRaftStorage>();
      storages[id] = storage;
      auto stateMachine =
          std::make_unique<KvStateMachine>(std::make_unique<CachedKvStore>(
              std::make_unique<InMemoryKvStore>(), 16));
      nodes[id] = std::make_unique<RaftNode>(id, peers, storage,
                                             std::move(stateMachine), options);
      nodes[id]->setTransport(transport);
      transport->registerNode(id, nodes[id].get());
    }
    for (auto &[id, node] : nodes)
      node->start();
  }

  ~ThreeNodeCluster() {
    for (auto &[id, node] : nodes) {
      node->stop();
      transport->unregisterNode(id);
    }
  }

  std::optional<NodeId> leader(std::optional<NodeId> excluded = std::nullopt) {
    for (const auto &[id, node] : nodes) {
      if ((!excluded || id != *excluded) && node->role() == Role::Leader)
        return id;
    }
    return std::nullopt;
  }

  std::shared_ptr<InProcessTransport> transport;
  std::unordered_map<NodeId, std::shared_ptr<MemoryRaftStorage>> storages;
  std::unordered_map<NodeId, std::unique_ptr<RaftNode>> nodes;
};

class FailingStorage final : public cppcache::raft::IRaftStorage {
public:
  cppcache::raft::PersistedRaftState load() const override { return {}; }
  void save(const cppcache::raft::PersistedRaftState &) override {
    throw std::runtime_error("injected persistence failure");
  }
};

class PausedStorage final : public cppcache::raft::IRaftStorage {
public:
  enum class Stage { Append, Commit };

  cppcache::raft::PersistedRaftState load() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
  }

  void save(const cppcache::raft::PersistedRaftState &state) override {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto stage = state.commitIndex == 1 ? Stage::Append : Stage::Commit;
    if (state.log.size() == 2 && stage_ == stage) {
      paused_ = true;
      changed_.notify_all();
      if (!changed_.wait_for(lock, 5s, [&] { return !stage_; }))
        throw std::runtime_error("timed out waiting to release Raft storage");
      if (failOnRelease_)
        throw std::runtime_error("injected save failure");
    }
    state_ = state;
  }

  void pauseAt(Stage stage) {
    std::lock_guard<std::mutex> lock(mutex_);
    stage_ = stage;
  }

  bool waitForPause(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, timeout, [&] { return paused_; });
  }

  void release(bool fail = false) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stage_.reset();
      failOnRelease_ = fail;
    }
    changed_.notify_all();
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  cppcache::raft::PersistedRaftState state_;
  std::optional<Stage> stage_;
  bool paused_{false};
  bool failOnRelease_{false};
};

class GroupCommitStorage final : public cppcache::raft::IRaftStorage {
public:
  cppcache::raft::PersistedRaftState load() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
  }

  void save(const cppcache::raft::PersistedRaftState &state) override {
    std::unique_lock<std::mutex> lock(mutex_);
    if (pausePast_ && state.log.size() > *pausePast_) {
      pendingSize_ = state.log.size();
      changed_.notify_all();
      if (!changed_.wait_for(lock, 5s, [&] {
            return !pausePast_ || state.log.size() <= *pausePast_;
          }))
        throw std::runtime_error("timed out waiting to release group save");
      pendingSize_ = 0;
    }
    state_ = state;
  }

  void pausePast(std::optional<std::size_t> logSize) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pausePast_ = logSize;
    }
    changed_.notify_all();
  }

  std::size_t waitForSavePast(std::size_t logSize) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!changed_.wait_for(lock, 1s, [&] { return pendingSize_ > logSize; }))
      return 0;
    return pendingSize_;
  }

private:
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  cppcache::raft::PersistedRaftState state_;
  std::optional<std::size_t> pausePast_;
  std::size_t pendingSize_{0};
};

class PausedApplyStore final : public cppcache::storage::IKvStore {
public:
  std::optional<std::string> get(const std::string &key) override {
    return store_.get(key);
  }
  void put(const std::string &key, const std::string &value) override {
    applying.release();
    resume.acquire();
    store_.put(key, value);
  }
  bool erase(const std::string &key) override { return store_.erase(key); }
  std::size_t size() const override { return store_.size(); }
  Entries snapshot() const override { return store_.snapshot(); }
  void restore(const Entries &entries) override { store_.restore(entries); }

  std::binary_semaphore applying{0};
  std::binary_semaphore resume{0};

private:
  InMemoryKvStore store_;
};

class ObservedFollowerTransport final : public cppcache::raft::IRaftTransport {
public:
  explicit ObservedFollowerTransport(bool delayVoteReply)
      : delayVoteReply_(delayVoteReply) {}

  std::atomic<int> heartbeats{0};

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId target,
              const cppcache::raft::RequestVoteRequest &request) override {
    if (delayVoteReply_) {
      std::unique_lock<std::mutex> lock(voteMutex_);
      if (target == 3) {
        pendingVoteTerm_ = request.term;
        voteChanged_.notify_all();
        if (!voteChanged_.wait_for(lock, 5s, [&] { return releaseVote_; }))
          return std::nullopt;
        returningReply_ = true;
        voteChanged_.notify_all();
        return cppcache::raft::RequestVoteResponse{request.term, true};
      }
      // Peer 2 supplies the winning vote only after peer 3 has a vote pending.
      if (!voteChanged_.wait_for(lock, 5s, [&] {
            return pendingVoteTerm_ == request.term || releaseVote_;
          }) ||
          pendingVoteTerm_ != request.term)
        return std::nullopt;
    }
    return follower_.handleRequestVote(request);
  }

  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId target,
                const cppcache::raft::AppendEntriesRequest &request) override {
    if (target != 2)
      return std::nullopt;
    const auto reply = follower_.handleAppendEntries(request);
    if (reply.success && request.entries.empty())
      ++heartbeats;
    return reply;
  }

  std::optional<cppcache::raft::InstallSnapshotResponse> installSnapshot(
      NodeId, const cppcache::raft::InstallSnapshotRequest &request) override {
    return follower_.handleInstallSnapshot(request);
  }

  LogIndex commitIndex() const { return follower_.commitIndex(); }

  void releaseDelayedVote() {
    {
      std::lock_guard<std::mutex> lock(voteMutex_);
      releaseVote_ = true;
    }
    voteChanged_.notify_all();
  }

  bool waitForDelayedVoteReply(cppcache::raft::Term term) {
    std::unique_lock<std::mutex> lock(voteMutex_);
    return voteChanged_.wait_for(lock, 1s, [&] { return returningReply_; }) &&
           pendingVoteTerm_ == term;
  }

private:
  RaftCore follower_{2, {1}, std::make_shared<MemoryRaftStorage>()};
  const bool delayVoteReply_;
  std::mutex voteMutex_;
  std::condition_variable voteChanged_;
  std::optional<cppcache::raft::Term> pendingVoteTerm_;
  bool releaseVote_{false};
  bool returningReply_{false};
};

KvCommand put(std::string value, std::uint64_t requestId) {
  return {KvOperation::Put, "key", std::move(value), "client", requestId};
}

// Grants every vote and drops every replication message, so a leader elected
// through it can append entries but never commit them.
class VoteOnlyTransport final : public cppcache::raft::IRaftTransport {
public:
  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId,
              const cppcache::raft::RequestVoteRequest &request) override {
    return cppcache::raft::RequestVoteResponse{request.term, true};
  }
  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId, const cppcache::raft::AppendEntriesRequest &) override {
    return std::nullopt;
  }
  std::optional<cppcache::raft::InstallSnapshotResponse>
  installSnapshot(NodeId,
                  const cppcache::raft::InstallSnapshotRequest &) override {
    return std::nullopt;
  }
};

class PartitionableTransport final : public cppcache::raft::IRaftTransport {
public:
  std::atomic<bool> partitioned{false};

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId,
              const cppcache::raft::RequestVoteRequest &request) override {
    return cppcache::raft::RequestVoteResponse{request.term, true};
  }
  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId target,
                const cppcache::raft::AppendEntriesRequest &request) override {
    if (partitioned.load() && target != 2)
      return std::nullopt;
    const LogIndex match = request.previousLogIndex + request.entries.size();
    return cppcache::raft::AppendEntriesResponse{request.term, true, match,
                                                 match + 1};
  }
  std::optional<cppcache::raft::InstallSnapshotResponse>
  installSnapshot(NodeId,
                  const cppcache::raft::InstallSnapshotRequest &) override {
    return std::nullopt;
  }
};

// Submits one command until it commits, retrying the same request id across
// leader changes; the state machine deduplicates repeated requests.
bool submitUntilCommitted(ThreeNodeCluster &cluster, NodeId excluded,
                          const KvCommand &command) {
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto leader = cluster.leader(excluded);
    if (!leader) {
      std::this_thread::sleep_for(10ms);
      continue;
    }
    if (cluster.nodes.at(*leader)->submit(command, 2s).status ==
        ClientStatus::Committed)
      return true;
  }
  return false;
}

// Fails, blocks or acknowledges AppendEntries while a test changes leadership
// and reuses positions in the uncommitted log.
class GateTransport final : public cppcache::raft::IRaftTransport {
public:
  enum class Mode { Fail, Block, Ack };
  std::atomic<Mode> mode{Mode::Fail};
  std::atomic<int> blockedCalls{0};

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    condition_.notify_all();
  }

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId,
              const cppcache::raft::RequestVoteRequest &request) override {
    return cppcache::raft::RequestVoteResponse{request.term, true};
  }
  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId,
                const cppcache::raft::AppendEntriesRequest &request) override {
    switch (mode.load()) {
    case Mode::Fail:
      return std::nullopt;
    case Mode::Block: {
      ++blockedCalls;
      std::unique_lock<std::mutex> lock(mutex_);
      condition_.wait(lock, [&] { return released_; });
      return std::nullopt;
    }
    case Mode::Ack: {
      std::this_thread::sleep_for(50ms);
      const LogIndex match = request.previousLogIndex + request.entries.size();
      return cppcache::raft::AppendEntriesResponse{request.term, true, match,
                                                   match + 1};
    }
    }
    return std::nullopt;
  }
  std::optional<cppcache::raft::InstallSnapshotResponse>
  installSnapshot(NodeId,
                  const cppcache::raft::InstallSnapshotRequest &) override {
    return std::nullopt;
  }

private:
  std::mutex mutex_;
  std::condition_variable condition_;
  bool released_{false};
};

class BlockedFollowerTransport final : public cppcache::raft::IRaftTransport {
public:
  enum class BlockedRpc { AppendEntries, RequestVote };

  BlockedFollowerTransport(RaftNode &slow, RaftNode &healthy, BlockedRpc rpc)
      : slowPeerId_(slow.id()), blockedRpc_(rpc) {
    transport_.registerNode(slowPeerId_, &slow);
    transport_.registerNode(healthy.id(), &healthy);
  }

  std::atomic<bool> healthyPeerAvailable{true};
  std::atomic<int> droppedHealthyPeerCalls{0};

  bool slowPeerIsBlocked() {
    std::lock_guard<std::mutex> lock(mutex_);
    return blocked_;
  }

  void releaseSlowPeer() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      released_ = true;
    }
    condition_.notify_all();
  }

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId target,
              const cppcache::raft::RequestVoteRequest &request) override {
    if (blockedRpc_ == BlockedRpc::RequestVote) {
      if (target == slowPeerId_) {
        if (!waitForSlowPeer())
          return std::nullopt;
      } else {
        std::unique_lock<std::mutex> lock(mutex_);
        // The winning vote comes back only after the slow vote is in flight.
        condition_.wait_for(lock, 5s,
                            [&] { return blocked_ || released_ || expired_; });
        if (!blocked_ || released_)
          return std::nullopt;
      }
    }
    return transport_.requestVote(target, request);
  }

  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId target,
                const cppcache::raft::AppendEntriesRequest &request) override {
    if (target == slowPeerId_) {
      if (blockedRpc_ != BlockedRpc::AppendEntries || !waitForSlowPeer())
        return std::nullopt;
    } else if (!healthyPeerAvailable.load()) {
      ++droppedHealthyPeerCalls;
      return std::nullopt;
    }
    return transport_.appendEntries(target, request);
  }

  std::optional<cppcache::raft::InstallSnapshotResponse> installSnapshot(
      NodeId target,
      const cppcache::raft::InstallSnapshotRequest &request) override {
    return transport_.installSnapshot(target, request);
  }

private:
  bool waitForSlowPeer() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (released_ || expired_ || blocked_)
      return released_ && blockedRpc_ == BlockedRpc::AppendEntries;

    blocked_ = true;
    condition_.notify_all();
    // Bound the wait even if a regression blocks the test's caller.
    expired_ = !condition_.wait_for(lock, 5s, [&] { return released_; });
    blocked_ = false;
    condition_.notify_all();
    return released_;
  }

  const NodeId slowPeerId_;
  const BlockedRpc blockedRpc_;
  InProcessTransport transport_;
  std::mutex mutex_;
  std::condition_variable condition_;
  bool blocked_{false};
  bool released_{false};
  bool expired_{false};
};

class CatchUpReadTransport final : public cppcache::raft::IRaftTransport {
public:
  CatchUpReadTransport(RaftNode &laggingPeer, RaftNode &upToDatePeer,
                       LogIndex electionCommit)
      : laggingPeerId_(laggingPeer.id()), electionCommit_(electionCommit) {
    transport_.registerNode(laggingPeerId_, &laggingPeer);
    transport_.registerNode(upToDatePeer.id(), &upToDatePeer);
  }

  std::atomic<int> startedBatches{0};
  std::atomic<bool> readRoundSeen{false};

  void allowBatches(int count) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      allowedBatches_ = count;
    }
    condition_.notify_all();
  }

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId target,
              const cppcache::raft::RequestVoteRequest &request) override {
    return transport_.requestVote(target, request);
  }

  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId target,
                const cppcache::raft::AppendEntriesRequest &request) override {
    if (target == laggingPeerId_ && !request.entries.empty()) {
      std::unique_lock<std::mutex> lock(mutex_);
      const auto batch = ++startedBatches;
      if (!condition_.wait_for(lock, 5s,
                               [&] { return allowedBatches_ >= batch; }))
        return std::nullopt;
    } else if (target != laggingPeerId_ &&
               request.leaderCommit >= electionCommit_) {
      // The up-to-date peer becomes unreachable after committing the no-op.
      readRoundSeen.store(true);
      return std::nullopt;
    }
    return transport_.appendEntries(target, request);
  }

  std::optional<cppcache::raft::InstallSnapshotResponse> installSnapshot(
      NodeId target,
      const cppcache::raft::InstallSnapshotRequest &request) override {
    return transport_.installSnapshot(target, request);
  }

private:
  const NodeId laggingPeerId_;
  const LogIndex electionCommit_;
  InProcessTransport transport_;
  std::mutex mutex_;
  std::condition_variable condition_;
  int allowedBatches_{0};
};

// Behaves like peer 3 with an initially empty log and never reaches peer 2. An
// RPC that carries a no-op entry is lost while dropNoOp is set.
class NoOpDroppingTransport final : public cppcache::raft::IRaftTransport {
public:
  std::atomic<bool> peerUp{false};
  std::atomic<bool> dropNoOp{true};

  std::optional<cppcache::raft::RequestVoteResponse>
  requestVote(NodeId,
              const cppcache::raft::RequestVoteRequest &request) override {
    return cppcache::raft::RequestVoteResponse{request.term, true};
  }
  std::optional<cppcache::raft::AppendEntriesResponse>
  appendEntries(NodeId target,
                const cppcache::raft::AppendEntriesRequest &request) override {
    if (target != 3 || !peerUp.load())
      return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    if (request.previousLogIndex > peerLogLength_)
      return cppcache::raft::AppendEntriesResponse{request.term, false, 0,
                                                   peerLogLength_ + 1};
    for (const auto &entry : request.entries) {
      if (entry.command.operation == KvOperation::NoOp && dropNoOp.load())
        return std::nullopt;
    }
    peerLogLength_ = request.previousLogIndex + request.entries.size();
    return cppcache::raft::AppendEntriesResponse{
        request.term, true, peerLogLength_, peerLogLength_ + 1};
  }
  std::optional<cppcache::raft::InstallSnapshotResponse>
  installSnapshot(NodeId,
                  const cppcache::raft::InstallSnapshotRequest &) override {
    return std::nullopt;
  }

private:
  std::mutex mutex_;
  LogIndex peerLogLength_{0};
};

} // namespace

TEST_CASE("three-node Raft cluster replicates committed KV commands",
          "[raft][cluster]") {
  ThreeNodeCluster cluster;
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }));
  const NodeId leader = *cluster.leader();

  const auto result = cluster.nodes.at(leader)->submit(put("value", 1), 2s);
  REQUIRE(result.status == ClientStatus::Committed);
  REQUIRE(waitUntil([&] {
    for (const auto &[id, node] : cluster.nodes) {
      if (node->localRead("key") != "value")
        return false;
    }
    return true;
  }));

  NodeId follower = leader == 1 ? 2 : 1;
  REQUIRE(cluster.nodes.at(follower)->submit(put("ignored", 2), 100ms).status ==
          ClientStatus::NotLeader);
}

TEST_CASE("Raft elects a replacement leader after a partition",
          "[raft][cluster][partition]") {
  ThreeNodeCluster cluster;
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }));
  const NodeId oldLeader = *cluster.leader();
  cluster.transport->isolate(oldLeader);

  REQUIRE(waitUntil([&] { return cluster.leader(oldLeader).has_value(); }, 4s));
  const NodeId newLeader = *cluster.leader(oldLeader);
  REQUIRE(cluster.nodes.at(newLeader)
              ->submit(put("after-failover", 1), 2s)
              .status == ClientStatus::Committed);
  REQUIRE(cluster.nodes.at(oldLeader)->read("key", 150ms).status ==
          ClientStatus::Timeout);

  cluster.transport->heal(oldLeader);
  REQUIRE(waitUntil([&] {
    return cluster.nodes.at(oldLeader)->localRead("key") == "after-failover";
  }));
  REQUIRE(cluster.nodes.at(oldLeader)->role() == Role::Follower);
}

TEST_CASE("Raft elects a leader while one vote request is blocked",
          "[raft][cluster][election][regression]") {
  const RaftNodeOptions options{100ms, 10ms, 1ms, 0};
  RaftNode slowPeer(
      2, {1, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  RaftNode healthyPeer(
      3, {1, 2}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  auto transport = std::make_shared<BlockedFollowerTransport>(
      slowPeer, healthyPeer, BlockedFollowerTransport::BlockedRpc::RequestVote);
  RaftNode candidate(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  candidate.setTransport(transport);
  candidate.start();

  REQUIRE(waitUntil([&] { return candidate.role() == Role::Leader; }));
  REQUIRE(transport->slowPeerIsBlocked());
  REQUIRE(candidate.submit(put("value", 1), 1s).status ==
          ClientStatus::Committed);
  REQUIRE(transport->slowPeerIsBlocked());

  // The slow peer reports a newer term when the old vote finally reaches it.
  const auto electedTerm = candidate.currentTerm();
  REQUIRE(slowPeer.handleRequestVote({electedTerm + 1, 3, 0, 0}).voteGranted);
  transport->releaseSlowPeer();
  REQUIRE(waitUntil([&] {
    return candidate.currentTerm() > electedTerm &&
           candidate.role() != Role::Leader;
  }));
}

TEST_CASE("Raft commits and confirms fresh reads with one follower blocked",
          "[raft][cluster][replication][regression]") {
  // Recovery in this test must come from the read's own retries.
  const RaftNodeOptions options{20ms, 10s, 1ms, 0};
  RaftNode slowPeer(
      2, {1, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  RaftNode healthyPeer(
      3, {1, 2}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  auto transport = std::make_shared<BlockedFollowerTransport>(
      slowPeer, healthyPeer,
      BlockedFollowerTransport::BlockedRpc::AppendEntries);
  RaftNode leader(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  leader.setTransport(transport);
  leader.start();
  REQUIRE(waitUntil([&] { return transport->slowPeerIsBlocked(); }));

  REQUIRE(leader.submit(put("value", 1), 1s).status == ClientStatus::Committed);
  REQUIRE(transport->slowPeerIsBlocked());

  // The successful write's earlier acknowledgement cannot authorize a read.
  transport->healthyPeerAvailable.store(false);
  CHECK(leader.read("key", 100ms).status == ClientStatus::Timeout);

  const auto dropsBeforeRead = transport->droppedHealthyPeerCalls.load();
  auto pendingRead =
      std::async(std::launch::async, [&] { return leader.read("key", 2s); });
  const bool retried = waitUntil(
      [&] {
        // Allow for both an in-flight and a queued request from the prior read.
        return transport->droppedHealthyPeerCalls.load() >= dropsBeforeRead + 4;
      },
      1s);
  const bool waitingForPeer =
      pendingRead.wait_for(0ms) == std::future_status::timeout;
  transport->healthyPeerAvailable.store(true);
  const auto read = pendingRead.get();
  REQUIRE(retried);
  REQUIRE(waitingForPeer);
  REQUIRE(read.status == ClientStatus::Committed);
  REQUIRE(read.value == "value");
  REQUIRE(transport->slowPeerIsBlocked());
  REQUIRE_FALSE(slowPeer.localRead("key"));

  transport->releaseSlowPeer();
  REQUIRE(waitUntil([&] { return slowPeer.localRead("key") == "value"; }));
}

TEST_CASE("Raft confirms a read while a lagging follower is catching up",
          "[raft][cluster][replication][regression]") {
  // The lagging peer needs a third batch even after acknowledging the read.
  const auto prefixSize = 2 * RaftCore::kMaxAppendEntriesPerRequest + 1;
  cppcache::raft::PersistedRaftState state;
  state.currentTerm = 1;
  state.commitIndex = prefixSize;
  state.log.assign(prefixSize, {1, {KvOperation::NoOp, "", "", "", 0}});
  state.log.front().command = put("value", 1);
  auto leaderStorage = std::make_shared<MemoryRaftStorage>();
  auto upToDateStorage = std::make_shared<MemoryRaftStorage>();
  leaderStorage->save(state);
  upToDateStorage->save(state);

  const LogIndex electionCommit = state.commitIndex + 1;
  const RaftNodeOptions options{20ms, 10s, 1ms, 0};
  RaftNode laggingPeer(
      2, {1, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  RaftNode upToDatePeer(
      3, {1, 2}, upToDateStorage,
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  auto transport = std::make_shared<CatchUpReadTransport>(
      laggingPeer, upToDatePeer, electionCommit);
  RaftNode leader(
      1, {2, 3}, leaderStorage,
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  leader.setTransport(transport);
  leader.start();
  REQUIRE(waitUntil([&] {
    return leader.commitIndex() == electionCommit &&
           transport->startedBatches.load() == 1;
  }));

  REQUIRE_FALSE(transport->readRoundSeen.load());
  auto pendingRead =
      std::async(std::launch::async, [&] { return leader.read("key", 2s); });
  REQUIRE(waitUntil([&] { return transport->readRoundSeen.load(); }));

  transport->allowBatches(1);
  REQUIRE(waitUntil([&] { return transport->startedBatches.load() == 2; }));
  // The first batch was sent before the read started.
  CHECK(pendingRead.wait_for(30ms) == std::future_status::timeout);

  transport->allowBatches(2);
  REQUIRE(waitUntil([&] { return transport->startedBatches.load() == 3; }));
  const auto read = pendingRead.get();
  transport->allowBatches(3);
  REQUIRE(read.status == ClientStatus::Committed);
  REQUIRE(read.value == "value");
}

TEST_CASE("Raft reads require acknowledgements from distinct peers",
          "[raft][cluster][regression]") {
  std::vector<NodeId> peers;
  SECTION("duplicate peer IDs") { peers = {2, 2, 2, 3, 4, 5}; }
  SECTION("duplicate and local peer IDs") { peers = {1, 2, 2, 2, 3, 4, 5}; }

  auto transport = std::make_shared<PartitionableTransport>();
  const RaftNodeOptions options{30ms, 10ms, 2ms, 0};
  RaftNode node(
      1, peers, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  node.setTransport(transport);
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }));
  REQUIRE(node.submit(put("value", 1), 1s).status == ClientStatus::Committed);

  transport->partitioned.store(true);
  REQUIRE(node.read("key", 50ms).status == ClientStatus::Timeout);
  REQUIRE_FALSE(node.workerFailure());
}

TEST_CASE("Raft installs a snapshot on a lagging follower",
          "[raft][cluster][snapshot]") {
  ThreeNodeCluster cluster(3);
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }));
  const NodeId leader = *cluster.leader();
  NodeId lagging = 3;
  if (lagging == leader)
    lagging = 2;
  cluster.transport->isolate(lagging);

  for (std::uint64_t request = 1; request <= 6; ++request) {
    REQUIRE(cluster.nodes.at(leader)
                ->submit(put("value-" + std::to_string(request), request), 2s)
                .status == ClientStatus::Committed);
  }
  REQUIRE(cluster.nodes.at(leader)->commitIndex() >= 7);

  cluster.transport->heal(lagging);
  REQUIRE(waitUntil([&] {
    return cluster.nodes.at(lagging)->localRead("key") == "value-6";
  }));
}

TEST_CASE("Raft replays a committed log that cannot fit in a snapshot",
          "[raft][snapshot][persistence][regression]") {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  struct TemporaryStateFile {
    std::filesystem::path path;
    ~TemporaryStateFile() {
      std::error_code error;
      std::filesystem::remove(path, error);
    }
  } stateFile{std::filesystem::temp_directory_path() /
              ("cpp-cache-raft-large-replay-" + std::to_string(suffix))};
  auto storage =
      std::make_shared<cppcache::raft::FileRaftStorage>(stateFile.path);
  const auto valueBytes = cppcache::raft::kMaxSnapshotBytes / 2;
  {
    cppcache::raft::PersistedRaftState state;
    state.currentTerm = 1;
    state.commitIndex = 2;
    state.log = {
        {1, {KvOperation::Put, "a", std::string(valueBytes, 'a'), "client", 1}},
        {1,
         {KvOperation::Put, "b", std::string(valueBytes, 'b'), "client", 2}}};
    storage->save(state);
  }

  const RaftNodeOptions options{300ms, 50ms, 10ms, 2};
  RaftNode restarted(
      2, {1}, storage,
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  REQUIRE(restarted.commitIndex() == 2);
  for (const char *key : {"a", "b"}) {
    const auto value = restarted.localRead(key);
    REQUIRE(value.has_value());
    REQUIRE(value->size() == valueBytes);
  }
  REQUIRE(storage->load().snapshotIndex == 0);

  REQUIRE(restarted
              .handleAppendEntries(
                  {1,
                   1,
                   2,
                   1,
                   {{1, {KvOperation::Erase, "a", "", "client", 3}}},
                   3})
              .success);
  REQUIRE(storage->load().snapshotIndex == 0);
  REQUIRE(restarted
              .handleAppendEntries(
                  {1,
                   1,
                   3,
                   1,
                   {{1, {KvOperation::Erase, "b", "", "client", 4}}},
                   4})
              .success);
  const auto compacted = storage->load();
  REQUIRE(compacted.snapshotIndex == 4);
  REQUIRE(compacted.log.empty());
  REQUIRE(
      cppcache::storage::decodeSnapshot(compacted.snapshot).entries.empty());
}

TEST_CASE("Raft catches up a follower that lags by several append batches",
          "[raft][cluster][replication]") {
  ThreeNodeCluster cluster(0);
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }));
  const NodeId leader = *cluster.leader();
  NodeId lagging = 3;
  if (lagging == leader)
    lagging = 2;
  cluster.transport->isolate(lagging);

  const std::uint64_t writes =
      cppcache::raft::RaftCore::kMaxAppendEntriesPerRequest + 10;
  for (std::uint64_t request = 1; request <= writes; ++request) {
    REQUIRE(submitUntilCommitted(
        cluster, lagging, put("value-" + std::to_string(request), request)));
  }

  cluster.transport->heal(lagging);
  const std::string lastValue = "value-" + std::to_string(writes);
  REQUIRE(waitUntil(
      [&] { return cluster.nodes.at(lagging)->localRead("key") == lastValue; },
      10s));
}

TEST_CASE("Raft worker survives repeated concurrent leader step-down",
          "[raft][cluster][regression]") {
  ThreeNodeCluster cluster(2);
  REQUIRE(waitUntil([&] { return cluster.leader().has_value(); }));

  std::atomic<bool> running{true};
  std::thread higherTermVotes([&] {
    cppcache::raft::Term term = 100;
    while (running.load(std::memory_order_relaxed)) {
      for (auto &[id, node] : cluster.nodes) {
        const NodeId candidate = id == 1 ? 2 : 1;
        (void)node->handleRequestVote(
            {term, candidate, node->commitIndex(), term});
      }
      ++term;
      std::this_thread::sleep_for(1ms);
    }
  });

  std::this_thread::sleep_for(500ms);
  running.store(false, std::memory_order_relaxed);
  higherTermVotes.join();

  for (const auto &[id, node] : cluster.nodes) {
    REQUIRE(node->currentTerm() >= 100);
    REQUIRE_FALSE(node->workerFailure());
  }
}

TEST_CASE("Raft worker reports failures and can be restarted safely",
          "[raft][cluster][regression]") {
  RaftNodeOptions options;
  options.electionTimeout = 10ms;
  options.tickInterval = 1ms;
  auto node = std::make_unique<RaftNode>(
      1, std::vector<NodeId>{}, std::make_shared<FailingStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  node->setTransport(std::make_shared<InProcessTransport>());

  node->start();
  REQUIRE(waitUntil([&] { return node->workerFailure().has_value(); }, 500ms));
  REQUIRE(*node->workerFailure() == "injected persistence failure");

  node->start();
  REQUIRE(waitUntil([&] { return node->workerFailure().has_value(); }, 500ms));

  std::thread firstStop([&] { node->stop(); });
  std::thread secondStop([&] { node->stop(); });
  firstStop.join();
  secondStop.join();
}

TEST_CASE("Raft sends heartbeats while a write waits for durable storage",
          "[raft][cluster][persistence][regression]") {
  auto stage = PausedStorage::Stage::Append;
  bool failSave = false;
  bool delayVoteReply = false;
  SECTION("the new entry is being saved") {}
  SECTION("the updated commit index is being saved") {
    stage = PausedStorage::Stage::Commit;
  }
  SECTION("persisting the new entry fails") { failSave = true; }
  SECTION("persisting the updated commit index fails") {
    stage = PausedStorage::Stage::Commit;
    failSave = true;
  }
  SECTION("a delayed vote reply arrives while the entry is being saved") {
    delayVoteReply = true;
  }

  const auto storage = std::make_shared<PausedStorage>();
  const auto transport =
      std::make_shared<ObservedFollowerTransport>(delayVoteReply);
  RaftNodeOptions options;
  options.electionTimeout = 100ms;
  options.heartbeatInterval = 20ms;
  options.tickInterval = 5ms;
  options.snapshotThreshold = 0;
  const auto peers = delayVoteReply ? std::vector<NodeId>{2, 3}
                                    : std::vector<NodeId>{2};
  RaftNode leader(1, peers, storage,
                  std::make_unique<KvStateMachine>(
                      std::make_unique<InMemoryKvStore>()),
                  options);
  std::future<cppcache::raft::SubmitResult> submission;
  struct ReleaseGates {
    PausedStorage &storage;
    ObservedFollowerTransport &transport;
    ~ReleaseGates() {
      storage.release();
      transport.releaseDelayedVote();
    }
  } release{*storage, *transport};
  leader.setTransport(transport);
  leader.start();
  REQUIRE(waitUntil([&] {
    return storage->load().commitIndex == 1 && transport->heartbeats > 0;
  }));

  storage->pauseAt(stage);
  submission = std::async(std::launch::async,
                          [&] { return leader.submit(put("value", 1), 3s); });

  REQUIRE(storage->waitForPause(1s));
  if (delayVoteReply) {
    transport->releaseDelayedVote();
    REQUIRE(transport->waitForDelayedVoteReply(storage->load().currentTerm));
  }
  const int initialHeartbeats = transport->heartbeats;
  const int requiredHeartbeats = delayVoteReply ? 5 : 2;
  CHECK(waitUntil(
      [&] { return transport->heartbeats >= initialHeartbeats + requiredHeartbeats; },
      1s));
  CHECK(storage->load().commitIndex == 1);
  CHECK(transport->commitIndex() == 1);
  CHECK(submission.wait_for(0ms) == std::future_status::timeout);

  storage->release(failSave);
  REQUIRE(submission.wait_for(2s) == std::future_status::ready);
  if (failSave) {
    CHECK(submission.get().status != ClientStatus::Committed);
    REQUIRE(waitUntil([&] { return leader.workerFailure().has_value(); }));
    CHECK(*leader.workerFailure() == "injected save failure");
    CHECK(storage->load().commitIndex == 1);
    CHECK_FALSE(leader.localRead("key"));
    return;
  }
  CHECK(submission.get().status == ClientStatus::Committed);
  CHECK(storage->load().commitIndex == 2);
  CHECK(leader.localRead("key") == "value");
}

TEST_CASE("Raft rechecks the election deadline at storage admission",
          "[raft][election][persistence][regression]") {
  const auto storage = std::make_shared<PausedStorage>();
  cppcache::raft::RaftCore follower(2, {1}, storage);
  REQUIRE(follower.handleAppendEntries({1, 1, 0, 0, {{1, put("before", 1)}}, 1})
              .success);
  storage->pauseAt(PausedStorage::Stage::Append);
  auto append = std::async(std::launch::async, [&] {
    return follower.handleAppendEntries({1, 1, 1, 1, {{1, put("after", 2)}}, 1});
  });
  std::future<std::optional<cppcache::raft::RequestVoteRequest>> election;
  struct ReleaseStorage {
    PausedStorage &storage;
    ~ReleaseStorage() { storage.release(); }
  } release{*storage};

  REQUIRE(storage->waitForPause(1s));
  election = std::async(std::launch::async, [&] {
    return follower.tryStartElection([] { return true; });
  });
  REQUIRE(election.wait_for(500ms) == std::future_status::ready);
  CHECK_FALSE(election.get());
  storage->release();
  REQUIRE(append.get().success);
  CHECK_FALSE(follower.tryStartElection([] { return false; }));
  CHECK(follower.currentTerm() == 1);
}

TEST_CASE("Raft follower acknowledges durable replication before applying",
          "[raft][cluster][persistence][regression]") {
  auto storage = std::make_shared<GroupCommitStorage>();
  auto store = std::make_unique<PausedApplyStore>();
  auto &paused = *store;
  RaftNodeOptions options;
  options.electionTimeout = 10s;
  RaftNode follower(2, {1}, storage,
                    std::make_unique<KvStateMachine>(std::move(store)),
                    options);
  follower.setTransport(std::make_shared<InProcessTransport>());
  follower.start();

  std::future<cppcache::raft::AppendEntriesResponse> append;
  {
    struct ReleaseApply {
      PausedApplyStore &store;
      ~ReleaseApply() { store.resume.release(); }
    } release{paused};
    append = std::async(std::launch::async, [&] {
      return follower.handleAppendEntries({1, 1, 0, 0, {{1, put("value", 1)}}, 1});
    });

    REQUIRE(paused.applying.try_acquire_for(1s));
    REQUIRE(append.wait_for(500ms) == std::future_status::ready);
    CHECK(append.get().success);
    CHECK(storage->load().commitIndex == 1);
  }
  CHECK(follower.localRead("key") == "value");
}

TEST_CASE("Raft acknowledges an applied write while a later batch saves",
          "[raft][cluster][persistence][regression]") {
  auto storage = std::make_shared<GroupCommitStorage>();
  auto store = std::make_unique<PausedApplyStore>();
  auto &paused = *store;
  RaftNodeOptions options;
  options.electionTimeout = 25ms;
  options.tickInterval = 5ms;
  options.snapshotThreshold = 0;
  RaftNode leader(1, {}, storage,
                  std::make_unique<KvStateMachine>(std::move(store)), options);
  leader.setTransport(std::make_shared<InProcessTransport>());
  leader.start();
  REQUIRE(waitUntil([&] { return storage->load().commitIndex == 1; }));

  std::future<cppcache::raft::SubmitResult> first;
  std::future<cppcache::raft::SubmitResult> later;
  struct ReleaseStorage {
    GroupCommitStorage &storage;
    ~ReleaseStorage() { storage.pausePast(std::nullopt); }
  } releaseStorage{*storage};
  storage->pausePast(2);
  {
    struct ReleaseApply {
      PausedApplyStore &store;
      ~ReleaseApply() { store.resume.release(); }
    } releaseApply{paused};
    first = std::async(std::launch::async,
                       [&] { return leader.submit(put("value", 1), 3s); });
    REQUIRE(paused.applying.try_acquire_for(1s));
    CHECK(storage->load().commitIndex == 2);
    later = std::async(std::launch::async, [&] {
      return leader.submit({KvOperation::Erase, "key", "", "eraser", 1}, 3s);
    });
    REQUIRE(storage->waitForSavePast(2) == 3);
    CHECK(first.wait_for(0ms) == std::future_status::timeout);
  }

  REQUIRE(first.wait_for(1s) == std::future_status::ready);
  const auto applied = first.get();
  REQUIRE(applied.status == ClientStatus::Committed);
  REQUIRE(applied.result);
  CHECK(applied.result->applied);
  CHECK(applied.result->value == "value");
  CHECK(later.wait_for(0ms) == std::future_status::timeout);
  CHECK(leader.localRead("key") == "value");

  storage->pausePast(std::nullopt);
  REQUIRE(later.wait_for(1s) == std::future_status::ready);
  CHECK(later.get().status == ClientStatus::Committed);
  CHECK_FALSE(leader.localRead("key"));
}

TEST_CASE("Raft groups concurrent writes into one durable append",
          "[raft][cluster][persistence][regression]") {
  auto storage = std::make_shared<GroupCommitStorage>();
  RaftNodeOptions options;
  options.electionTimeout = 25ms;
  options.tickInterval = 5ms;
  options.snapshotThreshold = 0;
  RaftNode leader(1, {}, storage,
                  std::make_unique<KvStateMachine>(
                      std::make_unique<InMemoryKvStore>()),
                  options);
  leader.setTransport(std::make_shared<InProcessTransport>());
  leader.start();
  REQUIRE(waitUntil([&] { return storage->load().commitIndex == 1; }));

  std::future<cppcache::raft::SubmitResult> first;
  std::future<cppcache::raft::ReadResult> read;
  std::vector<std::future<cppcache::raft::SubmitResult>> responses;
  struct ReleaseStorage {
    GroupCommitStorage &storage;
    ~ReleaseStorage() { storage.pausePast(std::nullopt); }
  } release{*storage};

  storage->pausePast(1);
  first = std::async(std::launch::async, [&] {
    return leader.submit({KvOperation::Put, "first", "seed", "seed", 1}, 3s);
  });
  REQUIRE(storage->waitForSavePast(1) == 2);

  // Queue concurrent writes while the initial save is paused. Distinct
  // clients let the test verify each result independently of admission order.
  for (int i = 0; i < 4; ++i) {
    responses.push_back(std::async(std::launch::async, [&, i] {
      const auto id = std::to_string(i);
      return leader.submit({KvOperation::Put, "key-" + id, "value-" + id,
                            "client-" + id, 1},
                           3s);
    }));
  }
  for (auto &response : responses)
    CHECK(response.wait_for(20ms) == std::future_status::timeout);

  const auto expired =
      leader.submit({KvOperation::Put, "expired", "value", "late", 1}, 20ms);
  CHECK(expired.status == ClientStatus::Timeout);

  // Advance only the initial write, then pause the next save to observe its
  // log before the group has persisted.
  storage->pausePast(2);
  REQUIRE(storage->waitForSavePast(2) >= 4);
  CHECK(storage->load().commitIndex == 2);
  for (auto &response : responses)
    CHECK(response.wait_for(0ms) == std::future_status::timeout);

  storage->pausePast(std::nullopt);
  REQUIRE(first.get().status == ClientStatus::Committed);
  for (std::size_t i = 0; i < responses.size(); ++i) {
    const auto response = responses[i].get();
    const auto id = std::to_string(i);
    CHECK(response.status == ClientStatus::Committed);
    REQUIRE(response.result);
    CHECK(response.result->applied);
    CHECK(response.result->value == "value-" + id);
    CHECK(leader.localRead("key-" + id) == "value-" + id);
  }
  CHECK(storage->load().commitIndex == 2 + responses.size());
  CHECK_FALSE(leader.localRead("expired"));

  const auto committed = storage->load().commitIndex;
  storage->pausePast(committed);
  first = std::async(std::launch::async, [&] {
    return leader.submit({KvOperation::Put, "slow", "value", "slow", 1}, 3s);
  });
  REQUIRE(storage->waitForSavePast(committed) == committed + 1);
  read = std::async(std::launch::async, [&] { return leader.read("first", 500ms); });
  REQUIRE(read.wait_for(1s) == std::future_status::ready);
  const auto result = read.get();
  CHECK(result.status == ClientStatus::Committed);
  CHECK(result.value == "seed");
  storage->pausePast(std::nullopt);
  CHECK(first.get().status == ClientStatus::Committed);
}

TEST_CASE("Raft validates snapshots before changing durable progress",
          "[raft][snapshot][regression]") {
  auto node = std::make_unique<RaftNode>(
      1, std::vector<NodeId>{}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));

  cppcache::storage::KvSnapshot oversized;
  for (std::size_t client = 1; client <= KvStateMachine::kMaxTrackedClients + 1;
       ++client) {
    oversized.clients.emplace(
        "client-" + std::to_string(client),
        cppcache::storage::ClientRequestRecord{1, client});
  }
  oversized.lastApplySequence = oversized.clients.size();
  const auto encoded = cppcache::storage::encodeSnapshot(oversized);

  REQUIRE_THROWS(node->handleInstallSnapshot({1, 2, 5, 1, encoded}));
  REQUIRE(node->currentTerm() == 0);
  REQUIRE(node->commitIndex() == 0);
  REQUIRE_FALSE(node->localRead("key"));
}

TEST_CASE("Raft halts when the state machine rejects an installed snapshot",
          "[raft][snapshot][regression]") {
  RaftNode node(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  const auto put = [](cppcache::raft::Term term, const std::string &key,
                      std::uint64_t request) {
    return cppcache::raft::LogEntry{
        term, {KvOperation::Put, key, "v", "writer", request}};
  };
  REQUIRE(node.handleAppendEntries(
                  {1, 2, 0, 0, {put(1, "k1", 1), put(1, "k2", 2)}, 2})
              .success);

  // Decodes fine, but restore() rejects it: the client record's apply
  // sequence is larger than the snapshot's last apply sequence.
  cppcache::storage::KvSnapshot bad;
  bad.entries.emplace("from-snapshot", "1");
  bad.clients.emplace("writer", cppcache::storage::ClientRequestRecord{9, 5});
  bad.lastApplySequence = 1;
  REQUIRE_THROWS(node.handleInstallSnapshot(
      {1, 2, 10, 1, cppcache::storage::encodeSnapshot(bad)}));

  // The core already advanced to the snapshot, so the node must not keep
  // answering with a state machine that never received it.
  REQUIRE_THROWS(
      node.handleAppendEntries({1, 2, 10, 1, {put(1, "k11", 11)}, 11}));
}

TEST_CASE("Raft submit reports NotLeader when its entry was overwritten",
          "[raft][cluster][regression]") {
  RaftNodeOptions options;
  options.electionTimeout = 20ms;
  options.heartbeatInterval = 10ms;
  options.tickInterval = 1ms;
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftNode node(
      1, {2, 3}, storage,
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  node.setTransport(std::make_shared<VoteOnlyTransport>());
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }));

  cppcache::raft::SubmitResult result;
  std::thread client([&] {
    result = node.submit({KvOperation::Put, "lost", "x", "client-a", 1}, 3s);
  });
  REQUIRE(waitUntil([&] { return storage->load().log.size() == 2; }));

  // A new leader overwrites the client's entry and commits its own.
  const auto newTerm = node.currentTerm() + 1;
  const auto response = node.handleAppendEntries(
      {newTerm,
       2,
       0,
       0,
       {{newTerm, {KvOperation::NoOp, "", "", "", 0}},
        {newTerm, {KvOperation::Put, "other", "y", "client-b", 1}}},
       2});
  REQUIRE(response.success);
  client.join();

  REQUIRE(result.status == ClientStatus::NotLeader);
  REQUIRE_FALSE(node.localRead("lost"));
  REQUIRE(node.localRead("other") == "y");
}

TEST_CASE("Raft submit does not return another request's result at a "
          "reused log index",
          "[raft][cluster][regression]") {
  RaftNodeOptions options;
  options.electionTimeout = 20ms;
  options.heartbeatInterval = 10s; // the test drives replication itself
  options.tickInterval = 1ms;
  auto storage = std::make_shared<MemoryRaftStorage>();
  auto transport = std::make_shared<GateTransport>();
  RaftNode node(
      1, {2, 3}, storage,
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  node.setTransport(transport);
  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }));
  const auto firstTerm = node.currentTerm();

  // A filler entry so that X lands on index 3 (no-op at 1, filler at 2).
  (void)node.submit({KvOperation::Put, "filler", "f", "client-f", 1}, 30ms);

  transport->mode = GateTransport::Mode::Block;
  cppcache::raft::SubmitResult resultX;
  std::thread submitterX([&] {
    resultX = node.submit({KvOperation::Put, "x", "1", "client-x", 1}, 5s);
  });
  REQUIRE(waitUntil([&] {
    return storage->load().log.size() == 3 && transport->blockedCalls >= 1;
  }));

  // Another leader replaces the whole uncommitted suffix with its no-op.
  const auto secondTerm = firstTerm + 1;
  const auto overwrite = node.handleAppendEntries(
      {secondTerm,
       2,
       0,
       0,
       {{secondTerm, {KvOperation::NoOp, "", "", "", 0}}},
       1});
  REQUIRE(overwrite.success);

  // This node wins the next election and Y lands on the same index as X.
  REQUIRE(waitUntil([&] {
    return node.role() == Role::Leader && node.currentTerm() > secondTerm;
  }));
  cppcache::raft::SubmitResult resultY;
  std::thread submitterY([&] {
    resultY = node.submit({KvOperation::Put, "y", "2", "client-y", 1}, 5s);
  });
  REQUIRE(waitUntil([&] {
    const auto log = storage->load().log;
    return log.size() == 3 && log[2].command.key == "y";
  }));

  transport->mode = GateTransport::Mode::Ack;
  transport->release();
  submitterX.join();
  submitterY.join();
  node.stop();

  REQUIRE(resultX.status == ClientStatus::NotLeader);
  REQUIRE(resultY.status == ClientStatus::Committed);
  REQUIRE_FALSE(node.localRead("x"));
  REQUIRE(node.localRead("y") == "2");
}

TEST_CASE("Raft does not skip committed entries after an apply failure",
          "[raft][cluster][regression]") {
  RaftNode node(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()));
  const cppcache::raft::AppendEntriesRequest request{
      1,
      2,
      0,
      0,
      {{1, {KvOperation::Put, "k1", "v1", "writer", 1}},
       {1, {KvOperation::Put, "k2", "v2", "", 1}}, // apply() rejects this one
       {1, {KvOperation::Put, "k3", "v3", "writer", 2}}},
      3};

  REQUIRE_THROWS(node.handleAppendEntries(request));
  // The leader's retry must not be acknowledged as if everything was applied.
  REQUIRE_THROWS(node.handleAppendEntries(request));
}

TEST_CASE("Raft leader does not serve a read before its own entry commits",
          "[raft][cluster][regression]") {
  RaftNodeOptions options;
  options.electionTimeout = 20ms;
  options.heartbeatInterval = 10s; // the test drives replication itself
  options.tickInterval = 1ms;
  auto transport = std::make_shared<NoOpDroppingTransport>();
  RaftNode node(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);
  node.setTransport(transport);

  // The old leader replicated W here, so W is committed on a majority, but it
  // crashed before this node learned about the commit.
  const std::string big(RaftCore::kMaxAppendBytesPerRequest, 'w');
  const auto appended = node.handleAppendEntries(
      {1, 2, 0, 0, {{1, {KvOperation::Put, "k", big, "writer", 1}}}, 0});
  REQUIRE(appended.success);

  node.start();
  REQUIRE(waitUntil([&] { return node.role() == Role::Leader; }));

  transport->peerUp = true;
  REQUIRE(node.read("k", 300ms).status != ClientStatus::Committed);

  transport->dropNoOp = false;
  const auto second = node.read("k", 1s);
  node.stop();
  REQUIRE(second.status == ClientStatus::Committed);
  REQUIRE(second.value);
  REQUIRE(second.value->size() == RaftCore::kMaxAppendBytesPerRequest);
}

TEST_CASE("Raft ignores a snapshot older than the applied index",
          "[raft][cluster][snapshot][regression]") {
  RaftNodeOptions options;
  options.snapshotThreshold = 10;
  RaftNode node(
      1, {2, 3}, std::make_shared<MemoryRaftStorage>(),
      std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
      options);

  const auto entry = [](std::uint64_t i, cppcache::raft::Term term) {
    return cppcache::raft::LogEntry{term,
                                    {KvOperation::Put, "k" + std::to_string(i),
                                     "v" + std::to_string(i), "writer", i}};
  };
  std::vector<cppcache::raft::LogEntry> first;
  for (std::uint64_t i = 1; i <= 10; ++i)
    first.push_back(entry(i, 1));
  REQUIRE(node.handleAppendEntries({1, 2, 0, 0, first, 10}).success);

  std::vector<cppcache::raft::LogEntry> second;
  for (std::uint64_t i = 11; i <= 16; ++i)
    second.push_back(entry(i, 1));
  REQUIRE(node.handleAppendEntries({1, 2, 10, 1, second, 16}).success);
  REQUIRE(node.localRead("k16") == "v16");

  KvStateMachine reference(std::make_unique<InMemoryKvStore>());
  for (std::uint64_t i = 1; i <= 13; ++i)
    reference.apply(entry(i, 1).command);
  const auto bytes = cppcache::storage::encodeSnapshot(reference.snapshot());
  REQUIRE(node.handleInstallSnapshot({2, 3, 13, 1, bytes}).success);

  for (std::uint64_t i = 13; i <= 16; ++i) {
    REQUIRE(node.localRead("k" + std::to_string(i)) == "v" + std::to_string(i));
  }
  REQUIRE(node.handleAppendEntries({2, 3, 16, 1, {entry(17, 2)}, 17}).success);
  REQUIRE(node.localRead("k17") == "v17");
}

// Storage whose save() can be switched to fail, simulating a dying disk.
class SwitchableStorage final : public cppcache::raft::IRaftStorage {
public:
  cppcache::raft::PersistedRaftState load() const override {
    return inner_.load();
  }
  void save(const cppcache::raft::PersistedRaftState &state) override {
    if (fail)
      throw std::runtime_error("injected disk failure");
    inner_.save(state);
  }
  std::atomic<bool> fail{false};

private:
  MemoryRaftStorage inner_;
};

TEST_CASE("In-process transport keeps a failing peer from killing callers",
          "[raft][cluster][regression]") {
  auto transport = std::make_shared<InProcessTransport>();
  auto flaky = std::make_shared<SwitchableStorage>();
  std::map<NodeId, std::unique_ptr<RaftNode>> nodes;
  for (NodeId id = 1; id <= 3; ++id) {
    std::vector<NodeId> peers;
    for (NodeId peer = 1; peer <= 3; ++peer)
      if (peer != id)
        peers.push_back(peer);
    RaftNodeOptions options;
    options.electionTimeout = id == 1 ? 50ms : (id == 2 ? 300ms : 3000ms);
    options.heartbeatInterval = 20ms;
    options.tickInterval = 2ms;
    std::shared_ptr<cppcache::raft::IRaftStorage> storage;
    if (id == 3)
      storage = flaky;
    else
      storage = std::make_shared<MemoryRaftStorage>();
    nodes[id] = std::make_unique<RaftNode>(
        id, peers, storage,
        std::make_unique<KvStateMachine>(std::make_unique<InMemoryKvStore>()),
        options);
    nodes[id]->setTransport(transport);
    transport->registerNode(id, nodes[id].get());
  }
  for (auto &[id, node] : nodes)
    node->start();
  REQUIRE(waitUntil([&] { return nodes[1]->role() == Role::Leader; }));
  REQUIRE(
      nodes[1]->submit({KvOperation::Put, "a", "1", "client", 1}, 2s).status ==
      ClientStatus::Committed);

  flaky->fail = true; // node 3's disk starts failing
  cppcache::raft::SubmitResult second;
  REQUIRE_NOTHROW(
      second = nodes[1]->submit({KvOperation::Put, "b", "2", "client", 2}, 2s));
  REQUIRE(second.status == ClientStatus::Committed);
  std::this_thread::sleep_for(200ms);
  REQUIRE_FALSE(nodes[1]->workerFailure());
  REQUIRE_FALSE(nodes[2]->workerFailure());

  for (auto &[id, node] : nodes)
    node->stop();
  for (auto &[id, node] : nodes)
    transport->unregisterNode(id);
}

TEST_CASE("KV command and snapshot codecs reject ambiguity", "[raft][codec]") {
  const KvCommand original{KvOperation::Append, std::string("a\0key", 5),
                           std::string("value\0data", 10), "client", 42};
  const auto encodedCommand = cppcache::storage::encodeCommand(original);
  const auto decodedCommand = cppcache::storage::decodeCommand(encodedCommand);
  REQUIRE(decodedCommand.operation == original.operation);
  REQUIRE(decodedCommand.key == original.key);
  REQUIRE(decodedCommand.value == original.value);
  REQUIRE(decodedCommand.clientId == original.clientId);
  REQUIRE(decodedCommand.requestId == original.requestId);

  cppcache::storage::KvSnapshot snapshot;
  snapshot.entries.emplace("key", "value");
  snapshot.clients.emplace("client",
                           cppcache::storage::ClientRequestRecord{42, 1});
  snapshot.lastApplySequence = 1;
  const auto decodedSnapshot = cppcache::storage::decodeSnapshot(
      cppcache::storage::encodeSnapshot(snapshot));
  REQUIRE(decodedSnapshot.entries == snapshot.entries);
  REQUIRE(decodedSnapshot.clients == snapshot.clients);
  REQUIRE(decodedSnapshot.lastApplySequence == snapshot.lastApplySequence);
  REQUIRE_THROWS(cppcache::storage::decodeCommand("truncated"));
}
