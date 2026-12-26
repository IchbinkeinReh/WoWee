#include "rendering/parallel_build.hpp"

#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace wowee {
namespace rendering {

unsigned parallelBuildThreads(unsigned cores) { return std::clamp(cores > 2 ? cores - 2 : 1u, 1u, 4u); }

unsigned parallelBuildThreads() { return parallelBuildThreads(std::thread::hardware_concurrency()); }

void buildInParallel(size_t count, const std::function<void(size_t)>& job) {
    if (count == 0) return;
    std::atomic<size_t> next{0};
    std::exception_ptr failure;
    std::mutex failureMutex;
    const auto work = [&] {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
            try {
                job(i);
            } catch (...) {
                const std::lock_guard<std::mutex> lock(failureMutex);
                if (!failure) failure = std::current_exception();
            }
        }
    };
    const size_t workers = std::min<size_t>(parallelBuildThreads(), count) - 1;
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t t = 0; t < workers; ++t) threads.emplace_back(work);
    work();
    for (auto& t : threads) t.join();
    if (failure) std::rethrow_exception(failure);
}

}  // namespace rendering
}  // namespace wowee
