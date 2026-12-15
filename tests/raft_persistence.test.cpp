#include <catch2/catch_test_macros.hpp>

#include "raft/FileRaftStorage.h"
#include "raft/IRaftStorage.h"
#include "raft/InProcessTransport.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftNode.h"
#include "raft_test_support.h"
#include "storage/KvCodec.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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
using cppcache::storage::InMemoryKvStore;
using cppcache::storage::KvOperation;
using cppcache::storage::KvStateMachine;
using raft_test::makeInMemoryStateMachine;
using raft_test::put;
using raft_test::waitUntil;

namespace {

class FailingStorage final : public cppcache::raft::IRaftStorage {
public:
  bool requiresBackgroundWriter() const noexcept override { return false; }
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
  std::atomic<bool> dropAppends{false};
  std::atomic<int> droppedAppends{0};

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
        return cppcache::raft::RequestVoteResponse{
            delayedReplyTerm_.value_or(request.term), !delayedReplyTerm_};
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
    if (dropAppends.load()) {
      ++droppedAppends;
      return std::nullopt;
    }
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

  void releaseDelayedVote(
      std::optional<cppcache::raft::Term> replyTerm = std::nullopt) {
    {
      std::lock_guard<std::mutex> lock(voteMutex_);
      delayedReplyTerm_ = replyTerm;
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
  std::optional<cppcache::raft::Term> delayedReplyTerm_;
  bool releaseVote_{false};
  bool returningReply_{false};
};

struct ResumeStorageAndVote {
  PausedStorage &storage;
  ObservedFollowerTransport &transport;
  ~ResumeStorageAndVote() {
    storage.release();
    transport.releaseDelayedVote();
  }
};

struct ResumeGroupSaves {
  GroupCommitStorage &storage;
  ~ResumeGroupSaves() { storage.pausePast(std::nullopt); }
};

struct ResumeApply {
  PausedApplyStore &store;
  ~ResumeApply() { store.resume.release(); }
};

} // namespace

TEST_CASE("File Raft storage creates nested directories and preserves valid state",
          "[raft][persistence][regression]") {
  const raft_test::TemporaryRaftStateFile temporary("cpp-cache-raft-nested-");
  struct RemoveTree {
    const std::filesystem::path &root;
    ~RemoveTree() {
      std::error_code error;
      std::filesystem::remove_all(root, error);
    }
  } cleanup{temporary.path};
  const auto path = temporary.path / "nested" / "state";
  cppcache::raft::FileRaftStorage storage(path);
  cppcache::raft::PersistedRaftState state;
  state.currentTerm = 2;
  storage.save(state);
  CHECK(cppcache::raft::FileRaftStorage(path).load().currentTerm == 2);

  state.commitIndex = 1;
  REQUIRE_THROWS(storage.save(state));
  CHECK(storage.load().currentTerm == 2);
  CHECK(storage.load().commitIndex == 0);
}

TEST_CASE("File Raft storage rejects invalid flags, sizes, and trailing bytes",
          "[raft][persistence][regression]") {
  const raft_test::TemporaryRaftStateFile temporary("cpp-cache-raft-format-");
  cppcache::raft::FileRaftStorage storage(temporary.path);
  cppcache::raft::PersistedRaftState state;
  state.currentTerm = 1;

  SECTION("invalid vote marker") {
    state.votedFor = 1;
    storage.save(state);
    std::fstream file(temporary.path, std::ios::in | std::ios::out |
                                         std::ios::binary);
    file.seekp(16); // Magic and current term precede the flag.
    file.put(2);
    REQUIRE(file.good());
  }
  SECTION("unread trailing byte") {
    storage.save(state);
    std::ofstream file(temporary.path, std::ios::app | std::ios::binary);
    file.put(1);
    REQUIRE(file.good());
  }
  SECTION("entries promised beyond the remaining file") {
    storage.save(state);
    std::fstream file(temporary.path, std::ios::in | std::ios::out |
                                         std::ios::binary);
    file.seekp(49); // Entry count of the empty state image.
    file.write("\0\0\0\0\0\x0f\x42\x40", 8);
    REQUIRE(file.good());
  }
  REQUIRE_THROWS(storage.load());
}

TEST_CASE("Raft rejects a restarted KV snapshot with missing payload",
          "[raft][snapshot][persistence][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  cppcache::raft::PersistedRaftState state;
  state.currentTerm = 1;
  state.snapshotIndex = 1;
  state.snapshotTerm = 1;
  state.commitIndex = 1;
  storage->save(state);
  REQUIRE_THROWS_AS(RaftNode(1, {}, storage, makeInMemoryStateMachine()),
                    std::runtime_error);
}

TEST_CASE("Raft validates snapshots before changing durable progress",
          "[raft][snapshot][regression]") {
  const raft_test::TemporaryRaftStateFile stateFile("cpp-cache-raft-invalid-");
  auto storage =
      std::make_shared<cppcache::raft::FileRaftStorage>(stateFile.path);
  cppcache::storage::KvSnapshot snapshot;
  snapshot.entries.emplace("key", "invalid");
  SECTION("too many client records") {
    for (std::size_t client = 1;
         client <= KvStateMachine::kMaxTrackedClients + 1; ++client) {
      snapshot.clients.emplace(
          "client-" + std::to_string(client),
          cppcache::storage::ClientRequestRecord{1, client});
    }
    snapshot.lastApplySequence = snapshot.clients.size();
  }
  SECTION("a client sequence exceeds the snapshot sequence") {
    snapshot.clients.emplace("writer",
                             cppcache::storage::ClientRequestRecord{9, 5});
    snapshot.lastApplySequence = 1;
  }
  const auto encoded = cppcache::storage::encodeSnapshot(snapshot);
  {
    RaftNode node(1, {2}, storage, makeInMemoryStateMachine());
    REQUIRE(node.handleAppendEntries({1, 2, 0, 0, {{1, put("before", 1)}}, 1})
                .success);
    REQUIRE_THROWS(node.handleInstallSnapshot({2, 2, 5, 2, encoded}));
    CHECK(node.currentTerm() == 1);
    CHECK(node.localRead("key") == "before");

    const auto persisted = storage->load();
    CHECK(persisted.currentTerm == 1);
    CHECK(persisted.snapshotIndex == 0);
    CHECK(persisted.commitIndex == 1);
    REQUIRE(persisted.log.size() == 1);
    CHECK(persisted.log.front().command.value == "before");
  }

  RaftNode restarted(1, {2}, storage, makeInMemoryStateMachine());
  CHECK(restarted.localRead("key") == "before");
  REQUIRE(restarted.handleAppendEntries({2, 2, 1, 1, {{2, put("after", 2)}}, 2})
              .success);
  CHECK(restarted.localRead("key") == "after");
}

TEST_CASE("Raft replays a committed log that cannot fit in a snapshot",
          "[raft][snapshot][persistence][regression]") {
  const raft_test::TemporaryRaftStateFile stateFile(
      "cpp-cache-raft-large-replay-");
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
  RaftNode restarted(2, {1}, storage, makeInMemoryStateMachine(), options);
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

TEST_CASE("Raft worker reports failures and can be restarted safely",
          "[raft][cluster][regression]") {
  RaftNodeOptions options;
  options.electionTimeout = 10ms;
  options.tickInterval = 1ms;
  auto node = std::make_unique<RaftNode>(1, std::vector<NodeId>{},
                                         std::make_shared<FailingStorage>(),
                                         makeInMemoryStateMachine(), options);
  node->setTransport(std::make_shared<InProcessTransport>());

  node->start();
  const auto failure = waitUntil([&] { return node->workerFailure(); }, 500ms);
  REQUIRE(failure == "injected persistence failure");

  node->start();
  // The restarted worker must report that the core halted on the failed save.
  const auto restartFailure =
      waitUntil([&] { return node->workerFailure(); }, 500ms);
  REQUIRE(restartFailure == "raft node halted after a failure; restart the node");

  std::jthread firstStop([&] { node->stop(); });
  std::jthread secondStop([&] { node->stop(); });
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
  RaftNode leader(1, peers, storage, makeInMemoryStateMachine(), options);
  std::future<cppcache::raft::SubmitResult> submission;
  ResumeStorageAndVote release{*storage, *transport};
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

TEST_CASE("Raft makes the election no-op durable before publishing leadership",
          "[raft][cluster][election][persistence][regression]") {
  auto storage = std::make_shared<GroupCommitStorage>();
  auto transport = std::make_shared<ObservedFollowerTransport>(false);
  const RaftNodeOptions options{100ms, 20ms, 5ms, 0};
  RaftNode leader(1, {2}, storage, makeInMemoryStateMachine(), options);
  std::future<cppcache::raft::ReadResult> read;
  ResumeGroupSaves release{*storage};
  // The self-vote has an empty log. Pause the first save that adds an entry.
  storage->pausePast(0);
  leader.setTransport(transport);
  leader.start();
  REQUIRE(storage->waitForSavePast(0) == 1);

  CHECK(leader.role() == Role::Candidate);
  CHECK_FALSE(leader.leaderId());
  read = std::async(std::launch::async, [&] { return leader.read("key", 50ms); });
  REQUIRE(read.wait_for(500ms) == std::future_status::ready);
  CHECK(read.get().status == ClientStatus::NotLeader);
  CHECK(storage->load().log.empty());

  storage->pausePast(std::nullopt);
  REQUIRE(waitUntil([&] { return leader.commitIndex() == 1; }));
  CHECK(leader.role() == Role::Leader);
  CHECK(leader.leaderId() == 1);
  CHECK(leader.read("key", 1s).status == ClientStatus::Committed);
}

TEST_CASE("Raft cancels a pending read on a newer vote term while disk is busy",
          "[raft][cluster][election][persistence][regression]") {
  const auto storage = std::make_shared<PausedStorage>();
  const auto transport = std::make_shared<ObservedFollowerTransport>(true);
  const RaftNodeOptions options{100ms, 10s, 5ms, 0};
  RaftNode leader(1, {2, 3}, storage, makeInMemoryStateMachine(), options);
  std::future<cppcache::raft::SubmitResult> submission;
  std::future<cppcache::raft::ReadResult> read;
  ResumeStorageAndVote release{*storage, *transport};
  leader.setTransport(transport);
  leader.start();
  REQUIRE(waitUntil([&] { return storage->load().commitIndex == 1; }));
  REQUIRE(leader.read("key", 1s).status == ClientStatus::Committed);
  const auto electedTerm = leader.currentTerm();

  storage->pauseAt(PausedStorage::Stage::Append);
  submission = std::async(std::launch::async,
                          [&] { return leader.submit(put("value", 1), 3s); });
  REQUIRE(storage->waitForPause(1s));

  transport->dropAppends.store(true);
  read = std::async(std::launch::async, [&] { return leader.read("key", 2s); });
  // A pending or in-flight heartbeat can account for the first drops.
  // Further rounds come from the read, since the write is still on disk.
  REQUIRE(waitUntil([&] { return transport->droppedAppends >= 4; }, 1s));

  const auto higherTerm = electedTerm + 1;
  transport->releaseDelayedVote(higherTerm);
  REQUIRE(waitUntil([&] { return leader.role() == Role::Follower; }, 1s));
  CHECK(leader.currentTerm() == electedTerm);
  REQUIRE(read.wait_for(500ms) == std::future_status::ready);
  CHECK(read.get().status == ClientStatus::NotLeader);
  const auto persisted = storage->load();
  CHECK(persisted.currentTerm == electedTerm);
  CHECK(persisted.log.size() == 1);

  storage->release();
  REQUIRE(waitUntil([&] { return storage->load().currentTerm >= higherTerm; }));
  CHECK(submission.get().status != ClientStatus::Committed);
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

TEST_CASE("Raft skips expired writes waiting behind an earlier save",
          "[raft][cluster][persistence][regression]") {
  auto storage = std::make_shared<PausedStorage>();
  auto transport = std::make_shared<ObservedFollowerTransport>(false);
  const RaftNodeOptions options{100ms, 20ms, 5ms, 0};
  RaftNode leader(1, {2}, storage, makeInMemoryStateMachine(), options);
  std::future<cppcache::raft::SubmitResult> first;
  ResumeStorageAndVote release{*storage, *transport};
  leader.setTransport(transport);
  leader.start();
  REQUIRE(waitUntil([&] { return leader.commitIndex() == 1; }));

  storage->pauseAt(PausedStorage::Stage::Commit);
  first = std::async(std::launch::async,
                     [&] { return leader.submit(put("before", 1), 3s); });
  REQUIRE(storage->waitForPause(1s));
  CHECK(leader.submit(put("expired", 2), 150ms).status == ClientStatus::Timeout);
  CHECK(storage->load().commitIndex == 1);

  storage->release();
  REQUIRE(first.get().status == ClientStatus::Committed);
  REQUIRE(leader.submit(put("after", 3), 2s).status == ClientStatus::Committed);
  CHECK(leader.localRead("key") == "after");
  CHECK(storage->load().log.size() == 3); // The no-op and two live writes.
}

TEST_CASE("Raft rejects invalid and already expired native writes before append",
          "[raft][cluster][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  const RaftNodeOptions options{20ms, 10ms, 2ms, 0};
  RaftNode leader(1, {}, storage, makeInMemoryStateMachine(), options);
  leader.setTransport(std::make_shared<InProcessTransport>());
  leader.start();
  REQUIRE(waitUntil([&] { return leader.commitIndex() == 1; }));

  auto command = put("value", 1);
  SECTION("unknown KV operation") {
    auto invalid = command;
    invalid.operation = static_cast<KvOperation>(256);
    REQUIRE_THROWS_AS(leader.submit(invalid, 1s), std::invalid_argument);
  }
  SECTION("zero remaining time") {
    CHECK(leader.submit(command, 0ms).status == ClientStatus::Timeout);
  }
  CHECK(storage->load().log.size() == 1);
  CHECK_FALSE(leader.localRead("key"));
  const auto accepted = leader.submit(command, 1s);
  REQUIRE(accepted.status == ClientStatus::Committed);
  REQUIRE(accepted.result);
  CHECK(accepted.result->applied);
}

TEST_CASE("File-backed Raft rejects oversized fields before queuing a write",
          "[raft][cluster][persistence][regression]") {
  const raft_test::TemporaryRaftStateFile file("cpp-cache-raft-admission-");
  auto storage = std::make_shared<cppcache::raft::FileRaftStorage>(file.path);
  {
    const RaftNodeOptions options{20ms, 10ms, 2ms, 0};
    RaftNode leader(1, {}, storage, makeInMemoryStateMachine(), options);
    leader.setTransport(std::make_shared<InProcessTransport>());
    leader.start();
    REQUIRE(waitUntil([&] { return leader.commitIndex() == 1; }));

    auto command = put(std::string(64u * 1024 * 1024 + 1, 'x'), 1);
    REQUIRE_THROWS_AS(leader.submit(command, 2s), std::invalid_argument);
    command.value.swap(command.key);
    REQUIRE_THROWS_AS(leader.submit(command, 2s), std::invalid_argument);
    command.key.swap(command.clientId);
    REQUIRE_THROWS_AS(leader.submit(command, 2s), std::invalid_argument);
    CHECK(storage->load().log.size() == 1);
    CHECK_FALSE(leader.workerFailure());

    const auto accepted = leader.submit(put("after", 1), 2s);
    REQUIRE(accepted.status == ClientStatus::Committed);
    REQUIRE(accepted.result);
    CHECK(accepted.result->applied);
  }
  RaftNode restarted(1, {}, storage, makeInMemoryStateMachine());
  CHECK(restarted.commitIndex() == 2);
  CHECK(restarted.localRead("key") == "after");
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
    ResumeApply release{paused};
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
  ResumeGroupSaves releaseStorage{*storage};
  storage->pausePast(2);
  {
    ResumeApply releaseApply{paused};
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
  RaftNode leader(1, {}, storage, makeInMemoryStateMachine(), options);
  leader.setTransport(std::make_shared<InProcessTransport>());
  leader.start();
  REQUIRE(waitUntil([&] { return storage->load().commitIndex == 1; }));

  std::future<cppcache::raft::SubmitResult> first;
  std::future<cppcache::raft::ReadResult> read;
  std::vector<std::future<cppcache::raft::SubmitResult>> responses;
  ResumeGroupSaves release{*storage};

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
