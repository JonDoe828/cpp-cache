#pragma once

namespace cppcache::cache {

// Common interface of all cache replacement policies.
template <typename Key, typename Value> class ICachePolicy {
public:
  virtual ~ICachePolicy() = default;

  // Inserts `value` under `key`, or overwrites the existing value. May evict
  // another entry to stay within capacity.
  virtual void put(const Key &key, const Value &value) = 0;

  // Looks up `key`. On a hit, copies the value into `value` and returns true;
  // on a miss, returns false and leaves `value` untouched.
  virtual bool get(const Key &key, Value &value) = 0;

  // Looks up `key` and returns its value. A miss returns a default-constructed
  // Value, so callers that must tell a miss from a stored default value should
  // use the bool overload instead.
  virtual Value get(const Key &key) = 0;
};

} // namespace cppcache::cache
