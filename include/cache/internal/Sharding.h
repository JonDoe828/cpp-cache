#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <thread>

namespace cppcache::cache::internal {

// Chooses how many shards a sharded cache uses. A positive `requested` is
// honoured; otherwise the hardware concurrency is used. The result is capped
// at `capacity` so that no shard is created with zero capacity, and is never
// less than one.
inline std::size_t resolveShardCount(std::size_t capacity, int requested) {
  std::size_t count = requested > 0
                          ? static_cast<std::size_t>(requested)
                          : std::max(1u, std::thread::hardware_concurrency());
  if (capacity > 0)
    count = std::min(count, capacity);
  return std::max<std::size_t>(1, count);
}

// Maps a key to the index of the shard that owns it, in [0, shardCount).
template <typename Key>
std::size_t shardIndex(const Key &key, std::size_t shardCount) {
  return std::hash<Key>{}(key) % shardCount;
}

} // namespace cppcache::cache::internal
