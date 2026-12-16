#pragma once

// A WDB cache file, as the client keeps its query answers between runs
// (Cache\WDB\<locale>\itemcache.wdb and its siblings).
//
// The file is the one the client writes and reads:
//
//   header, six little-endian dwords (24 bytes):
//     magic          'WIDB' for the item cache (bytes "BDIW")
//     build          12340
//     locale         the client's locale as a four-character constant
//                    ('deDE' -> bytes "EDed")
//     record size    0x204 for the item cache
//     record version 5 for the item cache
//     cache version  the realm's SMSG_CLIENTCACHE_VERSION value
//   records, each:
//     id, payload length (dwords), then the payload - the answer's record
//     after its id, as SMSG_ITEM_QUERY_SINGLE_RESPONSE carries it
//   end: id 0, length 0.
//
// A file whose magic, build, locale, record size or record version differs is
// not read at all (the client closes it and keeps nothing; the next save writes it
// anew). A file cut short - a record whose payload is not all there, or no end
// record - leaves nothing either: the client empties the cache it was filling. A
// record read from the file stands as an answer until the server says
// otherwise: a not-found answer drops it, and a cache version from the realm
// unlike the file's empties the whole cache.
//
// The other answer caches are the same file with their own header constants
// (see the factories below). Their payloads are the answer after its id as the
// item cache's are - except the quest cache, whose payload is the whole answer,
// its id first (the client's questcache.wdb: every payload starts with the
// record's own id). wowcache.wdb is not one of these: it holds the Warden
// modules, not query answers.

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wowee {
namespace game {

/// The answer caches kept between runs, in the order the client holds them.
enum class WdbKind : uint8_t { Item, Creature, GameObject, Quest, NpcText, PageText, ItemName, Count };

class WdbCache {
public:
    /// The cache of one kind, its file name, and whether its payload holds the
    /// answer's id too (the quest cache only).
    static WdbCache forKind(WdbKind kind);
    static const char* fileName(WdbKind kind);
    static bool payloadHoldsId(WdbKind kind) { return kind == WdbKind::Quest; }

    WdbCache(uint32_t magic, uint32_t recordSize, uint32_t recordVersion)
        : magic_(magic), recordSize_(recordSize), recordVersion_(recordVersion) {}

    /// The item cache's header constants.
    static WdbCache itemCache() { return WdbCache(0x57494442u, 0x204u, 5u); }
    /// The other answer caches, each as its loader checks the header
    /// (magic as the files start; record size and version as the loader
    /// checks them):
    ///   creaturecache.wdb   'WMOB' (bytes BOMW) 0x6c   1
    ///   gameobjectcache.wdb 'WGOB' (bytes BOGW) 0xa0   1
    ///   npccache.wdb        'WNPC' (bytes CPNW) 0x140  1
    ///   questcache.wdb      'WQST' (bytes TSQW) 0x28e4 3
    ///   pagetextcache.wdb   'WPTX' (bytes XTPW) 0xc    1
    ///   itemnamecache.wdb   'WNDB' (bytes BDNW) 0x8    1
    ///     (SMSG_ITEM_NAME_QUERY_RESPONSE: the name, then the inventory type)
    static WdbCache creatureCache() { return WdbCache(0x574d4f42u, 0x6cu, 1u); }
    static WdbCache gameObjectCache() { return WdbCache(0x57474f42u, 0xa0u, 1u); }
    static WdbCache npcCache() { return WdbCache(0x574e5043u, 0x140u, 1u); }
    static WdbCache questCache() { return WdbCache(0x57515354u, 0x28e4u, 3u); }
    static WdbCache pageTextCache() { return WdbCache(0x57505458u, 0xcu, 1u); }
    static WdbCache itemNameCache() { return WdbCache(0x574e4442u, 0x8u, 1u); }

    /// 'deDE' -> 0x64654445, as the client holds its locale. Anything but four
    /// characters is 0.
    static uint32_t localeConstant(const std::string& locale);

    enum class LoadResult { Loaded, Missing, Rejected, Truncated };

    /// Read a file. Whatever the cache held is replaced; on anything but
    /// Loaded it holds nothing (and the cache version stays as it was for a
    /// missing or rejected file).
    LoadResult load(const std::string& path, uint32_t build, uint32_t locale);

    /// Write the file whole: through a temporary beside it, then renamed over
    /// it, so a run killed mid-write keeps the old one. Creates the folder.
    bool save(const std::string& path, uint32_t build, uint32_t locale);

    void put(uint32_t id, std::vector<uint8_t> payload);
    void erase(uint32_t id);

    /// The realm's cache version (SMSG_CLIENTCACHE_VERSION): one unlike the
    /// cache's empties it. True when it did.
    bool setCacheVersion(uint32_t version);
    uint32_t cacheVersion() const { return cacheVersion_; }

    const std::map<uint32_t, std::vector<uint8_t>>& records() const { return records_; }
    bool dirty() const { return dirty_; }

private:
    uint32_t magic_;
    uint32_t recordSize_;
    uint32_t recordVersion_;
    uint32_t cacheVersion_ = 0;
    bool dirty_ = false;
    std::map<uint32_t, std::vector<uint8_t>> records_;
};

} // namespace game
} // namespace wowee
