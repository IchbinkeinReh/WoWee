/// Version ordering for the update notice.
///
/// The comparison is the whole of the decision: wrong one way it nags
/// somebody who is already current, wrong the other it stays quiet for
/// somebody who is not. No network here - only the ordering.

#include <catch_amalgamated.hpp>

#include "core/update_check.hpp"
#include "core/https_get.hpp"
#include "core/tls_trust.hpp"
#include "core/version.hpp"
#include "test_support.hpp"

#include <openssl/ssl.h>

#include <string>
#include <vector>

using wowee::core::isNewerVersion;

TEST_CASE("the release number has one source", "[update]") {
    // project() in CMakeLists.txt: CPack's packages, the client's version
    // line, the iOS and macOS bundles, the APK and vcpkg take it from there.
    const std::string cmake = wowee::test::slurp("CMakeLists.txt");
    REQUIRE(cmake.find("project(wowee VERSION 1.2.1 LANGUAGES C CXX)") != std::string::npos);
    CHECK(std::string(wowee::core::kProjectVersion) == "1.2.1");
    CHECK(std::string(wowee::core::kVersionString).rfind("1.2.1 ", 0) == 0);
    CHECK(cmake.find("MACOSX_BUNDLE_SHORT_VERSION_STRING \"${PROJECT_VERSION}\"") != std::string::npos);
    CHECK(cmake.find("-DWOWEE_PROJECT_VERSION=${PROJECT_VERSION}") != std::string::npos);
    CHECK(wowee::test::slurp("vcpkg.json").find("\"version\": \"1.2.1\"") != std::string::npos);
    const std::string gradle = wowee::test::slurp("android/app/build.gradle");
    CHECK(gradle.find("CMakeLists.txt\").text =~ /(?m)^project\\(wowee VERSION") != std::string::npos);
    CHECK(gradle.find("def parts = apkVersion.tokenize('.')") != std::string::npos);
    const std::string build = wowee::test::slurp(".github/workflows/build.yml");
    CHECK(build.find("<string>1.0.0</string>") == std::string::npos);
    CHECK(build.find("\"Wowee Asset Extractor.app\" \"${VERSION}\"") != std::string::npos);
}

TEST_CASE("a later release is newer", "[update]") {
    CHECK(isNewerVersion("v3.1.31", "v3.1.30"));
    CHECK(isNewerVersion("v3.2.0", "v3.1.30"));
    CHECK(isNewerVersion("v4.0.0", "v3.99.99"));
    // Ten is not one, which is what a string comparison would make of it.
    CHECK(isNewerVersion("v3.1.30", "v3.1.9"));
    CHECK(isNewerVersion("v3.10.0", "v3.9.0"));
}

TEST_CASE("the same release is not newer", "[update]") {
    CHECK_FALSE(isNewerVersion("v3.1.30", "v3.1.30"));
}

TEST_CASE("an older release is not newer", "[update]") {
    CHECK_FALSE(isNewerVersion("v3.1.29", "v3.1.30"));
    CHECK_FALSE(isNewerVersion("v2.9.9", "v3.0.0"));
    CHECK_FALSE(isNewerVersion("v3.1.9", "v3.1.30"));
}

TEST_CASE("a build past the tag is not sent backwards", "[update]") {
    // git describe on a build with commits on top of v3.1.30. It is ahead of
    // that release, so that release is not something to go and download.
    CHECK_FALSE(isNewerVersion("v3.1.30", "v3.1.30-7-gabc1234"));
    // A genuinely later release still shows, though.
    CHECK(isNewerVersion("v3.1.31", "v3.1.30-7-gabc1234"));
}

TEST_CASE("nothing to compare means no notice", "[update]") {
    CHECK_FALSE(isNewerVersion("", "v3.1.30"));
    CHECK_FALSE(isNewerVersion("v3.1.31", ""));
    CHECK_FALSE(isNewerVersion("", ""));
    // A tag that is not a version at all reads as 0.0.0 and must not be
    // announced as an upgrade over a real one.
    CHECK_FALSE(isNewerVersion("nightly", "v3.1.30"));
}

TEST_CASE("the v is optional on either side", "[update]") {
    CHECK(isNewerVersion("3.1.31", "v3.1.30"));
    CHECK(isNewerVersion("v3.1.31", "3.1.30"));
    CHECK_FALSE(isNewerVersion("3.1.30", "3.1.30"));
}

