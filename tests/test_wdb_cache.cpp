// The item cache kept between runs (T566): itemcache.wdb as 12340 writes and
// reads it (0x0066a980 / 0x0067cdd0).
#include <catch_amalgamated.hpp>

#include "core/application.hpp"
#include "game/wdb_cache.hpp"
#include "game/world_packets.hpp"
#include "network/packet.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// The packet layer reads Application::instance; no application here.
namespace wowee {
namespace core {
Application* Application::instance = nullptr;
}
}

using wowee::game::WdbCache;

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kBuild = 12340;

fs::path scratchFile(const char* name) {
    const fs::path dir = fs::temp_directory_path() / "wowee_test_wdb_cache";
    fs::create_directories(dir);
    const fs::path file = dir / name;
    std::error_code ec;
    fs::remove(file, ec);
    return file;
}

std::vector<uint8_t> readAll(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void writeAll(const fs::path& file, const std::vector<uint8_t>& bytes) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

uint32_t dwordAt(const std::vector<uint8_t>& b, size_t at) {
    return static_cast<uint32_t>(b[at]) | (static_cast<uint32_t>(b[at + 1]) << 8) |
           (static_cast<uint32_t>(b[at + 2]) << 16) | (static_cast<uint32_t>(b[at + 3]) << 24);
}

/// A WotLK item answer's record after its id, as the replay tests build one.
std::vector<uint8_t> itemPayload(const std::string& name) {
    wowee::network::Packet p(0);
    for (int i = 0; i < 3; ++i) p.writeUInt32(0);
    p.writeString(name);
    for (int i = 0; i < 3; ++i) p.writeString("");
    for (int i = 0; i < 160; ++i) p.writeUInt32(i == 1 ? 3u : 0u);
    return p.getData();
}

}  // namespace

TEST_CASE("the locale is held as the client's four-character constant", "[wdb]") {
    CHECK(WdbCache::localeConstant("deDE") == 0x64654445u);
    CHECK(WdbCache::localeConstant("enUS") == 0x656e5553u);
    CHECK(WdbCache::localeConstant("de") == 0u);
}

TEST_CASE("an item cache written is read back whole, in 12340's layout", "[wdb]") {
    const fs::path file = scratchFile("roundtrip.wdb");
    const uint32_t locale = WdbCache::localeConstant("deDE");
    WdbCache out = WdbCache::itemCache();
    CHECK_FALSE(out.setCacheVersion(0));
    CHECK(out.setCacheVersion(17));
    out.put(38, itemPayload("Rekrutenhemd"));
    out.put(6948, itemPayload("Ruhestein"));
    CHECK(out.dirty());
    REQUIRE(out.save(file.string(), kBuild, locale));
    CHECK_FALSE(out.dirty());

    // The header as the original's own file starts: "BDIW", 12340, "EDed",
    // 0x204, 5, the cache version; then id + length + payload; the end record.
    const auto bytes = readAll(file);
    REQUIRE(bytes.size() > 24);
    CHECK(std::string(bytes.begin(), bytes.begin() + 4) == "BDIW");
    CHECK(dwordAt(bytes, 4) == kBuild);
    CHECK(std::string(bytes.begin() + 8, bytes.begin() + 12) == "EDed");
    CHECK(dwordAt(bytes, 12) == 0x204u);
    CHECK(dwordAt(bytes, 16) == 5u);
    CHECK(dwordAt(bytes, 20) == 17u);
    CHECK(dwordAt(bytes, 24) == 38u);
    CHECK(dwordAt(bytes, 28) == itemPayload("Rekrutenhemd").size());
    CHECK(dwordAt(bytes, bytes.size() - 8) == 0u);
    CHECK(dwordAt(bytes, bytes.size() - 4) == 0u);

    WdbCache in = WdbCache::itemCache();
    REQUIRE(in.load(file.string(), kBuild, locale) == WdbCache::LoadResult::Loaded);
    CHECK(in.cacheVersion() == 17u);
    CHECK(in.records() == out.records());
    CHECK_FALSE(in.dirty());

    // A kept record still reads as the answer it was.
    const auto& payload = in.records().at(6948);
    std::vector<uint8_t> record = {0x24, 0x1b, 0, 0};   // 6948
    record.insert(record.end(), payload.begin(), payload.end());
    wowee::network::Packet answer(0, record);
    wowee::game::ItemQueryResponseData data;
    REQUIRE(wowee::game::ItemQueryResponseParser::parse(answer, data));
    CHECK(data.valid);
    CHECK(data.entry == 6948u);
    CHECK(data.name == "Ruhestein");
}

