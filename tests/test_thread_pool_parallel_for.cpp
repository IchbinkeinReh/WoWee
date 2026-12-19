// ThreadPool::parallelFor (thread_pool.hpp): every item once, on the caller
// and the pool's threads, back only when all are done - also when the pool's
// threads are all busy with other work, which is how the frame workers
// stand while the world records. A missed or doubled item would leave a
// light out of the frame or a ground trace unasked, and nothing would fail.
#include <catch_amalgamated.hpp>

#include "core/thread_pool.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

using wowee::core::ThreadPool;

TEST_CASE("parallelFor does every item once", "[thread_pool]") {
    ThreadPool pool(4);
    for (size_t count : {size_t{0}, size_t{1}, size_t{2}, size_t{7}, size_t{1000}}) {
        std::vector<std::atomic<int>> seen(count);
        pool.parallelFor(count, pool.threadCount(), [&](size_t i) { seen[i].fetch_add(1); });
        for (size_t i = 0; i < count; ++i) REQUIRE(seen[i].load() == 1);
    }
}

TEST_CASE("parallelFor with no helpers runs on the caller alone", "[thread_pool]") {
    ThreadPool pool(2);
    const auto caller = std::this_thread::get_id();
    bool elsewhere = false;
    pool.parallelFor(50, 0, [&](size_t) { elsewhere = elsewhere || std::this_thread::get_id() != caller; });
    REQUIRE_FALSE(elsewhere);
}

TEST_CASE("parallelFor finishes while the pool is busy", "[thread_pool]") {
    // Every thread of the pool held by a job until released: the caller does
    // all the items, and does not wait for helpers that never start.
    ThreadPool pool(2);
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    std::vector<std::future<void>> busy;
    for (size_t t = 0; t < pool.threadCount(); ++t) busy.push_back(pool.submit([released] { released.wait(); }));
    std::vector<int> seen(100, 0);
    pool.parallelFor(seen.size(), pool.threadCount(), [&](size_t i) { ++seen[i]; });
    for (int n : seen) REQUIRE(n == 1);
    release.set_value();
    for (auto& f : busy) f.get();
}

TEST_CASE("parallelFor hands an item's exception to the caller", "[thread_pool]") {
    ThreadPool pool(3);
    std::atomic<int> done{0};
    REQUIRE_THROWS_AS(pool.parallelFor(64, pool.threadCount(),
                                       [&](size_t i) {
                                           if (i == 17) throw std::runtime_error("item");
                                           done.fetch_add(1);
                                       }),
                      std::runtime_error);
    // The others were all done before it returned.
    REQUIRE(done.load() == 63);
}

TEST_CASE("JoinOnExit waits for the task when the scope is left by a throw", "[thread_pool]") {
    ThreadPool pool(1);
    std::atomic<bool> done{false};
    try {
        std::future<void> task;
        const wowee::core::JoinOnExit join(task);
        task = pool.submit([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            done = true;
        });
        throw std::runtime_error("between the launch and the join");
    } catch (const std::runtime_error&) {
        REQUIRE(done.load());
    }
}

TEST_CASE("JoinOnExit leaves a joined or never launched task alone", "[thread_pool]") {
    ThreadPool pool(1);
    std::future<void> never, joined;
    {
        const wowee::core::JoinOnExit a(never), b(joined);
        joined = pool.submit([] {});
        joined.get();
    }
    CHECK_FALSE(never.valid());
    CHECK_FALSE(joined.valid());
}

TEST_CASE("a pool's start hook runs once on each of its threads, before any task", "[thread_pool]") {
    std::atomic<int> started{0};
    std::atomic<bool> early{false};
    {
        thread_local bool mine = false;
        ThreadPool pool(3, [&] {
            mine = true;
            started.fetch_add(1);
        });
        std::vector<std::future<void>> tasks;
        for (int i = 0; i < 50; ++i)
            tasks.push_back(pool.submit([&] {
                if (!mine) early = true;
            }));
        for (auto& task : tasks) task.get();
    }
    CHECK(started.load() == 3);
    CHECK_FALSE(early.load());
}
