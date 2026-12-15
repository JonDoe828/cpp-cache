#include <catch2/catch_test_macros.hpp>

#include "cache/internal/Sharding.h"
#include "concurrent_test_support.h"
#include "storage/CachedKvStore.h"
#include "storage/InMemoryKvStore.h"
#include "storage/KvCodec.h"
#include "storage/KvStateMachine.h"

#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using cppcache::storage::CachedKvStore;
using cppcache::storage::IKvStore;
using cppcache::storage::InMemoryKvStore;
using cppcache::storage::KvCommand;
using cppcache::storage::KvOperation;
using cppcache::storage::KvSnapshot;
using cppcache::storage::KvStateMachine;

namespace {

using CachePolicy = CachedKvStore::Policy;

class InstrumentedKvStore final : public IKvStore {
public:
  std::optional<std::string> get(const std::string &key) override {
    ++reads;
    return store_.get(key);
  }
  void put(const std::string &key, const std::string &value) override {
    if (std::exchange(failNextPut, false))
      throw std::runtime_error("injected KV write failure");
    store_.put(key, value);
  }
  bool erase(const std::string &key) override { return store_.erase(key); }
  std::size_t size() const override { return store_.size(); }
  Entries snapshot() const override { return store_.snapshot(); }
  void restore(const Entries &entries) override { store_.restore(entries); }

  std::size_t reads{0};
  bool failNextPut{false};

private:
  InMemoryKvStore store_;
};

} // namespace

TEST_CASE("in-memory KV store supports CRUD and snapshots", "[storage]") {
  InMemoryKvStore store;
  REQUIRE_FALSE(store.get("missing"));

  store.put("alpha", "one");
  store.put("beta", "two");
  REQUIRE(store.get("alpha") == "one");
  REQUIRE(store.size() == 2);

  const IKvStore::Entries snapshot = store.snapshot();
  REQUIRE(store.erase("alpha"));
  REQUIRE_FALSE(store.erase("alpha"));
  store.restore(snapshot);

  REQUIRE(store.get("alpha") == "one");
  REQUIRE(store.get("beta") == "two");
}

TEST_CASE("cache eviction never removes authoritative KV data", "[storage]") {
  auto backingStore = std::make_unique<InstrumentedKvStore>();
  const auto *readCounter = backingStore.get();
  CachedKvStore store(std::move(backingStore), 1, CachePolicy::Lru);
  store.put("alpha", "one");
  REQUIRE(store.get("alpha") == "one");
  REQUIRE(readCounter->reads == 0);

  store.put("beta", "two");

  REQUIRE(store.size() == 2);
  REQUIRE(store.get("alpha") == "one");
  REQUIRE(readCounter->reads == 1);
  REQUIRE(store.get("beta") == "two");
}

TEST_CASE("cached KV uses the selected policy for eviction and admission",
          "[storage]") {
  for (const auto &[name, policy] : CachedKvStore::kPolicyOptions) {
    if (policy == CachePolicy::Auto)
      continue;
    CAPTURE(name);
    auto backingStore = std::make_unique<InstrumentedKvStore>();
    const auto *readCounter = backingStore.get();
    CachedKvStore store(std::move(backingStore), 2, policy);

    store.put("hot", "value");
    REQUIRE(store.get("hot") == "value");
    store.put("cold", "value");
    store.put("new", "value");

    // The other policies keep the hot value. LRU fetches it again.
    REQUIRE(store.get("hot") == "value");
    REQUIRE(readCounter->reads == (policy == CachePolicy::Lru ? 1u : 0u));
  }
}