TEST_CASE("an item cache of another build, locale or layout is not read", "[wdb]") {
    const fs::path file = scratchFile("stale.wdb");
    const uint32_t locale = WdbCache::localeConstant("deDE");
    WdbCache out = WdbCache::itemCache();
    out.setCacheVersion(17);
    out.put(38, itemPayload("Rekrutenhemd"));
    REQUIRE(out.save(file.string(), kBuild, locale));

    WdbCache in = WdbCache::itemCache();
    CHECK(in.load(file.string(), 12341, locale) == WdbCache::LoadResult::Rejected);
    CHECK(in.records().empty());
    CHECK(in.load(file.string(), kBuild, WdbCache::localeConstant("enUS")) == WdbCache::LoadResult::Rejected);
    CHECK(in.records().empty());
    // Another cache's header constants on this file.
    WdbCache creature(0x574d4f42u, 0x6cu, 1u);
    CHECK(creature.load(file.string(), kBuild, locale) == WdbCache::LoadResult::Rejected);
    // An older record version of the item cache.
    auto bytes = readAll(file);
    bytes[16] = 4;
    writeAll(file, bytes);
    CHECK(in.load(file.string(), kBuild, locale) == WdbCache::LoadResult::Rejected);
    CHECK(in.records().empty());
    // No file at all.
    CHECK(in.load((file.parent_path() / "none.wdb").string(), kBuild, locale) == WdbCache::LoadResult::Missing);
}

TEST_CASE("an item cache cut short leaves nothing (0x0066cc90)", "[wdb]") {
    const fs::path file = scratchFile("cut.wdb");
    const uint32_t locale = WdbCache::localeConstant("deDE");
    WdbCache out = WdbCache::itemCache();
    out.put(38, itemPayload("Rekrutenhemd"));
    out.put(6948, itemPayload("Ruhestein"));
    REQUIRE(out.save(file.string(), kBuild, locale));
    auto bytes = readAll(file);

    WdbCache in = WdbCache::itemCache();
    // Without its end record.
    bytes.resize(bytes.size() - 8);
    writeAll(file, bytes);
    CHECK(in.load(file.string(), kBuild, locale) == WdbCache::LoadResult::Truncated);
    CHECK(in.records().empty());
    // In the middle of the second payload.
    bytes.resize(bytes.size() - 20);
    writeAll(file, bytes);
    CHECK(in.load(file.string(), kBuild, locale) == WdbCache::LoadResult::Truncated);
    CHECK(in.records().empty());
}

TEST_CASE("a new cache version from the realm empties the item cache (0x0066fa90)", "[wdb]") {
    WdbCache cache = WdbCache::itemCache();
    cache.setCacheVersion(17);
    cache.put(38, itemPayload("Rekrutenhemd"));
    CHECK_FALSE(cache.setCacheVersion(17));
    CHECK(cache.records().size() == 1);
    CHECK(cache.setCacheVersion(18));
    CHECK(cache.records().empty());
    CHECK(cache.dirty());
    // A not-found answer drops one.
    cache.put(38, itemPayload("Rekrutenhemd"));
    cache.erase(38);
    CHECK(cache.records().empty());
}

