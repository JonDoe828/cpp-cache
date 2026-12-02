#include <catch2/catch_test_macros.hpp>

#include "raft/FileRaftStorage.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftCore.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

using cppcache::raft::AppendEntriesRequest;
using cppcache::raft::FileRaftStorage;
using cppcache::raft::LogEntry;
using cppcache::raft::MemoryRaftStorage;
using cppcache::raft::PersistedRaftState;
using cppcache::raft::RaftCore;
using cppcache::raft::Role;
using cppcache::storage::KvCommand;
using cppcache::storage::KvOperation;

namespace {

class CountingStorage final : public cppcache::raft::IRaftStorage {
public:
  PersistedRaftState load() const override { return state; }

  void save(const PersistedRaftState &newState) override {
    state = newState;
    ++saveCount;
  }

  PersistedRaftState state;
  std::size_t saveCount{0};
};

class SwitchableStorage final : public cppcache::raft::IRaftStorage {
public:
  PersistedRaftState load() const override { return state; }

  void save(const PersistedRaftState &newState) override {
    if (fail)
      throw std::runtime_error("injected save failure");
    state = newState;
  }

  PersistedRaftState state;
  bool fail{false};
};

KvCommand command(std::string value, std::uint64_t requestId = 1) {
  return {KvOperation::Put, "key", std::move(value), "client", requestId};
}

void elect(RaftCore &candidate, RaftCore &voter, std::uint32_t voterId) {
  const auto request = candidate.startElection();
  const auto response = voter.handleRequestVote(request);
  REQUIRE(response.voteGranted);
  REQUIRE(candidate.recordVote(voterId, response));
  REQUIRE(candidate.role() == Role::Leader);
}

} // namespace

