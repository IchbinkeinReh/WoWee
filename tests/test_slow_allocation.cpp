// The line a slow image or buffer allocation writes (slow_allocation.hpp):
// said from a second on, at most once in ten seconds, with the size, whether
// the allocation has memory of its own, and each heap's use of its budget.
// A load once drew no frame for 17.5 s while its main thread sat in the
// driver's vkAllocateMemory; whether the memory was full then is what the
// line is for. Values worked out by hand.
#include <catch_amalgamated.hpp>

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "rendering/slow_allocation.hpp"

using namespace wowee::rendering::slow_allocation;

TEST_CASE("slow allocation: said from a second on, once in ten seconds", "[slow_allocation]") {
    int64_t last = INT64_MIN;
    CHECK_FALSE(due(999.0, 5000, last));
    CHECK(last == INT64_MIN);  // nothing said, nothing taken
    CHECK(due(1000.0, 5000, last));
    CHECK(last == 5000);
    CHECK_FALSE(due(17000.0, 14999, last));  // within the quiet ten seconds
    CHECK(last == 5000);
    CHECK(due(1200.0, 15000, last));
    CHECK(last == 15000);
}

TEST_CASE("slow allocation: the line says size, kind and every heap's use and budget", "[slow_allocation]") {
    const HeapUse heaps[] = {{7210ull << 20, 7800ull << 20}, {900ull << 20, 16000ull << 20}};
    CHECK(line("image 512x512", 1678.4, 1024ull << 10, true, heaps, 2) ==
          "Slow allocation: image 512x512 took 1678 ms, 1024 KB, dedicated; heaps (MB used of budget): "
          "0 7210/7800, 1 900/16000");
    CHECK(line("buffer", 2500.0, 4096, false, nullptr, 0) ==
          "Slow allocation: buffer took 2500 ms, 4 KB, shared; heaps (MB used of budget):");
}

TEST_CASE("slow allocation: every image and buffer goes through the timing", "[slow_allocation]") {
    // createImage and createVmaBuffer (which createBuffer and the renderers'
    // own buffers go through) time their VMA call; nothing else is asked of
    // the allocator below the threshold.
    const char* src = std::getenv("WOWEE_SOURCE_DIR");
    if (!src) SKIP("WOWEE_SOURCE_DIR not set");
    std::FILE* f = std::fopen((std::string(src) + "/src/rendering/vk_utils.cpp").c_str(), "rb");
    REQUIRE(f);
    std::string text;
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) text.append(buf, n);
    std::fclose(f);
    CHECK(text.find("noteSlowAllocation(allocator, imageResult") != std::string::npos);
    CHECK(text.find("createVmaBufferUntimed(allocator, bufferInfo") != std::string::npos);
    const size_t early = text.find("if (ms < slow_allocation::kReportFromMs) return;");
    const size_t budgets = text.find("for (const VmaBudget& b : budgets) heaps.push_back");
    CHECK(early != std::string::npos);
    CHECK(budgets != std::string::npos);
    CHECK(early < budgets);
}
