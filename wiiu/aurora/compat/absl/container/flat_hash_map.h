#pragma once
// Abseil container replacement for the Wii U build of Aurora; see ../../README.md.

#include "../hash/hash.h"

#include <unordered_map>
#include <unordered_set>

namespace absl {

template <class K, class V, class HashFn = absl::Hash<K>, class Eq = std::equal_to<K>,
          class Alloc = std::allocator<std::pair<const K, V>>>
using flat_hash_map = std::unordered_map<K, V, HashFn, Eq, Alloc>;

template <class K, class V, class HashFn = absl::Hash<K>, class Eq = std::equal_to<K>,
          class Alloc = std::allocator<std::pair<const K, V>>>
using node_hash_map = std::unordered_map<K, V, HashFn, Eq, Alloc>;

template <class K, class HashFn = absl::Hash<K>, class Eq = std::equal_to<K>, class Alloc = std::allocator<K>>
using flat_hash_set = std::unordered_set<K, HashFn, Eq, Alloc>;

template <class K, class HashFn = absl::Hash<K>, class Eq = std::equal_to<K>, class Alloc = std::allocator<K>>
using node_hash_set = std::unordered_set<K, HashFn, Eq, Alloc>;

template <class Container, class Predicate>
typename Container::size_type erase_if(Container& container, Predicate predicate) {
  return std::erase_if(container, predicate);
}

} // namespace absl
