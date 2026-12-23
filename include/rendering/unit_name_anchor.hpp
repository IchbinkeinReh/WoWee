#pragma once

/// Where the client puts a unit's name and nameplate, and which plates it
/// shows by distance and draws dimmed.

#include <glm/glm.hpp>

#include <cstdint>

namespace wowee::rendering::unit_name_anchor {

/// The model attachments the client asks for the name: PlayerNameMounted on a
/// unit that rides, PlayerName otherwise (and when the mounted one is missing).
constexpr uint32_t kAttachmentPlayerName = 18;
constexpr uint32_t kAttachmentPlayerNameMounted = 29;

/// The height a name is raised by without an attachment: the model file's own
/// box - the header's vertex box - as its top less its bottom, set when the
/// unit's model loads; 0 for a box empty along any axis. Not
/// CreatureModelData's GeoBox, which sizes the name's text and is all zero
/// for many models whose own box is not flat: Dalaran's battleground portals,
/// whose names stand eleven yards up, in the stone over their alcoves.
inline float modelBoxHeight(const glm::vec3& boxMin, const glm::vec3& boxMax) {
    if (!(boxMin.x < boxMax.x) || !(boxMin.y < boxMax.y) || !(boxMin.z < boxMax.z)) return 0.0f;
    return boxMax.z - boxMin.z;
}
/// The client's anchor without either attachment: the unit's position raised by
/// its height (modelBoxHeight) times its scale, and a quarter again.
inline glm::vec3 fallbackNamePosition(const glm::vec3& position, float height, float scale) {
    return position + glm::vec3(0.0f, 0.0f, height * scale * 1.25f);
}

/// A nameplate stands two thirds of a yard over the name.
constexpr float kPlateLift = 0.6666667f;

/// A plate is shown while the unit is within 41 yards of the player, measured
/// between their positions; in an arena there is no limit.
constexpr float kPlateRangeSq = 1681.0f;
inline bool plateInRange(const glm::vec3& player, const glm::vec3& unit) {
    const glm::vec3 d = unit - player;
    return glm::dot(d, d) <= kPlateRangeSq;
}

/// With a target, every other unit's plate at alpha 0x7f; the target's, or
/// every plate with no target, at 0xff.
constexpr float plateAlpha(bool haveTarget, bool isTarget) {
    return haveTarget && !isTarget ? 127.0f / 255.0f : 1.0f;
}

/// How many pixels a yard is on screen in the plane that faces the camera at
/// clip depth `clipW`, for a projection whose [1][1] is `proj11` and a screen
/// `screenH` pixels tall. The name's world height is measured this way.
inline float pixelsPerYard(float proj11, float screenH, float clipW) {
    return (proj11 < 0.0f ? -proj11 : proj11) * 0.5f * screenH / clipW;
}

/// The largest size a name's glyphs are baked at: the ladder's step over 100
/// pixels. A name is world text and grows as 1/depth with no bound, so a unit
/// by the camera has a name a good part of the screen tall; that one is this
/// bake scaled up rather than a font size of its own in the atlas.
inline constexpr float kLargestNameBake = 108.0f;

/// The pixel size a name's glyphs are rasterized at, for a name `px` pixels
/// tall on screen: the step at or just over it on a ladder of quarter octaves from 4
/// (4, 5, 6, 7, 8, 10, 11, 13, 16, 19, 23, 27, 32, 38, 45...), at most
/// kLargestNameBake, the text then laid out at that size and scaled by
/// px / bake into the world.
///
/// A name's size on screen follows its distance continuously, and the
/// interface's font atlas bakes every whole pixel size it is asked for as
/// glyphs of their own. Asked for the size itself, a crowd walked through
/// baked new sizes every few frames, filled the atlas and had it repacked into
/// a new texture about twice a second - while names already laid out on the
/// old packing were drawn from the new one. On the ladder the sizes are few
/// and stay baked; the client's world string batch, too, draws one font
/// scaled into the world rather than one per distance.
inline float nameBakeSize(float px) {
    constexpr float kSmallest = 4.0f;
    if (!(px > kSmallest)) return kSmallest;
    const float step = glm::ceil(4.0f * glm::log2(px / kSmallest) - 1e-4f);
    // Whole pixels, as the atlas bakes them.
    const float bake = glm::round(kSmallest * glm::exp2(step * 0.25f));
    return bake < kLargestNameBake ? bake : kLargestNameBake;
}

/// A point of text laid out on screen, as its offset in that plane through the
/// anchor: yards right and up of it. The screen's y runs down and the view's
/// up, so the second is turned over. Added to the anchor in view space and
/// projected, it lands back on the pixel it was laid out at, and at the
/// anchor's depth - the string stands in the world as the client's world string
/// batch does, not over it.
inline glm::vec2 billboardOffset(const glm::vec2& pointPx, const glm::vec2& anchorPx, float pxPerYard) {
    return {(pointPx.x - anchorPx.x) / pxPerYard, -(pointPx.y - anchorPx.y) / pxPerYard};
}

}  // namespace wowee::rendering::unit_name_anchor
