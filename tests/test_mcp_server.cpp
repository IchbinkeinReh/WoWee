// The MCP server's working parts together: the socket it listens on, the
// threads between it and the game's loop, the steps of a call, the token's
// file, and what the tools work out on their own.

#include <catch_amalgamated.hpp>

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "mcp/http_server.hpp"
#include "mcp/image.hpp"
#include "mcp/main_queue.hpp"
#include "mcp/object_fields.hpp"
#include "mcp/object_kind.hpp"
#include "mcp/ring_log.hpp"
#include "mcp/script.hpp"
#include "mcp/token_file.hpp"
#include "mcp/walk_planner.hpp"
#include "mcp/world_probe.hpp"
#include "test_temp.hpp"

using namespace wowee::mcp;
using namespace std::chrono_literals;

namespace {

constexpr const char* kToken = "0123456789abcdef";

socket_t connectTo(uint16_t port, uint32_t address = INADDR_LOOPBACK) {
    const socket_t s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in at{};
    at.sin_family = AF_INET;
    at.sin_port = htons(port);
    at.sin_addr.s_addr = htonl(address);
    if (::connect(s, reinterpret_cast<const sockaddr*>(&at), sizeof(at)) != 0) {
        wowee::net::closeSocket(s);
        return INVALID_SOCK;
    }
    return s;
}

/// What comes back until the server closes, or has answered once.
std::string talk(uint16_t port, const std::string& bytes, bool untilClosed = false) {
    const socket_t s = connectTo(port);
    if (s == INVALID_SOCK) return "no connection";
    ::send(s, bytes.data(), static_cast<int>(bytes.size()), 0);
    std::string out;
    char buffer[4096];
    wowee::net::setNonBlocking(s);
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < until) {
        const auto n = ::recv(s, buffer, sizeof(buffer), 0);
        if (n == 0) break;
        if (n < 0) {
            if (!wowee::net::isWouldBlock(wowee::net::lastError())) break;
            std::this_thread::sleep_for(5ms);
            continue;
        }
        out.append(buffer, static_cast<size_t>(n));
        if (!untilClosed && out.find("\r\n\r\n") != std::string::npos) break;
    }
    wowee::net::closeSocket(s);
    return out;
}

std::string request(uint16_t port, const std::string& body, const std::string& token = kToken,
                    const std::string& method = "POST", const std::string& path = "/mcp",
                    const std::string& extra = "Content-Type: application/json\r\n", const std::string& host = "") {
    std::string out = method + " " + path + " HTTP/1.1\r\n";
    out += "Host: " + (host.empty() ? "127.0.0.1:" + std::to_string(port) : host) + "\r\n";
    if (!token.empty()) out += "Authorization: Bearer " + token + "\r\n";
    out += extra + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    return out;
}

int status(const std::string& answer) {
    return answer.size() > 12 ? std::atoi(answer.c_str() + 9) : 0;
}

struct Running {
    HttpServer server;
    std::atomic<int> calls{0};
    explicit Running(HttpServerLimits limits = {}) : server(limits) {
        std::string error;
        const bool ok = server.start(
            0, kToken,
            [this](const std::string& body) -> std::optional<std::string> {
                ++calls;
                if (body == "quiet") return std::nullopt;
                return "{\"got\":" + std::to_string(body.size()) + "}";
            },
            error);
        INFO(error);
        REQUIRE(ok);
        REQUIRE(server.port() != 0);
    }
};

}  // namespace

TEST_CASE("the socket answers who may ask, and nobody else", "[mcp][server]") {
    Running r;
    const uint16_t port = r.server.port();
    CHECK(status(talk(port, request(port, "{}"))) == 200);
    CHECK(talk(port, request(port, "{}")).find("{\"got\":2}") != std::string::npos);
    CHECK(status(talk(port, request(port, "quiet"))) == 202);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp", "Content-Type: application/json\r\n",
                                    "localhost:" + std::to_string(port)))) == 200);
    const int before = r.calls;
    CHECK(status(talk(port, request(port, "{}", ""))) == 401);
    CHECK(status(talk(port, request(port, "{}", "wrong"))) == 401);
    CHECK(talk(port, request(port, "{}", "")).find("WWW-Authenticate: Bearer") != std::string::npos);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp", "Content-Type: application/json\r\n",
                                    "evil.example"))) == 403);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp",
                                    "Content-Type: application/json\r\nOrigin: http://evil.example\r\n"))) == 403);
    CHECK(status(talk(port, request(port, "", kToken, "GET"))) == 405);
    CHECK(talk(port, request(port, "", kToken, "GET")).find("Allow: POST") != std::string::npos);
    CHECK(status(talk(port, request(port, "", kToken, "DELETE"))) == 405);
    CHECK(status(talk(port, request(port, "", kToken, "OPTIONS"))) == 405);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/"))) == 404);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp/../etc/passwd"))) == 404);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp", "Content-Type: text/plain\r\n"))) == 415);
    CHECK(status(talk(port, request(port, "{}", kToken, "POST", "/mcp", ""))) == 415);
    CHECK(status(talk(port, "garbage\r\n\r\n")) == 400);
    // Refused before the method, the path and the body are looked at.
    CHECK(status(talk(port, request(port, "{}", "", "GET", "/secret"))) == 401);
    CHECK(r.calls == before);
    CHECK(r.server.refused() >= 13);
}

