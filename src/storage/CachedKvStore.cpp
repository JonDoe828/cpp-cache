#include "storage/CachedKvStore.h"

#include "cache/ArcCache.h"
#include "cache/KCachePolicies.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"
#include "cache/internal/Sharding.h"

#include <functional>
#include <new>
#include <stdexcept>
#include <utility>
#include <variant>

namespace cppcache::storage {
namespace {

constexpr std::size_t kPolicySampleSize = 4096;

using Policy = CachedKvStore::Policy;

template <typename Key, typename Value>
using Cache =
    std::variant<cache::LruCache<Key, Value>, cache::LfuCache<Key, Value>,
                 cache::ArcCache<Key, Value>, cache::LruKCache<Key, Value>,
                 cache::LfuKCache<Key, Value>, cache::ArcKCache<Key, Value>>;

template <typename Key, typename Value>
std::unique_ptr<Cache<Key, Value>>
makeCache(Policy policy, std::size_t capacity) {
  constexpr int admissionThreshold = 2;
  switch (policy) {
  case Policy::Lru:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::LruCache<Key, Value>>, capacity);
  case Policy::Lfu:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::LfuCache<Key, Value>>, capacity);
  case Policy::Arc:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::ArcCache<Key, Value>>, capacity);
  case Policy::LruK:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::LruKCache<Key, Value>>, capacity, capacity,
        admissionThreshold);
  case Policy::LfuK:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::LfuKCache<Key, Value>>, capacity, capacity,
        admissionThreshold);
  case Policy::ArcK:
    return std::make_unique<Cache<Key, Value>>(
        std::in_place_type<cache::ArcKCache<Key, Value>>, capacity, capacity,
        admissionThreshold);
  case Policy::Auto:
    break;
  }
  throw std::invalid_argument("unknown cache policy");
}

} // namespace

struct CachedKvStore::Shard {
  enum class AccessKind { Read, Write, Erase };
  struct CacheAccess {
    std::size_t keyHash;
    AccessKind kind;
  };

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

CachedKvStore::CachedKvStore(std::unique_ptr<IKvStore> backingStore,
                             std::size_t cacheCapacity, Policy policy,
                             int shardCount)
    : backingStore_(std::move(backingStore)) {
  if (!backingStore_)
    throw std::invalid_argument("backing store must not be null");

  const auto count =
      cache::internal::resolveShardCount(cacheCapacity, shardCount);
  shards_.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    shards_.push_back(std::make_unique<Shard>(
        cache::internal::shardCapacity(cacheCapacity, count, index), policy));
  }
}

CachedKvStore::~CachedKvStore() = default;

CachedKvStore::Shard::Shard(std::size_t shardCapacity, Policy configuredPolicy)
    : capacity(shardCapacity),
      autoSelect(configuredPolicy == Policy::Auto && capacity != 0),
      activePolicy(configuredPolicy == Policy::Auto ? Policy::LruK
                                                    : configuredPolicy),
      cache(makeCache<std::string, std::string>(activePolicy, capacity)) {
  if (autoSelect)
    accessSample.reserve(kPolicySampleSize);
}

std::pair<CachedKvStore::Shard &, std::size_t>
CachedKvStore::shardFor(const std::string &key) {
  const auto count = shards_.size();
  const auto keyHash = count > 1 || shards_.front()->autoSelect
                           ? std::hash<std::string>{}(key)
                           : 0;
  const auto index =
      count > 1 ? cache::internal::shardIndexForHash(keyHash, count) : 0;
  return {*shards_[index], keyHash};
}

std::optional<std::string> CachedKvStore::get(const std::string &key) {
  auto [shard, keyHash] = shardFor(key);
  std::lock_guard<std::mutex> lock(shard.mutex);

  auto result = std::visit(
      [&](auto &cache) -> std::optional<std::string> {
        std::string value;
        if (cache.get(key, value))
          return value;

        std::optional<std::string> storedValue;
        {
          std::lock_guard<std::mutex> backingLock(backingMutex_);
          storedValue = backingStore_->get(key);
        }
        if (storedValue)
          cache.put(key, *storedValue);
        return storedValue;
      },
      *shard.cache);
  if (result)
    shard.recordAccess(Shard::AccessKind::Read, keyHash);
  return result;
}

