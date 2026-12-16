#pragma once

// What a container holds on the heap, for /mem's rows: an estimate, made the
// same way on every standard library, not an exact count. A string's
// characters count only when they are outside the string (past its short
// buffer); a hash map's node is its value plus two pointers, rounded up to the
// allocator's 16 bytes, and its buckets one pointer each; an ordered map's
// node is its value plus four pointer-sized fields. Measurement only.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wowee {
namespace core {
namespace memory_estimate {

/// Round up to the 16 bytes every desktop and phone allocator hands out.
constexpr uint64_t heapBlock(uint64_t bytes) { return (bytes + 15u) & ~uint64_t{15u}; }

/// The characters a string keeps outside itself: 0 while they sit in its own
/// short buffer.
inline uint64_t stringHeap(const std::string& s) {
    const char* self = reinterpret_cast<const char*>(&s);
    const char* data = s.data();
    if (data >= self && data < self + sizeof(std::string)) return 0;
    return heapBlock(uint64_t(s.capacity()) + 1u);
}

/// A vector's own block (its capacity), not what its elements hold.
template <typename T>
uint64_t vectorHeap(const std::vector<T>& v) {
    return v.capacity() == 0 ? 0 : heapBlock(uint64_t(v.capacity()) * sizeof(T));
}

/// A hash map's or hash set's nodes and buckets, not what its values hold.
template <typename HashContainer>
uint64_t hashHeap(const HashContainer& m) {
    using V = typename HashContainer::value_type;
    return uint64_t(m.size()) * heapBlock(sizeof(V) + 2u * sizeof(void*)) +
           uint64_t(m.bucket_count()) * sizeof(void*);
}

/// An ordered map's or set's nodes, not what its values hold.
template <typename OrderedContainer>
uint64_t treeHeap(const OrderedContainer& m) {
    using V = typename OrderedContainer::value_type;
    return uint64_t(m.size()) * heapBlock(sizeof(V) + 4u * sizeof(void*));
}

}  // namespace memory_estimate
}  // namespace core
}  // namespace wowee
