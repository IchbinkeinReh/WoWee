#include "core/thread_priority.hpp"

#include "core/logger.hpp"

#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace wowee {
namespace core {

void setThisThreadRole(ThreadRole role) {
    const char* asked = std::getenv("WOWEE_THREAD_PRIORITY");
    if (asked && std::strcmp(asked, "0") == 0) return;
    const bool main = role == ThreadRole::Main;
    bool set = true;
#if defined(_WIN32)
    set = SetThreadPriority(GetCurrentThread(),
                            main ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_BELOW_NORMAL) != 0;
#elif defined(__APPLE__)
    // The main thread has the interactive class from the system already.
    if (!main) set = pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0;
#elif defined(__linux__)
    // A thread's own nice value; raising the main thread's takes a privilege.
    if (!main) set = setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 5) == 0;
#endif
    if (!set) LOG_WARNING("Thread priority not set for the ", main ? "main" : "background", " thread");
}

}  // namespace core
}  // namespace wowee
