#pragma once

#include <cstddef>
#include <functional>

namespace wowee {
namespace rendering {

/// How many threads buildInParallel uses for a machine of `cores` (the calling
/// thread included): the cores less two - the main thread's and the loaders'
/// room - at least one, at most four.
[[nodiscard]] unsigned parallelBuildThreads(unsigned cores);
/// The same for this machine (std::thread::hardware_concurrency).
[[nodiscard]] unsigned parallelBuildThreads();

/// Runs job(0) .. job(count - 1), each exactly once, on parallelBuildThreads()
/// threads: the calling one and workers started here and joined before it
/// returns. For pipelines that do not depend on each other, each built into a
/// slot of its own; a job must not write a builder, map or static another job
/// uses. The calling thread takes jobs too, so its pipeline-built hook (the
/// loading screen) runs on between them. An exception from a job is thrown
/// again here, once every thread is joined; the other jobs still run.
void buildInParallel(size_t count, const std::function<void(size_t)>& job);

}  // namespace rendering
}  // namespace wowee
