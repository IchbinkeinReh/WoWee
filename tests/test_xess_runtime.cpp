// XeSS (Intel's libxess.dll, loaded at run time): what a machine without it
// gets - a reason, never a crash - and the pieces that keep its binary out of
// the repository and its licence beside it.

#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"
#include "rendering/xess_runtime.hpp"

using wowee::rendering::XessRuntime;

TEST_CASE("XeSS loads from beside the executable, or says why not", "[xess]") {
    // The tests run from the client's own folder, where a build made with the
    // SDK has copied libxess.dll and one without has not: either way the
    // answer is a loaded runtime or a reason, never a failure.
    XessRuntime& xess = XessRuntime::get();
    const bool loaded = xess.load();
    CHECK(xess.loaded() == loaded);
    CHECK(xess.load() == loaded);  // once
    uint32_t api = 123;
    const auto instanceExts = xess.requiredInstanceExtensions(api);
    if (loaded) {
        CHECK(xess.unavailableReason().empty());
        CHECK(api >= VK_API_VERSION_1_0);
    } else {
        CHECK_FALSE(xess.unavailableReason().empty());
        CHECK(instanceExts.empty());
        CHECK(api == 0);
        CHECK(xess.requiredDeviceExtensions(VK_NULL_HANDLE, VK_NULL_HANDLE).empty());
        XessRuntime::DeviceFeatures f;
        CHECK_FALSE(xess.requiredDeviceFeatures(VK_NULL_HANDLE, VK_NULL_HANDLE, f));
    }
    // Whatever rules it out later, the first reason given stays.
    xess.markUnavailable("the first reason");
    xess.markUnavailable("something later");
    CHECK(xess.unavailableReason() != "something later");
    CHECK_FALSE(xess.unavailableReason().empty());
}

TEST_CASE("XeSS is loaded from beside the executable only, and never committed", "[xess]") {
    const std::string runtime = wowee::test::slurp("src/rendering/xess_runtime.cpp");
    REQUIRE(runtime.size() > 1000);
    // A full path from the executable's folder, never the search path.
    CHECK(runtime.find("GetModuleFileNameW") != std::string::npos);
    CHECK(runtime.find("LoadLibraryExW(dll.c_str()") != std::string::npos);

    const std::string cmake = wowee::test::slurp("CMakeLists.txt");
    // Off unless pointed at an SDK, and the DLL with its licence copied beside
    // the executable when it is.
    CHECK(cmake.find("set(WOWEE_XESS_SDK_DIR \"\" CACHE PATH") != std::string::npos);
    CHECK(cmake.find("\"$<TARGET_FILE_DIR:wowee>/libxess.dll\"") != std::string::npos);
    CHECK(cmake.find("\"$<TARGET_FILE_DIR:wowee>/libxess-LICENSE.txt\"") != std::string::npos);
    CHECK(cmake.find("libxess-third-party-programs.txt") != std::string::npos);
}

TEST_CASE("the scene's texture filter takes the upscaler's mip bias", "[xess]") {
    const std::string filter = wowee::test::slurp("assets/shaders/texture_filter.glsli");
    CHECK(filter.find("dx *= mipScale;") != std::string::npos);
    for (const char* shader : {"m2", "terrain", "wmo", "character"}) {
        const std::string src = wowee::test::slurp(std::string("assets/shaders/") + shader + ".frag.glsl");
        INFO(shader);
        CHECK(src.find("#define TEXTURE_MIP_SCALE (lightColor.w)\n#include \"texture_filter.glsli\"") !=
              std::string::npos);
    }
}
