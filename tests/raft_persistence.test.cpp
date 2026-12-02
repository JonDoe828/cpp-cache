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
using cppcache::storage::InMemoryKvStore;
using cppcache::storage::KvOperation;
using cppcache::storage::KvStateMachine;
using raft_test::makeInMemoryStateMachine;
using raft_test::put;
using raft_test::waitUntil;

namespace {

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

struct ResumeGroupSaves {
  GroupCommitStorage &storage;
  ~ResumeGroupSaves() { storage.pausePast(std::nullopt); }
};

struct ResumeApply {
  PausedApplyStore &store;
  ~ResumeApply() { store.resume.release(); }
};

} // namespace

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
  RaftNode leader(1, peers, storage, makeInMemoryStateMachine(), options);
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
