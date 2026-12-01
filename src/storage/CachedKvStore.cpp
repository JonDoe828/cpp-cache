#include "storage/CachedKvStore.h"

#include "cache/ArcCache.h"
#include "cache/KCachePolicies.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"

#include <array>
#include <functional>
#include <new>
#include <stdexcept>
#include <utility>

namespace cppcache::storage {
namespace {

constexpr std::size_t kPolicySampleSize = 4096;

} // namespace

CachedKvStore::CachedKvStore(std::unique_ptr<IKvStore> backingStore,
                             std::size_t cacheCapacity, Policy policy)
    : backingStore_(std::move(backingStore)), capacity_(cacheCapacity),
      autoSelect_(policy == Policy::Auto && capacity_ != 0),
      activePolicy_(policy == Policy::Auto ? Policy::LruK : policy),
      cache_(makeCache<std::string, std::string>(activePolicy_, capacity_)) {
  if (!backingStore_)
    throw std::invalid_argument("backing store must not be null");
  if (autoSelect_)
    accessSample_.reserve(kPolicySampleSize);
}

template <typename Key, typename Value>
std::unique_ptr<CachedKvStore::Cache<Key, Value>>
CachedKvStore::makeCache(Policy policy, std::size_t capacity) {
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

std::optional<std::string> CachedKvStore::get(const std::string &key) {
  std::lock_guard<std::mutex> lock(mutex_);

  auto result = std::visit(
      [&](auto &cache) -> std::optional<std::string> {
        std::string value;
        if (cache.get(key, value))
          return value;

        auto storedValue = backingStore_->get(key);
        if (storedValue)
          cache.put(key, *storedValue);
        return storedValue;
      },
      *cache_);
  if (result)
    recordAccess(AccessKind::Read, key);
  return result;
}

void CachedKvStore::put(const std::string &key, const std::string &value) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::visit(
      [&](auto &cache) {
        // Invalidate first: either put below can throw.
        cache.remove(key);
        backingStore_->put(key, value);
        cache.put(key, value);
      },
      *cache_);
  recordAccess(AccessKind::Write, key);
}

bool CachedKvStore::erase(const std::string &key) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::visit([&](auto &cache) { cache.remove(key); }, *cache_);
  const bool erased = backingStore_->erase(key);
  recordAccess(AccessKind::Erase, key);
  return erased;
}

std::size_t CachedKvStore::size() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return backingStore_->size();
}

IKvStore::Entries CachedKvStore::snapshot() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return backingStore_->snapshot();
}

void CachedKvStore::restore(const Entries &entries) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::visit([](auto &cache) { cache.purge(); }, *cache_);
  accessSample_.clear();
  backingStore_->restore(entries);
}

CachedKvStore::Policy CachedKvStore::activePolicy() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return activePolicy_;
}

void CachedKvStore::recordAccess(AccessKind kind, const std::string &key) {
  if (!autoSelect_)
    return;
  if (accessSample_.size() < kPolicySampleSize)
    accessSample_.push_back({std::hash<std::string>{}(key), kind});
  if (kind != AccessKind::Read || accessSample_.size() < kPolicySampleSize)
    return;

  try {
    selectPolicy();
  } catch (const std::bad_alloc &) {
    // Sampling is optional. The current cache stays available if replay
    // or constructing the replacement exhausts memory.
  }
  accessSample_.clear();
}

void CachedKvStore::selectPolicy() {
  constexpr std::array candidates{Policy::Lru,  Policy::Lfu,  Policy::Arc,
                                  Policy::LruK, Policy::LfuK, Policy::ArcK};
  Policy bestPolicy = activePolicy_;
  std::size_t bestHits = replayHits(activePolicy_);
  for (const Policy policy : candidates) {
    if (policy == activePolicy_)
      continue;
    const auto hits = replayHits(policy);
    if (hits > bestHits) {
      bestHits = hits;
      bestPolicy = policy;
    }
  }
  if (bestPolicy == activePolicy_)
    return;
  cache_ = makeCache<std::string, std::string>(bestPolicy, capacity_);
  activePolicy_ = bestPolicy;
}

std::size_t CachedKvStore::replayHits(Policy policy) const {
  // Use key hashes and dummy values to keep trials independent of KV data.
  auto trial = makeCache<std::size_t, bool>(policy, capacity_);
  return std::visit(
      [&](auto &cache) {
        std::size_t hits = 0;
        for (const auto &[key, kind] : accessSample_) {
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