TEST_CASE("build-N tags compare by their build number", "[update]") {
    // The fork's releases and its dev builds: build-<N>-<hash>.
    CHECK(isNewerVersion("build-487-f8913a86", "build-482-1a31eac4"));
    CHECK_FALSE(isNewerVersion("build-482-1a31eac4", "build-482-1a31eac4"));
    CHECK_FALSE(isNewerVersion("build-480-500d132b", "build-482-1a31eac4"));
    // Numbers, not text: 1000 is after 999.
    CHECK(isNewerVersion("build-1000-abc1234", "build-999-def5678"));
    // A dev build with commits on top of build-482 is not behind it, and is
    // still behind a later one.
    CHECK_FALSE(isNewerVersion("build-482-1a31eac4", "build-482-1a31eac4-72-g1262e42c"));
    // A higher build number is no proof against a build past its tag: the
    // release may be of a commit it holds (p-928bbed66, labelled
    // build-592-6d71c5d1, was offered build-593-9e541e6c, its own ancestor).
    CHECK_FALSE(isNewerVersion("build-487-f8913a86", "build-482-1a31eac4-72-g1262e42c"));
    CHECK_FALSE(isNewerVersion("build-593-9e541e6c", "build-592-6d71c5d1-18-g928bbed66"));
}

// The label names HEAD (git describe --tags), and past its tag the release is
// judged by GitHub's compare of the two commits: offered only when "ahead".
TEST_CASE("a build past its tag asks how the commits stand", "[update]") {
    using wowee::core::needsCommitCompare;
    using wowee::core::compareSaysNewer;
    using wowee::core::buildTagCommit;
    CHECK(needsCommitCompare("build-593-9e541e6c", "build-592-6d71c5d1-18-g928bbed66"));
    CHECK_FALSE(needsCommitCompare("build-593-9e541e6c", "build-592-6d71c5d1"));
    CHECK_FALSE(needsCommitCompare("v3.1.31", "build-592-6d71c5d1-18-g928bbed66"));
    CHECK(compareSaysNewer("ahead"));
    CHECK_FALSE(compareSaysNewer("identical"));
    CHECK_FALSE(compareSaysNewer("behind"));
    CHECK_FALSE(compareSaysNewer("diverged"));
    CHECK_FALSE(compareSaysNewer(""));
    CHECK(buildTagCommit("build-593-9e541e6c") == "9e541e6c");
    CHECK(buildTagCommit("build-592-6d71c5d1-18-g928bbed66") == "6d71c5d1");
    CHECK(buildTagCommit("v3.1.30").empty());
}

// The compare path with GitHub's answers made up: the latest release, then
// /compare/<ours>...<theirs>. Only "ahead" offers; every other answer, a
// failed or unreadable one included, offers nothing (V691 f).
namespace {
struct FakeGitHub {
    std::string latest;                    // the /releases/latest body
    int compareStatus = 200;
    std::string compareBody;
    std::vector<std::string> asked;
    wowee::core::HttpsResponse operator()(const std::string& path) {
        asked.push_back(path);
        wowee::core::HttpsResponse r;
        r.ok = true;
        r.status = 200;
        if (path.find("/releases/latest") != std::string::npos) {
            r.body = latest;
        } else if (path.find("/compare/") != std::string::npos) {
            r.status = compareStatus;
            r.body = compareBody;
        } else {
            r.status = 404;
        }
        return r;
    }
};
std::string release(const std::string& tag) {
    return R"({"tag_name":")" + tag + R"(","html_url":"https://github.com/IchbinkeinReh/WoWee/releases/tag/)" +
           tag + R"("})";
}
wowee::core::UpdateVerdict ask(FakeGitHub& gh, const std::string& version, const std::string& commit) {
    return wowee::core::decideUpdate(version, commit,
                                     [&gh](const std::string& path) { return gh(path); });
}
}  // namespace

