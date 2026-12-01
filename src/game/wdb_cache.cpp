#include "game/wdb_cache.hpp"

#include <filesystem>
#include <fstream>
#include <system_error>

namespace wowee {
namespace game {

namespace {

bool readDword(std::istream& in, uint32_t& out) {
    uint8_t b[4];
    if (!in.read(reinterpret_cast<char*>(b), 4)) return false;
    out = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8) |
          (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    return true;
}

void writeDword(std::ostream& out, uint32_t v) {
    const char b[4] = {static_cast<char>(v & 0xff), static_cast<char>((v >> 8) & 0xff),
                       static_cast<char>((v >> 16) & 0xff), static_cast<char>((v >> 24) & 0xff)};
    out.write(b, 4);
}

}  // namespace

WdbCache WdbCache::forKind(WdbKind kind) {
    switch (kind) {
        case WdbKind::Creature: return creatureCache();
        case WdbKind::GameObject: return gameObjectCache();
        case WdbKind::Quest: return questCache();
        case WdbKind::NpcText: return npcCache();
        case WdbKind::PageText: return pageTextCache();
        case WdbKind::ItemName: return itemNameCache();
        default: return itemCache();
    }
}

const char* WdbCache::fileName(WdbKind kind) {
    switch (kind) {
        case WdbKind::Creature: return "creaturecache.wdb";
        case WdbKind::GameObject: return "gameobjectcache.wdb";
        case WdbKind::Quest: return "questcache.wdb";
        case WdbKind::NpcText: return "npccache.wdb";
        case WdbKind::PageText: return "pagetextcache.wdb";
        case WdbKind::ItemName: return "itemnamecache.wdb";
        default: return "itemcache.wdb";
    }
}

uint32_t WdbCache::localeConstant(const std::string& locale) {
    if (locale.size() != 4) return 0;
    return (static_cast<uint32_t>(static_cast<uint8_t>(locale[0])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(locale[1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(locale[2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(locale[3]));
}

WdbCache::LoadResult WdbCache::load(const std::string& path, uint32_t build, uint32_t locale) {
    records_.clear();
    dirty_ = false;
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return LoadResult::Missing;

    // 0x0067cdd0: the 24-byte header, each field as this client writes it.
    uint32_t magic = 0, fileBuild = 0, fileLocale = 0, recordSize = 0, recordVersion = 0, version = 0;
    if (!readDword(in, magic) || !readDword(in, fileBuild) || !readDword(in, fileLocale) ||
        !readDword(in, recordSize) || !readDword(in, recordVersion) || !readDword(in, version)) {
        return LoadResult::Rejected;
    }
    if (magic != magic_ || fileBuild != build || fileLocale != locale || recordSize != recordSize_ ||
        recordVersion != recordVersion_) {
        return LoadResult::Rejected;
    }
    cacheVersion_ = version;

    // Records until the end record (id 0). Running out first - no end record,
    // or a payload not all there - empties the cache (0x0066cc90).
    for (;;) {
        uint32_t id = 0, length = 0;
        if (!readDword(in, id) || !readDword(in, length)) break;
        if (id == 0) return LoadResult::Loaded;
        std::vector<uint8_t> payload(length);
        if (length != 0 && !in.read(reinterpret_cast<char*>(payload.data()), length)) break;
        records_[id] = std::move(payload);
    }
    records_.clear();
    return LoadResult::Truncated;
}

bool WdbCache::save(const std::string& path, uint32_t build, uint32_t locale) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path target(path);
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    fs::path temp = target;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        // 0x0066a980: the header, every record held, the end record.
        for (uint32_t v : {magic_, build, locale, recordSize_, recordVersion_, cacheVersion_}) writeDword(out, v);
        for (const auto& [id, payload] : records_) {
            writeDword(out, id);
            writeDword(out, static_cast<uint32_t>(payload.size()));
            if (!payload.empty()) out.write(reinterpret_cast<const char*>(payload.data()),
                                            static_cast<std::streamsize>(payload.size()));
        }
        writeDword(out, 0);
        writeDword(out, 0);
        if (!out) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    fs::rename(temp, target, ec);
    if (ec) {
        // A rename over an existing file can fail where the platform will not
        // replace it; take the old one away first.
        std::error_code ec2;
        fs::remove(target, ec2);
        ec.clear();
        fs::rename(temp, target, ec);
        if (ec) {
            fs::remove(temp, ec2);
            return false;
        }
    }
    dirty_ = false;
    return true;
}

void WdbCache::put(uint32_t id, std::vector<uint8_t> payload) {
    if (id == 0) return;
    const auto it = records_.find(id);
    if (it != records_.end() && it->second == payload) return;
    records_[id] = std::move(payload);
    dirty_ = true;
}

void WdbCache::erase(uint32_t id) {
    if (records_.erase(id) != 0) dirty_ = true;
}

bool WdbCache::setCacheVersion(uint32_t version) {
    if (version == cacheVersion_) return false;
    records_.clear();
    cacheVersion_ = version;
    dirty_ = true;
    return true;
}

}  // namespace game
}  // namespace wowee
