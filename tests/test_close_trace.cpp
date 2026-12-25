// The world socket's trace when the server closes it (network/close_trace.hpp):
// the last minute both ways by opcode and size, and how the socket was last
// read, so that a server gone silent can be told from a client that stopped
// reading.
#include <catch_amalgamated.hpp>
#include "network/close_trace.hpp"
#include "test_support.hpp"

#include <chrono>
#include <string>

namespace ct = wowee::network::close_trace;
using namespace std::chrono_literals;

namespace {
const char* nameOf(uint16_t op) { return op == 0xb7 ? "MSG_MOVE_STOP" : op == 0x402 ? "SMSG_MIRRORIMAGE_DATA" : "X"; }
bool anyLineHas(const std::vector<std::string>& lines, const std::string& text) {
    for (const auto& l : lines)
        if (l.find(text) != std::string::npos) return true;
    return false;
}
}  // namespace

TEST_CASE("close trace: the last minute both ways, bounded", "[network][close_trace]") {
    ct::History h;
    const auto t0 = ct::Clock::time_point{} + 1000s;
    h.record(t0, false, 0x402, 80);
    h.record(t0 + 30s, true, 0xb7, 36);
    REQUIRE(h.size() == 2);
    // Kept for a minute, then gone from the front.
    h.record(t0 + 59s, true, 0xb7, 36);
    CHECK(h.size() == 3);
    h.record(t0 + 61s, true, 0xb7, 36);
    CHECK(h.size() == 3);
    CHECK(h.at(0).when == t0 + 30s);
    // No more than kLimit, the oldest dropped and counted.
    ct::History full;
    for (size_t i = 0; i < ct::kLimit + 5; ++i) full.record(t0 + std::chrono::milliseconds(i), true, 0xb7, 36);
    CHECK(full.size() == ct::kLimit);
    CHECK(full.dropped() == 5);
    CHECK(full.at(0).when == t0 + 5ms);
    CHECK(ct::kWindow == 60s);
}

TEST_CASE("close trace: tells silence from not reading", "[network][close_trace]") {
    ct::History h;
    const auto t0 = ct::Clock::time_point{} + 1000s;
    h.record(t0, false, 0x402, 80);  // the last packet received
    h.noteRead(t0, ct::ReadResult::Data, 4096, 0);
    h.record(t0 + 20s, true, 0xb7, 36);
    h.noteRead(t0 + 28s, ct::ReadResult::WouldBlock, 0, 0);
    h.noteRead(t0 + 28500ms, ct::ReadResult::Closed, 0, 0);
    const auto lines = h.report(t0 + 28500ms, "peer_closed", 0, 0, 0, false, nameOf);
    REQUIRE(lines.size() == 3 + 2);
    CHECK(lines[0].find("reason='peer_closed' window=60s packets=2 (tx 1, rx 1) dropped=0") != std::string::npos);
    CHECK(lines[1].find("last recv -0ms gave 0 (closed); last data -28500ms (4096 bytes); last held back never; "
                        "socket unread=0 buffered=0 queued=0 parseDeferred=0") != std::string::npos);
    CHECK(lines[2].find("last RX -28500ms opcode=0x402 logical=SMSG_MIRRORIMAGE_DATA; last TX -8500ms") !=
          std::string::npos);
    CHECK(anyLineHas(lines, "RX -28500ms opcode=0x402 logical=SMSG_MIRRORIMAGE_DATA payload=80"));
    CHECK(anyLineHas(lines, "TX -8500ms opcode=0xb7 logical=MSG_MOVE_STOP payload=36"));
    // Not reading: held back with unparsed data, the kernel still holding bytes.
    ct::History held;
    held.noteRead(t0, ct::ReadResult::HeldBack, 0, 0);
    const auto heldLines = held.report(t0 + 1s, "peer_closed", 5000, 600000, 65536, true, nameOf);
    CHECK(heldLines[1].find("gave held back (unparsed data waiting)") != std::string::npos);
    CHECK(heldLines[1].find("socket unread=5000 buffered=600000 queued=65536 parseDeferred=1") != std::string::npos);
    CHECK(heldLines[2].find("no RX in the window; last TX never") != std::string::npos);
    CHECK(ct::History::resultText(ct::ReadResult::Error, 10054) == "error 10054");
    CHECK(ct::History::resultText(ct::ReadResult::WouldBlock, 0) == "would-block");
}

TEST_CASE("close trace: the socket writes it on every close it sees, and reads leave their mark",
          "[network][close_trace]") {
    const std::string ws = wowee::test::slurp("src/network/world_socket.cpp");
    CHECK(ws.find("dumpRecentPacketHistoryLocked(\"peer_closed\", bufferedBytes());") != std::string::npos);
    CHECK(ws.find("dumpRecentPacketHistoryLocked(\"recv_error\", bufferedBytes());") != std::string::npos);
    CHECK(ws.find("noteReadLocked(close_trace::ReadResult::Data, receivedSize, 0);") != std::string::npos);
    CHECK(ws.find("noteReadLocked(close_trace::ReadResult::WouldBlock, 0, 0);") != std::string::npos);
    CHECK(ws.find("noteReadLocked(close_trace::ReadResult::Closed, 0, 0);") != std::string::npos);
    CHECK(ws.find("noteReadLocked(close_trace::ReadResult::HeldBack, 0, 0);") != std::string::npos);
    CHECK(ws.find("net::pendingBytes(sockfd)") != std::string::npos);
    // Nothing of what is in the packets.
    const std::string h = wowee::test::slurp("include/network/close_trace.hpp");
    CHECK(h.find("toHexString") == std::string::npos);
    CHECK(h.find("getData") == std::string::npos);
}