TEST_CASE("the compare decides for a build past its tag", "[update]") {
    const std::string ours = "build-593-9e541e6c-25-gbf4a59bc6";
    for (const char* status : {"identical", "behind", "diverged", "", "AHEAD", "ahead "}) {
        FakeGitHub gh;
        gh.latest = release("build-595-0b22a05b");
        gh.compareBody = std::string(R"({"status":")") + status + R"("})";
        const auto v = ask(gh, ours, "bf4a59bc6");
        INFO(status);
        CHECK_FALSE(v.newer);
        REQUIRE(gh.asked.size() == 2);
        CHECK(gh.asked[1] == "/repos/IchbinkeinReh/WoWee/compare/bf4a59bc6...0b22a05b");
    }
    FakeGitHub gh;
    gh.latest = release("build-596-1a2b3c4d");
    gh.compareBody = R"({"status":"ahead","ahead_by":3,"behind_by":0})";
    const auto v = ask(gh, ours, "bf4a59bc6");
    CHECK(v.newer);
    CHECK(v.tag == "build-596-1a2b3c4d");
    CHECK(v.url.find("build-596-1a2b3c4d") != std::string::npos);
}

TEST_CASE("a compare that fails offers nothing", "[update]") {
    const std::string ours = "build-593-9e541e6c-25-gbf4a59bc6";
    // Our commit not on GitHub (404), a rate limit (403), a body that is not
    // JSON, a status that is not a string, no status at all.
    struct Case { int status; const char* body; };
    for (const Case c : {Case{404, R"({"message":"Not Found"})"}, Case{403, R"({"status":"ahead"})"},
                         Case{200, "<html>"}, Case{200, R"({"status":1})"}, Case{200, R"({})"},
                         Case{200, R"(["ahead"])"}}) {
        FakeGitHub gh;
        gh.latest = release("build-596-1a2b3c4d");
        gh.compareStatus = c.status;
        gh.compareBody = c.body;
        INFO(c.status << " " << c.body);
        CHECK_FALSE(ask(gh, ours, "bf4a59bc6").newer);
    }
    // Without our commit there is nothing to compare, and nothing is asked.
    FakeGitHub gh;
    gh.latest = release("build-596-1a2b3c4d");
    gh.compareBody = R"({"status":"ahead"})";
    CHECK_FALSE(ask(gh, ours, "unknown").newer);
    CHECK(gh.asked.size() == 1);
}

TEST_CASE("the release of this very commit is never offered", "[update]") {
    for (const char* ours : {"build-595-0b22a05b", "build-593-9e541e6c-25-g0b22a05b1"}) {
        FakeGitHub gh;
        gh.latest = release("build-595-0b22a05b");
        gh.compareBody = R"({"status":"ahead"})";
        INFO(ours);
        CHECK_FALSE(ask(gh, ours, "0b22a05b1").newer);
        CHECK(gh.asked.size() == 1);   // no compare asked
    }
}

TEST_CASE("a build on its own tag compares by build number without asking", "[update]") {
    FakeGitHub gh;
    gh.latest = release("build-595-0b22a05b");
    gh.compareBody = R"({"status":"ahead"})";
    CHECK(ask(gh, "build-594-11111111", "111111111").newer);
    CHECK_FALSE(ask(gh, "build-595-22222222", "222222222").newer);
    CHECK_FALSE(ask(gh, "build-596-33333333", "333333333").newer);
    for (const auto& path : gh.asked) CHECK(path.find("/compare/") == std::string::npos);
}

TEST_CASE("an unreadable release answer offers nothing", "[update]") {
    for (const char* body : {"", "{", R"({"tag_name":null})", R"({"tag_name":5})", R"({})", R"({"tag_name":""})"}) {
        FakeGitHub gh;
        gh.latest = body;
        INFO(body);
        const auto v = ask(gh, "build-593-9e541e6c-25-gbf4a59bc6", "bf4a59bc6");
        CHECK_FALSE(v.newer);
        CHECK(gh.asked.size() == 1);
    }
    // GitHub down or answering other than 200.
    const auto down = wowee::core::decideUpdate("build-593-9e541e6c", "9e541e6c0", [](const std::string&) {
        wowee::core::HttpsResponse r;
        r.error = "no connection";
        return r;
    });
    CHECK_FALSE(down.newer);
    const auto limited = wowee::core::decideUpdate("build-593-9e541e6c", "9e541e6c0", [](const std::string&) {
        wowee::core::HttpsResponse r;
        r.ok = true;
        r.status = 403;
        r.body = R"({"tag_name":"build-999-abcdef12"})";
        return r;
    });
    CHECK_FALSE(limited.newer);
}

TEST_CASE("a vX.Y.Z pair still compares as versions", "[update]") {
    CHECK(isNewerVersion("v3.1.54", "v3.1.53"));
    CHECK_FALSE(isNewerVersion("v3.1.53", "v3.1.54"));
}

TEST_CASE("a mixed pair compares as before", "[update]") {
    // build-N against vX.Y.Z reads build-N as 0.0.0, as it always has.
    CHECK(isNewerVersion("v3.1.54", "build-482-1a31eac4"));
    CHECK_FALSE(isNewerVersion("build-487-f8913a86", "v3.1.30"));
    // Not a build tag without the hash after the number.
    CHECK_FALSE(isNewerVersion("build-487", "build-482"));
}

TEST_CASE("the trust store has root certificates", "[update][tls]") {
    // OpenSSL's default paths name no store on Windows; the check has to
    // find the system's roots there, or every handshake fails.
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    REQUIRE(ctx != nullptr);
    const int added = wowee::core::loadTrustStore(ctx);
    CHECK(added > 0);
#ifdef _WIN32
    // Windows keeps dozens; a handful would mean the store was misread.
    CHECK(added >= 10);
#endif
    SSL_CTX_free(ctx);
}

// Hidden (needs the network): `test_update_check "[.network]"` runs it.
TEST_CASE("GitHub's release document is fetched over verified TLS", "[.network]") {
    const wowee::core::HttpsResponse reply = wowee::core::httpsGet(
        "api.github.com", "/repos/IchbinkeinReh/WoWee/releases/latest", "WoWee/test");
    INFO("error: " << reply.error);
    REQUIRE(reply.ok);
    CHECK(reply.status == 200);
    CHECK(reply.body.find("tag_name") != std::string::npos);
}
