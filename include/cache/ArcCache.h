#pragma once

#include "cache/ICachePolicy.h"

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <list>
#include <mutex>
#include <unordered_map>

namespace cppcache::cache {

// Adaptive replacement cache. Resident entries live in T1 (seen once recently)
// or T2 (seen at least twice); B1/B2 are ghost lists of keys recently evicted
// from T1/T2 whose hits shift the T1 target size. get and put are O(1). One
// mutex guards each instance.
template <typename Key, typename Value>
class ArcCache : public ICachePolicy<Key, Value> {
public:
  explicit ArcCache(std::size_t capacity = 10) : capacity_(capacity) {}

  // Accepts any integer type without overload ambiguity; a negative capacity
  // stores nothing.
  template <std::integral Integer>
  explicit ArcCache(Integer capacity)
      : ArcCache(capacity > 0 ? static_cast<std::size_t>(capacity)
                              : std::size_t{0}) {}

  ~ArcCache() override = default;

  void put(const Key &key, const Value &value) override {
    if (capacity_ == 0)
      return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (updateIfPresentLocked(key, value))
      return;

    auto b1It = b1Positions_.find(key);
    if (b1It != b1Positions_.end()) {
      const std::size_t delta =
          std::max<std::size_t>(1, b2_.size() / b1_.size());
      targetT1Size_ = std::min(capacity_, targetT1Size_ + delta);
      replace(key);
      // replace() can add a ghost to B1 and rehash its map, which invalidates
      // b1It, so the key is looked up again.
      eraseFromList(b1_, b1Positions_, b1Positions_.find(key));
      addResidentToFront(t2_, t2Positions_, key, value);
      return;
    }

    auto b2It = b2Positions_.find(key);
    if (b2It != b2Positions_.end()) {
      const std::size_t delta =
          std::max<std::size_t>(1, b1_.size() / b2_.size());
      targetT1Size_ = delta >= targetT1Size_ ? 0 : targetT1Size_ - delta;
      replace(key);
      // Same as above: replace() can rehash the B2 map.
      eraseFromList(b2_, b2Positions_, b2Positions_.find(key));
      addResidentToFront(t2_, t2Positions_, key, value);
      return;
    }

    makeRoomForNewKey(key);
    addResidentToFront(t1_, t1Positions_, key, value);
  }

  // A ghost hit (key in B1/B2) is a miss here and does not adapt the T1 target.
  // Callers are expected to load the value and put() it, and put() performs
  // the ARC adaptation, so each ghost hit is counted once.
  bool get(const Key &key, Value &value) override {
    std::lock_guard<std::mutex> lock(mutex_);

    auto t1It = t1Positions_.find(key);
    // The output is assigned last in both branches: `value` may be the same
    // object as `key`.
    if (t1It != t1Positions_.end()) {
      promoteToT2(key, t1It);
      value = values_.at(key);
      return true;
    }

    auto t2It = t2Positions_.find(key);
    if (t2It == t2Positions_.end())
      return false;

    moveToFront(t2_, t2It);
    value = values_.at(key);
    return true;
  }

  Value get(const Key &key) override {
    Value value{};
    (void)get(key, value);
    return value;
  }

  // Forget the key completely, including any eviction history.
  virtual void remove(const Key &key) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto t1Position = t1Positions_.find(key);
        t1Position != t1Positions_.end()) {
      values_.erase(key);
      eraseFromList(t1_, t1Positions_, t1Position);
    } else if (auto t2Position = t2Positions_.find(key);
               t2Position != t2Positions_.end()) {
      values_.erase(key);
      eraseFromList(t2_, t2Positions_, t2Position);
    } else if (auto b1Position = b1Positions_.find(key);
               b1Position != b1Positions_.end()) {
      eraseFromList(b1_, b1Positions_, b1Position);
    } else if (auto b2Position = b2Positions_.find(key);
               b2Position != b2Positions_.end()) {
      eraseFromList(b2_, b2Positions_, b2Position);
    }
  }

  virtual void purge() {
    std::lock_guard<std::mutex> lock(mutex_);
    values_.clear();
    t1Positions_.clear();
    t2Positions_.clear();
    b1Positions_.clear();
    b2Positions_.clear();
    t1_.clear();
    t2_.clear();
    b1_.clear();
    b2_.clear();
    targetT1Size_ = 0;
  }

  // Number of resident entries (ghost keys are not counted).
  std::size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return values_.size();
  }

protected:
  bool hasCapacity() const noexcept { return capacity_ != 0; }

  bool updateIfPresent(const Key &key, const Value &value) {
    std::lock_guard<std::mutex> lock(mutex_);
    return updateIfPresentLocked(key, value);
  }