// The original client's own file reads as one of these, and each of its records
// as an item answer that ends where the record does. Only where a copy is
// named (WOWEE_ORIGINAL_ITEMCACHE=<...>\Cache\WDB\deDE\itemcache.wdb).
TEST_CASE("the original client's itemcache.wdb reads record for record", "[wdb]") {
    const char* path = std::getenv("WOWEE_ORIGINAL_ITEMCACHE");
    if (!path || !*path) SKIP("WOWEE_ORIGINAL_ITEMCACHE not set");
    WdbCache in = WdbCache::itemCache();
    REQUIRE(in.load(path, kBuild, WdbCache::localeConstant("deDE")) == WdbCache::LoadResult::Loaded);
    REQUIRE_FALSE(in.records().empty());
    size_t parsed = 0;
    for (const auto& [id, payload] : in.records()) {
        std::vector<uint8_t> record = {static_cast<uint8_t>(id & 0xff), static_cast<uint8_t>((id >> 8) & 0xff),
                                       static_cast<uint8_t>((id >> 16) & 0xff), static_cast<uint8_t>(id >> 24)};
        record.insert(record.end(), payload.begin(), payload.end());
        wowee::network::Packet answer(0, record);
        wowee::game::ItemQueryResponseData data;
        INFO("item " << id);
        REQUIRE(wowee::game::ItemQueryResponseParser::parse(answer, data));
        CHECK(data.valid);
        CHECK(answer.getReadPos() == record.size());
        ++parsed;
    }
    CHECK(parsed == in.records().size());
}

// Each answer cache's header as its loader checks it and the original's own
// file starts (0x0067ba40 creature, 0x0067c0e0 game object, 0x0067d470 npc
// text, 0x0067e0e0 quest, 0x0067e740 page text).
TEST_CASE("each answer cache writes the header its 12340 loader reads", "[wdb]") {
    using wowee::game::WdbKind;
    struct Expect {
        WdbKind kind;
        const char* file;
        const char* magic;
        uint32_t recordSize;
        uint32_t recordVersion;
    };
    const Expect expected[] = {
        {WdbKind::Item, "itemcache.wdb", "BDIW", 0x204u, 5u},
        {WdbKind::Creature, "creaturecache.wdb", "BOMW", 0x6cu, 1u},
        {WdbKind::GameObject, "gameobjectcache.wdb", "BOGW", 0xa0u, 1u},
        {WdbKind::Quest, "questcache.wdb", "TSQW", 0x28e4u, 3u},
        {WdbKind::NpcText, "npccache.wdb", "CPNW", 0x140u, 1u},
        {WdbKind::PageText, "pagetextcache.wdb", "XTPW", 0xcu, 1u},
        {WdbKind::ItemName, "itemnamecache.wdb", "BDNW", 0x8u, 1u},
    };
    for (const auto& e : expected) {
        INFO(e.file);
        CHECK(std::string(WdbCache::fileName(e.kind)) == e.file);
        CHECK(WdbCache::payloadHoldsId(e.kind) == (e.kind == WdbKind::Quest));
        const fs::path file = scratchFile(e.file);
        WdbCache cache = WdbCache::forKind(e.kind);
        REQUIRE(cache.save(file.string(), kBuild, WdbCache::localeConstant("deDE")));
        const auto bytes = readAll(file);
        REQUIRE(bytes.size() == 32u);
        CHECK(std::string(bytes.begin(), bytes.begin() + 4) == e.magic);
        CHECK(dwordAt(bytes, 12) == e.recordSize);
        CHECK(dwordAt(bytes, 16) == e.recordVersion);
        // And no other cache reads it.
        for (const auto& other : expected) {
            if (other.kind == e.kind) continue;
            WdbCache wrong = WdbCache::forKind(other.kind);
            CHECK(wrong.load(file.string(), kBuild, WdbCache::localeConstant("deDE")) ==
                  WdbCache::LoadResult::Rejected);
        }
    }
}

namespace {

std::vector<uint8_t> withId(uint32_t id, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> record = {static_cast<uint8_t>(id & 0xff), static_cast<uint8_t>((id >> 8) & 0xff),
                                   static_cast<uint8_t>((id >> 16) & 0xff), static_cast<uint8_t>(id >> 24)};
    record.insert(record.end(), payload.begin(), payload.end());
    return record;
}

}  // namespace

