#pragma once

// The client's particle step and its spline emitter's curve, as pure logic.

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace wowee::rendering::m2_particle {

/// What an emitter hands every particle's step: gravity +0xb4 (file 0x84
/// track), drag +0x168 (file 0x174), wind +0x16c..0x174 (file 0x1a0) and the
/// age it blows until +0x178 (file 0x1ac).
struct StepParams {
    float gravity = 0.0f;
    float drag = 0.0f;
    glm::vec3 wind{0.0f};
    float windTime = 0.0f;
};

/// What an emitter's rate is multiplied by at this distance from the camera:
/// all of it out to 50 yards, then 2% less for each yard, and never below a
/// quarter, which it reaches at 87.5.
inline float emissionDistanceFactor(float distance) {
    return std::clamp(1.0f - (distance - 50.0f) * 0.02f, 0.25f, 1.0f);
}

/// One particle's move over dt. `age` is its age before the step. Wind first,
/// while the particle is younger than the wind time; then the move with
/// gravity's half-square term and gravity on the velocity; then drag takes
/// min(dt * drag, 1) of the velocity away.
inline void step(glm::vec3& position, glm::vec3& velocity, float age, float dt,
                 const StepParams& p) {
    if (age < p.windTime) {
        velocity += p.wind * dt;
    }
    position += velocity * dt;
    position.z -= p.gravity * dt * dt * 0.5f;
    velocity.z -= p.gravity * dt;
    if (p.drag != 0.0f) {
        const float k = std::min(dt * p.drag, 1.0f);
        velocity -= velocity * k;
    }
}

// The emitter's own frame against its bone's. The client hands every emitter
// the matrix R * T(position) * bone * model (row vectors), R the fixed quarter
// turn about Z: rows (0,1,0), (-1,0,0), (0,0,1). What an emitter makes in its
// own space - the spot on its plane, sphere or spline, the direction it flies
// off in - is turned by R before the position and the bone take it: the
// particles' X runs along the bone's Y, their Y along the bone's -X.
inline glm::vec3 emitterToBone(const glm::vec3& v) {
    return glm::vec3(-v.y, v.x, v.z);
}

/// Whether a sphere emitter sends its particles straight up instead of out from
/// the centre: the emitter's own flag 0x8000, which the model loader the client
/// sets from the file's flag 0x100 - for sphere emitters only. The file's own
/// 0x8000 is another flag (it clears the emitter's bit 0x1). Read as the file's
/// 0x8000, Hellfire's ring (HellFire_Impact_Caster_Base, file flags 0x28009)
/// flew up in a column round the caster (T671).
inline bool sphereStraightUp(uint32_t fileFlags) {
    return (fileFlags & 0x100u) != 0;
}

/// An emitter with the file's flag 0x8000 does not emit by the second: its
/// model's update the client leaves the emitter's bit 0x1 off and instead sets
/// 0x40 each time the emitter turns on - its enabled track on and its emission
/// rate above zero, where it was not the frame before (+0x86). The client then
/// makes, at once, the rate (plus a roll of its spread, times the density)
/// rounded, and clears 0x40. Hellfire's HellFire_Impact_Caster_Base (0x28009,
/// rate 0 then 200 from 67 ms) gives one ring of two hundred per model - a wave
/// each tick - where a steady 200 a second filled the disc (T671).
inline bool burstEmitter(uint32_t fileFlags) {
    return (fileFlags & 0x8000u) != 0;
}

/// One frame of a burst emitter: `on` whether it is enabled with a rate above
/// zero, `fired` its +0x86 (kept between frames), `rolledRate` the rate with
/// its spread and density. Returns how many particles it makes now.
inline int burstStep(uint8_t& fired, bool on, float rolledRate) {
    if (!on) {
        fired = 0;
        return 0;
    }
    if (fired) return 0;
    fired = 1;
    const float n = std::nearbyint(rolledRate);  // x87 ROUND, to nearest even
    return n > 0.0f ? static_cast<int>(n) : 0;
}

/// zSource (+0xbc, file track 0xF0), as its setter the client stores it:
/// anything under a thousandth is zero, and zero means "not used".
inline float zSourceValue(float v) {
    return std::fabs(v) < 0.001f ? 0.0f : v;
}

/// The direction a plane or spline emitter gives a particle born at `pos` when
/// zSource is set: away from the point zSource above the emitter's origin.
inline glm::vec3 zSourceDirection(const glm::vec3& pos, float zSource) {
    const glm::vec3 d(pos.x, pos.y, pos.z - zSource);
    const float len = std::sqrt(glm::dot(d, d));
    return len > 0.0f ? d / len : glm::vec3(0.0f, 0.0f, 1.0f);
}

/// The same for a sphere emitter, which only normalises a vector longer than
/// its epsilon.
inline glm::vec3 sphereZSourceDirection(const glm::vec3& pos, float zSource) {
    const glm::vec3 d(pos.x, pos.y, pos.z - zSource);
    const float lenSq = glm::dot(d, d);
    return lenSq > 2.3841858e-07f ? d / std::sqrt(lenSq) : d;
}

/// The spline emitter's curve: cubic Bezier segments of four points sharing
/// their ends, walked by arc length.
class BezierSpline {
public:
    /// N points make n / 3 segments and 3 * segments + 1 points.
    void setPoints(const std::vector<glm::vec3>& in) {
        const size_t segs = in.size() / 3;
        pts_.clear();
        segLen_.clear();
        total_ = 0.0f;
        if (segs == 0) return;
        const size_t n = std::min(in.size(), segs * 3 + 1);
        pts_.assign(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(n));
        while (pts_.size() < segs * 3 + 1) pts_.push_back(pts_.back());
        // The client measures only when there are more than three points.
        if (pts_.size() > 3) {
            for (size_t s = 0; s < segs; ++s) {
                segLen_.push_back(segmentLength(s * 3));
                total_ += segLen_.back();
            }
        }
    }

    bool empty() const { return pts_.empty(); }
    size_t segmentCount() const { return pts_.empty() ? 0 : (pts_.size() - 1) / 3; }
    float totalLength() const { return total_; }

    /// The first point at t <= 0, the last at t >= 1, otherwise the segment the
    /// arc length t * total falls in at the fraction of it that is left.
    glm::vec3 position(float t) const {
        if (pts_.empty()) return glm::vec3(0.0f);
        if (!(t > 0.0f)) return pts_.front();
        if (t >= 1.0f) return pts_.back();
        size_t seg = 0;
        float local = 0.0f;
        locate(t, seg, local);
        return bezier(seg * 3, local);
    }

    /// The derivative at t clamped to 0..1.
    glm::vec3 tangent(float t) const {
        if (pts_.empty()) return glm::vec3(0.0f, 0.0f, 1.0f);
        t = std::clamp(t, 0.0f, 1.0f);
        size_t seg = 0;
        float local = 0.0f;
        locate(t, seg, local);
        return derivative(seg * 3, local);
    }

private:
    glm::vec3 bezier(size_t i, float t) const {
        // The basis.
        const float u = 1.0f - t;
        return pts_[i] * (u * u * u) + pts_[i + 1] * (3.0f * t * u * u) +
               pts_[i + 2] * (3.0f * t * t * u) + pts_[i + 3] * (t * t * t);
    }
    glm::vec3 derivative(size_t i, float t) const {
        // The basis.
        return pts_[i] * ((-3.0f * t + 6.0f) * t - 3.0f) +
               pts_[i + 1] * ((9.0f * t - 12.0f) * t + 3.0f) +
               pts_[i + 2] * ((-9.0f * t + 6.0f) * t) +
               pts_[i + 3] * (3.0f * t * t);
    }
    /// Twenty chords of a twentieth.
    float segmentLength(size_t i) const {
        float len = 0.0f;
        glm::vec3 prev = bezier(i, 0.0f);
        float t = 0.05f;
        for (int k = 0; k < 20; ++k) {
            const glm::vec3 cur = bezier(i, t);
            len += glm::length(cur - prev);
            prev = cur;
            t += 0.05f;
        }
        return len;
    }
    /// With fewer than two segments, t itself.
    void locate(float t, size_t& seg, float& local) const {
        const size_t segs = segmentCount();
        seg = 0;
        if (segs < 2 || segLen_.size() < segs) {
            local = t;
            return;
        }
        const float target = total_ * t;
        float acc = 0.0f;
        do {
            const float next = segLen_[seg] + acc;
            if (!(next <= target)) break;
            ++seg;
            acc = next;
        } while (seg < segs - 1);
        local = segLen_[seg] > 0.0f ? (target - acc) / segLen_[seg] : 0.0f;
    }

    std::vector<glm::vec3> pts_;
    std::vector<float> segLen_;
    float total_ = 0.0f;
};

/// A spline emitter's direction when zSource is unset: up, turned about the
/// curve's tangent by `angle`; straight up when the vertical range is zero.
inline glm::vec3 splineDirection(const glm::vec3& tangent, float angle) {
    const float len = glm::length(tangent);
    if (!(len > 0.0f)) return glm::vec3(0.0f, 0.0f, 1.0f);
    const glm::quat q = glm::angleAxis(angle, tangent / len);
    return q * glm::vec3(0.0f, 0.0f, 1.0f);
}

/// The client's sine and cosine for a particle's turn: the angle in half turns,
/// split into a whole count (the truncation, one less at
/// or below zero) and the rest t, gives 1 - (6 - 4t) t^2, negated for an odd
/// count; the sine is the cosine a quarter turn back.
struct SinCos {
    float s = 0.0f;
    float c = 1.0f;
};
inline float clientHalfTurnCos(float halfTurns) {
    int whole = static_cast<int>(halfTurns);
    if (!(halfTurns > 0.0f)) whole -= 1;
    const float t = halfTurns - static_cast<float>(whole);
    const float v = 1.0f - (6.0f - t * 4.0f) * t * t;
    return (whole & 1) != 0 ? -v : v;
}
inline SinCos clientSinCos(float angle) {
    const float halfTurns = angle * 0.31830987f;
    return SinCos{clientHalfTurnCos(halfTurns - 0.5f), clientHalfTurnCos(halfTurns)};
}

/// A particle's turn as the client draws it: none unless the emitter has a rate
/// or a rate spread (+0xc8, +0xcc); else its start plus its age times its rate,
/// the whole turned the other way for a particle that drew it.
inline float particleSpinAngle(float emitterSpin, float emitterSpinVary, float age, float base,
                               float rate, bool flip, bool& turns) {
    turns = emitterSpin != 0.0f || emitterSpinVary != 0.0f;
    if (!turns) return 0.0f;
    const float angle = age * rate + base;
    return flip ? -angle : angle;
}

/// The twinkle, from the emitter's +0x13c speed, +0x140 percent and +0x144 /
/// +0x148 the size's minimum and range (file 0x160..0x16C). The client keeps
/// 128 randoms in 0..1; a particle reads the one at its own place in its pool
/// (its address / 32) plus its age times the speed, rounded, the last seven
/// bits. `seed` stands for the address: rolled once at the particle's birth,
/// 0..127.
struct TwinkleTable {
    float v[128];
};
inline const TwinkleTable& twinkleTable() {
    static const TwinkleTable table = [] {
        TwinkleTable t{};
        // Any even spread over 0..1 serves; the client's is rolled afresh
        // every start. A fixed one keeps the drawing the same from run to run.
        uint32_t x = 0x9e3779b9u;
        for (float& f : t.v) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            f = static_cast<float>(x >> 8) * (1.0f / 16777216.0f);
        }
        return t;
    }();
    return table;
}
inline uint32_t twinkleIndex(uint32_t seed, float speed, float age) {
    return (seed + static_cast<uint32_t>(static_cast<int32_t>(std::nearbyint(speed * age)))) & 0x7fu;
}
struct Twinkle {
    bool shown = true;  // false: this frame the particle is not drawn
    float size = 1.0f;  // what its size is multiplied by
};
/// The client looks the value up only when the percent is under 1 or the
/// range is not zero; otherwise it reads the table's first entry, which the
/// zero range takes out, so the size is the minimum alone.
inline Twinkle twinkle(float speed, float percent, float scaleMin, float scaleMax, uint32_t seed,
                       float age) {
    const float range = scaleMax - scaleMin;
    const bool looked = percent < 1.0f || range != 0.0f;
    const float r = twinkleTable().v[looked ? twinkleIndex(seed, speed, age) : 0u];
    Twinkle t;
    t.shown = !(percent < 1.0f && percent < r);
    t.size = r * range + scaleMin;
    return t;
}