private:
  using KeyList = std::list<Key>;
  using PositionMap = std::unordered_map<Key, typename KeyList::iterator>;
  using PositionIterator = typename PositionMap::iterator;

  bool updateIfPresentLocked(const Key &key, const Value &value) {
    auto t1It = t1Positions_.find(key);
    if (t1It != t1Positions_.end()) {
      values_[key] = value;
      promoteToT2(key, t1It);
      return true;
    }

    auto t2It = t2Positions_.find(key);
    if (t2It == t2Positions_.end())
      return false;

    values_[key] = value;
    moveToFront(t2_, t2It);
    return true;
  }

  static void eraseFromList(KeyList &list, PositionMap &positions,
                            PositionIterator positionIt) {
    list.erase(positionIt->second);
    positions.erase(positionIt);
  }

  // Splicing moves the existing node: no allocation, no key copy, and the
  // stored iterator stays valid.
  static void moveToFront(KeyList &list, PositionIterator positionIt) {
    list.splice(list.begin(), list, positionIt->second);
  }

  // Records the node in T2's index first (may throw, nothing changed yet),
  // then moves the node itself from T1 to the front of T2.
  void promoteToT2(const Key &key, PositionIterator t1It) {
    const auto node = t1It->second;
    t2Positions_[key] = node;
    t1Positions_.erase(t1It);
    t2_.splice(t2_.begin(), t1_, node);
  }

  void addResidentToFront(KeyList &list, PositionMap &positions, const Key &key,
                          const Value &value) {
    KeyList pending;
    pending.push_front(key);
    auto valueIt = values_.try_emplace(key).first;
    try {
      valueIt->second = value;
      positions.emplace(key, pending.begin());
    } catch (...) {
      values_.erase(valueIt);
      throw;
    }
    list.splice(list.begin(), pending);
  }

  static void removeLeastRecent(KeyList &list, PositionMap &positions) {
    if (list.empty())
      return;
    positions.erase(list.back());
    list.pop_back();
  }

  void evictToGhost(KeyList &resident, PositionMap &residentPositions,
                    KeyList &ghost, PositionMap &ghostPositions) {
    const Key &key = resident.back();
    const auto position = residentPositions.find(key);
    const auto value = values_.find(key);
    const auto node = position->second;
    // Reserve the ghost index before detaching the resident node.
    ghostPositions.emplace(key, node);
    residentPositions.erase(position);
    ghost.splice(ghost.begin(), resident, node);
    values_.erase(value);
  }

  void replace(const Key &incomingKey) {
    // Invalidation can free a resident slot while ghosts still occupy the
    // directory. Fill that slot without evicting another resident.
    if (values_.size() < capacity_)
      return;

    const bool incomingFromB2 =
        b2Positions_.find(incomingKey) != b2Positions_.end();
    if (!t1_.empty() && (t1_.size() > targetT1Size_ ||
                         (incomingFromB2 && t1_.size() == targetT1Size_))) {
      evictToGhost(t1_, t1Positions_, b1_, b1Positions_);
    } else if (!t2_.empty()) {
      evictToGhost(t2_, t2Positions_, b2_, b2Positions_);
    } else if (!t1_.empty()) {
      evictToGhost(t1_, t1Positions_, b1_, b1Positions_);
    }
  }

  void makeRoomForNewKey(const Key &key) {
    if (t1_.size() + b1_.size() == capacity_) {
      if (t1_.size() < capacity_) {
        removeLeastRecent(b1_, b1Positions_);
        replace(key);
      } else {
        const auto position = t1Positions_.find(t1_.back());
        const auto value = values_.find(t1_.back());
        eraseFromList(t1_, t1Positions_, position);
        values_.erase(value);
      }
      return;
    }

    if (t1_.size() + b1_.size() < capacity_) {
      const std::size_t totalSize =
          t1_.size() + t2_.size() + b1_.size() + b2_.size();
      if (totalSize >= capacity_) {
        if (totalSize >= 2 * capacity_)
          removeLeastRecent(b2_, b2Positions_);
        replace(key);
      }
    }
  }

  std::size_t capacity_;
  std::size_t targetT1Size_{0};
  mutable std::mutex mutex_;

  std::unordered_map<Key, Value> values_;

  // T1: entries seen once recently. T2: entries seen at least twice.
  // B1/B2: ghost keys (no values) recently evicted from T1/T2, used to adapt
  // targetT1Size_. All four lists are ordered by recency (front = newest);
  // T2 tracks repeated access, not access counts, so it is not an LFU list.
  KeyList t1_;
  KeyList t2_;
  KeyList b1_;
  KeyList b2_;
  PositionMap t1Positions_;
  PositionMap t2Positions_;
  PositionMap b1Positions_;
  PositionMap b2Positions_;
};

} // namespace cppcache::cache