TEST_CASE("a body too large is refused by its head", "[mcp][server]") {
    HttpServerLimits limits;
    limits.message.bodyBytes = 100;
    Running r(limits);
    const uint16_t port = r.server.port();
    CHECK(status(talk(port, request(port, std::string(100, 'a')))) == 200);
    CHECK(status(talk(port, request(port, std::string(101, 'a')), true)) == 413);
    // The whole of it sent: the answer is had all the same.
    CHECK(status(talk(port, request(port, std::string(200000, 'a')), true)) == 413);
    CHECK(r.calls == 1);
}

TEST_CASE("a connection is kept, and several requests answered on it", "[mcp][server]") {
    Running r;
    const uint16_t port = r.server.port();
    const std::string two =
        talk(port, request(port, "1") + request(port, "22", kToken, "POST", "/mcp",
                                                "Content-Type: application/json\r\nConnection: close\r\n"),
             true);
    CHECK(two.find("{\"got\":1}") != std::string::npos);
    CHECK(two.find("{\"got\":2}") != std::string::npos);
    // After a refusal nothing more is read.
    const std::string refused = talk(port, request(port, "1", "wrong") + request(port, "22"), true);
    CHECK(refused.find("{\"got\":2}") == std::string::npos);
}

TEST_CASE("slow requests and too many connections are let go of", "[mcp][server]") {
    HttpServerLimits limits;
    limits.connections = 2;
    limits.request = 300ms;
    // Far above any stall of a busy runner: the two silent connections below
    // must still hold their places when the third knocks. Nothing here waits
    // for it - they are closed by hand - and the server's stop does not.
    limits.idle = 30s;
    Running r(limits);
    const uint16_t port = r.server.port();
    const auto begun = std::chrono::steady_clock::now();
    CHECK(status(talk(port, "POST /mcp HTTP/1.1\r\nHost:", true)) == 408);
    CHECK(std::chrono::steady_clock::now() - begun < 3s);
    // Waited for as a condition, not a time. The connection just answered
    // 408 keeps its place for a moment after the answer: it is said to be
    // over (shutdown), and read until the client closes, then swept by the
    // accept loop. A silent connection arriving before that was weighed
    // against it and turned away, so the third below found one place free
    // and was answered 200 (1 in 40 under a loaded runner). So: every place
    // given back first, then both silent connections holding theirs.
    const auto placesBecome = [&](size_t n) {
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (r.server.placesTaken() != n && std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(5ms);
        return r.server.placesTaken() == n;
    };
    REQUIRE(placesBecome(0));
    // Two that say nothing are all there is room for.
    const socket_t a = connectTo(port);
    const socket_t b = connectTo(port);
    REQUIRE(a != INVALID_SOCK);
    REQUIRE(b != INVALID_SOCK);
    REQUIRE(placesBecome(2));
    CHECK(status(talk(port, request(port, "{}"), true)) == 503);
    wowee::net::closeSocket(a);
    wowee::net::closeSocket(b);
    // Their places come free once the server has seen them close; asked
    // again until then, within a few seconds.
    int last = 0;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
        last = status(talk(port, request(port, "{}")));
        if (last == 200) break;
        std::this_thread::sleep_for(50ms);
    } while (std::chrono::steady_clock::now() < deadline);
    CHECK(last == 200);
}

TEST_CASE("only the loopback is listened on, and not after the end", "[mcp][server]") {
    uint16_t port = 0;
    {
        Running r;
        port = r.server.port();
        // The same port on any address of this machine but the loopback.
        char name[256] = {};
        if (::gethostname(name, sizeof(name)) == 0) {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* list = nullptr;
            if (::getaddrinfo(name, nullptr, &hints, &list) == 0) {
                for (auto* a = list; a; a = a->ai_next) {
                    const auto address =
                        ntohl(reinterpret_cast<const sockaddr_in*>(a->ai_addr)->sin_addr.s_addr);
                    if ((address >> 24) == 127) continue;
                    CHECK(connectTo(port, address) == INVALID_SOCK);
                }
                ::freeaddrinfo(list);
            }
        }
        // Nor a second server on it.
        HttpServer second;
        std::string error;
        CHECK_FALSE(second.start(port, kToken, [](const std::string&) { return std::nullopt; }, error));
        CHECK_FALSE(error.empty());
    }
    CHECK(connectTo(port) == INVALID_SOCK);
    HttpServer none;
    std::string error;
    CHECK_FALSE(none.start(0, "", [](const std::string&) { return std::nullopt; }, error));
}

TEST_CASE("a call is run by the loop, step by step", "[mcp][queue]") {
    MainQueue queue;
    std::atomic<bool> stop{false};
    std::thread loop([&] {
        double now = 0.0;
        while (!stop) {
            queue.pump(now += 0.016, 4ms);
            std::this_thread::sleep_for(1ms);
        }
    });
    const auto answer = queue.submit(
        [] {
            auto s = std::make_shared<Script>();
            s->then(Script::frames(3));
            s->then(Script::seconds(0.1));
            s->then([](Script& script) { return script.done(script.elapsed()); });
            return s;
        },
        false, 5s);
    REQUIRE(answer.kind == MainQueue::Outcome::Kind::Finished);
    CHECK(answer.script->result.get<double>() >= 0.1);
    const auto thrown = queue.submit([]() -> std::shared_ptr<Script> { throw std::runtime_error("oh"); }, false, 5s);
    REQUIRE(thrown.kind == MainQueue::Outcome::Kind::Finished);
    CHECK(thrown.script->failed);
    stop = true;
    loop.join();
}

