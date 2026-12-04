#pragma once

#include "storage/IKvStore.h"

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

namespace cppcache::storage {

// IKvStore decorator with a sharded local cache in front of a backing store.
// Each shard serializes updates and read-through fills for its keys.
class CachedKvStore final : public IKvStore {
public:
  enum class Policy { Lru, Lfu, Arc, LruK, Auto, LfuK, ArcK };

  struct PolicyOption {
    std::string_view name;
    Policy policy;
  };

  // This order breaks ties between Auto candidates that beat the active policy.
  static constexpr std::array kPolicyOptions{
      PolicyOption{"auto", Policy::Auto},  PolicyOption{"lru", Policy::Lru},
      PolicyOption{"lfu", Policy::Lfu},    PolicyOption{"arc", Policy::Arc},
      PolicyOption{"lru-k", Policy::LruK}, PolicyOption{"lfu-k", Policy::LfuK},
      PolicyOption{"arc-k", Policy::ArcK}};

  CachedKvStore(std::unique_ptr<IKvStore> backingStore,
                std::size_t cacheCapacity, Policy policy = Policy::Lru,
                int shardCount = 1);
  ~CachedKvStore() override;

  std::optional<std::string> get(const std::string &key) override;
  void put(const std::string &key, const std::string &value) override;
  bool erase(const std::string &key) override;
  std::size_t size() const override;

  Entries snapshot() const override;
  void restore(const Entries &entries) override;
  // In a sharded store this reports the first shard's policy.
  Policy activePolicy() const;
  std::vector<Policy> activePolicies() const;

private:
  struct Shard;

  std::pair<Shard &, std::size_t> shardFor(const std::string &key);

  // Take shard locks before this lock when an operation needs both.
  mutable std::mutex backingMutex_;
  std::unique_ptr<IKvStore> backingStore_;
  std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace cppcache::storage
