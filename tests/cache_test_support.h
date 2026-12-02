#pragma once

#include <cstddef>
#include <functional>
#include <new>

namespace cache_test {

// Key whose copy constructor throws on the Nth copy after being armed.
struct FlakyKey {
  int id{0};
  static inline int copiesUntilThrow = 0;

  FlakyKey() = default;
  explicit FlakyKey(int value) : id(value) {}
  FlakyKey(const FlakyKey &other) : id(other.id) {
    if (copiesUntilThrow > 0 && --copiesUntilThrow == 0)
      throw std::bad_alloc();
  }
  FlakyKey &operator=(const FlakyKey &) = default;
  bool operator==(const FlakyKey &other) const { return id == other.id; }
};

class ScopedCopyFailure {
public:
  explicit ScopedCopyFailure(int copy) { FlakyKey::copiesUntilThrow = copy; }
  ~ScopedCopyFailure() { FlakyKey::copiesUntilThrow = 0; }

  ScopedCopyFailure(const ScopedCopyFailure &) = delete;
  ScopedCopyFailure &operator=(const ScopedCopyFailure &) = delete;
};

} // namespace cache_test

template <> struct std::hash<cache_test::FlakyKey> {
  std::size_t operator()(const cache_test::FlakyKey &key) const noexcept {
    return std::hash<int>{}(key.id);
  }
};
