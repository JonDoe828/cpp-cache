#include <catch2/catch_test_macros.hpp>

#include "raft/FileRaftStorage.h"
#include "raft/MemoryRaftStorage.h"
#include "raft/RaftCore.h"
#include "raft_test_support.h"

#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using cppcache::raft::AppendEntriesRequest;
using cppcache::raft::FileRaftStorage;
using cppcache::raft::LogEntry;
using cppcache::raft::LogIndex;
using cppcache::raft::MemoryRaftStorage;
using cppcache::raft::PersistedRaftState;
using cppcache::raft::RaftCore;
using cppcache::raft::Role;
using cppcache::raft::Term;
using cppcache::storage::KvCommand;
using cppcache::storage::KvOperation;
using raft_test::SwitchableStorage;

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

TEST_CASE("Raft ignores replies from outside the configured membership",
          "[raft][election][regression]") {
  RaftCore node(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  const auto election = node.startElection();
  const auto term = election.term;
  CHECK_FALSE(node.recordVote(9, {term, true}, term));
  REQUIRE(node.role() == Role::Candidate);
  CHECK_FALSE(node.recordVote(9, {term + 1, false}, term));
  CHECK(node.currentTerm() == term);
  REQUIRE(node.recordVote(2, {term, true}, term));

  const auto append = node.makeAppendEntries(2);
  REQUIRE(append);
  CHECK_FALSE(node.recordAppendEntriesResponse(9, *append, {term + 1, false}));
  node.recordInstallSnapshotResponse(9, {term, 1, 0, 0, ""},
                                     {term + 1, false});
  CHECK(node.currentTerm() == term);
  CHECK(node.role() == Role::Leader);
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

TEST_CASE("Raft rejects inconsistent acknowledgements and bounds retry hints",
          "[raft][replication][regression]") {
  RaftCore leader(1, {2, 3}, std::make_shared<MemoryRaftStorage>());
  RaftCore follower(2, {1, 3}, std::make_shared<MemoryRaftStorage>());
  elect(leader, follower, 2);
  const auto heartbeat = leader.makeAppendEntries(2);
  REQUIRE(heartbeat);
  REQUIRE(heartbeat->previousLogIndex == 1);
  REQUIRE(heartbeat->entries.empty());
  REQUIRE(leader.append(command("unsent")));
  const auto term = leader.currentTerm();

  CHECK_FALSE(leader.recordAppendEntriesResponse(
      2, *heartbeat, {term, true, 2, 3}));
  CHECK_FALSE(leader.recordAppendEntriesResponse(
      2, *heartbeat, {term, true, 0, 1}));
  CHECK(leader.commitIndex() == 0);
  REQUIRE(leader.recordAppendEntriesResponse(
      2, *heartbeat, {term, true, 1, 2}));

  const auto append = leader.makeAppendEntries(2);
  REQUIRE(append);
  CHECK_FALSE(leader.recordAppendEntriesResponse(2, *append,
                                                 {term, false, 0, 0}));
  const auto retry = leader.makeAppendEntries(2);
  REQUIRE(retry);
  CHECK(retry->previousLogIndex == 1);

  CHECK_FALSE(leader.recordAppendEntriesResponse(
      2, *retry, {term, false, 0, std::numeric_limits<LogIndex>::max()}));
  REQUIRE(leader.append(command("later", 2)));
  const auto bounded = leader.makeAppendEntries(2);
  REQUIRE(bounded);
  CHECK(bounded->previousLogIndex == 2);
  REQUIRE(bounded->entries.size() == 1);
  CHECK(bounded->entries.front().command.value == "later");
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

TEST_CASE("Raft rejects a conflicting committed log entry",
          "[raft][replication][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftCore follower(2, {1, 3}, storage);
  REQUIRE(follower.handleAppendEntries({1, 1, 0, 0, {{1, command("old")}}, 1})
              .success);

  const auto response =
      follower.handleAppendEntries({2, 3, 0, 0, {{2, command("new")}}, 1});
  CHECK_FALSE(response.success);
  CHECK(response.term == 2);
  CHECK(follower.commitIndex() == 1);
  const auto persisted = storage->load();
  REQUIRE(persisted.log.size() == 1);
  CHECK(persisted.log.front().command.value == "old");
}

TEST_CASE("Raft rejects invalid terms before replacing a log suffix",
          "[raft][replication][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftCore follower(2, {1, 3}, storage);
  const LogEntry prefix{2, command("prefix")};
  REQUIRE(follower
              .handleAppendEntries(
                  {2, 1, 0, 0, {prefix, {2, command("old", 2)}}, 1})
              .success);

  AppendEntriesRequest request{3, 3, 0, 0, {prefix, {3, command("new", 2)}}, 2};
  SECTION("term below the matching prefix") { request.entries.back().term = 1; }
  SECTION("term above the leader's term") { request.entries.back().term = 4; }
  SECTION("terms decrease within the replacement") {
    request.entries.push_back({2, command("last", 3)});
  }
  REQUIRE_FALSE(follower.handleAppendEntries(request).success);
  const auto saved = storage->load();
  CHECK(saved.currentTerm == 3);
  CHECK(saved.commitIndex == 1);
  REQUIRE(saved.log.size() == 2);
  CHECK(saved.log.back().command.value == "old");
}

TEST_CASE("Raft rejects an append batch whose next index would overflow",
          "[raft][replication][boundary]") {
  constexpr auto maxIndex = std::numeric_limits<LogIndex>::max();
  constexpr auto snapshotIndex = maxIndex - 1;
  auto storage = std::make_shared<MemoryRaftStorage>();
  PersistedRaftState saved;
  saved.currentTerm = 1;
  saved.snapshotIndex = snapshotIndex;
  saved.snapshotTerm = 1;
  saved.commitIndex = snapshotIndex;
  storage->save(saved);
  RaftCore follower(2, {1}, storage);

  const auto heartbeat =
      follower.handleAppendEntries({1, 1, snapshotIndex, 1, {}, snapshotIndex});
  REQUIRE(heartbeat.success);
  CHECK(heartbeat.nextIndexHint == maxIndex);

  const AppendEntriesRequest overflow{
      2, 1, snapshotIndex, 1, {{2, command("overflow")}}, snapshotIndex};
  REQUIRE_THROWS_AS(follower.handleAppendEntries(overflow),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(
      follower.handleAppendEntries({2, 1, maxIndex, 1, {}, snapshotIndex}),
      std::invalid_argument);
  CHECK(follower.currentTerm() == 1);
  CHECK(follower.lastLogIndex() == snapshotIndex);
  CHECK(storage->load().log.empty());
}

TEST_CASE("Raft rejects impossible restored log progress",
          "[raft][persistence][boundary]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  PersistedRaftState saved;
  saved.currentTerm = 2;
  SECTION("the snapshot uses the reserved next index") {
    saved.snapshotIndex = std::numeric_limits<LogIndex>::max();
    saved.commitIndex = saved.snapshotIndex;
  }
  SECTION("the log uses the reserved next index") {
    saved.snapshotIndex = std::numeric_limits<LogIndex>::max() - 1;
    saved.commitIndex = saved.snapshotIndex;
    saved.log.push_back({1, command("overflow")});
  }
  SECTION("commit precedes the snapshot") { saved.snapshotIndex = 1; }
  SECTION("commit follows the last entry") { saved.commitIndex = 1; }
  SECTION("log terms decrease") {
    saved.log = {{2, command("first")}, {1, command("last", 2)}};
  }
  SECTION("the log exceeds the current term") {
    saved.log = {{3, command("future")}};
  }
  SECTION("the snapshot exceeds the current term") {
    saved.snapshotIndex = saved.commitIndex = 1;
    saved.snapshotTerm = 3;
  }
  SECTION("the log starts below the snapshot term") {
    saved.snapshotIndex = saved.commitIndex = 1;
    saved.snapshotTerm = 2;
    saved.log = {{1, command("older")}};
  }
  storage->save(saved);
  REQUIRE_THROWS_AS(RaftCore(1, {}, storage), std::invalid_argument);
}

TEST_CASE("Raft refuses to wrap an exhausted term or log index",
          "[raft][election][replication][boundary]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  PersistedRaftState saved;
  SECTION("the term cannot advance") {
    saved.currentTerm = std::numeric_limits<Term>::max();
    storage->save(saved);
    RaftCore node(1, {}, storage);
    REQUIRE_THROWS_AS(node.startElection(), std::overflow_error);
    CHECK(node.currentTerm() == saved.currentTerm);
    CHECK(storage->load().log.empty());
  }
  SECTION("an election needs room for a no-op") {
    saved.snapshotIndex = std::numeric_limits<LogIndex>::max() - 1;
    saved.commitIndex = saved.snapshotIndex;
    storage->save(saved);
    RaftCore node(1, {}, storage);
    REQUIRE_THROWS_AS(node.startElection(), std::overflow_error);
    CHECK(node.currentTerm() == saved.currentTerm);
    CHECK(storage->load().log.empty());
  }
  SECTION("an append needs room before the reserved next index") {
    saved.snapshotIndex = std::numeric_limits<LogIndex>::max() - 2;
    saved.commitIndex = saved.snapshotIndex;
    storage->save(saved);
    RaftCore node(1, {}, storage);
    node.startElection();
    REQUIRE(node.role() == Role::Leader);
    REQUIRE_THROWS_AS(node.append(command("overflow")), std::overflow_error);
    CHECK(node.lastLogIndex() == saved.snapshotIndex + 1);
    CHECK(storage->load().log.size() == 1);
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

TEST_CASE("Raft conflict hint finds the first retained entry of a later term",
          "[raft][snapshot][replication]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftCore follower(2, {1, 3}, storage);
  REQUIRE(follower.handleInstallSnapshot({1, 1, 5, 1, "snapshot"}).success);
  const AppendEntriesRequest entries{2,
                                     1,
                                     5,
                                     1,
                                     {{1, command("a", 1)},
                                      {1, command("b", 2)},
                                      {2, command("c", 3)},
                                      {2, command("d", 4)},
                                      {2, command("e", 5)}},
                                     5};
  REQUIRE(follower.handleAppendEntries(entries).success);

  const auto conflict = follower.handleAppendEntries({3, 3, 10, 3, {}, 10});
  REQUIRE_FALSE(conflict.success);
  CHECK(conflict.nextIndexHint == 8);
  const auto persisted = storage->load();
  CHECK(persisted.currentTerm == 3);
  CHECK(persisted.commitIndex == 5);
  REQUIRE(persisted.log.size() == 5);
  CHECK(persisted.log.back().command.value == "e");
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

TEST_CASE("Raft rejects snapshots that conflict with committed progress",
          "[raft][snapshot][boundary][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftCore follower(2, {1, 3}, storage);
  REQUIRE(follower.handleAppendEntries({1, 1, 0, 0, {{1, command("old")}}, 1})
              .success);
  SECTION("the conflicting index is in the committed log") {}
  SECTION("the conflicting index is the existing snapshot boundary") {
    REQUIRE(follower.takeCommitted().size() == 1);
    follower.compact(1, "old snapshot");
  }
  const auto before = storage->load();
  const auto overflow = follower.handleInstallSnapshot(
      {2, 3, std::numeric_limits<LogIndex>::max(), 2, "bad"});
  CHECK_FALSE(overflow.success);
  CHECK(overflow.term == 1);
  CHECK(follower.currentTerm() == 1);
  const auto rejected = follower.handleInstallSnapshot({2, 3, 1, 2, "bad"});
  CHECK_FALSE(rejected.success);
  CHECK(rejected.term == 2);
  const auto after = storage->load();
  CHECK(after.commitIndex == before.commitIndex);
  CHECK(after.snapshotIndex == before.snapshotIndex);
  CHECK(after.snapshot == before.snapshot);
  REQUIRE(after.log.size() == before.log.size());
  if (!after.log.empty())
    CHECK(after.log.front().command.value == "old");
}

TEST_CASE("Raft bounds a newer snapshot by the committed and leader terms",
          "[raft][snapshot][regression]") {
  auto storage = std::make_shared<MemoryRaftStorage>();
  RaftCore follower(2, {1, 3}, storage);
  const AppendEntriesRequest entries{
      3, 1, 0, 0, {{2, command("committed")}, {3, command("local", 2)}}, 1};
  REQUIRE(follower.handleAppendEntries(entries).success);
  CHECK_FALSE(
      follower.handleInstallSnapshot({4, 3, 3, 1, "older term"}).success);
  CHECK_FALSE(
      follower.handleInstallSnapshot({4, 3, 3, 5, "future term"}).success);
  CHECK(storage->load().currentTerm == 4);
  CHECK(follower.commitIndex() == 1);
  CHECK(follower.lastLogIndex() == 2);
  CHECK(follower.handleInstallSnapshot({4, 3, 3, 2, "valid"}).success);
}

TEST_CASE("file Raft storage round-trips durable state",
          "[raft][persistence]") {
  const raft_test::TemporaryRaftStateFile stateFile("cpp-cache-raft-");
  FileRaftStorage storage(stateFile.path);
  PersistedRaftState expected;
  expected.currentTerm = 4;
  expected.votedFor = 2;
  expected.snapshotIndex = 7;
  expected.snapshotTerm = 3;
  expected.snapshot = "snapshot";
  expected.commitIndex = 7;
  expected.log.push_back({4, command("value", 9)});
  storage.save(expected);

  std::ifstream rawState(stateFile.path, std::ios::binary);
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
}

TEST_CASE("file Raft storage rejects state it cannot load back",
          "[raft][persistence]") {
  const raft_test::TemporaryRaftStateFile stateFile("cpp-cache-raft-limit-");
  FileRaftStorage storage(stateFile.path);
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
}

TEST_CASE("Raft rejects unpersistable commands before changing the log",
          "[raft][persistence][regression]") {
  const raft_test::TemporaryRaftStateFile file("cpp-cache-raft-batch-");
  auto storage = std::make_shared<FileRaftStorage>(file.path);
  RaftCore core(1, {2}, storage);
  RaftCore voter(2, {1}, std::make_shared<MemoryRaftStorage>());
  elect(core, voter, 2);
  constexpr std::size_t maxFieldBytes = 64u * 1024 * 1024;
  std::vector<KvCommand> batch;
  batch.push_back(command("first"));
  batch.push_back(command(std::string(maxFieldBytes + 1, 'x'), 2));
  REQUIRE_THROWS_AS(core.appendBatch(batch), std::invalid_argument);
  CHECK(core.lastLogIndex() == 1);
  CHECK(batch.front().value == "first");

  AppendEntriesRequest request{2, 2, 0, 0, {{2, command("replacement")}}, 2};
  request.entries.push_back({2, std::move(batch.back())});
  const auto rejected = core.handleAppendEntries(request);
  REQUIRE_FALSE(rejected.success);
  CHECK(rejected.term == 2);
  CHECK(core.role() == Role::Follower);
  CHECK(core.lastLogIndex() == 1);
  const auto unchanged = storage->load();
  CHECK(unchanged.currentTerm == 2);
  CHECK(unchanged.commitIndex == 0);
  REQUIRE(unchanged.log.size() == 1);
  CHECK(unchanged.log.front().term == 1);

  // The format limits each field separately, not the sum of their lengths.
  request.entries.back().command.value.resize(maxFieldBytes);
  REQUIRE(core.handleAppendEntries(request).success);
  const auto persisted = storage->load();
  REQUIRE(persisted.log.size() == 2);
  CHECK(persisted.log.back().command.value.size() == maxFieldBytes);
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
