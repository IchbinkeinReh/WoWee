// M2 billboard bones (0x0082f0f0's switch on flags & 0x78). U15: the mage
// portal's starry plane (MagePortal_Ogrimmar.m2, bone 0 flagged 0x40) stayed
// a fixed quad seen at an angle; a cylindrical bone turns about its own axis
// to the camera.
#include <catch_amalgamated.hpp>

#include <string>

#include <glm/gtc/matrix_transform.hpp>

#include "rendering/m2_billboard.hpp"
#include "test_support.hpp"

using namespace wowee::rendering;

namespace {
bool near(const glm::vec3& a, const glm::vec3& b) { return glm::length(a - b) < 1e-4f; }
}  // namespace

TEST_CASE("a Z-cylindrical bone keeps its Z and faces the camera round it", "[m2_billboard]") {
    const glm::mat3 authored(1.0f);
    const glm::vec3 pivot(0.0f);
    // A camera off to the side and above: the card's +X turns to it in the
    // ground plane, Z stays up.
    const glm::mat3 m = billboardCylinder(kM2BoneCylindricalZ, authored, glm::vec3(0.0f, 10.0f, 5.0f), pivot);
    CHECK(near(m[2], {0, 0, 1}));
    CHECK(near(m[0], {0, 1, 0}));
    CHECK(near(m[1], {-1, 0, 0}));
    // Right handed, as the authored frame is.
    CHECK(glm::determinant(m) == Catch::Approx(1.0f));
    // Walking round it: always facing.
    for (float a = 0.0f; a < 6.28f; a += 0.7f) {
        const glm::vec3 cam(std::cos(a) * 20.0f, std::sin(a) * 20.0f, 3.0f);
        const glm::mat3 r = billboardCylinder(kM2BoneCylindricalZ, authored, cam, pivot);
        CHECK(near(r[0], glm::normalize(glm::vec3(cam.x, cam.y, 0.0f))));
    }
}

TEST_CASE("the X and Y cylinders keep their own axis", "[m2_billboard]") {
    const glm::mat3 authored(1.0f);
    const glm::vec3 cam(3.0f, 4.0f, 12.0f);
    const glm::mat3 x = billboardCylinder(kM2BoneCylindricalX, authored, cam, glm::vec3(0.0f));
    CHECK(near(x[0], {1, 0, 0}));
    CHECK(glm::determinant(x) == Catch::Approx(1.0f));
    const glm::mat3 y = billboardCylinder(kM2BoneCylindricalY, authored, cam, glm::vec3(0.0f));
    CHECK(near(y[1], {0, 1, 0}));
    CHECK(glm::determinant(y) == Catch::Approx(1.0f));
}

TEST_CASE("a camera along the axis, or no cylinder flag, keeps the authored axes", "[m2_billboard]") {
    const glm::mat3 authored(1.0f);
    CHECK(billboardCylinder(kM2BoneCylindricalZ, authored, glm::vec3(0, 0, 9), glm::vec3(0.0f)) == authored);
    CHECK(billboardCylinder(kM2BoneSphericalBillboard, authored, glm::vec3(5, 0, 0), glm::vec3(0.0f)) == authored);
}

// T667: BE_LampPost_Eversong01's glow cards are bones 2 and 3 (0x208, spherical)
// under bone 1 (0x8, spherical itself), the lantern on its post. Billboarded in
// their own frame and then turned again by the parent's matrix, they stood
// edge-on to the camera as thin lines. 12340 poses the bone through its parents
// and then replaces its turn (billboardBoneMatrix).
namespace {
// The card's face (+X) and where its pivot went, for a bone posed `m`.
bool facesCamera(const glm::mat4& m, const glm::vec3& pivot, const glm::vec3& cam) {
    const glm::vec3 at = glm::vec3(m * glm::vec4(pivot, 1.0f));
    const glm::vec3 face = glm::normalize(glm::mat3(m) * glm::vec3(1.0f, 0.0f, 0.0f));
    return glm::dot(face, glm::normalize(cam - at)) > 0.999f;
}
glm::mat4 aboutPivot(const glm::vec3& pivot, const glm::mat4& turn) {
    return glm::translate(glm::mat4(1.0f), pivot) * turn * glm::translate(glm::mat4(1.0f), -pivot);
}
}  // namespace

TEST_CASE("a billboard bone under a billboard or a swaying parent faces the camera", "[m2_billboard]") {
    const glm::vec3 lantern(0.77f, -0.09f, 1.97f);  // bone 1
    const glm::vec3 card(0.64f, -0.10f, 2.01f);     // bone 2
    const glm::quat still(1.0f, 0.0f, 0.0f, 0.0f);
    for (float a = 0.0f; a < 6.28f; a += 0.5f) {
        const glm::vec3 cam(std::cos(a) * 3.0f, std::sin(a) * 3.0f, 3.2f);
        // The parent a billboard too.
        const glm::mat4 parent = billboardBoneMatrix(kM2BoneSphericalBillboard, glm::mat4(1.0f), still, lantern, cam);
        CHECK(facesCamera(parent, lantern, cam));
        const glm::mat4 child = billboardBoneMatrix(0x208u, parent * glm::mat4(1.0f), still, card, cam);
        CHECK(facesCamera(child, card, cam));
        // Its pivot goes where the parent put it.
        CHECK(near(glm::vec3(child * glm::vec4(card, 1.0f)), glm::vec3(parent * glm::vec4(card, 1.0f))));
        // A parent swaying on a chain, 35 degrees about Y, scaled by 1.5.
        const glm::mat4 sway = aboutPivot(lantern, glm::rotate(glm::mat4(1.0f), 0.61f, glm::vec3(0, 1, 0)) *
                                                       glm::scale(glm::mat4(1.0f), glm::vec3(1.5f)));
        const glm::mat4 swung = billboardBoneMatrix(kM2BoneSphericalBillboard, sway, still, card, cam);
        CHECK(facesCamera(swung, card, cam));
        CHECK(glm::length(glm::mat3(swung)[1]) == Catch::Approx(1.5f));
    }
    // No billboard flag: the posed matrix as it is.
    const glm::mat4 posed = glm::translate(glm::mat4(1.0f), glm::vec3(1, 2, 3));
    CHECK(billboardBoneMatrix(0x200u, posed, still, card, glm::vec3(5.0f)) == posed);
    // The bone update poses through the parent first, then billboards.
    const std::string internal = wowee::test::slurp("src/rendering/m2_renderer_internal.h");
    const size_t parentFirst = internal.find("m = instance.boneMatrices[bone.parentBone] * local;");
    const size_t then = internal.find("m = billboardBoneMatrix(bone.flags, m, rot, bone.pivot, camModel);");
    REQUIRE(parentFirst != std::string::npos);
    REQUIRE(then != std::string::npos);
    CHECK(parentFirst < then);
}
