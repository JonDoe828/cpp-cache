#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <thread>

namespace cppcache::cache::internal {

// Uses the requested count or hardware concurrency. A positive capacity
// limits the count so each shard gets space. A disabled cache uses one shard.
inline std::size_t resolveShardCount(std::size_t capacity, int requested) {
  if (capacity == 0)
    return 1;
  const std::size_t count =
      requested > 0 ? static_cast<std::size_t>(requested)
                    : std::max(1u, std::thread::hardware_concurrency());
  return std::min(count, capacity);
}

inline std::size_t shardCapacity(std::size_t total, std::size_t count,
                                 std::size_t index) noexcept {
  return total / count + (index < total % count ? 1 : 0);
}

inline std::size_t shardIndexForHash(std::size_t hash,
                                     std::size_t shardCount) noexcept {
  return hash % shardCount;
}

// Maps a key to the index of the shard that owns it, in [0, shardCount).
template <typename Key>
std::size_t shardIndex(const Key &key, std::size_t shardCount) {
  return shardIndexForHash(std::hash<Key>{}(key), shardCount);
}

} // namespace cppcache::cache::internal
