#include "core/dropin.hpp"
#include "core/android_crash.hpp"
#include "core/application.hpp"
#include "core/config_paths.hpp"
#include "core/logger.hpp"
#include "core/version.hpp"
#include "core/platform.hpp"
#ifndef WOWEE_MOBILE
#include "mcp/options.hpp"
#endif
#include <exception>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include "core/stall_report.hpp"
#include "core/thread_priority.hpp"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif
#include "core/env.hpp"
#include <cctype>
#include <filesystem>

#include "core/data_paths.hpp"
#include "core/data_prompt.hpp"
#include <string>
#include <SDL3/SDL.h>
// SDLActivity loads libwowee.so and calls SDL_main, the name this header gives
// main(). SDL2's SDL.h pulled it in; SDL3's does not, and without it the
// library exports only main and the activity has nothing to call.
#include "core/platform.hpp"
// iOS too: SDL_main.h is where SDL3 starts UIApplicationMain and calls this
// main from inside it.
#ifdef WOWEE_MOBILE
#include <SDL3/SDL_main.h>
#endif
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// backtrace(3) and friends live in libSystem on macOS and in glibc on Linux, so
// the useful crash report - faulting address, symbolized frames, a copy in the
// crash log - works the same on both. It used to be guarded on __linux__ alone,
// which left a macOS crash with no backtrace and no log at all. Only the X11
// mouse ungrab below is genuinely Linux-specific.
#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#include <libgen.h>
#include <cstdio>
#include <cstring>
// Bionic ships execinfo.h but declares backtrace() only from API 33, and this
// build targets lower. The crash log keeps everything but its stack section on
// Android, where logcat carries a native trace anyway.
#if !defined(__ANDROID__)
#define WOWEE_HAS_BACKTRACE 1
#include <execinfo.h>
#endif
#endif

// Android defines __linux__ and has no X11, so the mouse-ungrab path is gated
// on both. The other Linux branches in this file - /proc/self/exe, the
// backtrace - are correct there and are left alone.
#if defined(__linux__) && !defined(__ANDROID__)
#include <X11/Xlib.h>

// Keep a persistent X11 connection for emergency mouse release in signal handlers.
// XOpenDisplay inside a signal handler is unreliable, so we open it once at startup.
static Display* g_emergencyDisplay = nullptr;

static void releaseMouseGrab() {
    if (g_emergencyDisplay) {
        XUngrabPointer(g_emergencyDisplay, CurrentTime);
        XUngrabKeyboard(g_emergencyDisplay, CurrentTime);
        XFlush(g_emergencyDisplay);
    }
}
#else
static void releaseMouseGrab() {}
#endif

#ifdef WOWEE_HAS_BACKTRACE
static void crashHandlerSigaction(int sig, siginfo_t* info, void* /*ucontext*/) {
    releaseMouseGrab();
    void* frames[64];
    int n = backtrace(frames, 64);
    const char* sigName = (sig == SIGSEGV) ? "SIGSEGV" :
                          (sig == SIGABRT) ? "SIGABRT" :
                          (sig == SIGFPE)  ? "SIGFPE"  : "UNKNOWN";
    void* faultAddr = info ? info->si_addr : nullptr;
    fprintf(stderr, "\n=== CRASH: signal %s (%d) faultAddr=%p ===\n",
            sigName, sig, faultAddr);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    FILE* f = fopen("/tmp/wowee_debug.log", "a");
    if (f) {
        fprintf(f, "\n=== CRASH: signal %s (%d) faultAddr=%p ===\n",
                sigName, sig, faultAddr);
        fflush(f);
        backtrace_symbols_fd(frames, n, fileno(f));
        fclose(f);
    }
    // Re-raise with default handler
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigaction(sig, &sa, nullptr);
    raise(sig);
}
#else
static void crashHandler(int sig) {
    releaseMouseGrab();
#ifdef _WIN32
    if (sig == SIGABRT || sig == SIGSEGV || sig == SIGFPE) {
        wowee::core::stall_report::writeCrash(sig == SIGABRT ? "SIGABRT (abort)"
                                              : sig == SIGSEGV ? "SIGSEGV" : "SIGFPE");
    }
#endif
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}
#endif

