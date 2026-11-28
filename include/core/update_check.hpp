#pragma once

/// Whether a newer WoWee has been released, asked of GitHub once at startup.
///
/// Telling somebody a fix exists is most of the value of having made it: a
/// bug reported against a version that was corrected weeks ago costs both
/// sides the whole exchange to discover that. This only ever reads - it
/// downloads nothing and installs nothing, and says where the release is so
/// the person decides.
///
/// Off unless the setting says otherwise, because it is a request to a third
/// party made on the player's connection.

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/https_get.hpp"

namespace wowee::core {

class UpdateCheck {
public:
    ~UpdateCheck();

    /// Ask, on a thread of its own. Returns immediately. Does nothing when
    /// the check is switched off, when one has already run this session, or
    /// when this build has no version to compare against.
    void start();

    /// The newer version's tag, or empty when there is none, the check has
    /// not finished, or it failed. Safe to call every frame.
    [[nodiscard]] std::string newerVersion() const;

    /// Where to get it. Empty until there is something to get.
    [[nodiscard]] std::string releaseUrl() const;

    /// True once the answer is in, whatever the answer was.
    [[nodiscard]] bool finished() const { return finished_.load(); }

private:
    void run();

    mutable std::mutex mutex_;
    std::string newerVersion_;
    std::string releaseUrl_;

    std::thread thread_;
    std::atomic<bool> started_{false};
    std::atomic<bool> finished_{false};
};

/// Compare two `vX.Y.Z` tags, ignoring anything git describe appended - or
/// two `build-N-<hash>` tags (the fork's releases and its dev builds) by N.
/// A mixed pair compares as vX.Y.Z, where build-N reads as 0.0.0.
///
/// Exposed for the tests: the ordering is the whole of the decision, and a
/// wrong answer either nags somebody who is current or silences the notice
/// for somebody who is not.
/// @return true when `candidate` is newer than `current`.
[[nodiscard]] bool isNewerVersion(const std::string& candidate, const std::string& current);

/// Whether a `build-M-<hash>` release can only be judged against this build
/// by its commit: this build has commits on top of its own tag
/// (`build-N-<hash>-K-g<commit>`), so M > N says nothing - the release may be
/// of a commit this build already holds. Then the update check asks GitHub
/// how the two commits stand and offers the release only when it is ahead.
[[nodiscard]] bool needsCommitCompare(const std::string& candidate, const std::string& current);

/// The answer of GitHub's compare (`/compare/<ours>...<theirs>`): only
/// "ahead" - the release holds every commit of this build and more - is
/// newer. "identical", "behind", "diverged" and anything unread are not:
/// nothing is offered that is not shown to be newer.
[[nodiscard]] bool compareSaysNewer(const std::string& status);

/// The hash of a `build-N-<hash>` tag, or empty.
[[nodiscard]] std::string buildTagCommit(const std::string& tag);

/// One GET of api.github.com by path. The check hands httpsGet in; the tests
/// hand in GitHub's answers.
using GitHubGet = std::function<HttpsResponse(const std::string& path)>;

/// What the check made of GitHub's answers.
struct UpdateVerdict {
    bool newer = false;      ///< offer `tag`
    std::string tag;         ///< the latest release's tag, or empty
    std::string url;         ///< its page
    std::string compared;    ///< the compare path asked, empty when none was
    std::string status;      ///< the compare's "status", empty when unread
};

/// The whole decision: the latest release (`/releases/latest`), and for a
/// build past its tag GitHub's compare of this build's commit with the
/// release's. A release of this very commit, one shown identical, behind or
/// diverged, and any answer not read are never offered.
[[nodiscard]] UpdateVerdict decideUpdate(const std::string& ourVersion, const std::string& ourCommit,
                                         const GitHubGet& get);

}  // namespace wowee::core
