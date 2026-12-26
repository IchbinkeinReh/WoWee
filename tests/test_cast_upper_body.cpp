// Whatever a cast, a channel or a kit puts on a unit goes with it.
//
// The unit's two slots, the body and the upper body, are driven here the way
// CharacterRenderer drives them - an ask goes through the decision
// (upper_body::decide) and the kit's (applyKitAnimation); a body's one-shot
// ending asks the base animation again; an upper body's one-shot ending goes
// on as upper_body::upperBodyEnded says. For every way an animation of a cast gets
// on (a PrecastKit's AnimID, a CastKit's, a channel's loop, a state kit),
// on the body and on the upper body (the unit turning on the spot as it
// starts, its cast not yet on it), and every way it ends (to its end,
// stopped, interrupted), with and without a turn at the end: after the end
// neither slot holds the cast's animation, and nothing holds one for good.
#include <catch_amalgamated.hpp>

#include "rendering/animation/base_animation.hpp"
#include "rendering/animation/kit_animation.hpp"
#include "rendering/animation/upper_body.hpp"

#include <string>

namespace a = wowee::rendering::anim;
namespace ub = wowee::rendering::upper_body;
namespace ba = wowee::rendering::base_animation;
namespace ka = wowee::rendering::kit_animation;

namespace {

a::AnimationDataTable table() {
    std::vector<a::AnimationDataRecord> rows;
    for (uint32_t id = 0; id < 506; ++id) rows.push_back({.id = id, .flags = 0, .fallback = 0, .behavior = id, .tier = 0});
    return a::AnimationDataTable(std::move(rows));
}

constexpr uint32_t kStand = 0, kShuffleLeft = 11, kStun = 14, kEmoteWork = 62, kUseStandingLoop = 123,
                   kChannelCastOmni = 125;

/// One unit's two slots, as CharacterRenderer plays them.
struct Sim {
    a::AnimationDataTable data = table();
    ub::Unit unit;
    ub::Slots now{.body = {static_cast<int32_t>(kStand), 0.0f, true}, .upper = {}};

    // The decision with the kit's on top, then each slot as decided.
    void ask(uint32_t anim, bool loop, ub::Pass pass = ub::Pass::Asked) {
        ub::Slots seen = now;
        if (pass == ub::Pass::BodyEnded) seen.body = {};
        ub::Decision d = ub::decide(data, unit, ub::Slot{static_cast<int32_t>(anim), 0.0f, loop}, seen, pass);
        if (d.queue) return;
        if (unit.kitAnim && !ub::isDeath(data.behavior(anim))) ub::applyKitAnimation(seen, d, *unit.kitAnim);
        if (d.upperAction == ub::Action::Release) now.upper = {};
        else if (d.upperAction == ub::Action::Play && d.upper.anim >= 0) now.upper = d.upper;
        if (d.bodyAction == ub::Action::Play && d.body.anim >= 0) now.body = d.body;
    }
    ba::Pick pick(ba::Ask ask = {}) const {
        const int32_t shown = now.upper.anim >= 0 ? now.upper.anim : now.body.anim;
        const auto has = [](uint32_t) { return true; };
        return ba::pick(data, unit, ba::Playing{shown, now.body.anim}, ask, has, has);
    }
    // playBaseAnimation.
    void askBase() {
        const ba::Pick p = pick();
        if (p.anim != ba::kKeep) ask(p.anim, p.loop);
    }
    // A kit's animation played on the unit.
    void playKit(const ka::KitPlay& kit) {
        const ka::Action act = ka::onKitPlayed(data, kit, now.upper.anim >= 0 ? now.upper.anim : now.body.anim);
        if (act.kind == ka::Action::Kind::Start) ask(act.anim, false);
        if (act.kind == ka::Action::Kind::Play) ask(act.anim, !act.once);
    }
    // Each slot playing once reaches its end: the body asks again from its
    // end (the kept loop from its start), the upper body goes on as
    // upperBodyEnded says.
    void endOnce() {
        if (now.upper.anim >= 0 && !now.upper.loop) {
            const ba::Pick p = pick();
            const auto next =
                ub::upperBodyEnded(data, unit, unit.kitAnim, p.anim, p.loop, now.body.anim);
            if (next.release) now.upper = {};
            else now.upper = ub::Slot{static_cast<int32_t>(next.anim), 0.0f, !next.once};
        }
        if (!now.body.loop) {
            const ba::Pick p = pick({.free = ba::kBodyFree, .flags = 0x10});
            if (p.anim == ba::kKeep) {
                if (!p.repeats) now.body.loop = true;  // held where it ended
            } else {
                ask(p.anim, p.loop, ub::Pass::BodyEnded);
            }
        }
    }
    void endsFor(int rounds) {
        for (int i = 0; i < rounds; ++i) endOnce();
    }
    [[nodiscard]] bool holds(uint32_t anim) const {
        return now.body.anim == static_cast<int32_t>(anim) || now.upper.anim == static_cast<int32_t>(anim);
    }
    // Turning on the spot starts and stops: the body shuffles, and the
    // base animation is asked as it stops (asksBaseAgain).
    void turnStarts() {
        unit.turningInPlace = true;
        ask(kShuffleLeft, true);
    }
    void turnStops() {
        unit.turningInPlace = false;
        askBase();
    }
};

enum class Start { PrecastKit, CastKitAndChannel, ChannelLoop, StateKit };
enum class Place { Body, UpperBody };
enum class End { ToItsEnd, Stopped, Interrupted };

const char* name(Start s) {
    switch (s) {
        case Start::PrecastKit: return "PrecastKit's AnimID (a mining swing)";
        case Start::CastKitAndChannel: return "CastKit, then the channel's kit (Hellfire)";
        case Start::ChannelLoop: return "a channel's loop (a bandage)";
        case Start::StateKit: return "a state kit (a stun)";
    }
    return "";
}

uint32_t animOf(Start s) {
    switch (s) {
        case Start::PrecastKit: return kEmoteWork;
        case Start::CastKitAndChannel: return kChannelCastOmni;
        case Start::ChannelLoop: return kUseStandingLoop;
        case Start::StateKit: return kStun;
    }
    return 0;
}

// The start as the unit sees it: the kit's animation asked first, while the
// unit's state still lacks the cast (the game has it a frame later), then
// the state.
void start(Sim& sim, Start s) {
    const uint32_t anim = animOf(s);
    switch (s) {
        case Start::PrecastKit:
            sim.playKit(ka::KitPlay{.type = ka::kTypePrecast, .anim = static_cast<int32_t>(anim), .castTime = true});
            sim.unit.castTimed = true;
            sim.unit.castLoopAnim = anim;
            break;
        case Start::CastKitAndChannel:
            sim.playKit(ka::KitPlay{.type = 1, .anim = static_cast<int32_t>(anim)});
            sim.unit.channeling = true;
            sim.unit.castLoopAnim = anim;
            sim.unit.kitAnim = anim;
            sim.askBase();  // the kit coming on asks again
            break;
        case Start::ChannelLoop:
            sim.unit.channeling = true;
            sim.unit.castLoopAnim = anim;
            sim.askBase();
            break;
        case Start::StateKit:
            sim.unit.kitAnim = anim;
            sim.askBase();
            break;
    }
}

void end(Sim& sim, Start s, End e) {
    const bool channel = s == Start::CastKitAndChannel || s == Start::ChannelLoop;
    const auto clear = [&] {
        if (s == Start::StateKit) {
            sim.unit.kitAnim.reset();
        } else {
            ub::endCast(sim.unit, channel);
            sim.unit.kitAnim.reset();
        }
    };
    switch (e) {
        case End::ToItsEnd:
            // The end takes the unit out of it, then asks (castEnded).
            clear();
            sim.askBase();
            break;
        case End::Stopped:
            // Stopped: out of it before its callback, which asks.
            clear();
            sim.askBase();
            sim.askBase();
            break;
        case End::Interrupted:
            // Asked with the state still on, then the state goes with no
            // ask but the kit's going.
            sim.askBase();
            clear();
            if (s == Start::StateKit || s == Start::CastKitAndChannel) sim.askBase();
            break;
    }
}

}  // namespace

