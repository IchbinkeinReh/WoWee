#pragma once

// One image's or buffer's allocation that held its thread for a second or
// more, said in the log with what it was and how full the memory was then.
// A load once drew no frame for 17.5 s; the main thread was found in the
// driver's vkAllocateMemory for a terrain blend texture's own memory, on the
// first load after another client had closed. Whether the heap was full is
// what a repeat has to show, so the slow call says it. Measurement only.
#include <cstdint>
#include <cstdio>
#include <string>

namespace wowee::rendering::slow_allocation {

// From this long a call is reported.
inline constexpr double kReportFromMs = 1000.0;
// At most one line in this long, whatever else is slow meanwhile.
inline constexpr int64_t kQuietMs = 10000;

struct HeapUse {
    uint64_t usage = 0;   // the process's, bytes (VmaBudget::usage)
    uint64_t budget = 0;  // bytes (VmaBudget::budget)
};

// Whether a call of `ms` is said now, `lastMs` the time of the last one said
// (INT64_MIN for none); taken when it is.
inline bool due(double ms, int64_t nowMs, int64_t& lastMs) {
    if (ms < kReportFromMs) return false;
    if (lastMs != INT64_MIN && nowMs - lastMs < kQuietMs) return false;
    lastMs = nowMs;
    return true;
}

// "Slow allocation: image 512x512 took 1678 ms, 1024 KB, dedicated; heaps
// (MB used of budget): 0 7210/7800, 1 900/16000"
inline std::string line(const char* what, double ms, uint64_t bytes, bool dedicated, const HeapUse* heaps,
                        uint32_t heapCount) {
    char head[160];
    std::snprintf(head, sizeof(head), "Slow allocation: %s took %.0f ms, %llu KB, %s; heaps (MB used of budget):",
                  what ? what : "?", ms, static_cast<unsigned long long>(bytes >> 10),
                  dedicated ? "dedicated" : "shared");
    std::string s = head;
    for (uint32_t i = 0; i < heapCount; ++i) {
        char part[64];
        std::snprintf(part, sizeof(part), "%s %u %llu/%llu", i ? "," : "", i,
                      static_cast<unsigned long long>(heaps[i].usage >> 20),
                      static_cast<unsigned long long>(heaps[i].budget >> 20));
        s += part;
    }
    return s;
}

}  // namespace wowee::rendering::slow_allocation
