// buildInParallel: the MSAA change's and the first world entry's pipeline
// variants on a few threads (rendering/parallel_build.hpp).
#include <catch_amalgamated.hpp>

#include "rendering/parallel_build.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using wowee::rendering::buildInParallel;
using wowee::rendering::parallelBuildThreads;

TEST_CASE("the build threads are the cores less two, one to four", "[parallel_build]") {
    CHECK(parallelBuildThreads(0) == 1);
    CHECK(parallelBuildThreads(1) == 1);
    CHECK(parallelBuildThreads(2) == 1);
    CHECK(parallelBuildThreads(3) == 1);
    CHECK(parallelBuildThreads(4) == 2);
    CHECK(parallelBuildThreads(5) == 3);
    CHECK(parallelBuildThreads(6) == 4);
    CHECK(parallelBuildThreads(32) == 4);
    CHECK(parallelBuildThreads() >= 1);
    CHECK(parallelBuildThreads() <= 4);
}

TEST_CASE("every job runs exactly once, into its own slot", "[parallel_build]") {
    for (size_t count : {size_t{0}, size_t{1}, size_t{3}, size_t{72}, size_t{108}}) {
        std::vector<std::atomic<int>> runs(count);
        buildInParallel(count, [&](size_t i) { runs[i].fetch_add(1); });
        for (size_t i = 0; i < count; ++i) CHECK(runs[i].load() == 1);
    }
}

TEST_CASE("the calling thread takes jobs, and no more threads than allowed", "[parallel_build]") {
    const auto caller = std::this_thread::get_id();
    std::mutex m;
    std::set<std::thread::id> seen;
    std::atomic<bool> callerRan{false};
    buildInParallel(64, [&](size_t) {
        const auto id = std::this_thread::get_id();
        if (id == caller) callerRan = true;
        // Long enough that every thread started gets some of them.
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        const std::lock_guard<std::mutex> lock(m);
        seen.insert(id);
    });
    CHECK(callerRan.load());
    CHECK(seen.size() <= parallelBuildThreads());
}

TEST_CASE("every thread is joined before it returns", "[parallel_build]") {
    std::atomic<int> running{0};
    std::atomic<int> done{0};
    buildInParallel(40, [&](size_t) {
        running.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        running.fetch_sub(1);
        done.fetch_add(1);
    });
    CHECK(running.load() == 0);
    CHECK(done.load() == 40);
}

TEST_CASE("a job's exception is thrown again after the rest have run", "[parallel_build]") {
    std::vector<std::atomic<int>> runs(20);
    CHECK_THROWS_AS(buildInParallel(20,
                                    [&](size_t i) {
                                        runs[i].fetch_add(1);
                                        if (i == 7) throw std::runtime_error("job 7");
                                    }),
                    std::runtime_error);
    for (size_t i = 0; i < runs.size(); ++i) CHECK(runs[i].load() == 1);
}