// A call worked on is the hands at work: the loop counts it as input, so a
// long wait of a tool does not run into the idle logout (tester's wish).
TEST_CASE("the loop says when it worked on a call", "[mcp][queue]") {
    MainQueue queue;
    CHECK_FALSE(queue.pump(0.0, 4ms));
    std::atomic<bool> stop{false};
    std::atomic<int> worked{0};
    std::thread loop([&] {
        double now = 0.0;
        while (!stop) {
            if (queue.pump(now += 0.016, 4ms)) ++worked;
            std::this_thread::sleep_for(1ms);
        }
    });
    const auto answer = queue.submit(
        [] {
            auto s = std::make_shared<Script>();
            s->then(Script::frames(3));
            return s;
        },
        false, 5s);
    REQUIRE(answer.kind == MainQueue::Outcome::Kind::Finished);
    stop = true;
    loop.join();
    CHECK(worked >= 3);
    CHECK_FALSE(queue.pump(1.0, 4ms));
}

TEST_CASE("calls that press something wait their turn; calls that look do not", "[mcp][queue]") {
    MainQueue queue;
    std::atomic<bool> stop{false};
    std::atomic<int> pressing{0};
    std::atomic<int> most{0};
    std::thread loop([&] {
        double now = 0.0;
        while (!stop) {
            queue.pump(now += 0.016, 4ms);
            std::this_thread::sleep_for(1ms);
        }
    });
    const auto press = [&] {
        queue.submit(
            [&] {
                auto s = std::make_shared<Script>();
                s->then([&](Script&) {
                    most = std::max(most.load(), ++pressing);
                    return Script::Step::Next;
                });
                s->then(Script::frames(20));
                s->then([&](Script&) {
                    --pressing;
                    return Script::Step::Next;
                });
                return s;
            },
            true, 10s);
    };
    std::thread a(press);
    std::thread b(press);
    std::this_thread::sleep_for(15ms);
    const auto began = std::chrono::steady_clock::now();
    const auto look = queue.submit(
        [] {
            auto s = std::make_shared<Script>();
            s->then([](Script& script) { return script.done(1); });
            return s;
        },
        false, 5s);
    CHECK(look.kind == MainQueue::Outcome::Kind::Finished);
    CHECK(std::chrono::steady_clock::now() - began < 2s);
    a.join();
    b.join();
    CHECK(most == 1);
    stop = true;
    loop.join();
}

TEST_CASE("a call nobody waits for any more is ended, and lets go", "[mcp][queue]") {
    MainQueue queue;
    bool ended = false;
    const auto make = [&] {
        auto s = std::make_shared<Script>();
        s->then([](Script&) { return Script::Step::Again; });
        s->onEnd = [&] { ended = true; };
        return s;
    };
    std::thread caller([&] {
        CHECK(queue.submit(make, true, 1500ms).kind == MainQueue::Outcome::Kind::TimedOut);
    });
    for (int i = 0; i < 100 && !queue.handsBusy(); ++i) {
        queue.pump(i, 4ms);
        std::this_thread::sleep_for(5ms);
    }
    CHECK(queue.handsBusy());
    caller.join();
    queue.pump(101, 4ms);
    CHECK(ended);
    CHECK_FALSE(queue.handsBusy());
}

TEST_CASE("the end of the client is the end of every call", "[mcp][queue]") {
    MainQueue queue;
    std::thread caller([&] {
        CHECK(queue.submit([] { return std::make_shared<Script>(); }, false, 10s).kind ==
              MainQueue::Outcome::Kind::Closed);
    });
    std::this_thread::sleep_for(50ms);
    queue.close();
    caller.join();
    CHECK(queue.submit([] { return std::make_shared<Script>(); }, false, 10s).kind ==
          MainQueue::Outcome::Kind::Closed);
}

// Behind the loading screen the loop stands still in the world's load, which
// pumps only the calls that may answer then (`state`); the rest wait for the
// loop (tester's wish: state timed out during loading screens).
TEST_CASE("while the world loads, only the calls marked for it are run", "[mcp][queue]") {
    MainQueue queue;
    std::atomic<int> answered{0};
    const auto make = [&] {
        auto s = std::make_shared<Script>();
        s->then([&](Script& script) {
            ++answered;
            return script.done(1);
        });
        return s;
    };
    std::thread loadAnswer([&] {
        CHECK(queue.submit(make, false, 5s, /*duringLoad=*/true).kind == MainQueue::Outcome::Kind::Finished);
    });
    std::thread waitsForLoop([&] {
        CHECK(queue.submit(make, false, 5s).kind == MainQueue::Outcome::Kind::Finished);
    });
    // Hands are never run from inside a load, whatever they ask.
    std::thread hands([&] {
        CHECK(queue.submit(make, true, 5s, /*duringLoad=*/true).kind == MainQueue::Outcome::Kind::Finished);
    });
    for (int i = 0; i < 200 && answered < 1; ++i) {
        queue.pump(0.0, 4ms, /*loadingOnly=*/true);
        std::this_thread::sleep_for(2ms);
    }
    loadAnswer.join();
    // Some more loading steps: the other two stay waiting.
    for (int i = 0; i < 20; ++i) {
        queue.pump(0.0, 4ms, /*loadingOnly=*/true);
        std::this_thread::sleep_for(2ms);
    }
    CHECK(answered == 1);
    for (int i = 0; i < 200 && answered < 3; ++i) {
        queue.pump(0.0, 4ms);
        std::this_thread::sleep_for(2ms);
    }
    waitsForLoop.join();
    hands.join();
    CHECK(answered == 3);
}

