// /mem's container estimates (core/memory_estimate.hpp): a short string held
// inside itself costs nothing more, a long one its capacity; containers count
// their blocks and nodes, rounded to 16 bytes.
#include <catch_amalgamated.hpp>

#include "core/memory_estimate.hpp"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace me = wowee::core::memory_estimate;

TEST_CASE("memory estimate rounds to heap blocks", "[memory_estimate]") {
    CHECK(me::heapBlock(0) == 0);
    CHECK(me::heapBlock(1) == 16);
    CHECK(me::heapBlock(16) == 16);
    CHECK(me::heapBlock(17) == 32);
}

TEST_CASE("memory estimate counts only a string's outside characters", "[memory_estimate]") {
    const std::string empty;
    CHECK(me::stringHeap(empty) == 0);
    const std::string shortText = "abc";
    CHECK(me::stringHeap(shortText) == 0);
    const std::string longText(200, 'x');
    CHECK(me::stringHeap(longText) >= 201);
    CHECK(me::stringHeap(longText) % 16 == 0);
}

TEST_CASE("memory estimate counts containers' blocks", "[memory_estimate]") {
    std::vector<uint32_t> v;
    CHECK(me::vectorHeap(v) == 0);
    v.reserve(10);
    CHECK(me::vectorHeap(v) >= 40);

    std::unordered_map<uint32_t, uint64_t> h;
    CHECK(me::hashHeap(h) == h.bucket_count() * sizeof(void*));
    for (uint32_t i = 0; i < 100; ++i) h[i] = i;
    CHECK(me::hashHeap(h) >= 100 * (sizeof(std::pair<const uint32_t, uint64_t>) + 2 * sizeof(void*)));

    std::map<uint32_t, uint32_t> t;
    CHECK(me::treeHeap(t) == 0);
    t[1] = 2;
    t[3] = 4;
    CHECK(me::treeHeap(t) == 2 * me::heapBlock(sizeof(std::pair<const uint32_t, uint32_t>) + 4 * sizeof(void*)));
}