TEST_CASE("what a cast, a channel or a kit puts on a unit goes with it", "[cast_upper_body]") {
    for (const Start s : {Start::PrecastKit, Start::CastKitAndChannel, Start::ChannelLoop, Start::StateKit}) {
        for (const Place place : {Place::Body, Place::UpperBody}) {
            for (const End e : {End::ToItsEnd, End::Stopped, End::Interrupted}) {
                for (const bool turnAtEnd : {false, true}) {
                    const uint32_t anim = animOf(s);
                    INFO(name(s) << (place == Place::UpperBody ? ", begun turning" : ", begun standing")
                                 << (e == End::ToItsEnd   ? ", to its end"
                                     : e == End::Stopped ? ", stopped"
                                                          : ", interrupted")
                                 << (turnAtEnd ? ", turning at the end" : ""));
                    Sim sim;
                    if (place == Place::UpperBody) sim.turnStarts();
                    start(sim, s);
                    if (place == Place::UpperBody) {
                        // Where a turning unit's went: the upper body, or the
                        // body for a kit on the unit as a whole.
                        sim.turnStops();
                    }
                    // While it lasts the unit shows it, through any number of
                    // ends.
                    sim.endsFor(6);
                    CHECK(sim.holds(anim));
                    if (turnAtEnd) sim.turnStarts();
                    end(sim, s, e);
                    if (turnAtEnd) sim.turnStops();
                    // After it: gone within a few ends of what played, and
                    // nothing left looping on the upper body.
                    sim.endsFor(6);
                    CHECK_FALSE(sim.holds(anim));
                    CHECK((sim.now.upper.anim < 0 || !sim.now.upper.loop));
                }
            }
        }
    }
}

TEST_CASE("nothing a cast, a channel or a kit puts on the upper body loops there", "[cast_upper_body]") {
    // Begun turning on the spot, each goes to the upper body once at most:
    // played once, so its end asks again.
    for (const Start s : {Start::PrecastKit, Start::CastKitAndChannel, Start::ChannelLoop, Start::StateKit}) {
        INFO(name(s));
        Sim sim;
        sim.turnStarts();
        start(sim, s);
        for (int i = 0; i < 4; ++i) {
            CHECK((sim.now.upper.anim < 0 || !sim.now.upper.loop));
            sim.endOnce();
        }
    }
}
