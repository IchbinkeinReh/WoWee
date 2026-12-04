#pragma once

// A native crash report for Android, into the session log.
//
// On Android a crash left nothing in wowee.log: the log simply stopped, and
// the native trace went only to logcat and the tombstone, which a player
// sending in their log does not have. This installs a handler for SIGSEGV,
// SIGABRT, SIGBUS and SIGFPE that appends a "=== CRASH ===" block to the log -
// the signal, its code, the fault address and the stack, each frame with its
// library and symbol where dladdr knows them - and then hands the signal on
// to the handler that was there before (debuggerd's), so logcat and the
// tombstone still get it.
//
// Everything the handler writes is formatted into stack buffers and written
// with write(2) to a descriptor opened at install time; it allocates nothing
// and takes no lock. Lines the logger still holds in its buffer are not on
// disk (it cannot be flushed from a signal handler); the report is appended
// after what is.
//
// Not a report for every way the process can end: the low-memory killer and
// the system ending the app send SIGKILL, which no handler sees - a log that
// stops with no CRASH block is that, or a hang the system ended.

#include <filesystem>

namespace wowee::core::android_crash {

/// Opens `logFile` for appending and installs the handlers. Does nothing off
/// Android. Safe to call once, after the logger has opened its file.
void install(const std::filesystem::path& logFile);

}  // namespace wowee::core::android_crash
