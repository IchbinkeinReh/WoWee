#include "core/update_check.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <string>

#include "core/https_get.hpp"
#include "core/logger.hpp"
#include "core/config_paths.hpp"
#include "core/version.hpp"

namespace wowee::core {
namespace {

constexpr const char* kHost = "api.github.com";
constexpr const char* kPath = "/repos/IchbinkeinReh/WoWee/releases/latest";

/// Read the toggle straight out of settings.cfg.
///
/// The settings panel owns the field and writes the file; reading it back
/// here rather than asking the panel keeps core from depending on the
/// interface for a value it needs before any of it is up. Absent means on,
/// which is the default the panel starts the field at.
bool wantsUpdateCheck() {
    std::ifstream in(getConfigRoot() + "/settings.cfg");
    if (!in.is_open()) return true;
    std::string line;
    while (std::getline(in, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        // The file spells it with underscores, as it spells the rest of
        // its bool rows; the schema key it is bound to has none.
        if (line.substr(0, eq) != "check_for_updates") continue;
        return line.substr(eq + 1) != "0";
    }
    return true;
}

/// The numbers out of a tag, stopping at the first thing that is not one.
///
/// `git describe` gives "v3.1.30" on a tagged build and "v3.1.30-7-gabc1234"
/// seven commits later; both are the 3.1.30 line as far as this is concerned,
/// and the suffix is handled by the caller rather than here.
std::array<long, 3> versionParts(const std::string& tag) {
    std::array<long, 3> parts{0, 0, 0};
    std::size_t at = (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) ? 1 : 0;
    for (long& part : parts) {
        if (at >= tag.size() || std::isdigit(static_cast<unsigned char>(tag[at])) == 0) break;
        char* end = nullptr;
        part = std::strtol(tag.c_str() + at, &end, 10);
        at = static_cast<std::size_t>(end - tag.c_str());
        if (at < tag.size() && tag[at] == '.') ++at;
    }
    return parts;
}

/// The N of a `build-N-<hash>` tag - the form the fork's releases and its
/// dev builds carry - or -1 for any other form. Anything git describe adds
/// after the hash ("-72-g1262e42c", commits on top) is ignored, as for vX.Y.Z.
long buildNumber(const std::string& tag) {
    static const std::string prefix = "build-";
    if (tag.compare(0, prefix.size(), prefix) != 0) return -1;
    std::size_t at = prefix.size();
    if (at >= tag.size() || std::isdigit(static_cast<unsigned char>(tag[at])) == 0) return -1;
    char* end = nullptr;
    const long n = std::strtol(tag.c_str() + at, &end, 10);
    at = static_cast<std::size_t>(end - tag.c_str());
    // A hash must follow: build-482-1a31eac4.
    if (at >= tag.size() || tag[at] != '-' || at + 1 >= tag.size() ||
        std::isxdigit(static_cast<unsigned char>(tag[at + 1])) == 0) {
        return -1;
    }
    return n;
}

/// Whether a tag carries git describe's "-K-g<hash>" after it.
bool hasCommitsOnTop(const std::string& tag) {
    const std::size_t g = tag.rfind("-g");
    if (g == std::string::npos || g == 0 || g + 2 >= tag.size()) return false;
    for (std::size_t i = g + 2; i < tag.size(); ++i)
        if (std::isxdigit(static_cast<unsigned char>(tag[i])) == 0) return false;
    std::size_t k = g;
    while (k > 0 && std::isdigit(static_cast<unsigned char>(tag[k - 1])) != 0) --k;
    return k < g && k > 0 && tag[k - 1] == '-';
}

}  // namespace

std::string buildTagCommit(const std::string& tag) {
    if (buildNumber(tag) < 0) return {};
    const std::size_t at = tag.find('-', 6);
    std::size_t end = at + 1;
    while (end < tag.size() && std::isxdigit(static_cast<unsigned char>(tag[end])) != 0) ++end;
    return tag.substr(at + 1, end - at - 1);
}

bool needsCommitCompare(const std::string& candidate, const std::string& current) {
    return buildNumber(candidate) >= 0 && buildNumber(current) >= 0 && hasCommitsOnTop(current);
}

bool compareSaysNewer(const std::string& status) { return status == "ahead"; }

bool isNewerVersion(const std::string& candidate, const std::string& current) {
    if (candidate.empty() || current.empty()) return false;

    // Both build-N-<hash>: the build numbers decide. A build with commits on
    // top of build-N is not behind release build-N, as for vX.Y.Z below; nor
    // is it shown to be behind a later build-M, which may be of a commit it
    // holds - that takes the commits themselves (needsCommitCompare).
    const long theirBuild = buildNumber(candidate);
    const long ourBuild = buildNumber(current);
    if (theirBuild >= 0 && ourBuild >= 0) {
        if (hasCommitsOnTop(current)) return false;
        return theirBuild > ourBuild;
    }

    const std::array<long, 3> them = versionParts(candidate);
    const std::array<long, 3> us = versionParts(current);
    if (them != us) return them > us;

    // Same numbers, so there is nothing newer to go and get. Either this is
    // exactly that release, or it is a build with commits on top of the tag,
    // which is ahead of the release rather than behind it - somebody running
    // their own build of master should not be sent to download what they are
    // already past.
    return false;
}

UpdateCheck::~UpdateCheck() {
    if (thread_.joinable()) thread_.join();
}

void UpdateCheck::start() {
    if (started_.exchange(true)) return;   // once a session

    if (!wantsUpdateCheck()) {
        finished_.store(true);
        return;
    }
    // A build with no tag behind it has nothing to compare, and every release
    // would look newer than it.
    if (std::string(kVersion).empty() || std::string(kVersion) == "unknown") {
        finished_.store(true);
        return;
    }

    thread_ = std::thread(&UpdateCheck::run, this);
}

UpdateVerdict decideUpdate(const std::string& ourVersion, const std::string& ourCommit,
                           const GitHubGet& get) {
    UpdateVerdict verdict;
    const HttpsResponse reply = get(kPath);

    if (!reply.ok) {
        // Not an error the player needs to see. No connection yet, a proxy,
        // GitHub down - none of it is their problem and none of it stops the
        // client doing what they opened it for.
        // WARNING, not INFO: this build logs INFO nowhere, and a check
        // that quietly never runs is indistinguishable from one that ran
        // and found nothing. One line a session either way.
        LOG_WARNING("Update check: ", reply.error);
        return verdict;
    }
    if (reply.status != 200) {
        LOG_WARNING("Update check: GitHub answered ", reply.status);
        return verdict;
    }

    std::string tag;
    std::string url;
    try {
        const nlohmann::json doc = nlohmann::json::parse(reply.body);
        // A tag_name that is not a string throws as well: nothing offered.
        tag = doc.value("tag_name", std::string{});
        url = doc.value("html_url", std::string{});
    } catch (const std::exception& exc) {
        LOG_WARNING("Update check: could not read the reply - ", exc.what());
        return verdict;
    }
    if (tag.empty()) {
        LOG_WARNING("Update check: the reply names no release");
        return verdict;
    }
    verdict.tag = tag;
    verdict.url = url;

    bool newer = isNewerVersion(tag, ourVersion);
    const std::string theirCommit = buildTagCommit(tag);
    const bool knowOurs = !ourCommit.empty() && ourCommit != "unknown";
    if (!theirCommit.empty() && knowOurs &&
        (ourCommit.compare(0, theirCommit.size(), theirCommit) == 0 ||
         theirCommit.compare(0, ourCommit.size(), ourCommit) == 0)) {
        newer = false;   // the release of this very commit
    } else if (needsCommitCompare(tag, ourVersion)) {
        newer = false;   // shown newer by the compare only
        if (!theirCommit.empty() && knowOurs) {
            // How the release's commit stands to this build's.
            verdict.compared = std::string("/repos/IchbinkeinReh/WoWee/compare/") + ourCommit +
                               "..." + theirCommit;
            const HttpsResponse cmp = get(verdict.compared);
            if (cmp.ok && cmp.status == 200) {
                try {
                    const nlohmann::json doc = nlohmann::json::parse(cmp.body);
                    if (doc.is_object() && doc.contains("status") && doc["status"].is_string())
                        verdict.status = doc["status"].get<std::string>();
                } catch (const std::exception&) {
                }
            }
            newer = compareSaysNewer(verdict.status);
        }
        if (verdict.status.empty()) LOG_WARNING("Update check: could not compare ", tag, " with this build");
    }
    verdict.newer = newer;
    return verdict;
}

void UpdateCheck::run() {
    const std::string agent = std::string("WoWee/") + kVersion;
    const UpdateVerdict verdict = decideUpdate(kVersion, kCommit, [&agent](const std::string& path) {
        return httpsGet(kHost, path, agent);
    });

    if (verdict.newer) {
        LOG_WARNING("Update available: ", verdict.tag, " (this is ", kVersion, ")");
        std::lock_guard<std::mutex> lock(mutex_);
        newerVersion_ = verdict.tag;
        releaseUrl_ = verdict.url;
    } else if (!verdict.tag.empty()) {
        LOG_WARNING("Update check: ", kVersion, " is current (newest is ", verdict.tag, ")");
    }
    finished_.store(true);
}

std::string UpdateCheck::newerVersion() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return newerVersion_;
}

std::string UpdateCheck::releaseUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return releaseUrl_;
}

}  // namespace wowee::core