TEST_CASE("a game object's update fields and template are told by name", "[mcp][entity]") {
    using namespace object_fields;
    Fields f;
    f.hasFlags = true;
    f.flags = 0x24;  // interact_cond | no_despawn
    f.hasBytes1 = true;
    f.bytes1 = 0xFF000601;  // state 1, type 6 (trap), art kit 0, progress 255
    f.hasDynamic = true;
    f.dynamic = 0x80000009;
    f.hasScale = true;
    const float scale = 2.5f;
    std::memcpy(&f.scaleBits, &scale, sizeof(scale));
    const json j = fieldsJson(f);
    CHECK(j["flags"] == "0x24");
    CHECK(j["flag_names"] == json::array({"interact_cond", "no_despawn"}));
    CHECK(j["state"] == 1);
    CHECK(j["type"] == 6);
    CHECK(j["type_name"] == "trap");
    CHECK(j["art_kit"] == 0);
    CHECK(j["anim_progress"] == 255);
    CHECK(j["dynamic_names"] == json::array({"activate", "sparkle"}));
    CHECK(j["path_progress"] == 0x8000);
    CHECK(j["scale"] == 2.5);
    CHECK_FALSE(j.contains("faction"));  // not sent, not said
    CHECK(fieldsJson(Fields{}).empty());

    uint32_t data[24] = {};
    data[0] = 7;
    data[2] = 9;
    const json t = templateJson(30, data, true, 1.5f, 2233, {0, 37888, 0, 0, 0, 0});
    CHECK(t["type"] == 30);
    CHECK(t["type_name"] == "aura_generator");
    CHECK(t["data"] == json::array({7, 0, 9}));
    CHECK(t["display"] == 2233);
    CHECK(t["size"] == 1.5);
    CHECK(t["quest_items"] == json::array({37888}));
    CHECK_FALSE(templateJson(3, data, false, 1.0f, 1, {}).contains("data"));
}

TEST_CASE("a unit the realm shows a game master alone says why", "[mcp][entity]") {
    using namespace object_fields;
    GmSight s;
    s.displayId = kGmTriggerDisplay;
    CHECK(gmOnlyReasons(s).empty());  // not a GM: nothing to say
    s.playerIsGm = true;
    CHECK(gmOnlyReasons(s).size() == 1);
    s.displayId = 1234;
    CHECK(gmOnlyReasons(s).empty());
    s.stealthAura = true;
    s.invisibilityAura = true;
    CHECK(gmOnlyReasons(s).size() == 2);
    s = GmSight{.playerIsGm = true, .npcFlags = kNpcFlagSpiritHealer};
    CHECK(gmOnlyReasons(s).size() == 1);
    s.playerDeadOrGhost = true;  // the dead see it anyway
    CHECK(gmOnlyReasons(s).empty());
}

TEST_CASE("the player's place says its building group or the ground", "[mcp][state]") {
    using namespace object_fields;
    CHECK(placeJson(PlaceIn{}).is_null());
    const json in = placeJson({.known = true, .indoors = true, .inGroup = true, .wmoId = 5094, .instanceId = 3,
                               .group = 12, .groupFlags = 0x2000, .groundArea = 4100});
    CHECK(in["indoors"] == true);
    CHECK(in["wmo"] == 5094);
    CHECK(in["instance"] == 3);
    CHECK(in["group"] == 12);
    CHECK(in["group_flags"] == "0x2000");
    CHECK(in["exterior"] == false);
    CHECK_FALSE(in.contains("row_flags"));
    const json out = placeJson({.known = true, .groundArea = 4100, });
    CHECK(out["on_ground"] == true);
    CHECK(out["indoors"] == false);
    CHECK(out["ground_area"] == 4100);
    CHECK_FALSE(out.contains("wmo"));
    CHECK(placeJson({.known = true, .inGroup = true, .groupFlags = 0x8, .hasRow = true, .rowFlags = 4})["row_flags"] ==
          "0x4");
}

TEST_CASE("steps put first come first", "[mcp][script]") {
    Script s;
    std::string order;
    const auto say = [&](char c) {
        return [&order, c](Script&) {
            order += c;
            return Script::Step::Next;
        };
    };
    s.then([&](Script& script) {
        order += 'a';
        script.first({say('b'), say('c')});
        return Script::Step::Next;
    });
    s.then(say('d'));
    CHECK(s.run(0.0));
    CHECK(order == "abcd");
    Script failing;
    failing.then([](Script& script) { return script.fail("why"); });
    failing.then(say('x'));
    CHECK(failing.run(0.0));
    CHECK(failing.failed);
    CHECK(failing.result == "why");
    CHECK(order == "abcd");
}

