#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cstdint>
#include <unordered_map>
#include <cstddef>
#include <vector>

#include "core/weapon_attachment.hpp"

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering {

class M2Renderer;

/// The glitter over what has loot or use for the player, as the
/// client draws it: Particles\LootFX.m2 on a corpse for as long as the server
/// marks it lootable (UNIT_DYNFLAG_LOOTABLE, which it only sends to a player
/// allowed to loot it), and on a game object while it is marked to sparkle or
/// tracked (go_use::kDynSparkle), and taken off once that ends or the thing
/// is gone.
class LootSparkles {
public:
    /// One thing that sparkles now: its guid and the sparkle's world frame
    /// (where on the thing it hangs, and its size).
    struct Spot {
        uint64_t guid = 0;
        glm::mat4 frame{1.0f};
    };

    /// The attachment a corpse's sparkle hangs on: the built-in effect 4,
    /// SpellVisualEffectName 14, at 0x13. A model without it shows none (the
    /// client has no fallback and takes the effect off).
    static constexpr uint32_t kCorpseAttachment = 0x13;
    /// That effect's Scale and allowed scales (SpellVisualEffectName 14).
    static constexpr float kCorpseEffectScale = 1.0f;
    static constexpr float kCorpseMinScale = 0.01f;
    static constexpr float kCorpseMaxScale = 100.0f;

    /// A corpse's spot: on the creature model's attachment 0x13 as it is now
    /// (`attachment`, the attachment point's world frame), sized as
    /// the client sizes an effect on a unit - its CreatureModelData
    /// AttachedEffectScale times the effect's scale, kept within the allowed
    /// scales as the attachment's own scale shows it (core::kitEffectScale) -
    /// on top of the attachment's frame, which carries the unit's size.
    static Spot onCorpse(uint64_t guid, const glm::mat4& attachment, float attachedEffectScale) {
        const float scale = core::kitEffectScale(attachedEffectScale, kCorpseEffectScale,
                                                 glm::length(glm::vec3(attachment[0])), kCorpseMinScale,
                                                 kCorpseMaxScale);
        Spot spot;
        spot.guid = guid;
        spot.frame = attachment * glm::scale(glm::mat4(1.0f), glm::vec3(scale));
        return spot;
    }

    /// Once a frame with everything that sparkles now. Starts the sparkle on
    /// new ones, keeps each on its thing, and stops it on the rest.
    void update(M2Renderer* m2, pipeline::AssetManager* assets, const std::vector<Spot>& spots);

    /// How many sparkles are up.
    [[nodiscard]] std::size_t count() const { return instances_.size(); }

private:
    /// Clear of the ranges the level-up effect (999900) and spell visuals
    /// (below 999800) take.
    static constexpr uint32_t MODEL_ID = 999901;

    bool ensureModel(M2Renderer* m2, pipeline::AssetManager* assets);

    M2Renderer* m2_ = nullptr;
    bool failed_ = false;
    struct Shown {
        uint32_t instance = 0;
        glm::mat4 frame{1.0f};
    };
    std::unordered_map<uint64_t, Shown> instances_;  // guid -> its sparkle
};

} // namespace rendering
} // namespace wowee