/// How many seconds of its flight a particle's streak covers:
/// the emitter's tail length, or the particle's age where that is shorter and
/// the emitter is flagged 0x400 (internal 0x20000).
inline float tailSeconds(float tailLength, bool noLongerThanAge, float age) {
    return (noLongerThanAge && age < tailLength) ? age : tailLength;
}

/// A particle's streak in the view, the four corners in strip
/// order, as m2_particle.vert builds them. `tail` is its velocity backwards
/// times the streak's seconds, in view space; `size` the half widths.
/// Where the streak's length across the view is over 1/36 the quad runs
/// from the particle (the texture's left edge) to the streak's end (its
/// right), a half width either side of that line; shorter, the client draws
/// the plain quad about the particle instead.
struct TailQuad {
    glm::vec3 corner[4];
    glm::vec2 uv[4];
    bool streak = false;
};
inline TailQuad tailQuad(const glm::vec3& centre, const glm::vec3& tail, const glm::vec2& size) {
    static constexpr glm::vec2 kCorner[4] = {{-1.0f, 1.0f}, {-1.0f, -1.0f}, {1.0f, 1.0f}, {1.0f, -1.0f}};
    static constexpr glm::vec2 kUv[4] = {{0.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}};
    TailQuad q;
    // A 36th of a yard, squared: the client's own 0.00077160494.
    constexpr float kShortest = (1.0f / 36.0f) * (1.0f / 36.0f);
    const float across = tail.x * tail.x + tail.y * tail.y;
    q.streak = across > kShortest;
    for (int i = 0; i < 4; ++i) {
        q.uv[i] = kUv[i];
        if (!q.streak) {
            q.corner[i] = centre + glm::vec3(kCorner[i] * size, 0.0f);
            continue;
        }
        const float inv = 1.0f / std::sqrt(across);
        // A half width either side, square to the streak in the view.
        const glm::vec2 side(-tail.y * inv * size.y, tail.x * inv * size.x);
        const glm::vec3 end = kCorner[i].x > 0.0f ? centre + tail : centre;
        q.corner[i] = end + glm::vec3(side * kCorner[i].y, 0.0f);
    }
    return q;
}

/// What of a particle's area the twinkle leaves on the mean, its table taken
/// as even over 0..1: the mean of the size's square over the values drawn,
/// times the share of them drawn (those up to the percent, where it is under 1).
inline float twinkleMeanArea(float percent, float scaleMin, float scaleMax) {
    const float range = scaleMax - scaleMin;
    const float upTo = percent < 1.0f ? std::max(percent, 0.0f) : 1.0f;
    if (std::fabs(range) < 1e-6f) return upTo * scaleMin * scaleMin;
    const float top = upTo * range + scaleMin;
    return (top * top * top - scaleMin * scaleMin * scaleMin) / (3.0f * range);
}

}  // namespace wowee::rendering::m2_particle
