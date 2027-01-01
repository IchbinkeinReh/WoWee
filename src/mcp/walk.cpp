// A walk by keys: W, the turn keys, and SPACE where something low is in the
// way, along the way walk_planner.hpp found.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <memory>
#include <utility>

#include "core/application.hpp"
#include "game/entity.hpp"
#include "game/game_handler.hpp"
#include "game/protocol_constants.hpp"
#include "mcp/game_view.hpp"
#include "mcp/hands.hpp"
#include "mcp/walk_planner.hpp"
#include "rendering/camera_controller.hpp"
#include "rendering/renderer.hpp"

namespace wowee::mcp {

namespace {

constexpr float kDegrees = 57.29578f;

float flat(const glm::vec3& a, const glm::vec3& b) {
    return glm::length(glm::vec2(a) - glm::vec2(b));
}

class Walker {
public:
    Walker(ToolContext& context, std::function<std::optional<glm::vec3>()> goal, WalkOptions options,
           std::shared_ptr<json> told)
        : context_(context), goal_(std::move(goal)), options_(options), told_(std::move(told)),
          forward_(context, core::MoveDrive::kForward), left_(context, core::MoveDrive::kTurnLeft),
          right_(context, core::MoveDrive::kTurnRight), up_(context, core::MoveDrive::kAscend),
          down_(context, core::MoveDrive::kDescend), back_(context, core::MoveDrive::kBackward) {}

    Script::Step step(Script& s) {
        if (!begun_) begin(s);
        auto* gh = context_.app.getGameHandler();
        auto* renderer = context_.app.getRenderer();
        auto* cc = renderer ? renderer->getCameraController() : nullptr;
        if (!gh || !cc || !inWorld(context_)) return over(s, "left the world", false);
        // A ghost walks (to its corpse, a spirit healer); only a body lying
        // dead ends the walk.
        if (gh->isPlayerDead() && !gh->isPlayerGhost()) return over(s, "the character died", false);
        if (gh->getCurrentMapId() != map_) return over(s, "the map changed", false);
        const auto goal = goal_();
        if (!goal) return over(s, "what was walked to is gone", false);
        const glm::vec3 me = playerAt(context_);
        travelled_ += flat(me, last_);
        last_ = me;
        const float away = flat(me, *goal);
        const float dz = goal->z - me.z;
        const bool floats = cc->isSwimming() || cc->isFlightAirborne();
        // Afloat a little more height is let (a goal on the surface, the body
        // under it), not any (T527: 'arrived' under a dock 10 yd below its top).
        if (away <= options_.stopWithin && std::fabs(dz) < (floats ? 6.0f : 4.0f)) return over(s, "arrived", true);
        // From the call's start, keys freed first included, so the answer
        // comes before the server's patience (timeout + 20 s) runs out.
        if (s.elapsed() > options_.timeout) return over(s, "time ran out", false);
        if (options_.stopInCombat && inCombat(*gh)) return over(s, "in combat", false);

        // Held again and again a step or two short: something solid stands
        // on the very place (T527 (4): 40 stucks, 20 jumps for a minute 1.1
        // yd from the goal). Said, not walked on.
        nearGoal_ = away < std::max(3.0f, options_.stopWithin + 2.0f);
        if (nearStucks_ >= 4) return over(s, "blocked at the goal", false);
        if (backUntil_ > s.now()) return Script::Step::Again;
        back_.set(false);
        // Afloat, straight at it: the ways planned are over the ground, and
        // what is looked for is the shore.
        if (floats) {
            points_.clear();
            replan_ = true;
            blank_ = 0;
            // What the plans over the ground gave up on is not given up
            // afloat (T527: a blank plan of a moment ashore ended a swim in
            // open water 7.6 yd short).
            planGaveUp_ = false;
            // Held at a bank or a wall: off to one side for a while, then
            // straight at it again (watch() sets the turn).
            glm::vec3 aim = *goal;
            if (detourUntil_ > s.now()) {
                const glm::vec2 ahead = glm::vec2(*goal) - glm::vec2(me);
                const float c = std::cos(detourTurn_), sn = std::sin(detourTurn_);
                const glm::vec2 side(ahead.x * c - ahead.y * sn, ahead.x * sn + ahead.y * c);
                const float len = glm::length(side);
                if (len > 0.01f) aim = me + glm::vec3(side / len * 12.0f, 0.0f);
            }
            // Down only when the goal's depth is near enough to need it; far
            // off, level (T527: 'descending' all the way over a seabed above
            // the goal's height, scraping into a stuck place).
            const bool deepen = dz < -1.5f && away < 3.0f * -dz + 5.0f;
            steer(me, aim, true, true, dz < -1.5f && !deepen ? 0.0f : dz);
            watch(s, me, *cc);
            return gaveUp_ ? over(s, "no way there was found", false) : Script::Step::Again;
        }
        plan(s, me, *goal);
        if (planning_.valid() && points_.empty()) {
            steer(me, *goal, false, false, dz);
            return Script::Step::Again;
        }
        // The plans gave up a short way off (tester b5, V720 (c): wading off
        // the Booty Bay dock, the planner read the seabed and gave up 13 yd
        // from open water): straight at it once, for a while, before that is
        // the answer; watch() still says when it is held.
        if (planGaveUp_ && !gaveUp_ && !straightTried_ && away < 30.0f) {
            straightTried_ = true;
            straightUntil_ = s.now() + 8.0;
        }
        if (straightUntil_ > s.now() && !gaveUp_) {
            steer(me, *goal, true, false, 0.0f);
            watch(s, me, *cc);
            return Script::Step::Again;
        }
        if (gaveUp_ || planGaveUp_) return over(s, "no way there was found", false);

        glm::vec3 next = *goal;
        while (!points_.empty() && passed(me, points_.front())) {
            leg_ = points_.front();
            points_.erase(points_.begin());
        }
        if (!points_.empty()) next = points_.front();
        else if (!reaches_) replan_ = true;  // the end of what was known
        steer(me, next, true, false, 0.0f);
        watch(s, me, *cc);
        return Script::Step::Again;
    }

private:
    void begin(Script& s) {
        begun_ = true;
        start_ = s.now();
        last_ = from_ = watchedAt_ = playerAt(context_);
        watchedSince_ = s.now();
        if (auto* gh = context_.app.getGameHandler()) map_ = gh->getCurrentMapId();
    }