// The original client's other caches read whole, and each record is the
// realm's answer after its id (the quest cache's with its id) and ends where
// the answer does. Only where the folder is named
// (WOWEE_ORIGINAL_WDB=<...>\Cache\WDB\deDE).
TEST_CASE("the original client's answer caches read record for record", "[wdb]") {
    const char* dir = std::getenv("WOWEE_ORIGINAL_WDB");
    if (!dir || !*dir) SKIP("WOWEE_ORIGINAL_WDB not set");
    using wowee::game::WdbKind;
    const uint32_t deDE = WdbCache::localeConstant("deDE");
    const auto load = [&](WdbKind kind) {
        WdbCache cache = WdbCache::forKind(kind);
        INFO(WdbCache::fileName(kind));
        REQUIRE(cache.load((fs::path(dir) / WdbCache::fileName(kind)).string(), kBuild, deDE) ==
                WdbCache::LoadResult::Loaded);
        return cache;
    };

    const WdbCache creatures = load(WdbKind::Creature);
    CHECK_FALSE(creatures.records().empty());
    for (const auto& [id, payload] : creatures.records()) {
        const auto record = withId(id, payload);
        wowee::network::Packet answer(0, record);
        wowee::game::CreatureQueryResponseData data;
        INFO("creature " << id);
        REQUIRE(wowee::game::CreatureQueryResponseParser::parse(answer, data));
        CHECK(data.entry == id);
        CHECK(answer.getReadPos() == record.size());
    }

    const WdbCache objects = load(WdbKind::GameObject);
    CHECK_FALSE(objects.records().empty());
    for (const auto& [id, payload] : objects.records()) {
        const auto record = withId(id, payload);
        wowee::network::Packet answer(0, record);
        wowee::game::GameObjectQueryResponseData data;
        INFO("object " << id);
        REQUIRE(wowee::game::GameObjectQueryResponseParser::parse(answer, data));
        CHECK(data.entry == id);
        CHECK(data.hasData);
        CHECK(answer.getReadPos() == record.size());
    }

    // Npc text: eight options of probability, two texts, language and three
    // emote pairs, as SMSG_NPC_TEXT_UPDATE after its id.
    const WdbCache texts = load(WdbKind::NpcText);
    CHECK_FALSE(texts.records().empty());
    for (const auto& [id, payload] : texts.records()) {
        wowee::network::Packet answer(0, payload);
        INFO("npc text " << id);
        for (int i = 0; i < 8; ++i) {
            REQUIRE(answer.hasRemaining(4));
            answer.readFloat();
            answer.readString();
            answer.readString();
            REQUIRE(answer.hasRemaining(28));
            for (int w = 0; w < 7; ++w) answer.readUInt32();
        }
        CHECK(answer.getReadPos() == payload.size());
    }

    // Quests: the payload starts with the quest's own id.
    const WdbCache quests = load(WdbKind::Quest);
    CHECK_FALSE(quests.records().empty());
    for (const auto& [id, payload] : quests.records()) {
        INFO("quest " << id);
        REQUIRE(payload.size() >= 4);
        CHECK(dwordAt(payload, 0) == id);
    }

    // The page text cache loads (the deDE copy holds no page).
    load(WdbKind::PageText);

    // Item names (0x0067c740): the name, its terminator and the inventory
    // type, as SMSG_ITEM_NAME_QUERY_RESPONSE carries them after the id.
    const WdbCache names = load(WdbKind::ItemName);
    CHECK_FALSE(names.records().empty());
    for (const auto& [id, payload] : names.records()) {
        wowee::network::Packet answer(0, payload);
        INFO("item name " << id);
        CHECK_FALSE(answer.readString().empty());
        REQUIRE(answer.hasRemaining(4));
        answer.readUInt32();
        CHECK(answer.getReadPos() == payload.size());
    }
}
