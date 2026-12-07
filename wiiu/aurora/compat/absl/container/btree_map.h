#pragma once
// Abseil btree replacement for the Wii U build of Aurora; see ../../README.md.

#include <map>
#include <set>

namespace absl {
template <class K, class V, class Compare = std::less<K>, class Alloc = std::allocator<std::pair<const K, V>>>
using btree_map = std::map<K, V, Compare, Alloc>;
template <class K, class V, class Compare = std::less<K>, class Alloc = std::allocator<std::pair<const K, V>>>
using btree_multimap = std::multimap<K, V, Compare, Alloc>;
template <class K, class Compare = std::less<K>, class Alloc = std::allocator<K>>
using btree_set = std::set<K, Compare, Alloc>;
} // namespace absl
