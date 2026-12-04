#pragma once

#include "cache/ArcCache.h"
#include "cache/KCachePolicies.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"
#include "storage/IKvStore.h"

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <variant>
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
  template <typename Key, typename Value>
  using Cache =
      std::variant<cache::LruCache<Key, Value>, cache::LfuCache<Key, Value>,
                   cache::ArcCache<Key, Value>, cache::LruKCache<Key, Value>,
                   cache::LfuKCache<Key, Value>, cache::ArcKCache<Key, Value>>;

  template <typename Key, typename Value>
  static std::unique_ptr<Cache<Key, Value>> makeCache(Policy policy,
                                                      std::size_t capacity);

  enum class AccessKind { Read, Write, Erase };
  struct CacheAccess {
    std::size_t keyHash;
    AccessKind kind;
  };

  struct Shard {
    Shard(std::size_t shardCapacity, Policy configuredPolicy);
    void recordAccess(AccessKind kind, std::size_t keyHash);

    mutable std::mutex mutex;
    const std::size_t capacity;
    const bool autoSelect;
    Policy activePolicy;
    std::unique_ptr<Cache<std::string, std::string>> cache;
    std::vector<CacheAccess> accessSample;

  private:
    void selectPolicy();
    std::size_t replayHits(Policy policy) const;
  };

  std::pair<Shard &, std::size_t> shardFor(const std::string &key);

  // Take shard locks before this lock when an operation needs both.
  mutable std::mutex backingMutex_;
  std::unique_ptr<IKvStore> backingStore_;
  std::vector<std::unique_ptr<Shard>> shards_;
};

} // namespace cppcache::storage
