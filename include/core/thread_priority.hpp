#pragma once

namespace wowee {
namespace core {

/// How a thread of the client stands against its others when more of them want
/// to run than there are cores.
enum class ThreadRole {
    Main,        ///< the frame waits on it: a step above the others
    Background,  ///< streaming and disk reads, which no frame waits on: a step below
};

/// Gives the calling thread its role's priority. The frame workers keep the
/// system's default: the main thread joins them several times a frame, and
/// lowered it would only wait longer. A system that refuses (Linux lets no
/// ordinary process raise a thread) leaves the thread as it was.
/// WOWEE_THREAD_PRIORITY=0 leaves every thread at the default, to measure by.
void setThisThreadRole(ThreadRole role);

}  // namespace core
}  // namespace wowee