TEST_CASE("cache policy options preserve CLI names and replay order",
          "[storage][cache-policy]") {
  constexpr std::array<CachedKvStore::PolicyOption, 7> expected{
      {{"auto", CachePolicy::Auto},
       {"lru", CachePolicy::Lru},
       {"lfu", CachePolicy::Lfu},
       {"arc", CachePolicy::Arc},
       {"lru-k", CachePolicy::LruK},
       {"lfu-k", CachePolicy::LfuK},
       {"arc-k", CachePolicy::ArcK}}};
  const auto &options = CachedKvStore::kPolicyOptions;
  REQUIRE(options.size() == expected.size());
  for (std::size_t index = 0; index < expected.size(); ++index) {
    CHECK(options[index].name == expected[index].name);
    CHECK(options[index].policy == expected[index].policy);
  }
}

TEST_CASE("LFU-K and ARC-K keep first accesses in candidate history",
          "[storage][cache-policy]") {
  for (const auto policy : {CachePolicy::LfuK, CachePolicy::ArcK}) {
    CAPTURE(static_cast<int>(policy));
    auto backingStore = std::make_unique<InstrumentedKvStore>();
    const auto *readCounter = backingStore.get();
    CachedKvStore store(std::move(backingStore), 1, policy);

    store.put("hot", "one");
    REQUIRE(store.get("hot") == "one");
    store.put("candidate", "two");
    REQUIRE(store.get("hot") == "one");
    REQUIRE(readCounter->reads == 0);

    REQUIRE(store.get("candidate") == "two");
    REQUIRE(readCounter->reads == 0);
    REQUIRE(store.get("hot") == "one");
    REQUIRE(readCounter->reads == 1);
  }
}

TEST_CASE("cached KV switches to the better policy in successive samples",
          "[storage][cache-policy]") {
  CachedKvStore store(std::make_unique<InMemoryKvStore>(), 2,
                      CachePolicy::Auto);
  REQUIRE(store.activePolicy() == CachePolicy::LruK);

  store.put("alpha", "one");
  store.put("beta", "two");
  store.put("gamma", "three");
  const IKvStore::Entries expected{
      {"alpha", "one"}, {"beta", "two"}, {"gamma", "three"}};

  // Repeated reads promote each key into LRU-K's two slots, driving turnover.
  // LFU keeps a frequently used key across those runs.
  constexpr std::array readPattern{"alpha", "alpha", "beta", "beta",
                                   "beta",  "gamma", "gamma"};
  constexpr std::size_t sampleSize = 4'096;
  constexpr std::size_t readsToFillSample = sampleSize - 3;
  for (std::size_t request = 0; request < readsToFillSample - 1; ++request) {
    const char *key = readPattern[request % readPattern.size()];
    REQUIRE(store.get(key) == expected.at(key));
  }
  REQUIRE(store.activePolicy() == CachePolicy::LruK);
  const char *lastKey =
      readPattern[(readsToFillSample - 1) % readPattern.size()];
  REQUIRE(store.get(lastKey) == expected.at(lastKey));
  REQUIRE(store.activePolicy() == CachePolicy::Lfu);

  // Single reads of beta and gamma between repeated reads of alpha now
  // favor LFU-K, which combines frequency tracking with separate history.
  constexpr std::array nextPattern{"alpha", "alpha", "beta", "gamma"};
  for (std::size_t request = 0; request < sampleSize; ++request) {
    const char *key = nextPattern[request % nextPattern.size()];
    REQUIRE(store.get(key) == expected.at(key));
  }
  REQUIRE(store.activePolicy() == CachePolicy::LfuK);
  REQUIRE(store.snapshot() == expected);
}

