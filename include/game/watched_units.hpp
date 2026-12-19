#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_set>

namespace wowee {
namespace game {

/// The units a per-frame pass has to look at: those a field once said
/// something of - a channel's spell, a body with loot - so the pass reads them
/// alone and not every entity there is. A unit is heard of where its field is
/// written, its fields are read live each time it is visited, and it is
/// dropped when it is gone or the field no longer says so.
class WatchedUnits {
public:
    void heard(uint64_t guid) { guids_.insert(guid); }
    [[nodiscard]] size_t size() const { return guids_.size(); }

    /// visit(guid, entity) for each unit `lookup` still finds and `holds` is
    /// still true of; the others are no longer watched.
    template <typename Lookup, typename Holds, typename Visit>
    void visit(Lookup&& lookup, Holds&& holds, Visit&& visit) {
        for (auto it = guids_.begin(); it != guids_.end();) {
            const auto entity = lookup(*it);
            if (!entity || !holds(*entity)) {
                it = guids_.erase(it);
                continue;
            }
            visit(*it, *entity);
            ++it;
        }
    }

private:
    std::unordered_set<uint64_t> guids_;
};

}  // namespace game
}  // namespace wowee