TEST_CASE("Raft elects a leader with a majority vote", "[raft][election]") {
  RaftCore first(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  RaftCore second(2, {1, 3}, std::make_shared<MemoryRaftStorage>());

  elect(first, second, 2);
  REQUIRE(first.currentTerm() == 1);
  REQUIRE(first.leaderId() == 1);
  REQUIRE(second.role() == Role::Follower);
}

TEST_CASE("Raft grants at most one vote per term", "[raft][election]") {
  RaftCore voter(3, {1, 2}, std::make_shared<MemoryRaftStorage>());
  const auto firstVote = voter.handleRequestVote({1, 1, 0, 0});
  const auto secondVote = voter.handleRequestVote({1, 2, 0, 0});

  REQUIRE(firstVote.voteGranted);
  REQUIRE_FALSE(secondVote.voteGranted);
}

TEST_CASE("Raft commits an entry only after majority replication",
          "[raft][replication]") {
  RaftCore leader(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  elect(leader, follower, 2);

  const auto appended = leader.append(command("value"));
  REQUIRE(appended);
  REQUIRE(appended->index == 2);
  REQUIRE(leader.commitIndex() == 0);

  auto request = leader.makeAppendEntries(2);
  REQUIRE(request);
  auto response = follower.handleAppendEntries(*request);
  REQUIRE_FALSE(response.success);
  leader.recordAppendEntriesResponse(2, *request, response);

  request = leader.makeAppendEntries(2);
  REQUIRE(request);
  response = follower.handleAppendEntries(*request);
  REQUIRE(response.success);
  leader.recordAppendEntriesResponse(2, *request, response);
  REQUIRE(leader.commitIndex() == 2);

  const auto heartbeat = leader.makeAppendEntries(2);
  REQUIRE(heartbeat);
  REQUIRE(heartbeat->entries.empty());
  REQUIRE(follower.handleAppendEntries(*heartbeat).success);

  const auto leaderCommitted = leader.takeCommitted();
  const auto followerCommitted = follower.takeCommitted();
  REQUIRE(leaderCommitted.size() == 2);
  REQUIRE(followerCommitted.size() == 2);
  REQUIRE(leaderCommitted.back().command.value == "value");
  REQUIRE(followerCommitted.back().command.value == "value");
}

TEST_CASE("Raft advances commit to the current-term majority match",
          "[raft][replication]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  PersistedRaftState previous;
  previous.currentTerm = 1;
  previous.log.push_back({1, command("previous term")});
  storage->save(previous);

  RaftCore leader(1, {2, 3, 4}, storage);
  const auto election = leader.startElection();
  REQUIRE_FALSE(leader.recordVote(2, {election.term, true}));
  REQUIRE(leader.recordVote(3, {election.term, true}));
  REQUIRE(leader.append(command("first", 2)));
  REQUIRE(leader.append(command("second", 3)));
  REQUIRE(leader.lastLogIndex() == 4);

  const auto acknowledge = [&](std::uint32_t peer, std::uint64_t index) {
    const auto term = index == 1 ? previous.currentTerm : election.term;
    return leader.recordAppendEntriesResponse(
        peer, {election.term, 1, index, term, {}, 0},
        {election.term, true, index, index + 1});
  };
  REQUIRE_FALSE(acknowledge(2, 4));
  REQUIRE_FALSE(acknowledge(9, 4)); // Outside the configured voters.
  REQUIRE_FALSE(acknowledge(3, 1)); // A majority matches only the old term.
  REQUIRE(leader.commitIndex() == 0);
  REQUIRE(acknowledge(3, 3));
  REQUIRE(leader.commitIndex() == 3);
  REQUIRE(acknowledge(4, 4));
  REQUIRE(leader.commitIndex() == 4);
}

TEST_CASE("Raft ignores replication hints from a previous leadership term",
          "[raft][replication][regression]") {
  RaftCore first(1, {2, 3, 4, 5}, std::make_shared<MemoryRaftStorage>());
  RaftCore peer(2, {1, 3, 4, 5}, std::make_shared<MemoryRaftStorage>());
  RaftCore replacement(3, {1, 2, 4, 5}, std::make_shared<MemoryRaftStorage>());
  RaftCore fourth(4, {1, 2, 3, 5}, std::make_shared<MemoryRaftStorage>());
  RaftCore fifth(5, {1, 2, 3, 4}, std::make_shared<MemoryRaftStorage>());

  const auto firstElection = first.startElection();
  first.recordVote(2, peer.handleRequestVote(firstElection));
  REQUIRE(first.recordVote(3, replacement.handleRequestVote(firstElection)));
  for (std::uint64_t id = 1; id <= 4; ++id)
    REQUIRE(first.append(command("uncommitted", id)));

  auto probe = first.makeAppendEntries(2);
  REQUIRE(probe);
  first.recordAppendEntriesResponse(2, *probe, peer.handleAppendEntries(*probe));
  const auto suffix = first.makeAppendEntries(2);
  REQUIRE(suffix);
  const auto accepted = peer.handleAppendEntries(*suffix);
  REQUIRE(accepted.success);
  first.recordAppendEntriesResponse(2, *suffix, accepted);
  const auto oldRequest = first.makeAppendEntries(2);
  REQUIRE(oldRequest);

  // The other three nodes elect a leader without the uncommitted suffix.
  const auto replacementElection = replacement.startElection();
  replacement.recordVote(4, fourth.handleRequestVote(replacementElection));
  REQUIRE(replacement.recordVote(5, fifth.handleRequestVote(replacementElection)));
  probe = replacement.makeAppendEntries(1);
  REQUIRE(probe);
  replacement.recordAppendEntriesResponse(1, *probe,
                                          first.handleAppendEntries(*probe));
  const auto shorterLog = replacement.makeAppendEntries(1);
  REQUIRE(shorterLog);
  REQUIRE(first.handleAppendEntries(*shorterLog).success);

  const auto newElection = first.startElection();
  first.recordVote(2, peer.handleRequestVote(newElection));
  REQUIRE(first.recordVote(3, replacement.handleRequestVote(newElection)));
  const auto currentRequest = first.makeAppendEntries(2);
  REQUIRE(currentRequest);

  const auto delayed = peer.handleAppendEntries(*oldRequest);
  REQUIRE_FALSE(delayed.success);
  REQUIRE(delayed.term == newElection.term);
  REQUIRE(delayed.nextIndexHint > first.lastLogIndex() + 1);
  first.recordAppendEntriesResponse(2, *oldRequest, delayed);

  const auto nextRequest = first.makeAppendEntries(2);
  REQUIRE(nextRequest);
  REQUIRE(nextRequest->previousLogIndex == currentRequest->previousLogIndex);

  const auto higherTerm = peer.startElection().term;
  first.recordAppendEntriesResponse(2, *oldRequest,
                                    peer.handleAppendEntries(*oldRequest));
  REQUIRE(first.currentTerm() == higherTerm);
  REQUIRE(first.role() == Role::Follower);
}

TEST_CASE("Raft does not build replication requests after leader step-down",
          "[raft][regression]") {
  RaftCore node(1, {}, std::make_shared<MemoryRaftStorage>());
  node.startElection();
  REQUIRE(node.role() == Role::Leader);

  node.handleRequestVote({node.currentTerm() + 1, 2, 0, 0});
  REQUIRE(node.role() == Role::Follower);
  REQUIRE_FALSE(node.makeAppendEntries(2));
  REQUIRE_FALSE(node.makeInstallSnapshot(2));
}

TEST_CASE("Raft splits AppendEntries into bounded batches",
          "[raft][replication]") {
  RaftCore leader(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  elect(leader, follower, 2);

  const std::size_t limit = RaftCore::kMaxAppendEntriesPerRequest;
  for (std::uint64_t request = 1; request <= limit + 10; ++request)
    REQUIRE(leader.append(command("v", request)));
  const auto lastIndex = leader.lastLogIndex();

  // Index 1 is the leader's no-op; the first probe is rejected and moves
  // nextIndex back to the start of the log.
  const auto firstProbe = leader.makeAppendEntries(2);
  REQUIRE(firstProbe);
  auto response = follower.handleAppendEntries(*firstProbe);
  REQUIRE_FALSE(response.success);
  leader.recordAppendEntriesResponse(2, *firstProbe, response);

  for (std::size_t batch = 0; batch < 2; ++batch) {
    REQUIRE(follower.lastLogIndex() < lastIndex);
    const auto request = leader.makeAppendEntries(2);
    REQUIRE(request);
    REQUIRE(!request->entries.empty());
    REQUIRE(request->entries.size() <= limit);
    response = follower.handleAppendEntries(*request);
    REQUIRE(response.success);
    leader.recordAppendEntriesResponse(2, *request, response);
  }
  REQUIRE(follower.lastLogIndex() == lastIndex);
  REQUIRE(leader.commitIndex() == lastIndex);
}

TEST_CASE("Raft AppendEntries batches respect the byte budget",
          "[raft][replication]") {
  RaftCore leader(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  elect(leader, follower, 2);

  const std::string large(RaftCore::kMaxAppendBytesPerRequest, 'x');
  REQUIRE(leader.append(command(large, 1)));
  REQUIRE(leader.append(command(large, 2)));

  const auto firstProbe = leader.makeAppendEntries(2);
  REQUIRE(firstProbe);
  auto response = follower.handleAppendEntries(*firstProbe);
  REQUIRE_FALSE(response.success);
  leader.recordAppendEntriesResponse(2, *firstProbe, response);

  // The no-op fits, then the oversized entry would exceed the budget.
  auto request = leader.makeAppendEntries(2);
  REQUIRE(request);
  REQUIRE(request->entries.size() == 1);
  leader.recordAppendEntriesResponse(2, *request,
                                     follower.handleAppendEntries(*request));

  // An entry larger than the whole budget is still sent on its own.
  request = leader.makeAppendEntries(2);
  REQUIRE(request);
  REQUIRE(request->entries.size() == 1);
  REQUIRE(request->entries.front().command.value.size() == large.size());
}

TEST_CASE("Raft follower does not persist unchanged heartbeats",
          "[raft][persistence][regression]") {
  auto storage = std::make_shared<CountingStorage>();
  RaftCore follower(2, {1}, storage);
  const AppendEntriesRequest heartbeat{1, 1, 0, 0, {}, 0};

  REQUIRE(follower.handleAppendEntries(heartbeat).success);
  const std::size_t savesAfterNewTerm = storage->saveCount;
  REQUIRE(savesAfterNewTerm == 1);
  for (int heartbeatIndex = 0; heartbeatIndex < 20; ++heartbeatIndex)
    REQUIRE(follower.handleAppendEntries(heartbeat).success);
  REQUIRE(storage->saveCount == savesAfterNewTerm);
}

TEST_CASE("Raft repairs a conflicting follower suffix", "[raft][replication]") {
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  AppendEntriesRequest oldLeader{1, 1, 0, 0, {LogEntry{1, command("old")}}, 0};
  REQUIRE(follower.handleAppendEntries(oldLeader).success);

  AppendEntriesRequest newLeader{2, 3, 0, 0, {LogEntry{2, command("new")}}, 1};
  REQUIRE(follower.handleAppendEntries(newLeader).success);
  const auto committed = follower.takeCommitted();
  REQUIRE(committed.size() == 1);
  REQUIRE(committed.front().command.value == "new");
  REQUIRE(follower.currentTerm() == 2);
}

TEST_CASE("Raft rejects an append batch whose next index would overflow",
          "[raft][replication][boundary]") {
  using cppcache::raft::LogIndex;
  constexpr auto maxIndex = std::numeric_limits<LogIndex>::max();
  for (const auto snapshotIndex : {maxIndex - 1, maxIndex}) {
    auto storage = std::make_shared<MemoryRaftStorage>();
    PersistedRaftState saved;
    saved.currentTerm = 1;
    saved.snapshotIndex = snapshotIndex;
    saved.snapshotTerm = 1;
    saved.commitIndex = snapshotIndex;
    storage->save(saved);
    RaftCore follower(2, {1}, storage);

    if (snapshotIndex == maxIndex - 1) {
      const auto heartbeat = follower.handleAppendEntries(
          {1, 1, snapshotIndex, 1, {}, snapshotIndex});
      REQUIRE(heartbeat.success);
      CHECK(heartbeat.nextIndexHint == maxIndex);
    }

    const AppendEntriesRequest overflow{
        2, 1, snapshotIndex, 1, {{2, command("overflow")}}, snapshotIndex};
    REQUIRE_THROWS_AS(follower.handleAppendEntries(overflow),
                      std::invalid_argument);
    CHECK(follower.currentTerm() == 1);
    CHECK(follower.lastLogIndex() == snapshotIndex);
    CHECK(storage->load().log.empty());
  }
}

TEST_CASE("Raft conflict hint stops after the snapshot boundary",
          "[raft][snapshot][replication]") {
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  REQUIRE(follower.handleInstallSnapshot({1, 1, 5, 1, "snapshot"}).success);
  REQUIRE(
      follower
          .handleAppendEntries(
              {1, 1, 5, 1, {{1, command("old")}, {1, command("old", 2)}}, 5})
          .success);

  const auto conflict = follower.handleAppendEntries({2, 3, 7, 2, {}, 5});
  REQUIRE_FALSE(conflict.success);
  REQUIRE(conflict.nextIndexHint == 6);
  REQUIRE(follower.handleAppendEntries({2, 3, 5, 1, {{2, command("new")}}, 6})
              .success);
}

TEST_CASE("Raft follower commits only entries verified by the request",
          "[raft][replication][regression]") {
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  AppendEntriesRequest oldLeader{1,
                                 1,
                                 0,
                                 0,
                                 {LogEntry{1, command("a", 1)},
                                  LogEntry{1, command("stale-b", 2)},
                                  LogEntry{1, command("stale-c", 3)}},
                                 0};
  REQUIRE(follower.handleAppendEntries(oldLeader).success);

  // The new leader has only confirmed index 1 in this request, even though
  // its own commit index is higher. Indices 2..3 may still conflict.
  const AppendEntriesRequest partialBatch{2, 3, 1, 1, {}, 3};
  REQUIRE(follower.handleAppendEntries(partialBatch).success);
  REQUIRE(follower.commitIndex() == 1);

  const auto committed = follower.takeCommitted();
  REQUIRE(committed.size() == 1);
  REQUIRE(committed.front().command.value == "a");
}

TEST_CASE("Raft rejects candidates with stale logs", "[raft][election]") {
  RaftCore voter(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  REQUIRE(
      voter.handleAppendEntries({2, 3, 0, 0, {LogEntry{2, command("new")}}, 0})
          .success);

  const auto response = voter.handleRequestVote({3, 1, 0, 0});
  REQUIRE_FALSE(response.voteGranted);
  REQUIRE(response.term == 3);
}

TEST_CASE("Raft compacts and installs snapshots", "[raft][snapshot]") {
  RaftCore source(1, {}, std::make_shared<MemoryRaftStorage>());
  source.startElection();
  REQUIRE(source.role() == Role::Leader);
  const auto first = source.append(command("one", 1));
  REQUIRE(first);
  REQUIRE(first->index == 2);
  const auto second = source.append(command("two", 2));
  REQUIRE(second);
  REQUIRE(second->index == 3);
  REQUIRE(source.takeCommitted().size() == 3);
  source.compact(3, "snapshot-data");

  RaftCore target(2, {1}, std::make_shared<MemoryRaftStorage>());
  const auto response = target.handleInstallSnapshot(
      {source.currentTerm(), 1, 3, source.currentTerm(), "snapshot-data"});
  REQUIRE(response.success);
  REQUIRE(target.snapshotIndex() == 3);
  REQUIRE(target.snapshot() == "snapshot-data");
}

TEST_CASE("file Raft storage round-trips durable state",
          "[raft][persistence]") {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto path = std::filesystem::temp_directory_path() /
                    ("cpp-cache-raft-" + std::to_string(suffix) + ".bin");

  FileRaftStorage storage(path);
  PersistedRaftState expected;
  expected.currentTerm = 4;
  expected.votedFor = 2;
  expected.snapshotIndex = 7;
  expected.snapshotTerm = 3;
  expected.snapshot = "snapshot";
  expected.commitIndex = 7;
  expected.log.push_back({4, command("value", 9)});
  storage.save(expected);

  std::ifstream rawState(path, std::ios::binary);
  std::string headerAndTerm(16, '\0');
  rawState.read(headerAndTerm.data(),
                static_cast<std::streamsize>(headerAndTerm.size()));
  REQUIRE(headerAndTerm.substr(0, 8) == "CPPRAFT4");
  REQUIRE(headerAndTerm.substr(8, 8) == std::string("\0\0\0\0\0\0\0\4", 8));

  const PersistedRaftState actual = storage.load();
  REQUIRE(actual.currentTerm == expected.currentTerm);
  REQUIRE(actual.votedFor == expected.votedFor);
  REQUIRE(actual.snapshotIndex == expected.snapshotIndex);
  REQUIRE(actual.snapshotTerm == expected.snapshotTerm);
  REQUIRE(actual.snapshot == expected.snapshot);
  REQUIRE(actual.commitIndex == expected.commitIndex);
  REQUIRE(actual.log.size() == 1);
  REQUIRE(actual.log.front().term == 4);
  REQUIRE(actual.log.front().command.value == "value");
  REQUIRE(actual.log.front().command.requestId == 9);

  std::filesystem::remove(path);
}

TEST_CASE("file Raft storage rejects state it cannot load back",
          "[raft][persistence]") {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const auto path = std::filesystem::temp_directory_path() /
                    ("cpp-cache-raft-limit-" + std::to_string(suffix) + ".bin");

  FileRaftStorage storage(path);
  PersistedRaftState valid;
  valid.currentTerm = 7;
  storage.save(valid);

  PersistedRaftState oversized;
  oversized.currentTerm = 8;
  oversized.snapshot.assign(64u * 1024 * 1024 + 1, 'x');
  REQUIRE_THROWS_AS(storage.save(oversized), std::runtime_error);
  REQUIRE(storage.load().currentTerm == 7);

  for (const int operation : {4, 256}) {
    PersistedRaftState invalid;
    invalid.currentTerm = 8;
    auto entry = command("invalid operation");
    entry.operation = static_cast<KvOperation>(operation);
    invalid.log.push_back({8, entry});
    REQUIRE_THROWS_AS(storage.save(invalid), std::runtime_error);
    REQUIRE(storage.load().currentTerm == 7);
  }

  std::filesystem::remove(path);
}

TEST_CASE("Raft replays committed entries after restart",
          "[raft][persistence]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  {
    RaftCore original(1, {}, storage);
    original.startElection();
    const auto appended = original.append(command("durable"));
    REQUIRE(appended);
    REQUIRE(appended->index == 2);
    REQUIRE(original.commitIndex() == 2);
  }

  RaftCore restored(1, {}, storage);
  const auto committed = restored.takeCommitted();
  REQUIRE(committed.size() == 2);
  REQUIRE(committed.back().command.value == "durable");
}

TEST_CASE("Raft follower does not acknowledge entries after a failed save",
          "[raft][persistence][regression]") {
  auto storage = std::make_shared<SwitchableStorage>();
  RaftCore follower(2, {1, 3}, storage);
  const AppendEntriesRequest request{1, 1, 0, 0, {{1, command("v")}}, 0};

  storage->fail = true;
  REQUIRE_THROWS(follower.handleAppendEntries(request));
  REQUIRE_THROWS(follower.handleAppendEntries(request));

  storage->fail = false;
  RaftCore restarted(2, {1, 3}, storage);
  REQUIRE(restarted.lastLogIndex() == 0);
}

TEST_CASE("Raft voter does not grant a vote after a failed save",
          "[raft][persistence][regression]") {
  auto storage = std::make_shared<SwitchableStorage>();
  RaftCore voter(2, {1, 3}, storage);

  storage->fail = true;
  REQUIRE_THROWS(voter.handleRequestVote({5, 1, 0, 0}));
  REQUIRE_THROWS(voter.handleRequestVote({5, 1, 0, 0}));
}
