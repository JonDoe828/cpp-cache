#pragma once

#include <concepts>
#include <cstddef>
#include <mutex>
#include <optional>

namespace cppcache::cache {

// The public LruCache header supplies the bounded history used here.
template <typename Key, typename Value> class LruCache;

// A key is admitted to the main cache only after k accesses, so
// one-off keys do not evict hot ones. Access counts live in a bounded LRU
// history list; only `put` creates history entries (a `get` of an unknown key
// does not), and the value is parked in the history entry until admission.
// History operations add O(1) average work.
template <typename Key, typename Value, typename Policy>
class KAdmissionCache : public Policy {
public:
  // Without history capacity, access counts cannot accumulate and no key could
  // ever reach k, so a non-positive historyCapacity falls back to k = 1.
  template <std::integral Capacity, std::integral HistoryCapacity>
  KAdmissionCache(Capacity capacity, HistoryCapacity historyCapacity, int k)
      : Policy(capacity), admissionThreshold_(k > 0 && historyCapacity > 0
                                                  ? static_cast<std::size_t>(k)
                                                  : std::size_t{1}),
        historyCache_(historyCapacity) {}

  bool get(const Key &key, Value &value) override {
    if (!this->hasCapacity())
      return false;

    std::lock_guard<std::mutex> lock(admissionMutex_);
    if (Policy::get(key, value))
      return true;

    // Only put creates history entries; reading an unknown key must not
    // occupy the bounded history list.
    HistoryEntry history;
    if (!historyCache_.get(key, history))
      return false;
    ++history.accessCount;

    if (history.accessCount >= admissionThreshold_ && history.value) {
      // The output is assigned last: `value` may be the same object as `key`.
      historyCache_.remove(key);
      Policy::put(key, *history.value);
      value = *history.value;
      return true;
    }

    historyCache_.put(key, history);
    return false;
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  void put(const Key &key, const Value &value) override {
    if (!this->hasCapacity())
      return;

    std::lock_guard<std::mutex> lock(admissionMutex_);
    if (this->updateIfPresent(key, value))
      return;

    HistoryEntry history;
    (void)historyCache_.get(key, history);
    ++history.accessCount;
    history.value = value;

    if (history.accessCount >= admissionThreshold_) {
      historyCache_.remove(key);
      Policy::put(key, value);
      return;
    }

    historyCache_.put(key, history);
  }

  void remove(const Key &key) override {
    std::lock_guard<std::mutex> lock(admissionMutex_);
    Policy::remove(key);
    historyCache_.remove(key);
  }

  void purge() override {
    std::lock_guard<std::mutex> lock(admissionMutex_);
    Policy::purge();
    historyCache_.purge();
  }

private:
  struct HistoryEntry {
    std::size_t accessCount{0};
    std::optional<Value> value;
  };

  const std::size_t admissionThreshold_;
  // Serializes operations that span the main cache and history.
  std::mutex admissionMutex_;
  LruCache<Key, HistoryEntry> historyCache_;
};

} // namespace cppcache::cache
