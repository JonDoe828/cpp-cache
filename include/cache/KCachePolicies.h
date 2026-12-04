#pragma once

#include "cache/ArcCache.h"
#include "cache/LfuCache.h"
#include "cache/LruCache.h"
#include "cache/internal/KAdmissionCache.h"

namespace cppcache::cache {

template <typename Key, typename Value>
using LruKCache =
    internal::KAdmissionCache<Key, Value, LruCache<Key, Value>, LruCache>;

template <typename Key, typename Value>
using LfuKCache =
    internal::KAdmissionCache<Key, Value, LfuCache<Key, Value>, LruCache>;

template <typename Key, typename Value>
using ArcKCache =
    internal::KAdmissionCache<Key, Value, ArcCache<Key, Value>, LruCache>;

} // namespace cppcache::cache