void CachedKvStore::put(const std::string &key, const std::string &value) {
  auto [shard, keyHash] = shardFor(key);
  std::lock_guard<std::mutex> lock(shard.mutex);
  std::visit(
      [&](auto &cache) {
        // Invalidate first: either put below can throw.
        cache.remove(key);
        {
          std::lock_guard<std::mutex> backingLock(backingMutex_);
          backingStore_->put(key, value);
        }
        cache.put(key, value);
      },
      *shard.cache);
  shard.recordAccess(Shard::AccessKind::Write, keyHash);
}

bool CachedKvStore::erase(const std::string &key) {
  auto [shard, keyHash] = shardFor(key);
  std::lock_guard<std::mutex> lock(shard.mutex);
  std::visit([&](auto &cache) { cache.remove(key); }, *shard.cache);
  bool erased;
  {
    std::lock_guard<std::mutex> backingLock(backingMutex_);
    erased = backingStore_->erase(key);
  }
  shard.recordAccess(Shard::AccessKind::Erase, keyHash);
  return erased;
}

std::size_t CachedKvStore::size() const {
  std::lock_guard<std::mutex> lock(backingMutex_);
  return backingStore_->size();
}

IKvStore::Entries CachedKvStore::snapshot() const {
  std::lock_guard<std::mutex> lock(backingMutex_);
  return backingStore_->snapshot();
}

void CachedKvStore::restore(const Entries &entries) {
  // Lock shards in index order before the backing store so every in-flight
  // read-through fill finishes before invalidation and restore.
  std::vector<std::unique_lock<std::mutex>> locks;
  locks.reserve(shards_.size());
  for (const auto &shard : shards_)
    locks.emplace_back(shard->mutex);

  std::lock_guard<std::mutex> backingLock(backingMutex_);
  for (const auto &shard : shards_) {
    std::visit([](auto &cache) { cache.purge(); }, *shard->cache);
    shard->accessSample.clear();
  }
  backingStore_->restore(entries);
}

CachedKvStore::Policy CachedKvStore::activePolicy() const {
  const auto &shard = *shards_.front();
  std::lock_guard<std::mutex> lock(shard.mutex);
  return shard.activePolicy;
}

std::vector<CachedKvStore::Policy> CachedKvStore::activePolicies() const {
  std::vector<Policy> policies;
  policies.reserve(shards_.size());
  for (const auto &shard : shards_) {
    std::lock_guard<std::mutex> lock(shard->mutex);
    policies.push_back(shard->activePolicy);
  }
  return policies;
}

void CachedKvStore::Shard::recordAccess(AccessKind kind, std::size_t keyHash) {
  if (!autoSelect)
    return;
  if (accessSample.size() < kPolicySampleSize)
    accessSample.push_back({keyHash, kind});
  if (kind != AccessKind::Read || accessSample.size() < kPolicySampleSize)
    return;

  try {
    selectPolicy();
  } catch (const std::bad_alloc &) {
    // Sampling is optional. The current cache stays available if replay
    // or constructing the replacement exhausts memory.
  }
  accessSample.clear();
}

void CachedKvStore::Shard::selectPolicy() {
  // Writes and erases after the last read cannot affect any trial's hit count.
  while (!accessSample.empty() && accessSample.back().kind != AccessKind::Read)
    accessSample.pop_back();
  if (accessSample.empty())
    return;

  Policy bestPolicy = activePolicy;
  std::size_t bestHits = replayHits(activePolicy);
  for (const auto &option : kPolicyOptions) {
    const auto policy = option.policy;
    if (policy == Policy::Auto || policy == activePolicy)
      continue;
    const auto hits = replayHits(policy);
    if (hits > bestHits) {
      bestHits = hits;
      bestPolicy = policy;
    }
  }
  if (bestPolicy == activePolicy)
    return;
  cache = makeCache<std::string, std::string>(bestPolicy, capacity);
  activePolicy = bestPolicy;
}

std::size_t CachedKvStore::Shard::replayHits(Policy policy) const {
  // Use key hashes and dummy values to keep trials independent of KV data.
  auto trial = makeCache<std::size_t, bool>(policy, capacity);
  return std::visit(
      [&](auto &cache) {
        std::size_t hits = 0;
        for (const auto &[key, kind] : accessSample) {
          switch (kind) {
          case AccessKind::Read: {
            bool value;
            if (cache.get(key, value))
              ++hits;
            else
              cache.put(key, true);
            break;
          }
          case AccessKind::Write:
            cache.remove(key);
            cache.put(key, true);
            break;
          case AccessKind::Erase:
            cache.remove(key);
            break;
          }
        }
        return hits;
      },
      *trial);
}

} // namespace cppcache::storage
