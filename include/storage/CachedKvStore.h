#pragma once

#include "cache/ArcCache.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"
#include "storage/IKvStore.h"

#include <memory>
#include <mutex>
#include <variant>
#include <vector>

namespace cppcache::storage {

// IKvStore decorator with a local cache in front of a backing store. One
// mutex covers updates to both layers.
class CachedKvStore final : public IKvStore {
public:
  enum class Policy { Lru, Lfu, Arc, LruK, Auto, LfuK, ArcK };

  CachedKvStore(std::unique_ptr<IKvStore> backingStore,
                std::size_t cacheCapacity, Policy policy = Policy::Lru);

  std::optional<std::string> get(const std::string &key) override;
  void put(const std::string &key, const std::string &value) override;
  bool erase(const std::string &key) override;
  std::size_t size() const override;

  Entries snapshot() const override;
  void restore(const Entries &entries) override;
  Policy activePolicy() const;

private:
  template <typename Key, typename Value>
  using LfuKCache =
      cache::KAdmissionCache<Key, Value, cache::LfuCache<Key, Value>>;

  template <typename Key, typename Value>
  using ArcKCache =
      cache::KAdmissionCache<Key, Value, cache::ArcCache<Key, Value>>;

  template <typename Key, typename Value>
  using Cache =
      std::variant<cache::LruCache<Key, Value>, cache::LfuCache<Key, Value>,
                   cache::ArcCache<Key, Value>, cache::LruKCache<Key, Value>,
                   LfuKCache<Key, Value>, ArcKCache<Key, Value>>;

  template <typename Key, typename Value>
  static std::unique_ptr<Cache<Key, Value>> makeCache(Policy policy,
                                                      std::size_t capacity);

  enum class AccessKind { Read, Write, Erase };
  struct CacheAccess {
    std::size_t keyHash;
    AccessKind kind;
  };

  void recordAccess(AccessKind kind, const std::string &key);
  void selectPolicy();
  std::size_t replayHits(Policy policy) const;

  mutable std::mutex mutex_;
  std::unique_ptr<IKvStore> backingStore_;
  const std::size_t capacity_;
  const bool autoSelect_;
  Policy activePolicy_;
  std::unique_ptr<Cache<std::string, std::string>> cache_;
  std::vector<CacheAccess> accessSample_;
};

} // namespace cppcache::storage
