#pragma once

#include "core/thread_priority.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <type_traits>
#include <vector>

namespace wowee {
namespace core {

// Persistent worker pool for short-lived parallel jobs that run every frame
// (bone matrix computation, secondary command buffer recording, collision
// floor queries). Replaces per-frame std::async calls, which create and
// destroy an OS thread per invocation on libstdc++/libc++ - hundreds of
// thread spawns per second at typical frame rates.
//
// Tasks submitted to the pool must not block waiting on other pool tasks,
// with one sanctioned exception: a task may submit chunked sub-work and wait
// for it, provided it also processes a share of that work on its own thread
// (caller-runs-a-chunk pattern). All other tasks are non-blocking compute,
// so the queue always drains and such waits always complete.
class ThreadPool {
public:
    /// `onStart`, where given, runs first on each of the pool's threads.
    explicit ThreadPool(size_t threadCount, std::function<void()> onStart = {}) {
        workers_.reserve(threadCount);
        for (size_t i = 0; i < threadCount; ++i) {
            workers_.emplace_back([this, onStart]() {
                if (onStart) onStart();
                workerLoop();
            });
        }
    }

    ~ThreadPool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& w : workers_) {
            if (w.joinable()) w.join();
        }
    }

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Shared pool for per-frame render/update work, sized for the machine.
    //
    // The two shared pools are never destroyed. A process that ends through
    // ExitProcess with them still running - a crash's exit, an exit under a
    // job's memory limit - has its workers killed while they wait on cv_, and
    // the destructor run afterwards by the C runtime's exit handlers then
    // destroyed a condition variable with waiters that would never leave:
    // MinGW's pthread_cond_destroy waits for them, forever. The client sat at
    // its last thread with gigabytes still committed, and could not be ended.
    static ThreadPool& frameWorkers() {
        static ThreadPool* pool = new ThreadPool(defaultThreadCount());
        return *pool;
    }

    // Small, separate pool for blocking filesystem work. Keeping it distinct from
    // frameWorkers prevents a slow disk read from occupying render/update workers.
    static ThreadPool& ioWorkers() {
        static ThreadPool* pool = new ThreadPool(2, [] { setThisThreadRole(ThreadRole::Background); });
        return *pool;
    }

    // Schedule fn on a worker thread. The returned future carries fn's result
    // or any exception it threw (same semantics as std::async).
    template <typename F>
    auto submit(F&& fn) -> std::future<std::invoke_result_t<std::decay_t<F>>> {
        using R = std::invoke_result_t<std::decay_t<F>>;
        auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(fn));
        std::future<R> fut = task->get_future();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.emplace([task]() { (*task)(); });
        }
        cv_.notify_one();
        return fut;
    }

    [[nodiscard]] size_t threadCount() const { return workers_.size(); }

    // fn(i) for every i below count, on this thread and on up to `helpers`
    // of the pool's at once; returns when all are done. The items are taken
    // one at a time by whoever is free, this thread included, and it waits
    // for the items alone, never for a helper the pool has not started yet -
    // so a pool busy with long jobs (the world's recording) makes it no
    // slower than doing them all here. fn must write only what its own item
    // owns. A helper started after the last item finds none and touches
    // nothing of the caller's.
    template <typename F>
    void parallelFor(size_t count, size_t helpers, F&& fn) {
        if (count == 0) return;
        if (count == 1 || helpers == 0) {
            for (size_t i = 0; i < count; ++i) fn(i);
            return;
        }
        struct State {
            std::atomic<size_t> next{0};
            std::atomic<size_t> done{0};
            std::mutex mutex;
            std::condition_variable allDone;
            std::exception_ptr error;
        };
        auto state = std::make_shared<State>();
        auto* body = &fn;
        const auto work = [state, body, count]() {
            for (;;) {
                const size_t i = state->next.fetch_add(1, std::memory_order_relaxed);
                if (i >= count) return;
                try {
                    (*body)(i);
                } catch (...) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (!state->error) state->error = std::current_exception();
                }
                if (state->done.fetch_add(1, std::memory_order_acq_rel) + 1 == count) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->allDone.notify_all();
                }
            }
        };
        const size_t extra = std::min(helpers, count - 1);
        for (size_t h = 0; h < extra; ++h) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                tasks_.emplace(work);
            }
            cv_.notify_one();
        }
        work();
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->allDone.wait(lock, [&] { return state->done.load(std::memory_order_acquire) == count; });
        }
        if (state->error) std::rethrow_exception(state->error);
    }

private:
    static size_t defaultThreadCount() {
        // Asked for outright, to measure by.
        if (const char* asked = std::getenv("WOWEE_FRAME_WORKERS")) {
            if (const long n = std::strtol(asked, nullptr, 10); n >= 1 && n <= 64) return static_cast<size_t>(n);
        }
        size_t hw = std::thread::hardware_concurrency();
        if (hw == 0) hw = 4;
        // Leave a core for the main thread; cap for very wide machines.
        size_t count = (hw > 1) ? hw - 1 : 1;
        if (count < 2) count = 2;
        if (count > 16) count = 16;
        return count;
    }

    void workerLoop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() { return stop_ || !tasks_.empty(); });
                if (stop_ && tasks_.empty()) return;
                task = std::move(tasks_.front());
                tasks_.pop();
            }
            task();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<std::function<void()>> tasks_;
    std::vector<std::thread> workers_;
    bool stop_ = false;
};

// Waits, at the end of its scope, for a pool task still running: for one whose
// captures or data must not be let go of under it, where the code between the
// launch and the join can throw - a pool's future, unlike std::async's, does
// not wait when it is destroyed. Made before the launch, after the future.
class JoinOnExit {
public:
    explicit JoinOnExit(std::future<void>& future) : future_(future) {}
    ~JoinOnExit() {
        if (future_.valid()) future_.wait();
    }
    JoinOnExit(const JoinOnExit&) = delete;
    JoinOnExit& operator=(const JoinOnExit&) = delete;

private:
    std::future<void>& future_;
};

} // namespace core
} // namespace wowee