    /// At a corner of the way, or just by it: what was looked at is the line
    /// to it and the line from it, not one that cuts it off.
    bool passed(const glm::vec3& me, const glm::vec3& point) const {
        const float away = flat(me, point);
        if (away < 0.6f) return true;
        const glm::vec2 along = glm::vec2(point) - glm::vec2(leg_);
        const glm::vec2 left = glm::vec2(point) - glm::vec2(me);
        return away < 1.5f && glm::dot(along, left) <= 0.0f;
    }

    static bool inCombat(game::GameHandler& gh) {
        const auto self = gh.getEntityManager().getEntity(gh.getPlayerGuid());
        return self && self->getType() == game::ObjectType::PLAYER &&
               (static_cast<const game::Unit&>(*self).getUnitFlags() & game::UNIT_FLAG_IN_COMBAT) != 0;
    }

    /// The way worked out on another thread, over faces gathered here.
    void plan(Script& s, const glm::vec3& me, const glm::vec3& goal) {
        if (planning_.valid()) {
            if (planning_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            const WalkPlan made = planning_.get();
            ++plans_;
            points_ = made.points;
            leg_ = me;
            reaches_ = made.reaches;
            // Nothing to walk and no nearer to it: a pocket the near look led
            // into (tester a5, V718 (d): the Orgrimmar auction house, the
            // near look's place nearest a goal far beyond it). Where it was
            // planned from is kept as a dead end no plan ends at, and it is
            // looked at again round it, not ahead; then wider; then twice
            // over, and it is given up.
            if (points_.empty() && !reaches_) {
                const WalkLimits plain;
                bool inOne = false;
                for (const auto& d : deadEnds_) {
                    inOne = inOne || (std::fabs(d.z - plannedFrom_.z) < 6.0f &&
                                      flat(d, plannedFrom_) < plain.deadEndRadius);
                }
                if (!planningEscape_ && !planningWide_ && !inOne && deadEnds_.size() < kMostDeadEnds &&
                    flat(plannedFrom_, plannedGoal_) > plain.deadEndRadius + 5.0f) {
                    deadEnds_.push_back(plannedFrom_);
                    escape_ = true;
                    replan_ = true;
                } else if (!planningWide_ && wides_ < kMostWideLooks) {
                    wide_ = true;
                    replan_ = true;
                } else if (++blank_ >= 2) {
                    planGaveUp_ = true;
                }
            } else {
                blank_ = 0;
            }
            return;
        }
        const bool moved = flat(goal, plannedGoal_) > 4.0f;
        if (plans_ > 0 && !replan_ && !moved) return;
        if (s.now() - lastPlan_ < 0.8) return;
        lastPlan_ = s.now();
        replan_ = false;
        plannedGoal_ = goal;
        plannedFrom_ = me;
        planningWide_ = wide_;
        if (wide_) ++wides_;
        wide_ = false;
        planningEscape_ = escape_ && !planningWide_;
        escape_ = false;
        // Out of a dead end: the faces round the feet, not ahead, for the
        // way out is most often the way in.
        auto facets = planningWide_     ? facetsForWalk(context_, me, goal, kWideWalkRadius, kWideWalkAhead)
                      : planningEscape_ ? facetsForWalk(context_, me, goal, 45.0f, 0.0f)
                                        : facetsForWalk(context_, me, goal);
        WalkLimits limits = planningWide_ ? wideWalkLimits() : WalkLimits{};
        limits.avoid = avoid_;
        limits.deadEnds = deadEnds_;
        if (auto* renderer = context_.app.getRenderer()) {
            if (const auto* cc = renderer->getCameraController()) {
                limits.bodyHeight = std::max(limits.bodyHeight, cc->collisionHeight());
            }
        }
        planning_ = std::async(std::launch::async, [facets = std::move(facets), me, goal, limits]() mutable {
            return planWalk(FacetIndex(std::move(facets)), me, goal, limits);
        });
    }

    void steer(const glm::vec3& me, const glm::vec3& to, bool go, bool floats, float climb) {
        const float err = turnTo(me, playerFacing(context_), to) * kDegrees;
        const float frame = 180.0f * static_cast<float>(std::clamp(context_.frameSeconds, 0.005, 0.1));
        const float stopAt = std::max(2.0f, frame * 0.6f);
        const bool turning = left_.isDown() || right_.isDown();
        const bool turn = std::fabs(err) > (turning ? stopAt : stopAt + 4.0f);
        left_.set(turn && err > 0.0f);
        right_.set(turn && err < 0.0f);
        // Standing while it looks far away from where it goes; nearer the
        // place, less far.
        const float most = flat(me, to) < 5.0f ? 30.0f : 60.0f;
        forward_.set(go && std::fabs(err) < most);
        up_.set(floats && climb > 1.5f);
        down_.set(floats && climb < -1.5f);
    }

    /// Whether it gets on; what to do where it does not.
    void watch(Script& s, const glm::vec3& me, const rendering::CameraController& cc) {
        if (!forward_.isDown()) {
            watchedSince_ = s.now();
            watchedAt_ = me;
            return;
        }
        if (s.now() - watchedSince_ < 0.7) return;
        const float moved = flat(me, watchedAt_);
        watchedSince_ = s.now();
        watchedAt_ = me;
        // In the air (a jump, a fall, flying) it is not held; swimming it can
        // be, at a bank too steep or a wall under the water.
        const bool swimming = cc.isSwimming();
        if (moved > 1.2f || (!cc.isGrounded() && !swimming)) {
            if (moved > 2.5f) stuckRun_ = 0;
            return;
        }
        if (nearGoal_) ++nearStucks_;
        if (swimming) {
            ++stuck_;
            ++stuckRun_;
            if (stuckAt_.size() < 6) stuckAt_.push_back(me);
            if (stuckRun_ >= 10 || detours_ >= 16) {
                gaveUp_ = true;
            } else if (stuckRun_ == 1 && jumps_ == 0) {
                // Out onto a low bank, most often.
                ++jumps_;
                append(s, pressControl(context_, core::MoveDrive::kAscend, 0.08));
            } else {
                // Along the bank: the same way while that got somewhere, the
                // other way when it did not, each time further round.
                if (stuckRun_ > 1 || detourSide_ == 0.0f) detourSide_ = detourSide_ > 0.0f ? -1.0f : 1.0f;
                ++detours_;
                detourTurn_ = detourSide_ * std::min(1.5f, 0.8f + 0.15f * static_cast<float>(stuckRun_));
                detourUntil_ = s.now() + 1.5 + 0.4 * stuckRun_;
            }
            return;
        }
        ++stuck_;
        ++stuckRun_;
        if (stuckAt_.size() < 6) stuckAt_.push_back(me);
        if (stuckRun_ == 1) {
            // Something low, most often.
            ++jumps_;
            append(s, pressControl(context_, core::MoveDrive::kAscend, 0.08));
        } else if (stuckRun_ >= 10) {
            gaveUp_ = true;
        } else {
            // Back a step, and looked at anew, with what is in front here
            // known to be in the way.
            const float facing = playerFacing(context_);
            avoid_.push_back(me + 0.9f * glm::vec3(std::cos(facing), std::sin(facing), 0.0f));
            forward_.set(false);
            back_.set(true);
            backUntil_ = s.now() + 0.5 + 0.1 * stuckRun_;
            replan_ = true;
            points_.clear();
        }
    }

    /// Steps put in front of this one, which goes on after them.
    void append(Script& s, Steps steps) {
        pending_ = std::move(steps);
        (void)s;
    }

public:
    /// What watch() wanted pressed before the next step.
    Steps takePending() { return std::exchange(pending_, {}); }

private:
    Script::Step over(Script& s, const char* why, bool arrived) {
        forward_.set(false);
        left_.set(false);
        right_.set(false);
        up_.set(false);
        down_.set(false);
        back_.set(false);
        const glm::vec3 me = playerAt(context_);
        json out = {{"arrived", arrived},
                    {"why", why},
                    {"at", vec3Json(me)},
                    {"from", vec3Json(from_)},
                    {"walked_yards", rounded(travelled_, 1)},
                    {"seconds", rounded(s.now() - start_, 1)},
                    {"plans", plans_}};
        if (const auto goal = goal_()) out["yards_left"] = rounded(glm::length(*goal - me), 1);
        if (stuck_ > 0) {
            out["stuck"] = stuck_;
            json at = json::array();
            for (const auto& p : stuckAt_) at.push_back(vec3Json(p));
            out["stuck_at"] = std::move(at);
        }
        if (jumps_ > 0) out["jumps"] = jumps_;
        if (wides_ > 0) out["wide_looks"] = wides_;
        if (!deadEnds_.empty()) {
            json at = json::array();
            for (const auto& p : deadEnds_) at.push_back(vec3Json(p));
            out["dead_ends"] = std::move(at);
        }
        if (detours_ > 0) out["swim_detours"] = detours_;
        // What held the character's keys as it ended, where anything did (T402).
        if (!arrived && !context_.app.movementHolds().empty()) out["held_by"] = context_.app.movementHolds();
        if (told_) *told_ = std::move(out);
        return Script::Step::Next;
    }

    ToolContext& context_;
    std::function<std::optional<glm::vec3>()> goal_;
    WalkOptions options_;
    std::shared_ptr<json> told_;
    HeldControl forward_, left_, right_, up_, down_, back_;
    bool begun_ = false;
    double start_ = 0.0;
    uint32_t map_ = 0;
    glm::vec3 from_{0.0f};
    glm::vec3 last_{0.0f};
    float travelled_ = 0.0f;
    std::future<WalkPlan> planning_;
    std::vector<glm::vec3> points_;
    glm::vec3 leg_{0.0f};             ///< where the way to the next point began
    std::vector<glm::vec3> avoid_;    ///< where it was stuck
    glm::vec3 plannedGoal_{0.0f};
    bool reaches_ = false;
    bool replan_ = false;
    bool gaveUp_ = false;
    bool planGaveUp_ = false;   ///< from blank plans; not counted afloat
    /// The next plan looks wider (wideWalkLimits), the one under way does,
    /// and how many have.
    static constexpr int kMostWideLooks = 4;
    bool wide_ = false;
    bool planningWide_ = false;
    int wides_ = 0;
    /// Where plans got no nearer (WalkLimits::deadEnds); the next plan is the
    /// look out of the last, the one under way is.
    static constexpr size_t kMostDeadEnds = 8;
    std::vector<glm::vec3> deadEnds_;
    bool escape_ = false;
    bool planningEscape_ = false;
    glm::vec3 plannedFrom_{0.0f};
    int plans_ = 0;
    int blank_ = 0;
    double lastPlan_ = -10.0;
    double watchedSince_ = 0.0;
    glm::vec3 watchedAt_{0.0f};
    double backUntil_ = 0.0;
    /// Swimming, held: the turn off the straight line and until when.
    double detourUntil_ = 0.0;
    float detourTurn_ = 0.0f;
    float detourSide_ = 0.0f;
    int detours_ = 0;
    int stuck_ = 0;
    int stuckRun_ = 0;
    bool straightTried_ = false;  ///< the one straight go after the plans gave up
    double straightUntil_ = 0.0;
    bool nearGoal_ = false;  ///< a step or two from the goal, this step
    int nearStucks_ = 0;     ///< held there
    std::vector<glm::vec3> stuckAt_;
    int jumps_ = 0;
    Steps pending_;
};

}  // namespace

Steps walkTo(ToolContext& context, std::function<std::optional<glm::vec3>()> goal, WalkOptions options,
             std::shared_ptr<json> told) {
    auto walker = std::make_shared<Walker>(context, std::move(goal), options, std::move(told));
    Steps out;
    out.push_back(wantKeysFree(context));
    // A step that asks itself again, with what it wants pressed put first.
    struct Loop {
        static Script::Fn make(std::shared_ptr<Walker> w) {
            return [w](Script& s) {
                const Script::Step what = w->step(s);
                if (what != Script::Step::Again) return what;
                Steps press = w->takePending();
                if (press.empty()) return what;
                press.push_back(make(w));
                s.first(std::move(press));
                return Script::Step::Next;
            };
        }
    };
    out.push_back(Loop::make(std::move(walker)));
    out.push_back(Script::frames(2));
    return out;
}

}  // namespace wowee::mcp