TEST_CASE("a cursor is given what came after it", "[mcp][ring]") {
    RingLog<int> ring(3);
    CHECK(ring.last() == 0);
    for (int i = 1; i <= 5; ++i) ring.push(i);
    const auto all = [](int) { return true; };
    CHECK(ring.last() == 5);
    CHECK(ring.oldest() == 3);
    REQUIRE(ring.after(0, 10, all).size() == 3);
    CHECK(ring.after(0, 10, all).front().value == 3);
    CHECK(ring.after(4, 10, all).size() == 1);
    CHECK(ring.after(5, 10, all).empty());
    REQUIRE(ring.after(0, 2, all).size() == 2);
    CHECK(ring.after(0, 2, all).front().value == 4);
    CHECK(ring.after(0, 10, [](int v) { return v % 2 == 0; }).size() == 1);
}

TEST_CASE("the token is new each time, and its file this user's", "[mcp][token]") {
    const std::string a = makeToken();
    const std::string b = makeToken();
    CHECK(a.size() == 64);
    CHECK(a != b);
    const auto dir = wowee::test::tempRoot() / ("wowee_mcp_test_" + a.substr(0, 12));
    const auto path = tokenFilePath((dir / "config").string());
    REQUIRE(writeTokenFile(path, {.port = 1234, .token = a, .pid = 7}));
    const auto text = [&] {
        std::ifstream in(path);
        std::ostringstream all;
        all << in.rdbuf();
        return all.str();
    };
    CHECK(text().find(a) != std::string::npos);
    CHECK(text().find("1234") != std::string::npos);
#ifndef _WIN32
    const auto mode = std::filesystem::status(path).permissions();
    CHECK((mode & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
          std::filesystem::perms::none);
#endif
    // A second client's takes its place, and is not taken away by the first.
    REQUIRE(writeTokenFile(path, {.port = 1235, .token = b, .pid = 8}));
    CHECK(text().find(a) == std::string::npos);
    removeTokenFile(path, a);
    CHECK(std::filesystem::exists(path));
    removeTokenFile(path, "");
    CHECK(std::filesystem::exists(path));
    removeTokenFile(path, b);
    CHECK_FALSE(std::filesystem::exists(path));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

TEST_CASE("pictures are cut, made smaller and written as text", "[mcp][image]") {
    // Four by two, blue first: the first row blue, the second red.
    std::vector<uint8_t> bgra;
    for (int i = 0; i < 4; ++i) bgra.insert(bgra.end(), {255, 0, 0, 9});
    for (int i = 0; i < 4; ++i) bgra.insert(bgra.end(), {0, 0, 255, 9});
    const Picture whole = cutFrame(bgra, 4, 2, 0, 0, 0, 0);
    REQUIRE(whole.width == 4);
    REQUIRE(whole.height == 2);
    CHECK(whole.rgb[2] == 255);
    CHECK(whole.rgb[12] == 255);
    const Picture part = cutFrame(bgra, 4, 2, 3, 1, 10, 10);
    CHECK(part.width == 1);
    CHECK(part.height == 1);
    CHECK(part.rgb == std::vector<uint8_t>{255, 0, 0});
    const Picture small = shrink(whole, 2);
    CHECK(small.width == 2);
    CHECK(small.height == 1);
    CHECK(small.rgb[0] == 128);
    CHECK(shrink(whole, 0).width == 4);
    CHECK(shrink(whole, 100).width == 4);
    CHECK(cutFrame(bgra, 400, 200, 0, 0, 0, 0).rgb.empty());
    CHECK(base64({}) == "");
    CHECK(base64({'f'}) == "Zg==");
    CHECK(base64({'f', 'o'}) == "Zm8=");
    CHECK(base64({'f', 'o', 'o', 'b', 'a', 'r'}) == "Zm9vYmFy");
}

namespace {

using probe::Facet;

void quad(std::vector<Facet>& out, glm::vec3 a, glm::vec3 b, glm::vec3 c, glm::vec3 d, Facet::Kind kind) {
    const glm::vec3 n = glm::normalize(glm::cross(b - a, c - a));
    for (const auto& t : {std::array{a, b, c}, std::array{a, c, d}}) {
        Facet f = wowee::rendering::collision::makeFacet(n, t[0], t[1], t[2]);
        f.kind = kind;
        out.push_back(f);
    }
}

/// Level ground 60 yards across, at z 0.
std::vector<Facet> plain() {
    std::vector<Facet> out;
    quad(out, {-30, -30, 0}, {30, -30, 0}, {30, 30, 0}, {-30, 30, 0}, Facet::Kind::Ground);
    return out;
}

/// A wall of both sides across x = 5, from y = lo to y = hi, three yards high.
void wall(std::vector<Facet>& out, float lo, float hi) {
    quad(out, {5, lo, 0}, {5, lo, 3}, {5, hi, 3}, {5, hi, 0}, Facet::Kind::Building);
    quad(out, {5, lo, 0}, {5, hi, 0}, {5, hi, 3}, {5, lo, 3}, Facet::Kind::Building);
}

}  // namespace

TEST_CASE("rays and ground are met as the character meets them", "[mcp][probe]") {
    auto world = plain();
    wall(world, -10, 10);
    const auto hit = probe::castRay(world, {0, 0, 1}, {1, 0, 0}, 20);
    REQUIRE(hit);
    CHECK(hit->distance == Catch::Approx(5.0f));
    CHECK(hit->kind == Facet::Kind::Building);
    CHECK_FALSE(probe::castRay(world, {0, 0, 1}, {1, 0, 0}, 4.9f));
    CHECK_FALSE(probe::castRay(world, {0, 20, 1}, {1, 0, 0}, 20));
    const auto ground = probe::groundAt(world, 1, 1, 0.5f, 1.0f);
    REQUIRE(ground);
    CHECK(ground->z == Catch::Approx(0.0f).margin(1e-4));
    CHECK(ground->slopeDegrees == Catch::Approx(0.0f).margin(0.1));
    CHECK_FALSE(probe::groundAt(world, 100, 0, 0, 1));
    // Of two floors, the one that can be stood on from here.
    quad(world, {-5, -5, 4}, {5, -5, 4}, {5, 5, 4}, {-5, 5, 4}, Facet::Kind::Building);
    CHECK(probe::groundAt(world, 0, 0, 0.0f, 1.0f)->z == Catch::Approx(0.0f).margin(1e-4));
    CHECK(probe::groundAt(world, 0, 0, 4.0f, 1.0f)->z == Catch::Approx(4.0f));
}

TEST_CASE("a grid of the ground lies as a map does", "[mcp][probe]") {
    std::vector<Facet> slope;
    // Rising to the north (+x) by one in two.
    quad(slope, {-30, -30, -15}, {30, -30, 15}, {30, 30, 15}, {-30, 30, -15}, Facet::Kind::Ground);
    const auto grid = probe::groundGrid(slope, {0, 0, 0}, 4, 2, 100);
    REQUIRE(grid.side == 5);
    CHECK(grid.place(0, 0) == glm::vec2(4, 4));
    CHECK(grid.place(4, 4) == glm::vec2(-4, -4));
    REQUIRE(grid.at(0, 2));
    CHECK(grid.at(0, 2)->z == Catch::Approx(2.0f));
    CHECK(grid.at(4, 2)->z == Catch::Approx(-2.0f));
    CHECK(grid.at(2, 2)->slopeDegrees == Catch::Approx(26.565f).margin(0.1));
}

TEST_CASE("how far one can go", "[mcp][probe]") {
    auto world = plain();
    wall(world, -10, 10);
    const auto ahead = probe::wayAlong(world, {0, 0, 0}, {1, 0}, 20, 5);
    CHECK(ahead.why == probe::Way::Why::Wall);
    CHECK(ahead.clear == Catch::Approx(5.0f).margin(0.01));
    const auto back = probe::wayAlong(world, {0, 0, 0}, {-1, 0}, 20, 5);
    CHECK(back.why == probe::Way::Why::Reach);
    CHECK(back.clear == Catch::Approx(20.0f));
    const auto edge = probe::wayAlong(world, {0, 20, 0}, {0, 1}, 20, 5);
    CHECK(edge.why == probe::Way::Why::Drop);
    CHECK(edge.clear == Catch::Approx(10.0f).margin(1.1));
}

// A game object's face - a lift's, a door's - is told by its owner.
TEST_CASE("a face says whose it is", "[mcp][probe]") {
    auto world = plain();
    const size_t before = world.size();
    wall(world, -10, 10);
    for (size_t i = before; i < world.size(); ++i) {
        world[i].kind = Facet::Kind::Doodad;
        world[i].owner = 42;
    }
    const auto hit = probe::castRay(world, {0, 0, 1}, {1, 0, 0}, 20);
    REQUIRE(hit);
    CHECK(hit->owner == 42);
    const auto way = probe::wayAlong(world, {0, 0, 0}, {1, 0}, 20, 5);
    CHECK(way.owner == 42);
    CHECK(way.at.x == Catch::Approx(5.0f).margin(0.01));
    quad(world, {-5, -5, 0.2f}, {5, -5, 0.2f}, {5, 5, 0.2f}, {-5, 5, 0.2f}, Facet::Kind::Building);
    world[world.size() - 1].owner = world[world.size() - 2].owner = 7;
    CHECK(probe::groundAt(world, 0, 0, 0.5f, 1.0f)->owner == 7);
    const auto grid = probe::groundGrid(world, {0, 0, 0}, 4, 2, 100);
    CHECK(grid.at(2, 2)->owner == 7);
}

TEST_CASE("a game object's kind is its type's", "[mcp][probe]") {
    CHECK(std::string(objectKind(0)) == "door");
    CHECK(std::string(objectKind(11)) == "transport");
    CHECK(std::string(objectKind(15)) == "mo_transport");
    CHECK(std::string(objectKind(19)) == "mailbox");
    CHECK(std::string(objectKind(21)) == "guard_post");
    CHECK(std::string(objectKind(25)) == "fishing_hole");
    CHECK(std::string(objectKind(32)) == "barber_chair");
    CHECK(std::string(objectKind(33)) == "destructible");
    CHECK(std::string(objectKind(34)) == "guild_bank");
    CHECK(std::string(objectKind(35)) == "trapdoor");
    CHECK(std::string(objectKind(36)) == "?");
    CHECK(std::string(objectKind(0xFFFFFFFFu)) == "?");
}

TEST_CASE("a long line is looked at a stretch at a time", "[mcp][probe]") {
    auto world = plain();
    wall(world, -10, 10);
    int asked = 0;
    float most = 0.0f;
    const auto all = [&](const glm::vec3& lo, const glm::vec3& hi) -> std::optional<std::vector<Facet>> {
        ++asked;
        most = std::max(most, hi.x - lo.x);
        return world;
    };
    float known = 0.0f;
    // Forty yards off: in the third stretch.
    const auto hit = probe::castLine(all, {-35, 0, 1}, {60, 0, 1}, &known);
    REQUIRE(hit);
    CHECK(hit->distance == Catch::Approx(40.0f));
    CHECK(asked == 3);
    CHECK(most < 16.0f);
    // One that meets nothing is looked at to its end.
    CHECK_FALSE(probe::castLine(all, {-35, 15, 1}, {60, 15, 1}, &known));
    CHECK(known == Catch::Approx(95.0f));
    // Where the world is not loaded it ends, and says so.
    const auto half = [&](const glm::vec3& lo, const glm::vec3&) -> std::optional<std::vector<Facet>> {
        if (lo.x > -10.0f) return std::nullopt;
        return world;
    };
    CHECK_FALSE(probe::castLine(half, {-35, 0, 1}, {60, 0, 1}, &known));
    CHECK(known == Catch::Approx(30.0f));
    CHECK_FALSE(probe::castLine(all, {0, 0, 1}, {0, 0, 1}, &known));
    CHECK(known == 0.0f);
}

TEST_CASE("a way goes round what is in the way", "[mcp][walk]") {
    auto world = plain();
    wall(world, -10, 10);
    const WalkPlan plan = planWalk(FacetIndex(world), {0, 0, 0}, {10, 0, 0});
    REQUIRE(plan.reaches);
    REQUIRE(plan.points.size() >= 2);
    bool round = false;
    for (const auto& p : plan.points) round = round || std::fabs(p.y) > 10.0f;
    CHECK(round);
    // Each leg of it clear.
    FacetIndex index(world);
    glm::vec3 at(0.0f);
    for (const auto& p : plan.points) {
        CHECK(index.clear(at, p, 0.3f, 2.0f));
        at = p;
    }
    // Straight where nothing is.
    const WalkPlan straight = planWalk(FacetIndex(world), {0, 0, 0}, {-10, 3, 0});
    REQUIRE(straight.reaches);
    CHECK(straight.points.size() == 1);
}

TEST_CASE("what hangs over the way stops a rider, and a place known to be blocked anybody", "[mcp][walk]") {
    auto world = plain();
    // A beam two and a half yards up, across x = 5 from y = -10 to 10.
    quad(world, {5, -10, 2.4f}, {5, -10, 3}, {5, 10, 3}, {5, 10, 2.4f}, Facet::Kind::Building);
    quad(world, {5, -10, 2.4f}, {5, 10, 2.4f}, {5, 10, 3}, {5, -10, 3}, Facet::Kind::Building);
    const FacetIndex index(world);
    CHECK(planWalk(index, {0, 0, 0}, {10, 0, 0}).points.size() == 1);
    WalkLimits rider;
    rider.bodyHeight = 3.0f;
    const WalkPlan ridden = planWalk(index, {0, 0, 0}, {10, 0, 0}, rider);
    REQUIRE(ridden.reaches);
    CHECK(ridden.points.size() > 1);
    WalkLimits stuckBefore;
    stuckBefore.avoid.push_back({5, 0, 0});
    const WalkPlan round = planWalk(FacetIndex(plain()), {0, 0, 0}, {10, 0, 0}, stuckBefore);
    REQUIRE(round.reaches);
    CHECK(round.points.size() > 1);
    for (const auto& p : round.points) CHECK(glm::length(glm::vec2(p) - glm::vec2(5, 0)) >= 0.9f);
}

TEST_CASE("where there is no way, it goes as near as it can", "[mcp][walk]") {
    auto world = plain();
    wall(world, -30, 30);
    const WalkPlan plan = planWalk(FacetIndex(world), {0, 0, 0}, {10, 0, 0});
    CHECK_FALSE(plan.reaches);
    CHECK(plan.left > 4.0f);
    for (const auto& p : plan.points) CHECK(p.x < 5.0f);
    const WalkPlan nowhere = planWalk(FacetIndex({}), {0, 0, 0}, {10, 0, 0});
    CHECK_FALSE(nowhere.reaches);
    CHECK(nowhere.points.empty());
}

// Tester z4 (Orgrimmar gate to the Valley of Honor): the near look's budget
// ran out round a long row of houses; the wider, coarser one goes round it.
TEST_CASE("a wide look goes round what the near one cannot", "[mcp][walk]") {
    std::vector<Facet> world;
    quad(world, {-200, -200, 0}, {200, -200, 0}, {200, 200, 0}, {-200, 200, 0}, Facet::Kind::Ground);
    wall(world, -150, 150);
    const FacetIndex index(world);
    const WalkPlan close = planWalk(index, {0, 0, 0}, {20, 0, 0});
    CHECK_FALSE(close.reaches);
    const WalkPlan wide = planWalk(index, {0, 0, 0}, {20, 0, 0}, wideWalkLimits());
    REQUIRE(wide.reaches);
    glm::vec3 at(0.0f);
    bool round = false;
    for (const auto& p : wide.points) {
        CHECK(index.clear(at, p, 0.3f, 2.0f));
        round = round || std::fabs(p.y) > 150.0f;
        at = p;
    }
    CHECK(round);
}

// Tester a5 (V718 (d)): the near look's place nearest a goal far beyond the
// faces was the back of the Orgrimmar auction house, and from there no place
// was nearer. Kept as a dead end, a plan from it ends outside it.
TEST_CASE("a plan from a dead end ends out of it", "[mcp][walk]") {
    // The ground known ends at x = -5 but for the floor of a house open to
    // the west: its back wall at x = 5, its sides at y = +-10.
    std::vector<Facet> world;
    quad(world, {-50, -50, 0}, {-5, -50, 0}, {-5, 50, 0}, {-50, 50, 0}, Facet::Kind::Ground);
    quad(world, {-5, -10, 0}, {5, -10, 0}, {5, 10, 0}, {-5, 10, 0}, Facet::Kind::Ground);
    wall(world, -10, 10);
    for (const float y : {-10.0f, 10.0f}) {
        quad(world, {-5, y, 0}, {-5, y, 3}, {5, y, 3}, {5, y, 0}, Facet::Kind::Building);
        quad(world, {-5, y, 0}, {5, y, 0}, {5, y, 3}, {-5, y, 3}, Facet::Kind::Building);
    }
    const FacetIndex index(world);
    const glm::vec3 goal(400, 0, 0);
    const WalkPlan in = planWalk(index, {-20, 0, 0}, goal);
    REQUIRE_FALSE(in.points.empty());
    const glm::vec3 back = in.points.back();
    // Greedy: into the house, to its back wall.
    CHECK(back.x > 2.0f);
    CHECK(std::fabs(back.y) < 10.0f);
    const WalkPlan stuck = planWalk(index, back, goal);
    CHECK(stuck.points.empty());
    WalkLimits limits;
    limits.deadEnds.push_back(back);
    const WalkPlan out = planWalk(index, back, goal, limits);
    REQUIRE_FALSE(out.points.empty());
    CHECK_FALSE(out.reaches);
    CHECK(std::isfinite(out.left));
    CHECK(glm::length(glm::vec2(out.points.back()) - glm::vec2(back)) >= limits.deadEndRadius);
    // Out of the house, not by its back wall.
    CHECK((out.points.back().x <= -5.0f || std::fabs(out.points.back().y) > 10.0f));
    glm::vec3 at = back;
    for (const auto& p : out.points) {
        CHECK(index.clear(at, p, 0.3f, 2.0f));
        at = p;
    }
    // From the start the plan no longer ends in the house either.
    const WalkPlan again = planWalk(index, {-20, 0, 0}, goal, limits);
    REQUIRE_FALSE(again.points.empty());
    CHECK(glm::length(glm::vec2(again.points.back()) - glm::vec2(back)) >= limits.deadEndRadius);
}

// The path tool's account of a plan that got no further than where it began
// (tester: walk_to out of the Warsong flag rooms looked at one place).
TEST_CASE("a step the planner does not take says why", "[mcp][walk]") {
    auto world = plain();
    wall(world, -10, 10);
    const FacetIndex index(world);
    CHECK(whyNoStep(index, {0, 0, 0}, {1, 0}).empty());
    const std::string blocked = whyNoStep(index, {4.6f, 0, 0}, {5.6f, 0});
    CHECK(blocked.rfind("blocked by a building", 0) == 0);
    CHECK(whyNoStep(index, {0, 0, 0}, {500, 500}) == "no ground");
    WalkLimits stuckBefore;
    stuckBefore.avoid.push_back({1, 0, 0});
    CHECK(whyNoStep(index, {0.5f, 0, 0}, {1, 0}, stuckBefore) == "a place stuck at before");
}

// V511 (Warsong flag room): one query of the world stops at 0x2000 building
// faces; a walk's box of ninety yards was filled with other rooms' faces first
// and the floor under the character was left out - every first step 'no
// ground'. Asked a piece at a time, each piece has room for it.
TEST_CASE("a walk's faces are gathered a piece at a time (V511)", "[mcp][walk]") {
    // Small floor tiles at the start, then many walls far off listed first,
    // and a query that keeps only the first 40 faces it meets.
    std::vector<Facet> world;
    for (int i = 0; i < 30; ++i) {
        const float x = -39.0f + 14.0f * static_cast<float>(i % 6), y = -39.0f + 14.0f * static_cast<float>(i / 6);
        quad(world, {x, y, 0}, {x, y, 3}, {x, y + 0.5f, 3}, {x, y + 0.5f, 0}, Facet::Kind::Building);
    }
    quad(world, {-2, -2, 0}, {2, -2, 0}, {2, 2, 0}, {-2, 2, 0}, Facet::Kind::Building);
    const auto capped = [&world](const glm::vec3& lo, const glm::vec3& hi) {
        std::vector<Facet> out;
        for (const auto& f : world) {
            glm::vec3 a = glm::min(glm::min(f.v[0], f.v[1]), f.v[2]);
            glm::vec3 b = glm::max(glm::max(f.v[0], f.v[1]), f.v[2]);
            if (b.x < lo.x || a.x > hi.x || b.y < lo.y || a.y > hi.y || b.z < lo.z || a.z > hi.z) continue;
            out.push_back(f);
            if (out.size() >= 40) break;
        }
        return std::optional<std::vector<Facet>>(out);
    };
    const glm::vec3 lo(-45, -45, -45), hi(45, 45, 45);
    // The whole box at once: the floor is not among the first forty.
    CHECK_FALSE(FacetIndex(*capped(lo, hi)).groundAt(0, 0, 0.5f, 1.1f));
    const auto pieces = gatherInPieces(capped, lo, hi);
    CHECK(FacetIndex(pieces).groundAt(0, 0, 0.5f, 1.1f));
    // Each face once, though the floor reaches over the seam at 0.
    CHECK(pieces.size() == world.size());
}
