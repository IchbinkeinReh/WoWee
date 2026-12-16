#pragma once

/// Spell missiles: the model that flies from the caster to the target between
/// SMSG_SPELL_GO and the impact - the Frostbolt, the Shadow Bolt, the Wrath.
///
/// SMSG_SPELL_GO builds one missile per target from the
/// spell's SpellVisual row: the model is SpellVisualEffectName[MissileModel],
/// the speed is Spell.dbc Speed (column 47, yards per second), the destination
/// is MissileDestinationAttachment on the target plus MissileImpactOffset. The
/// caster launches it from MissileAttachment plus MissileCastOffset. Every
/// frame the client moves it straight at where the target is now - it homes -
/// by speed times the frame time, faces it along that line, and when the step
/// would reach the target it arrives, which is when the impact kit plays and
/// the missile goes away.
///
/// What is here is the arithmetic of that, kept apart from the renderer so it
/// can be tested without one.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <string>

namespace wowee::rendering::spell_missile {

/// SpellVisual.dbc MissileAttachment and MissileDestinationAttachment are not
/// M2 attachment ids. They index the client's table: head, chest, base, the two
/// spell hands, breath, the three specials, the two chest blood points, the
/// omni and the directed spell hand. Entry 13 is the main-hand weapon; without
/// a weapon model of its own the client falls back to the right spell hand,
/// which is what it is here.
inline constexpr std::array<int32_t, 16> kVisualAttachmentToM2 = {
    20, 34, 19, 21, 22, 17, 23, 24, 25, 15, 16, 37, 38, 22, 47, 48};

/// SpellVisual.dbc Flags the missile reads.
/// 0x200: the two attachment columns hold M2 attachment ids already.
inline constexpr uint32_t kFlagRawAttachmentIds = 0x200;
/// 0x1: a spell aimed at a location still sends a missile to each target.
inline constexpr uint32_t kFlagMissilePerTargetAtLocation = 0x1;
/// 0x100: no missile to a location when nothing was hit.
inline constexpr uint32_t kFlagNoLocationMissileWithoutTargets = 0x100;

/// When a target's model has no attachment the visual names, the client tries
/// ChestBloodFront (15), then Base (19), then gives up on attachments and aims
/// at the unit's origin.
inline constexpr std::array<int32_t, 2> kDestinationFallbacks = {15, 19};

/// The M2 attachment id a SpellVisual attachment column names, or -1 for
/// none (the column holds -1 when the visual leaves it to the default).
inline int32_t m2AttachmentFor(int32_t dbcValue, uint32_t visualFlags) {
    if (dbcValue < 0) return -1;
    if (visualFlags & kFlagRawAttachmentIds) return dbcValue;
    if (static_cast<size_t>(dbcValue) >= kVisualAttachmentToM2.size()) return -1;
    return kVisualAttachmentToM2[static_cast<size_t>(dbcValue)];
}

/// SpellVisual Flags 0x20: the caster holds the missile model from the cast's
/// start until it flies.
inline constexpr uint32_t kVisualFlagHeldMissile = 0x20;

/// The held missile's frame within its attachment: turned -pi/2 about Z, scaled
/// by the effect's Scale over the unit's own scale (which the attachment
/// already carries).
inline glm::mat4 heldMissileLocal(float effectScale, float unitScale) {
    const float s = unitScale > 0.0f ? effectScale / unitScale : effectScale;
    // RotZ(-pi/2): x -> -y, y -> x.
    glm::mat4 m(0.0f);
    m[0] = glm::vec4(0.0f, -s, 0.0f, 0.0f);
    m[1] = glm::vec4(s, 0.0f, 0.0f, 0.0f);
    m[2] = glm::vec4(0.0f, 0.0f, s, 0.0f);
    m[3] = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    return m;
}

/// SpellVisual.dbc offsets are stored with y mirrored: the client negates it
/// before carrying the offset through the attachment's frame.
inline glm::vec3 attachmentOffset(const glm::vec3& dbcOffset) {
    return {dbcOffset.x, -dbcOffset.y, dbcOffset.z};
}

/// SpellCastTargets flags SMSG_SPELL_GO carries, as the client tests them.
inline constexpr uint32_t kTargetFlagUnit           = 0x0002;
inline constexpr uint32_t kTargetFlagSourceLocation = 0x0020;
inline constexpr uint32_t kTargetFlagDestLocation   = 0x0040;
inline constexpr uint32_t kTargetFlagGameObject     = 0x0800;

enum class Targeting {
    None,           ///< no missile at all
    EachTarget,     ///< one missile to every target in the hit and miss lists
    Location,       ///< one missile to the cast's source or destination point
};

/// Which missiles a cast sends, as the client decides it: one per target when
/// the cast was aimed at a unit or object and either named no location or the
/// visual asks for per-target missiles anyway; otherwise one to the location,
/// unless nothing was hit and the visual says not to bother.
inline Targeting chooseTargeting(uint32_t targetFlags, size_t targetCount,
                                 uint32_t visualFlags) {
    const bool hasLocation =
        (targetFlags & (kTargetFlagSourceLocation | kTargetFlagDestLocation)) != 0;
    const bool perTargetAllowed =
        !hasLocation || (visualFlags & kFlagMissilePerTargetAtLocation) != 0;
    if (targetCount != 0 &&
        (targetFlags & (kTargetFlagUnit | kTargetFlagGameObject)) != 0 &&
        perTargetAllowed) {
        return Targeting::EachTarget;
    }
    if (hasLocation &&
        (targetCount != 0 || (visualFlags & kFlagNoLocationMissileWithoutTargets) == 0)) {
        return Targeting::Location;
    }
    return Targeting::None;
}

/// Seconds a missile needs to cover `distance` yards at `speed` yards per
/// second, if neither end moves. A spell without a speed hits at once and sends
/// nothing - the client does not move a missile whose speed is zero.
inline float flightTime(float distance, float speed) {
    if (!(speed > 0.0f)) return 0.0f;
    return std::max(distance, 0.0f) / speed;
}

struct Step {
    glm::vec3 position{0.0f};
    bool arrived = false;
};

/// One frame: from `position` straight at `target` - the target as it is this
/// frame, so a missile follows a unit that runs - by `speed * dt`. When that
/// step would reach the target the missile has arrived and stands on it.
inline Step advance(const glm::vec3& position, const glm::vec3& target,
                    float speed, float dt) {
    const glm::vec3 toTarget = target - position;
    const float distance = glm::length(toTarget);
    const float stepLength = std::max(speed, 0.0f) * std::max(dt, 0.0f);
    if (distance <= stepLength || distance < 1e-4f) {
        return {target, true};
    }
    return {position + toTarget * (stepLength / distance), false};
}

/// A missile SMSG_SET_PROJECTILE_POSITION has stopped: it lands where it is
/// once the step it would take leaves it further from the stop than it is now.
inline bool passedStop(const glm::vec3& position, const glm::vec3& next, const glm::vec3& stop) {
    const glm::vec3 now = position - stop;
    const glm::vec3 then = next - stop;
    return glm::dot(now, now) < glm::dot(then, then);
}

// ---------------------------------------------------------------------------
// ADJUST_MISSILE: the arc.
//
// A cast with flag 0x20000 - siege engines, vehicles, a thrown barrel - names
// in SMSG_SPELL_GO the missile's elevation and how long after the packet it
// lands. Such a missile is not homed: at launch the client works out one
// ballistic flight from the launch point to where the target is then, under the
// gravity of the spell's SpellMissile row, and every frame puts the missile on
// it, landing when the time is up.

/// Gravity, yards per second squared, when the spell has no SpellMissile row
/// (0x419a542f).
inline constexpr float kDefaultMissileGravity = 19.29f;

/// What the arc reads of a SpellMissile.dbc row: its two speeds (+0x10, +0x14)
/// and its gravity (+0x30) - columns 4, 5 and 12 of the fifteen the client
/// loads.
struct SpellMissileRow {
    float speeds[2] = {0.0f, 0.0f};
    float gravity = kDefaultMissileGravity;
    /// Flags (+4), whose 0x3c give a missile its collision object, and
    /// CollisionRadius (+0x38, column 14).
    uint32_t flags = 0;
    float collisionRadius = 0.0f;
};

/// An elevation past straight up or down folded back into [-pi/2, pi/2].
inline float foldElevation(float pitch) {
    constexpr float kHalfPi = 1.5707964f;
    if (pitch > kHalfPi) return pitch - (pitch - kHalfPi) * 2.0f;
    if (pitch < -kHalfPi) return pitch + (-kHalfPi - pitch) * 2.0f;
    return pitch;
}

enum class ArcSolve { NoSolution = 0, Degenerate = 1, Solved = 2 };

/// The flight that leaves at `pitch` and passes through `delta` under
/// `gravity`: its launch speed, its time and its velocity. Degenerate when the
/// pitch is vertical, the target straight above or below, or there is no
/// gravity; no solution when the target lies above the line the pitch points
/// along.
inline ArcSolve solveArcAtPitch(float pitch, const glm::vec3& delta, float gravity,
                                float& speed, float& time, glm::vec3& velocity) {
    const float c = std::cos(pitch);
    const float s = std::sin(pitch);
    const float horizontal = std::sqrt(delta.x * delta.x + delta.y * delta.y);
    if (std::abs(c) < 1e-4f || std::abs(horizontal) < 1e-4f || std::abs(gravity) < 1e-4f)
        return ArcSolve::Degenerate;
    const float timeSq = ((1.0f / c) * horizontal * s - delta.z) / gravity * 2.0f;
    if (timeSq <= 0.01f) return ArcSolve::NoSolution;
    time = std::sqrt(timeSq);
    speed = (horizontal / time) * (1.0f / c);
    velocity = {speed * delta.x * (1.0f / horizontal) * c,
                speed * (1.0f / horizontal) * c * delta.y,
                s * speed};
    return ArcSolve::Solved;
}

/// The time a flight at `pitch` and `speed` takes to reach `delta`: by the
/// horizontal distance when it moves sideways, else by the height under
/// gravity, the earlier root that is not negative. -1 when it never gets there.
inline float arcTimeAtSpeed(float pitch, float speed, const glm::vec3& delta, float gravity) {
    const float horizontalSpeed = std::cos(pitch) * speed;
    if (horizontalSpeed > 1e-4f)
        return std::sqrt(delta.x * delta.x + delta.y * delta.y) / horizontalSpeed;
    if (speed <= 1e-4f) {
        if (std::abs(gravity) <= 1e-4f) return -1.0f;
    } else if (std::abs(gravity) <= 1e-4f) {
        return std::abs(delta.z) / speed;
    }
    const float vertical = std::sin(pitch) * speed;
    const float disc = vertical * vertical - (delta.z * gravity + delta.z * gravity);
    if (disc < 0.0f) return -1.0f;
    const float root = std::sqrt(disc);
    const float first = (root - vertical) * (-1.0f / gravity);
    const float second = (-vertical - root) * (-1.0f / gravity);
    if (first >= 0.0f && (second < 0.0f || first < second)) return first;
    return second;
}

/// A missile's flight, as the client plans it at launch.
struct MissileArc {
    /// On the arc. False when no arc reaches the target: the missile then
    /// flies straight at `straightSpeed`, timed to land when the arc would.
    bool onArc = false;
    glm::vec3 velocity{0.0f};
    float gravity = kDefaultMissileGravity;
    /// Arc seconds per second of flight, so the arc's own time fits the
    /// flight the server gave it; held to [0, 2].
    float timeScale = 0.0f;
    float straightSpeed = 0.0f;
    /// Seconds from launch to landing.
    float flightSeconds = 0.0f;
    /// The pitch the arc was solved at and the speed it leaves at, which its
    /// collision path is drawn from.
    float pitch = 0.0f;
    float launchSpeed = 0.0f;
};

/// Plan the flight from a launch point to a target `delta` away, at the cast's
/// `elevation`, landing `flightSeconds` after launch. `castSpeed` is the speed
/// the cast carries - zero for another's cast, whose spell object starts
/// cleared. `row` is the spell's SpellMissile row, null when it has none.
inline MissileArc planMissileArc(float elevation, float castSpeed, const glm::vec3& delta,
                                 const SpellMissileRow* row, float flightSeconds) {
    MissileArc arc;
    arc.gravity = row ? row->gravity : kDefaultMissileGravity;
    float pitch = foldElevation(elevation);
    float speed = 0.0f;
    float time = 0.0f;
    glm::vec3 velocity(0.0f);
    bool onArc = true;
    ArcSolve solved = solveArcAtPitch(pitch, delta, arc.gravity, speed, time, velocity);
    if (solved == ArcSolve::NoSolution) {
        // Once more a hundredth of a radian further along the gravity.
        const float nudge = (std::isnan(arc.gravity) || arc.gravity < 0.0f) ? -0.01f : 0.01f;
        pitch = foldElevation(elevation + nudge);
        solved = solveArcAtPitch(pitch, delta, arc.gravity, speed, time, velocity);
        if (solved == ArcSolve::NoSolution) onArc = false;
    }
    if (onArc && solved == ArcSolve::Degenerate) {
        // Timed by a speed instead: the cast's, then the row's two.
        if (!row) {
            onArc = false;
        } else {
            speed = castSpeed;
            time = arcTimeAtSpeed(pitch, speed, delta, arc.gravity);
            if (time < 1e-4f) {
                speed = row->speeds[0];
                time = arcTimeAtSpeed(pitch, speed, delta, arc.gravity);
            }
            if (time < 1e-4f) {
                speed = row->speeds[1];
                time = arcTimeAtSpeed(pitch, speed, delta, arc.gravity);
            }
            if (time < 1e-4f) onArc = false;
            else velocity = delta * (1.0f / time);
        }
    }
    const float remaining = std::max(flightSeconds, 1e-4f);
    arc.flightSeconds = std::max(flightSeconds, 0.0f);
    arc.pitch = pitch;
    arc.launchSpeed = speed;
    arc.onArc = onArc;
    if (!onArc) {
        arc.straightSpeed = glm::length(delta) / remaining;
        return arc;
    }
    arc.velocity = velocity;
    const float scale = time / remaining;
    arc.timeScale = scale < 0.0f ? 0.0f : (scale >= 2.0f ? 2.0f : scale);
    return arc;
}

/// A missile's speed at its first launch (hop +0xf0 zero, with a speed): the
/// time since the cast made it (+0x180 now less +0xe4) comes off its flight
/// over `distance`, and it flies at the speed that lands it then, at
/// most twice its speed - and at twice it where no time is left, a missile with
/// no way to go included.
inline float retimedLaunchSpeed(float speed, float distance, float sinceCastSeconds) {
    if (!(speed > 0.0f)) return speed;
    const float most = speed + speed;
    const float left = distance / speed - sinceCastSeconds;
    if (!(left > 0.0f)) return most;
    const float s = distance / left;
    return most < s ? most : s;
}

/// The time an ADJUST_MISSILE relaunch is planned to land in: the hit time
/// (+0x134) is fixed once, at the cast, so a bouncing missile's later hops get
/// what is left of it after the hops already flown - nothing, once it has run
/// out, which planMissileArc takes as landing at once.
inline float relaunchFlightSeconds(float flightSeconds, float flownSeconds) {
    return flightSeconds - flownSeconds;
}

/// The bouncing missile's next target: the first from `from` on whose unit is
/// still there; a target that is not is passed over when the missile reaches
/// it, not when it was cast. `count` when none is left.
template <class Present>
inline size_t nextPresentHop(size_t from, size_t count, Present present) {
    for (size_t i = from; i < count; ++i)
        if (present(i)) return i;
    return count;
}

/// Where a missile on its arc is `elapsed` seconds after leaving `start`: along
/// the launch velocity, fallen under gravity, both in the arc's own time.
inline glm::vec3 arcPosition(const glm::vec3& start, const MissileArc& arc, float elapsed) {
    const float t = std::max(elapsed, 0.0f) * arc.timeScale;
    glm::vec3 p = start + arc.velocity * t;
    p.z -= arc.gravity * t * t * 0.5f;
    return p;
}

/// Euler angles (render axes, the order placementModelMatrix composes) that
/// turn an M2's forward axis, +x, onto `direction` - the client builds the
/// missile's matrix from its travel direction each frame. A zero direction
/// keeps the model level, facing +x.
inline glm::vec3 facingEuler(const glm::vec3& direction) {
    const float horizontal = std::sqrt(direction.x * direction.x + direction.y * direction.y);
    if (horizontal < 1e-6f && std::abs(direction.z) < 1e-6f) return glm::vec3(0.0f);
    return {0.0f, -std::atan2(direction.z, horizontal), std::atan2(direction.y, direction.x)};
}

/// A missile's sound: SpellVisual MissileSound, a SoundEntries row, started at
/// the missile when it is launched and kept looping wherever it flies, then
/// faded out over 0.15 s when it arrives.
inline constexpr float kMissileSoundFadeSeconds = 0.15f;

/// The file a SoundEntries row plays, from its DirectoryBase and its ten
/// File columns: the first that is set. Empty when none is.
inline std::string soundEntryFile(const std::string& directory, const std::array<std::string, 10>& files) {
    for (const std::string& file : files) {
        if (file.empty()) continue;
        return directory.empty() ? file : directory + "\\" + file;
    }
    return {};
}

}  // namespace wowee::rendering::spell_missile