#ifdef _WIN32
// What ended a Windows run that left no trace: an exception nothing caught
// (std::terminate, then abort - exit code 3, and nothing in the log), or a
// fault no handler took. Each writes crash_report.txt with every thread's
// stack before the process goes.
static LONG WINAPI unhandledExceptionReport(EXCEPTION_POINTERS* info) {
    char reason[160];
    const auto* rec = info ? info->ExceptionRecord : nullptr;
    const unsigned long code = rec ? static_cast<unsigned long>(rec->ExceptionCode) : 0ul;
    // The ones worth a name. 0x20474343 is how libgcc raises a C++ throw on
    // Windows; seen here, nothing caught it - an exception out of a thread.
    const char* what = code == 0xC0000005ul ? "access violation"
                     : code == 0x20474343ul ? "C++ exception"
                     : code == 0xC00000FDul ? "stack overflow"
                     : code == 0xC0000409ul ? "fast fail"
                     : code == 0xC0000094ul ? "integer division by zero"
                     : "exception";
    std::snprintf(reason, sizeof(reason), "%s nothing handled (0x%08lx) at %p", what, code,
                  rec ? rec->ExceptionAddress : nullptr);
    wowee::core::stall_report::writeCrash(reason, info ? info->ContextRecord : nullptr);
    return EXCEPTION_CONTINUE_SEARCH;
}

[[noreturn]] static void terminateReport() {
    char reason[512] = "std::terminate with no exception";
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& ex) {
            std::snprintf(reason, sizeof(reason), "std::terminate: uncaught %s", ex.what());
        } catch (...) {
            std::snprintf(reason, sizeof(reason), "std::terminate: uncaught non-standard exception");
        }
    }
    wowee::core::stall_report::writeCrash(reason);
    std::signal(SIGABRT, SIG_DFL);
    std::abort();
}
#endif

static wowee::core::LogLevel readLogLevelFromEnv() {
    const char* raw = std::getenv("WOWEE_LOG_LEVEL");
    if (!raw || !*raw) return wowee::core::LogLevel::WARNING;
    std::string level(raw);
    for (char& c : level) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (level == "debug") return wowee::core::LogLevel::DEBUG;
    if (level == "info") return wowee::core::LogLevel::INFO;
    if (level == "warn" || level == "warning") return wowee::core::LogLevel::WARNING;
    if (level == "error") return wowee::core::kLogLevelError;
    if (level == "fatal") return wowee::core::LogLevel::FATAL;
    return wowee::core::LogLevel::WARNING;
}

/// Point the client at the per-user data directory, if an extraction is there.
///
/// Only when nobody has said otherwise, and only when that directory actually
/// holds an extraction - so a first run with nothing installed still falls
/// through to Data/ beside the executable, which is what a development tree
/// and a portable install both want.
///
/// This was macOS only, which left the asset manager and the client with no
/// agreed destination on Linux or Windows at all: the manager wrote wherever
/// the terminal was and the client looked beside itself.
#if defined(WOWEE_IOS)
namespace wowee::ui {
/// data_folder_picker_ios.mm: the folder a stored bookmark names, opened for
/// this run (startAccessingSecurityScopedResource); empty when it cannot be.
std::string iosResolveFolderBookmark(const std::string& base64);
}
#endif

static void selectUserDataPath() {
    if (std::getenv("WOW_DATA_PATH")) return;

#if defined(WOWEE_IOS)
    // A folder chosen outside the app's own container opens only through the
    // bookmark the document picker granted, and its path may differ from the
    // one written down when it was chosen. Resolved first, every start.
    if (const std::string bookmark = wowee::core::getCustomDataBookmark(); !bookmark.empty()) {
        const std::string at = wowee::ui::iosResolveFolderBookmark(bookmark);
        if (!at.empty()) {
            std::filesystem::path root = wowee::core::resolveDataFolderChoice(at);
            if (root.empty()) root = at;
            wowee::core::setEnvVar("WOW_DATA_PATH", root.string().c_str(), /*overwrite=*/false);
            return;
        }
        LOG_WARNING("The chosen game data folder could not be opened again; looking in the "
                    "default places instead");
    }
#endif

    // The folder chosen at the login screen, ahead of the default search. Not
    // when it has gone - an external drive that is not plugged in - where the
    // client starts from the default rather than from an empty folder, and
    // says why.
    if (const std::string chosen = wowee::core::getCustomDataRoot(); !chosen.empty()) {
        std::error_code ec;
        if (std::filesystem::is_directory(chosen, ec)) {
            wowee::core::setEnvVar("WOW_DATA_PATH", chosen.c_str(), /*overwrite=*/false);
            return;
        }
        LOG_WARNING("The chosen game data folder ", chosen,
                    " is not there; looking in the default places instead");
    }

    const std::filesystem::path dataRoot = wowee::core::userDataRoot();
    if (!wowee::core::holdsExtraction(dataRoot)) return;

    wowee::core::setEnvVar("WOW_DATA_PATH", dataRoot.string().c_str(), /*overwrite=*/false);
}

