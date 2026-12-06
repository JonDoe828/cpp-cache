#pragma once

#include "cache/LruCache.h"

#include <concepts>
#include <cstddef>
#include <mutex>
#include <optional>

namespace cppcache::cache::internal {

// Promotes keys to the main cache after k accesses to protect resident keys
// from one-off accesses. The candidate cache holds values and access counts
// until promotion. Its default LRU implementation takes O(1) average work
// per operation.
template <typename Key, typename Value, typename MainCache,
          template <typename, typename> class CandidateCache = LruCache>
class KAdmissionCache : public MainCache {
public:
  // An empty candidate cache cannot retain access counts. Fall back to direct
  // admission (k = 1) when it has no capacity.
  template <std::integral MainCapacity, std::integral CandidateCapacity>
  KAdmissionCache(MainCapacity mainCapacity,
                  CandidateCapacity candidateCapacity, int k)
      : MainCache(mainCapacity),
        admissionThreshold_(k > 0 && candidateCapacity > 0
                                ? static_cast<std::size_t>(k)
                                : std::size_t{1}),
        candidateCache_(candidateCapacity) {}

  bool get(const Key &key, Value &value) override {
    if (!this->hasCapacity())
      return false;

    std::lock_guard<std::mutex> lock(admissionMutex_);
    if (MainCache::get(key, value))
      return true;

    // Only put creates candidates, so unknown reads leave candidate space free.
    CandidateEntry candidate;
    if (!candidateCache_.get(key, candidate))
      return false;
    ++candidate.accessCount;

    if (candidate.accessCount >= admissionThreshold_ && candidate.value) {
      // The output is assigned last: `value` may be the same object as `key`.
      candidateCache_.remove(key);
      MainCache::put(key, *candidate.value);
      value = *candidate.value;
      return true;
    }

    candidateCache_.put(key, candidate);
    return false;
  }

  // The main cache's one-argument get calls the virtual overload above.
  using MainCache::get;

  void put(const Key &key, const Value &value) override {
    if (!this->hasCapacity())
      return;

    std::lock_guard<std::mutex> lock(admissionMutex_);
    if (this->updateIfPresent(key, value))
      return;

    CandidateEntry candidate;
    (void)candidateCache_.get(key, candidate);
    ++candidate.accessCount;
    candidate.value = value;

    if (candidate.accessCount >= admissionThreshold_) {
      candidateCache_.remove(key);
      MainCache::put(key, value);
      return;
    }

    candidateCache_.put(key, candidate);
  }

  void remove(const Key &key) override {
    std::lock_guard<std::mutex> lock(admissionMutex_);
    MainCache::remove(key);
    candidateCache_.remove(key);
  }

  void purge() override {
    std::lock_guard<std::mutex> lock(admissionMutex_);
    MainCache::purge();
    candidateCache_.purge();
  }

private:
  struct CandidateEntry {
    std::size_t accessCount{0};
    std::optional<Value> value;
  };

  const std::size_t admissionThreshold_;
  // Serializes operations that span both caches.
  std::mutex admissionMutex_;
  CandidateCache<Key, CandidateEntry> candidateCache_;
};

} // namespace cppcache::cache::internal
