// Where the third-person camera pivots on the character it follows.
//
// The numbers below are measured off the shipped WotLK models: the height is
// the largest vertex Z in bind pose, the head is the pivot of the bone whose
// keyBoneId is 6. They are here because the fault this guards was invisible
// in the arithmetic and only showed up against real skeletons - every race in
// the game put the old pivot between 81% and 92% of the way up to its head
// bone, and a gnome put it at 126%, above the skull.
#include <catch_amalgamated.hpp>

#include "rendering/camera_controller.hpp"
#include "test_support.hpp"
#include "rendering/camera_entry.hpp"

using wowee::rendering::CameraController;
using Catch::Matchers::WithinAbs;

namespace {

struct Race {
    const char* name;
    float height;
    float headZ;
};

// A camera setting of 1.6 is the default, chosen against a human male.
constexpr float kDefault = 1.6f;

constexpr Race kHumanMale{"human male", 2.127f, 1.843f};
constexpr Race kGnomeMale{"gnome male", 1.325f, 0.752f};
constexpr Race kGnomeFemale{"gnome female", 1.174f, 0.702f};
constexpr Race kNightElfFemale{"night elf female", 2.291f, 2.042f};
constexpr Race kTaurenMale{"tauren male", 2.329f, 1.894f};
constexpr Race kDwarfMale{"dwarf male", 1.672f, 1.364f};
constexpr Race kDraeneiMale{"draenei male", 2.707f, 2.286f};

float pivot(const Race& race, float setting = kDefault) {
    return CameraController::pivotHeightFor(setting, race.height, race.headZ);
}

}  // namespace

TEST_CASE("the default leaves the character it was chosen against alone") {
    // 1.6 was picked by eye on a human, so a human's camera must not move.
    REQUIRE_THAT(pivot(kHumanMale), WithinAbs(1.6f, 0.01f));
}

TEST_CASE("the pivot stays below the head bone for every race") {
    // The old rule scaled the setting by total height, which is how a gnome
    // ended up with its pivot a quarter of a metre above its head bone: its
    // head and hair are 40% of its height where a human's are 13%.
    for (const Race& race : {kHumanMale, kGnomeMale, kGnomeFemale, kNightElfFemale,
                             kTaurenMale, kDwarfMale, kDraeneiMale}) {
        INFO(race.name);
        CHECK(pivot(race) < race.headZ);
        CHECK(pivot(race) > race.headZ * 0.75f);
    }
}

TEST_CASE("a gnome's pivot comes down from above its head") {
    // What the height-proportional rule gave: 1.325 * (1.6 / 2.13) = 0.995,
    // against a head bone at 0.752.
    CHECK(pivot(kGnomeMale) < 0.752f);
    CHECK_THAT(pivot(kGnomeMale), WithinAbs(0.653f, 0.01f));
    CHECK_THAT(pivot(kGnomeFemale), WithinAbs(0.609f, 0.01f));
}

TEST_CASE("the tall races keep roughly what they had") {
    // They were never the complaint, and a fix that moves them is a
    // regression dressed as one. Within 10cm of the old height-proportional
    // figures, which were themselves within a hand's width of the fixed 1.6.
    CHECK_THAT(pivot(kNightElfFemale), WithinAbs(1.772f, 0.05f));
    CHECK_THAT(pivot(kTaurenMale), WithinAbs(1.644f, 0.05f));
    CHECK_THAT(pivot(kDraeneiMale), WithinAbs(1.985f, 0.05f));
}

TEST_CASE("the setting still scales the pivot") {
    CHECK(pivot(kHumanMale, 2.0f) > pivot(kHumanMale, 1.6f));
    CHECK(pivot(kGnomeMale, 1.0f) < pivot(kGnomeMale, 1.6f));
    // Doubling the setting doubles the pivot, until the clamp.
    CHECK_THAT(pivot(kGnomeMale, 3.2f), WithinAbs(pivot(kGnomeMale, 1.6f) * 2.0f, 0.01f));
}