int main([[maybe_unused]] int argc, [[maybe_unused]] char* argv[]) {
#ifndef WOWEE_MOBILE
    // The few things the command line says. Before anything is opened, so that
    // --help is only that.
    const wowee::mcp::Options mcpOptions = wowee::mcp::parseOptions(argc, argv);
    if (mcpOptions.help) {
        std::fputs(wowee::mcp::helpText().c_str(), stdout);
        return 0;
    }
#endif
#ifdef __ANDROID__
    // Everything after this opens its files relative to the working directory,
    // which on Android is not a directory that holds any of them.
    wowee::core::enterResourceRoot();
#endif
#ifndef _WIN32
    // Writing to a socket the server has already closed raises SIGPIPE, whose
    // default action is to terminate - the client would vanish mid-frame with
    // no log line and no crash report, because SIGPIPE is not one of the
    // signals handled below. Ignoring it makes send() answer EPIPE instead,
    // which the send paths already handle: they log the failure and stop
    // writing, and the recv side sees the closed connection and disconnects.
    //
    // Done process-wide rather than per-socket: the flag that suppresses this
    // at the call site is spelled differently on each platform (MSG_NOSIGNAL
    // on Linux, the SO_NOSIGPIPE socket option on macOS/BSD), and nothing here
    // wants SIGPIPE for anything.
    std::signal(SIGPIPE, SIG_IGN);
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    g_emergencyDisplay = XOpenDisplay(nullptr);
#endif
#ifdef WOWEE_HAS_BACKTRACE
    // Use sigaction for SIGSEGV/SIGABRT/SIGFPE to get si_addr (faulting address)
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = crashHandlerSigaction;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
        sigaction(SIGFPE,  &sa, nullptr);
    }
    std::signal(SIGTERM, [](int) { std::_Exit(1); });
    std::signal(SIGINT,  [](int) { std::_Exit(1); });
#elif defined(__ANDROID__)
    // Android already has a crash reporter, and it is a far better one than
    // this: debuggerd writes a symbolised tombstone and the abort message to
    // logcat. Ours writes a backtrace to stderr, which on Android goes nowhere,
    // and installing it costs the tombstone. So only the two exit signals here;
    // the fault signals get core/android_crash.hpp once the log is open, which
    // writes into the log and then hands each on to debuggerd.
    std::signal(SIGTERM, crashHandler);
    std::signal(SIGINT,  crashHandler);
#else
#ifdef _WIN32
    SetUnhandledExceptionFilter(unhandledExceptionReport);
    std::set_terminate(terminateReport);
#endif
    std::signal(SIGSEGV, crashHandler);
    std::signal(SIGABRT, crashHandler);
    std::signal(SIGFPE,  crashHandler);
    std::signal(SIGTERM, crashHandler);
    std::signal(SIGINT,  crashHandler);
#endif
    // Change working directory so relative asset paths resolve from any launch
    // location. A signed macOS bundle keeps data in Contents/Resources because
    // Contents/MacOS may contain code only.
