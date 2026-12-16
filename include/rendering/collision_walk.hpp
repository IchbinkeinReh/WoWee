#pragma once

/// The client's ground movement and the step-up it tries at a face too steep to
/// walk, ported on the sweep (collision_sweep.hpp).
///
/// A walk moves the body along the ground by a distance over a span of
/// milliseconds. Each sweep stops at the first facet in the way, and what
/// is left of the move goes on from there:
///
///  - a walkable facet (a player's ground less steep than 50
///    degrees) lifts the rest of the move onto it, as far up
///    as the step height allows;
///  - a facet too steep is tried as a step: the body is swept
///    up by what is left of the step height, across by a third of a yard or
///    more, and down again; if it lands on walkable ground, or on nothing,
///    or would fall clear past the edge, the unit is marked as
///    stepping (+0x44 0x4000000, from the height it stood at, +0x88) and
///    the rest of the move climbs the face like walkable ground until the
///    step height is used up. Otherwise the move slides along the face
///  - with the time used up and nothing hit, the body is swept down by
///    1.849399 times the move (the pyramid's slope) to keep it on the
///    ground going down a slope or a stair; finding nothing, or only a face
///    too steep it is not stepping on, it falls.
///
/// The client gives up after more than five sweeps that each take less than
/// a millisecond of the move.

#include <cstdint>
#include <functional>
#include <vector>

#include <glm/glm.hpp>

#include "rendering/collision_facets.hpp"
#include "rendering/collision_sweep.hpp"

namespace wowee::rendering::collision {

/// The client's limits: a player's ground, and anyone else's.
inline constexpr float kWalkableNormalZ = 0.64278764f;
inline constexpr float kWalkableNormalZOther = 0.17364818f;
/// How far across a step is tried, in step heights (tan 50).
inline constexpr float kStepAcross = 1.1917536f;
/// How far down the body is kept on the ground, in move lengths.
inline constexpr float kStepDownPerMove = kPyramidRise;
/// What a slide pushes off a face by.
inline constexpr float kSlidePushOff = 0.001f;

/// The parts of a moving unit the ground movement reads and
/// writes, by their offsets in the client.
struct Mover {
    glm::vec3 pos{0.0f};              ///< +0x10, the feet
    float halfWidth = kPlayerHalfWidth;   ///< +0xc8
    float height = kPlayerHeight;     ///< +0xcc
    float stepHeight = 1.0f;
    bool player = true;               ///< Moved by this client
    bool stepping = false;            ///< +0x44 0x4000000
    float stepBaseZ = 0.0f;           ///< +0x88, where stepping began
    bool falling = false;             ///< +0x44 0x1000
    bool fallingFar = false;
    bool safeFall = false;            ///< +0x44 0x20000000: a slow fall
    float fallStartZ = 0.0f;          ///< +0x84
    uint32_t fallMs = 0;              ///< +0x80, time since the fall began
    float fallV0 = 0.0f;              ///< +0xb8, its starting speed, down positive
    float fallSpeed = 0.0f;           ///< +0x8c, how fast it goes across the ground
    glm::vec2 fallDir{0.0f};          ///< +0x70/+0x74, and which way
    float hoverHeight = 0.0f;         ///< +0xb4
    bool swimming = false;            ///< +0x44 0x200000
    bool flying = false;              ///< +0x44 0x2000000
};

/// The facets round a box.
using FacetGather = std::function<void(const glm::vec3& boxMin, const glm::vec3& boxMax,
                                       std::vector<Facet>& out)>;

/// A sweep against what is gathered round its path, keeping the facets so
/// that the facet it reports can be read after.
class Sweeper {
public:
    explicit Sweeper(FacetGather gather) : gather_(std::move(gather)) {}
    SweepResult run(const Mover& m, const glm::vec3& dir, float dist, bool pyramidOnly = false);
    [[nodiscard]] const Facet& facet(int index) const { return facets_[static_cast<size_t>(index)]; }
    /// The body planes of the last sweep, for its contacts.
    [[nodiscard]] const Body& body() const { return body_; }

private:
    FacetGather gather_;
    std::vector<Facet> facets_;
    Body body_;
};

/// The step height (2 for a unit this client does not move).
float stepHeightOf(const Mover& m);
/// What is left of it, less what stepping has climbed already.
float stepBudget(const Mover& m);
/// A face too steep to walk.
inline bool tooSteep(const glm::vec3& n) { return n.z <= kWalkableNormalZ; }

/// What the body's touching faces together push along, when all of them are the
/// pyramid's (none of the column's): one face's normal, two faces' sum scaled
/// to unit length, three the one of them lying along an axis on its own, all
/// four nothing. False when a column face touches.
bool contactPush(const Body& body, const std::vector<int>& contacts, glm::vec3& out);

/// How a walkable face lifts the rest of a move: the climb, and `remaining` cut
/// back where the step height does not reach.
glm::vec3 liftOnto(const Mover& m, const glm::vec3& dir, float& remaining, glm::vec3 n,
                   bool usePush, const glm::vec3& push);

/// The sideways move along a face too steep to climb: the rest of the move
/// turned along it, no longer across the ground than `horizontalLeft`. Nothing
/// for a face overhead.
glm::vec3 slideAlong(const glm::vec3& dir, float remaining, float horizontalLeft, const glm::vec3& n);

struct WalkResult {
    bool fell = false;       ///< the fall was started: the unit now falls
    bool stopped = false;    ///< the move was cut short
    int groundFacet = -1;    ///< the facet it ended on, in the last sweep's set
    glm::vec3 groundNormal{0.0f, 0.0f, 1.0f};
    /// The last facet too steep to walk that the move met, for the debug
    /// line.
    bool blocked = false;
    Facet blocking;
};

/// Walk `dist` yards along the ground direction `dir` (x, y) over `ms`
/// milliseconds. The step down at the end reaches 1.849399 times `downMove` -
/// the move the client makes at once, a whole frame's (the caller splits a
/// frame into steps); `dist` when not given.
WalkResult walk(Mover& m, const glm::vec2& dir, float dist, uint32_t ms, Sweeper& sweeper,
                float downMove = -1.0f);

/// What the last step-up probe found, for the port's debug line: how far it
/// rose, how far across it got of how far it tried, the face it met going
/// across, and how far down it then came and onto what.
struct StepUpTrace {
    bool tried = false;
    float rise = 0.0f;
    float went = 0.0f;
    float across = 0.0f;
    bool sideHit = false;
    glm::vec3 sideN{0.0f};
    bool wentDown = false;
    float down = 0.0f;
    bool downHit = false;
    glm::vec3 downN{0.0f};
    bool stepped = false;
};
/// The last probe's trace (one mover is walked at a time).
StepUpTrace& lastStepUpTrace();

/// Try the face with normal `n`, met walking along `dir`, as a step. False only
/// when a sweep could not be made at all.
bool tryStepUp(Mover& m, const glm::vec2& dir, const glm::vec3& n, const Facet& met, Sweeper& sweeper);

/// The unit starts to fall from where it is.
void startFall(Mover& m);

}  // namespace wowee::rendering::collision