TEST_CASE("cached KV scores only reads in a sample ending with writes",
          "[storage][cache-policy]") {
  CachedKvStore store(std::make_unique<InMemoryKvStore>(), 2,
                      CachePolicy::Auto);
  constexpr std::size_t sampleSize = 4'096;
  constexpr std::array pattern{"a", "a", "b", "b", "b", "c", "c"};
  for (std::size_t i = 0; i < sampleSize; ++i)
    store.put(pattern[i % pattern.size()], "value");
  REQUIRE(store.get("a") == "value");
  REQUIRE(store.activePolicy() == CachePolicy::LruK);

  // The read pattern favors LFU. The trailing writes cannot change its score.
  constexpr std::size_t reads = 1'024;
  for (std::size_t i = 0; i < reads; ++i)
    REQUIRE(store.get(pattern[i % pattern.size()]) == "value");
  for (std::size_t i = reads; i < sampleSize; i += 2) {
    store.put("scratch", "unused");
    REQUIRE(store.erase("scratch"));
  }
  REQUIRE_FALSE(store.get("scratch"));
  REQUIRE(store.activePolicy() == CachePolicy::LruK);
  REQUIRE(store.get("a") == "value");
  REQUIRE(store.activePolicy() == CachePolicy::Lfu);
}

TEST_CASE("cached KV keeps its active policy when all policies tie",
          "[storage][cache-policy]") {
  CachedKvStore store(std::make_unique<InMemoryKvStore>(), 1,
                      CachePolicy::Auto);
  const auto startingPolicy = store.activePolicy();
  store.put("stable", "value");

  for (int request = 0; request < 5'000; ++request)
    REQUIRE(store.get("stable") == "value");

  REQUIRE(store.activePolicy() == startingPolicy);
}

TEST_CASE("cached KV selects policies independently by shard",
          "[storage][cache-policy]") {
  CachedKvStore store(std::make_unique<InMemoryKvStore>(), 4,
                      CachePolicy::Auto, 2);
  REQUIRE(store.activePolicies() ==
          std::vector{CachePolicy::LruK, CachePolicy::LruK});

  std::vector<std::string> keys;
  for (int index = 0; index < 128 && keys.size() < 3; ++index) {
    const auto key = "auto-" + std::to_string(index);
    if (cppcache::cache::internal::shardIndex(key, 2) == 0)
      keys.push_back(key);
  }
  REQUIRE(keys.size() == 3);
  for (const auto &key : keys)
    store.put(key, "value");

  constexpr std::array pattern{0, 0, 1, 1, 1, 2, 2};
  for (std::size_t read = 0; read < 4'096 - keys.size(); ++read)
    (void)store.get(keys[pattern[read % pattern.size()]]);
  CHECK(store.activePolicies() ==
        std::vector{CachePolicy::Lfu, CachePolicy::LruK});
}

TEST_CASE("cached KV restores every shard at a bounded capacity",
          "[storage][cache-policy]") {
  CachedKvStore store(std::make_unique<InMemoryKvStore>(), 2, CachePolicy::Lru,
                      4);
  REQUIRE(store.activePolicies().size() == 2);
  std::array<std::string, 2> keys;
  for (int index = 0; index < 128; ++index) {
    const auto key = "restore-" + std::to_string(index);
    keys[cppcache::cache::internal::shardIndex(key, keys.size())] = key;
    if (!keys[0].empty() && !keys[1].empty())
      break;
  }
  REQUIRE_FALSE(keys[0].empty());
  REQUIRE_FALSE(keys[1].empty());
  store.put(keys[0], "old");
  store.put(keys[1], "deleted");
  const IKvStore::Entries replacement{{keys[0], "new"}};
  store.restore(replacement);
  CHECK(store.get(keys[0]) == "new");
  CHECK_FALSE(store.get(keys[1]));
  CHECK(store.snapshot() == replacement);
}

TEST_CASE("cached KV writes and restores cannot return stale values",
          "[storage]") {
  for (const auto &[name, policy] : CachedKvStore::kPolicyOptions) {
    if (policy == CachePolicy::Auto)
      continue;
    CAPTURE(name);
    CachedKvStore store(std::make_unique<InMemoryKvStore>(), 2, policy);
    store.put("key", "old");
    REQUIRE(store.get("key") == "old");

    store.put("key", "new");
    REQUIRE(store.get("key") == "new");

    store.put("candidate", "old");
    store.restore({{"key", "restored"}});
    REQUIRE(store.get("key") == "restored");
    REQUIRE_FALSE(store.get("candidate"));

    store.put("candidate", "new");
    REQUIRE(store.erase("candidate"));
    REQUIRE_FALSE(store.get("candidate"));
    REQUIRE(store.erase("key"));
    REQUIRE_FALSE(store.get("key"));
  }
}

TEST_CASE("cached KV rejects a null backing store", "[storage][boundary]") {
  REQUIRE_THROWS_AS(CachedKvStore(nullptr, 2), std::invalid_argument);
}

TEST_CASE("KV state machine applies deterministic commands",
          "[state-machine]") {
  auto store =
      std::make_unique<CachedKvStore>(std::make_unique<InMemoryKvStore>(), 2);
  KvStateMachine stateMachine(std::move(store));

  auto putResult =
      stateMachine.apply({KvOperation::Put, "key", "a", "client-1", 1});
  REQUIRE(putResult.applied);
  REQUIRE(putResult.value == "a");

  auto appendResult =
      stateMachine.apply({KvOperation::Append, "key", "b", "client-1", 2});
  REQUIRE(appendResult.applied);
  REQUIRE(appendResult.value == "ab");
  REQUIRE(stateMachine.get("key") == "ab");

  auto eraseResult =
      stateMachine.apply({KvOperation::Erase, "key", "", "client-1", 3});
  REQUIRE(eraseResult.applied);
  REQUIRE(eraseResult.value == "ab");
  REQUIRE_FALSE(stateMachine.get("key"));
}

TEST_CASE("KV state machine rejects duplicate client requests",
          "[state-machine]") {
  KvStateMachine stateMachine(std::make_unique<InMemoryKvStore>());
  const KvCommand command{KvOperation::Append, "key", "first", "client-1", 1};

  REQUIRE(stateMachine.apply(command).applied);
  REQUIRE_FALSE(stateMachine.apply(command).applied);
  REQUIRE(stateMachine.get("key") == "first");
}

TEST_CASE("KV state machine allows retry after a failed store write",
          "[state-machine]") {
  auto store = std::make_unique<InstrumentedKvStore>();
  auto *backingStore = store.get();
  KvStateMachine stateMachine(std::move(store));
  REQUIRE(stateMachine.apply({KvOperation::Put, "key", "a", "client-1", 1})
              .applied);
  const auto before = stateMachine.snapshot();

  const KvCommand append{KvOperation::Append, "key", "b", "client-1", 2};
  backingStore->failNextPut = true;
  REQUIRE_THROWS_AS(stateMachine.apply(append), std::runtime_error);
  const auto failed = stateMachine.snapshot();
  CHECK(failed.clients == before.clients);
  CHECK(failed.lastApplySequence == before.lastApplySequence);

  REQUIRE(stateMachine.apply(append).applied);
  CHECK_FALSE(stateMachine.apply(append).applied);
  CHECK(stateMachine.get("key") == "ab");
}

TEST_CASE("KV rejects invalid operations before encoding or deduplication",
          "[state-machine][codec][boundary]") {
  KvStateMachine stateMachine(std::make_unique<InMemoryKvStore>());
  const KvCommand invalid{static_cast<KvOperation>(256), "key", "ignored",
                          "client-1", 1};
  REQUIRE_THROWS_AS(cppcache::storage::encodeCommand(invalid),
                    std::invalid_argument);
  REQUIRE_THROWS_AS(stateMachine.apply(invalid), std::invalid_argument);
  CHECK_FALSE(stateMachine.get("key"));

  REQUIRE(stateMachine.apply({KvOperation::Put, "key", "accepted", "client-1", 1})
              .applied);
  CHECK(stateMachine.get("key") == "accepted");
}

TEST_CASE("KV snapshots preserve data and request deduplication",
          "[state-machine][snapshot]") {
  KvStateMachine source(std::make_unique<InMemoryKvStore>());
  const KvCommand command{KvOperation::Append, "key", "value", "client-1", 7};
  REQUIRE(source.apply(command).applied);

  const KvSnapshot snapshot = source.snapshot();
  KvStateMachine restored(std::make_unique<InMemoryKvStore>());
  restored.restore(snapshot);

  REQUIRE_FALSE(restored.apply(command).applied);
  REQUIRE(restored.get("key") == "value");
}

TEST_CASE("KV request deduplication metadata remains bounded",
          "[state-machine][boundary]") {
  KvStateMachine stateMachine(std::make_unique<InMemoryKvStore>());
  for (std::size_t client = 0; client <= KvStateMachine::kMaxTrackedClients;
       ++client) {
    REQUIRE(stateMachine
                .apply({KvOperation::Put, "key", std::to_string(client),
                        "client-" + std::to_string(client), 1})
                .applied);
  }

  REQUIRE(stateMachine.snapshot().clients.size() ==
          KvStateMachine::kMaxTrackedClients);
}

TEST_CASE("KV deduplication evicts the least recently applied client",
          "[state-machine][boundary]") {
  KvStateMachine stateMachine(std::make_unique<InMemoryKvStore>());
  for (std::size_t client = 0; client < KvStateMachine::kMaxTrackedClients;
       ++client) {
    REQUIRE(stateMachine
                .apply({KvOperation::Put, "key", "value",
                        "client-" + std::to_string(client), 1})
                .applied);
  }

  REQUIRE(
      stateMachine.apply({KvOperation::Put, "key", "refreshed", "client-0", 2})
          .applied);

  KvStateMachine restored(std::make_unique<InMemoryKvStore>());
  restored.restore(cppcache::storage::decodeSnapshot(
      cppcache::storage::encodeSnapshot(stateMachine.snapshot())));
  for (auto *machine : {&stateMachine, &restored}) {
    REQUIRE(machine->apply({KvOperation::Put, "key", "new", "new-client", 1})
                .applied);

    const auto snapshot = machine->snapshot();
    REQUIRE(snapshot.clients.contains("client-0"));
    REQUIRE_FALSE(snapshot.clients.contains("client-1"));
    REQUIRE(snapshot.clients.contains("new-client"));
  }
}

TEST_CASE("KV wire codec uses platform-independent big-endian integers",
          "[state-machine][codec]") {
  const KvCommand command{KvOperation::Append, "k", "v", "c",
                          0x0102030405060708};
  const std::string encoded = cppcache::storage::encodeCommand(command);

  REQUIRE(static_cast<unsigned char>(encoded.at(0)) == 1);
  REQUIRE(encoded.substr(1, 8) == std::string("\0\0\0\0\0\0\0\1", 8));
  REQUIRE(encoded.substr(encoded.size() - 8) ==
          std::string("\1\2\3\4\5\6\7\10", 8));
  REQUIRE(cppcache::storage::decodeCommand(encoded).requestId ==
          command.requestId);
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

TEST_CASE("KV state machine serializes concurrent command application",
          "[state-machine][thread]") {
  KvStateMachine stateMachine(std::make_unique<InMemoryKvStore>());
  constexpr std::array writerBytes{'a', 'b', 'c', 'd'};
  constexpr int requestsPerWriter = 200;

  test_support::runConcurrently(writerBytes.size(), [&](std::size_t writer) {
    const std::string value(1, writerBytes[writer]);
    const auto clientId = "client-" + std::to_string(writer);
    for (std::uint64_t request = 1; request <= requestsPerWriter; ++request)
      stateMachine.apply({KvOperation::Append, "key", value, clientId, request});
  });

  const auto result = stateMachine.get("key");
  REQUIRE(result);
  REQUIRE(result->size() == writerBytes.size() * requestsPerWriter);
  for (char byte : writerBytes) {
    CAPTURE(byte);
    CHECK(std::count(result->begin(), result->end(), byte) == requestsPerWriter);
  }
}