#ifdef __APPLE__
    // MoltenVK translates a frame into Metal inside vkQueueSubmit, and by
    // default it does that on the thread that submits - the main thread, which
    // is also the one running the game and the interface. A profile on an
    // Intel MacBook Air put that translation at a third of the main thread
    // (endFrame, ~45ms a frame). Asynchronous submits hand it to MoltenVK's
    // own dispatch queue instead; the command buffers already outlive the
    // submit until their fence, which is all Vulkan asks of them. Set before
    // anything loads MoltenVK, since it reads its configuration once, and
    // without overwrite so MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=1 still
    // restores the old behaviour.
    wowee::core::setEnvVar("MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS", "0", /*overwrite=*/false);
    {
        uint32_t bufSize = 0;
        _NSGetExecutablePath(nullptr, &bufSize);
        std::string exePath(bufSize, '\0');
        _NSGetExecutablePath(exePath.data(), &bufSize);
        const std::filesystem::path executableDir =
            std::filesystem::path(exePath.c_str()).parent_path();
        const std::filesystem::path resourceDir =
            executableDir.parent_path() / "Resources";
        const std::filesystem::path runtimeDir =
            std::filesystem::is_directory(resourceDir / "assets")
                ? resourceDir
                : executableDir;
        if (chdir(runtimeDir.c_str()) != 0) {}
    }
#elif defined(__linux__)
    {
        char buf[4096];
        ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (len > 0) { buf[len] = '\0'; if (chdir(dirname(buf)) != 0) {} }
    }
#endif

    // After the working directory is settled, and on every platform: this used
    // to sit inside the macOS branch above, so Linux and Windows went on
    // looking beside the executable for assets the asset manager had written
    // to their own per-user directory.
    // Copied into an original client's folder: work from WoWee\ beside the
    // executable and read the client's Data\ in place (core/dropin.hpp).
    // Before selectUserDataPath, which keeps a WOW_DATA_PATH this sets.
    const std::string dropInNote = wowee::core::enterDropInRoot();
    selectUserDataPath();

    try {
        wowee::core::Logger::getInstance().setLogLevel(readLogLevelFromEnv());
        LOG_INFO("=== Wowee Native Client ===");
        // At warning level, with the platform, because a log sent in after a
        // crash is filtered to warnings and errors. Which build produced it is
        // the first question asked of any report and the log did not answer it:
        // a device loss on a version predating the fix for that very loss reads
        // exactly like a new one.
#if defined(_WIN32)
        constexpr const char* kPlatform = "windows";
#elif defined(__ANDROID__)
        constexpr const char* kPlatform = "android";
#elif defined(WOWEE_IOS)
        constexpr const char* kPlatform = "ios";
#elif defined(__APPLE__)
        constexpr const char* kPlatform = "macos";
#elif defined(__linux__)
        constexpr const char* kPlatform = "linux";
#else
        constexpr const char* kPlatform = "unknown-platform";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        constexpr const char* kArch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
        constexpr const char* kArch = "x86-64";
#else
        constexpr const char* kArch = "unknown-arch";
#endif
        LOG_WARNING("Wowee ", wowee::core::kVersionString, " ", kPlatform, " ", kArch);
        // Android: a native crash appends its report to this log and then
        // goes on to debuggerd (core/android_crash.hpp); the log is open now.
        wowee::core::android_crash::install(wowee::core::Logger::getInstance().logFilePath());
        if (!dropInNote.empty()) LOG_WARNING(dropInNote);
        LOG_INFO("Starting application...");

        // Seed portable config from the per-user location on first portable launch.
        wowee::core::migratePortableConfigIfNeeded();

        wowee::core::Application app;
#ifndef WOWEE_MOBILE
        for (const auto& problem : mcpOptions.problems) {
            LOG_ERROR("MCP server: ", problem, "; not started");
        }
        app.setMcpOptions(mcpOptions);
#endif

        if (!app.initialize()) {
            LOG_FATAL("Failed to initialize application");
            return 1;
        }

        wowee::core::setThisThreadRole(wowee::core::ThreadRole::Main);
        app.run();
        app.shutdown();

        LOG_INFO("Application exited successfully");
#if defined(__linux__) && !defined(__ANDROID__)
        if (g_emergencyDisplay) { XCloseDisplay(g_emergencyDisplay); g_emergencyDisplay = nullptr; }
#endif
        return 0;
    }
    catch (const std::exception& e) {
        releaseMouseGrab();
        LOG_FATAL("Unhandled exception: ", e.what());
        return 1;
    }
    catch (...) {
        releaseMouseGrab();
        LOG_FATAL("Unknown exception occurred");
        return 1;
    }
}
