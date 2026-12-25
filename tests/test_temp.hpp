#pragma once

/// The temporary folder a test writes into: one of this process's own.
///
/// Tests that named their folder in the system temp folder by a fixed name,
/// by std::rand() without a seed, or by an address shared it with the same
/// test in another process: two checkouts' ctest runs at once (or two test
/// binaries of one) created, filled and removed the same folder under each
/// other, and a test failed on a file the other run had just taken away.
/// Under tempRoot() every process has a folder named by its process id, and
/// uniqueName() adds a counter for tests that make several at once. The
/// folder is removed when the process ends, or by a later run once it is a
/// day old when the process could not remove it.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace wowee::test {

inline long processId() {
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(getpid());
#endif
}

/// <system temp>/wowee_tests_<pid>, made on first use and removed at exit.
inline const std::filesystem::path& tempRoot() {
    struct Root {
        std::filesystem::path path;
        Root() {
            std::error_code ec;
            path = std::filesystem::temp_directory_path(ec);
            if (ec) path = std::filesystem::current_path(ec);
            const std::filesystem::path base = path;
            path /= "wowee_tests_" + std::to_string(processId());
            std::filesystem::create_directories(path, ec);
            // A folder a process could not remove (a file it still held open
            // at exit, as the taint log is) is taken away by a later run once
            // it is a day old - no run lasts that long.
            const auto dayAgo = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
            for (std::filesystem::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec)) {
                const std::string name = it->path().filename().string();
                if (name.rfind("wowee_tests_", 0) != 0 || it->path() == path) continue;
                std::error_code timeEc;
                const auto written = std::filesystem::last_write_time(it->path(), timeEc);
                std::error_code removeEc;
                if (!timeEc && written < dayAgo) std::filesystem::remove_all(it->path(), removeEc);
            }
        }
        ~Root() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    };
    static const Root root;
    return root.path;
}

/// prefix plus a number no other call in this process gets.
inline std::string uniqueName(const std::string& prefix) {
    static std::atomic<unsigned> counter{0};
    return prefix + std::to_string(counter.fetch_add(1));
}

}  // namespace wowee::test