TEST_CASE("a skeleton with no head bone falls back to its height") {
    // Some models name no head - the tuskarr and one of the broken. They get
    // what they got before this, rather than the 0.2 floor.
    const float noHead = CameraController::pivotHeightFor(kDefault, 2.881f, 0.0f);
    CHECK_THAT(noHead, WithinAbs(2.881f * (kDefault / 2.13f), 0.01f));

    // And a model that has not been measured at all gets the setting whole.
    CHECK_THAT(CameraController::pivotHeightFor(kDefault, 0.0f, 0.0f),
               WithinAbs(kDefault, 0.001f));
}

TEST_CASE("the pivot is clamped to something a camera can use") {
    // A doll-sized instance must not pull the pivot to its feet, and a
    // world boss must not put it out of reach.
    CHECK(CameraController::pivotHeightFor(kDefault, 0.3f, 0.2f) >= 0.2f);
    CHECK(CameraController::pivotHeightFor(kDefault, 40.0f, 30.0f) <= 3.0f);
}

// ── no lift, no step ─────────────────────────────────────────
//
// The client's camera draws the pivot down under a ceiling and
// the distance in along the line and the near clip's box, down to nothing;
// it raises nothing and steps nowhere. A hill behind the character is met by
// that sweep, and at a wall the eye stays at the pivot.

TEST_CASE("the follow camera has no lift, no forward step and no floor clamp of its own") {
    const std::string src = wowee::test::slurp("src/rendering/camera_controller.cpp");
    const size_t begin = src.find("void CameraController::updateOrbitCamera(");
    REQUIRE(begin != std::string::npos);
    const size_t end = src.find("\nvoid CameraController::", begin + 10);
    const std::string body = src.substr(begin, end - begin);
    CHECK(body.find("glm::vec3 pivot = targetPos + glm::vec3(0.0f, 0.0f, pivotHeightNow);") != std::string::npos);
    CHECK(body.find("pivotLift") == std::string::npos);
    CHECK(body.find("f.forward3D * 0.1f") == std::string::npos);
    CHECK(body.find("glm::vec3 actualCam = pivot + camDir * actualDist;") != std::string::npos);
    CHECK(body.find("MIN_FLOOR_CLEARANCE") == std::string::npos);
    CHECK(body.find("targetPos.z + 0.15f") == std::string::npos);
    // The ground in the sweep, along the line and in the box, down to zero.
    CHECK(body.find("terrainManager->gatherBlobShadowGround(") != std::string::npos);
    CHECK(body.find("hitOf(terrainTris, pivot, dir, nearest)") != std::string::npos);
    CHECK(body.find("{&terrainTris, 3}") != std::string::npos);
    CHECK(body.find("camera_sweep::sweptDistance(probeDistance, nearest, 0.0f)") != std::string::npos);
}

TEST_CASE("the camera is read from the CVars at the login and kept over a map change") {
    // The client runs as the character's CVars are read, which a map change
    // does not do.
    const wowee::rendering::CameraStand kept{.distance = 17.0f, .pitchDown = 20.0f};
    int asked = 0;
    const auto stored = [&asked] {
        ++asked;
        return wowee::rendering::CameraStand{.distance = 6.0f, .pitchDown = 0.0f};
    };
    const auto after = wowee::rendering::cameraStandOnEntry(true, kept, stored);
    CHECK_THAT(after.distance, WithinAbs(17.0f, 1e-6f));
    CHECK_THAT(after.pitchDown, WithinAbs(20.0f, 1e-6f));
    CHECK(asked == 0);
    const auto login = wowee::rendering::cameraStandOnEntry(false, kept, stored);
    CHECK_THAT(login.distance, WithinAbs(6.0f, 1e-6f));
    CHECK_THAT(login.pitchDown, WithinAbs(0.0f, 1e-6f));
    CHECK(asked == 1);
}
