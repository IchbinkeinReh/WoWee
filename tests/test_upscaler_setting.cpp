// The "upscaler" setting: how a saved file is read into it, the schema row's
// choices, and the plumbing that keeps a choice this device cannot run greyed
// and refused.

#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"
#include "ui/settings_schema.hpp"
#include "ui/upscaler_choice.hpp"
#include "rendering/world_text_place.hpp"

using namespace wowee::ui;

TEST_CASE("a saved file's upscaler: its own key, else the older ones", "[settings][upscaler]") {
    // A file with the new key: as it says, XeSS included.
    CHECK(upscalerFromSaved(kUpscalerOff, -1, -1) == kUpscalerOff);
    CHECK(upscalerFromSaved(kUpscalerFsr, -1, -1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(kUpscalerXess, -1, -1) == kUpscalerXess);
    // FSR 1 is gone (2026-12-23): a file that chose it, the phones' default
    // included, now gets FSR 3.1 - not Off, not full resolution.
    CHECK(upscalerFromSaved(kUpscalerRetiredFsr1, -1, -1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(kUpscalerRetiredFsr1, 0, 0) == kUpscalerFsr);
    // An index past the list is Off, not a choice that is not there.
    CHECK(upscalerFromSaved(9, -1, -1) == kUpscalerOff);

    // The new key wins over the older ones in the same file.
    CHECK(upscalerFromSaved(kUpscalerOff, 2, 1) == kUpscalerOff);
    CHECK(upscalerFromSaved(kUpscalerXess, 1, 1) == kUpscalerXess);

    // A file from before it: FSR 1 and FSR 2.2 are both the FSR entry - and
    // the old 2 (FSR 2.2) is never the new 2 (XeSS).
    CHECK(upscalerFromSaved(-1, 0, -1) == kUpscalerOff);
    CHECK(upscalerFromSaved(-1, 1, -1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(-1, 2, -1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(-1, 2, 0) == kUpscalerFsr);
    CHECK(upscalerFromSaved(-1, 1, 1) == kUpscalerFsr);
    // The oldest files had fsr=0/1 alone, or with a 0 mode written beside it.
    CHECK(upscalerFromSaved(-1, -1, 1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(-1, 0, 1) == kUpscalerFsr);
    CHECK(upscalerFromSaved(-1, -1, 0) == kUpscalerOff);
    // Nothing at all: Off.
    CHECK(upscalerFromSaved(-1, -1, -1) == kUpscalerOff);
}

TEST_CASE("the upscaler row lists every stored value, in order", "[settings][upscaler]") {
    std::size_t count = 0;
    const SettingDesc* schema = clientSettingsSchema(count);
    const SettingDesc* row = nullptr;
    for (std::size_t i = 0; i < count; ++i) {
        CHECK(std::string(schema[i].key) != "upscaling");  // retired: its 2 was FSR 2.2
        if (std::string(schema[i].key) == "upscaler") row = &schema[i];
    }
    REQUIRE(row != nullptr);
    CHECK(row->kind == SettingKind::Enum);
    CHECK(row->maxValue == static_cast<float>(kUpscalerChoices - 1));
    CHECK(row->defaultValue == static_cast<float>(kUpscalerOff));
    const std::string choices = row->choices;
    CHECK(choices.rfind("Off|", 0) == 0);
    CHECK(choices == "Off|FSR 3.1|XeSS");
    CHECK(row->maxValue == 2.0f);
}

TEST_CASE("FSR 1 and FSR 2.2 are gone, FSR 3.1 carries the phones' reduced size",
          "[settings][upscaler]") {
    // A phone's automatic reduced render size asks for FSR 3.1 now.
    const std::string screen = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    REQUIRE(screen.size() > 1000);
    CHECK(screen.find("pendingUpscaler = SettingsPanel::kUpscalerFsr;") != std::string::npos);
    CHECK(screen.find("kUpscalerFsr1") == std::string::npos);
    // Nothing refuses the temporal path for features FSR 3.1 checks itself:
    // a device without them gets the plain scaling, not full resolution.
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE(renderer.size() > 1000);
    CHECK(renderer.find("areFsr2ComputeFeaturesSupported") == std::string::npos);
    CHECK(renderer.find("setFSREnabled") == std::string::npos);
    // The plain scaling stays: the scene itself where no upscaler ran.
    const std::string post = wowee::test::slurp("src/rendering/post_process_pipeline.cpp");
    REQUIRE(post.size() > 1000);
    CHECK(post.find("imgInfo.imageView = temporal_.sceneColor.imageView;") != std::string::npos);
    CHECK(post.find("fsr_easu") == std::string::npos);
    CHECK(post.find("ffxFsr2") == std::string::npos);
}

TEST_CASE("the upscaler is saved under its own key and read through upscalerFromSaved",
          "[settings][upscaler]") {
    const std::string screen = wowee::test::slurp("src/ui/game_screen_minimap.cpp");
    REQUIRE(screen.size() > 1000);
    CHECK(screen.find("out << \"upscaler=\"") != std::string::npos);
    // The older keys are only read, never written again.
    CHECK(screen.find("out << \"upscaling_mode=\"") == std::string::npos);
    CHECK(screen.find("out << \"fsr=\"") == std::string::npos);
    CHECK(screen.find("upscalerFromSaved(savedUpscaler, savedUpscalingMode, savedFsr)") != std::string::npos);
}

TEST_CASE("a choice this device cannot run is greyed and refused", "[settings][upscaler]") {
    const std::string panel = wowee::test::slurp("src/ui/settings_panel.cpp");
    REQUIRE(panel.size() > 1000);
    // The settings window: listed greyed, with why.
    CHECK(panel.find("ImGuiSelectableFlags_Disabled") != std::string::npos);
    // And refused when set, from any control or addon.
    CHECK(panel.find("const std::string why = choiceUnavailableReason(key,") != std::string::npos);
    // The interface's options panel gets the reasons and greys the entry.
    const std::string api = wowee::test::slurp("src/addons/lua_system_api.cpp");
    CHECK(api.find("\"choiceunavailable\"") != std::string::npos);
    const std::string snippets = wowee::test::slurp("include/addons/addon_lua_snippets.hpp");
    CHECK(snippets.find("setting.choiceunavailable") != std::string::npos);
    // And a saved choice the device cannot run is drawn as Off, not tried:
    // at startup too, which applies through the same function.
    CHECK(panel.find("choiceUnavailableReason(\"upscaler\", pendingUpscaler).empty()") != std::string::npos);
    const std::string game = wowee::test::slurp("src/ui/game_screen.cpp");
    CHECK(game.find("settingsPanel_.applyUpscalerAndFrameGeneration(renderer, inWorld)") != std::string::npos);
}

TEST_CASE("the names over heads go over the upscaler's output, not through it", "[settings][upscaler]") {
    // In the upscaler's scene they were drawn small and jittered, with no
    // motion of their own, and it smeared them over the frames: a walking
    // unit's name trailed ghosts (FSR 3.1 a little, XeSS badly).
    const std::string renderer = wowee::test::slurp("src/rendering/renderer.cpp");
    REQUIRE(renderer.size() > 1000);
    CHECK(renderer.find("const bool namesHere = worldTextPlace_ == WorldTextPlace::AfterUpscale && worldText_ && camera;") !=
          std::string::npos);
    CHECK(renderer.find("camera->getUnjitteredProjectionMatrix()") != std::string::npos);
    // Still depth tested: against the scene's depth, in the shader.
    const std::string frag = wowee::test::slurp("assets/shaders/world_text_overlay.frag.glsl");
    REQUIRE(frag.size() > 100);
    CHECK(frag.find("uSceneDepth") != std::string::npos);
    CHECK(frag.find("discard") != std::string::npos);
}

TEST_CASE("the motion pass reads no draw list of models destroyed during the frame", "[upscaler][motion]") {
    // A logout cleared the M2 renderer between the frame's draw and the
    // motion pass at its end, which then bound the destroyed models' particle
    // sets: the driver crashed. Each way a model or instance goes first drops
    // the lists this frame's draw made.
    const std::string m2 = wowee::test::slurp("src/rendering/m2_renderer_instance.cpp");
    const auto body = [&](const std::string& text, const std::string& head) {
        const size_t at = text.find(head);
        REQUIRE(at != std::string::npos);
        const size_t end = text.find("\n}", at);
        return text.substr(at, end - at);
    };
    const std::string forget = body(m2, "void M2Renderer::forgetFrameDraws() {");
    CHECK(forget.find("particleRuns_.clear();") != std::string::npos);
    CHECK(forget.find("sortedVisible_.clear();") != std::string::npos);
    CHECK(forget.find("preAllocSet = VK_NULL_HANDLE") != std::string::npos);
    for (const char* head : {"void M2Renderer::clear() {", "void M2Renderer::clearInstances() {",
                             "void M2Renderer::unloadModel(uint32_t modelId) {"}) {
        INFO(head);
        CHECK(body(m2, head).find("forgetFrameDraws();") != std::string::npos);
    }
    const std::string cleanup = body(m2, "void M2Renderer::cleanupUnusedModels() {");
    CHECK(cleanup.find("forgetFrameDraws();") < cleanup.find("destroyModelGPU("));

    const std::string wmo = wowee::test::slurp("src/rendering/wmo_renderer.cpp");
    for (const char* head : {"void WMORenderer::unloadModel(uint32_t id) {",
                             "void WMORenderer::removeInstances(const std::vector<uint32_t>& instanceIds) {",
                             "void WMORenderer::clearInstances() {"}) {
        INFO(head);
        CHECK(body(wmo, head).find("motionSeenSerial_ = renderSerial_;") != std::string::npos);
    }
}

TEST_CASE("under frame generation the names are in the frame, its HUD-less copy taken before them", "[framegen]") {
    // The names drawn into the frame as without frame generation,
    // the screen effects over them; the frame without them kept for the
    // in-between frames and given the same effects.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    const size_t keep = r.find("hudlessThisFrame = frameGenerationUi && keepFrameWithoutNames();");
    const size_t names = r.find("drawNames(currentCmd);", keep);
    const size_t effects = r.find("recordScreenEffects();", names);
    const size_t over = r.find("if (hudlessThisFrame) drawEffectsOverFrameWithoutNames();", effects);
    REQUIRE(keep != std::string::npos);
    CHECK(keep < names);
    CHECK(names < effects);
    CHECK(effects < over);
    // No longer in the interface's image.
    CHECK(r.find("names over heads (frame generation's interface)") == std::string::npos);
    const std::string fg = wowee::test::slurp("src/rendering/renderer_frame_generation.cpp");
    const size_t body = fg.find("void Renderer::drawEffectsOverFrameWithoutNames()");
    REQUIRE(body != std::string::npos);
    for (const char* step : {"screenEffects_->recopy(", "sunShafts_->composite(", "eyeAdaptation_->prepareComposite(",
                             "noteFrameGenerationHudlessDrawn()"}) {
        INFO(step);
        CHECK(fg.find(step, body) != std::string::npos);
    }
    const std::string ctx = wowee::test::slurp("src/rendering/vk_context.cpp");
    CHECK(ctx.find("fgHudlessDrawn_ ? fgHudlessImage_ : VK_NULL_HANDLE") != std::string::npos);
    const std::string gen = wowee::test::slurp("src/rendering/frame_generation.cpp");
    CHECK(gen.find("config.HUDLessColor = textureResource(hudless") != std::string::npos);
}

TEST_CASE("with no upscaler running the names go in before FXAA, the HUD-less copy given FXAA too", "[framegen]") {
    // frame generation's plain path (no upscaler) with FXAA on drew the
    // names over FXAA's output; with frame generation off they go in before.
    const std::string p = wowee::test::slurp("src/rendering/post_process_pipeline.cpp");
    const size_t sharpen = p.find("\"FSR sharpen (before FXAA)\"");
    const size_t call = p.find("if (namesDraw && !xess_.ready() && !fsr3_.ready()) {", sharpen);
    const size_t fxaa = p.find("renderFXAAPass();", call);
    REQUIRE(sharpen != std::string::npos);
    CHECK(sharpen < call);
    CHECK(call < fxaa);
    // In the body: FXAA into the copy without them first, then the names.
    const size_t body = p.find("void PostProcessPipeline::drawNamesBeforeFxaa(");
    REQUIRE(body != std::string::npos);
    const size_t copyFxaa = p.find("renderFXAAPass();", body);
    const size_t names = p.find("draw(currentCmd_);", body);
    CHECK(copyFxaa < names);
    CHECK(p.find("rp.framebuffer = fxaa_.sharpenFramebuffer;", body) < names);
    // The renderer does not draw them again, nor copy the frame with them.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    const size_t before = r.find("if (postProcessPipeline_->namesWentBeforeFxaa()) {");
    REQUIRE(before != std::string::npos);
    CHECK(r.find("hudlessThisFrame = frameGenerationUi && postProcessPipeline_->frameWithoutNamesMade();", before) <
          r.find("hudlessThisFrame = frameGenerationUi && keepFrameWithoutNames();", before));
}

TEST_CASE("the names over heads are drawn in exactly one place in every mode", "[settings][upscaler][names]") {
    // With the upscaler, MSAA and frame generation all off (the default
    // preset) the names were taken out of the scene's pass for the water's,
    // which drew last frame's text only - and in the threaded frame the
    // interface has laid out this frame's by then: no names anywhere.
    using namespace wowee::rendering;
    // Every combination the frame can be in: upscaler or frame generation
    // (the scene through the temporal path), MSAA 1x or 4x, water seen or
    // not, ray tracing or not, the water in a pass of its own or the scene's
    // (MSAA onto an off-screen scene keeps it there, cut or not). Water seen
    // and ray tracing change nothing about where the water's pass is; they
    // are run through to say so.
    int frames = 0;
    for (int upscaler = 0; upscaler < 3; ++upscaler)
    for (int frameGen = 0; frameGen < 2; ++frameGen)
    for (int msaa : {1, 4})
    for (int offscreen = 0; offscreen < 2; ++offscreen)
    for (int waterSeen = 0; waterSeen < 2; ++waterSeen)
    for (int rt = 0; rt < 2; ++rt)
    for (int pipelineFollowed = 0; pipelineFollowed < 2; ++pipelineFollowed)
    for (int vlDebug = 0; vlDebug < 2; ++vlDebug) {
        (void)waterSeen;
        (void)rt;
        WorldTextFrame f;
        f.camera = true;
        f.volumetricLightDebugView = vlDebug != 0;
        f.sceneThroughUpscaler = upscaler != 0 || frameGen != 0;
        // Renderer::waterDrawsInContinuePass: under MSAA only onto the
        // swapchain (the 1x pass); without it the scene's continuation.
        f.waterInOwnPass = msaa > 1 ? offscreen == 0 : true;
        // The pipeline follows the water's pass (syncSwimEffectsTargetPass)
        // once a frame has begun; the frame before it may not have yet.
        f.namesPipelineForWaterPass = f.waterInOwnPass && pipelineFollowed != 0;
        const WorldTextPlace place = worldTextPlace(f);
        // The three places, each asking for its own value.
        const int drawn = (place == WorldTextPlace::Scene) + (place == WorldTextPlace::WaterPass) +
                          (place == WorldTextPlace::AfterUpscale);
        if (vlDebug) {
            CHECK(drawn == 0);
        } else {
            CHECK(drawn == 1);
        }
        // Never in the scene's pass where the water copies it.
        const bool copiedWithWater = f.waterInOwnPass && f.namesPipelineForWaterPass;
        if (place == WorldTextPlace::Scene) CHECK_FALSE(copiedWithWater);
        ++frames;
    }
    CHECK(frames == 3 * 2 * 2 * 2 * 2 * 2 * 2 * 2);
    WorldTextFrame none;
    CHECK(worldTextPlace(none) == WorldTextPlace::None);

    // The text the water's pass draws: this frame's where the world is
    // finished after the interface's layout, the last frame's where it is
    // finished at once. The scene's pass only the last frame's, the
    // upscaler's output only this frame's.
    CHECK(worldTextFrameUsable(10, 10, WorldTextWhen::Either));
    CHECK(worldTextFrameUsable(9, 10, WorldTextWhen::Either));
    CHECK_FALSE(worldTextFrameUsable(8, 10, WorldTextWhen::Either));
    CHECK(worldTextFrameUsable(9, 10, WorldTextWhen::BeforeLayout));
    CHECK_FALSE(worldTextFrameUsable(10, 10, WorldTextWhen::BeforeLayout));
    CHECK(worldTextFrameUsable(10, 10, WorldTextWhen::AfterLayout));
    CHECK_FALSE(worldTextFrameUsable(9, 10, WorldTextWhen::AfterLayout));

    // Each place draws by the frame's one decision (worldTextPlace_, made
    // by renderWorld), and the water's pass takes either frame's text.
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(r.find("worldTextPlace_ = worldTextPlaceNow();") != std::string::npos);
    CHECK(r.find("worldTextPlace_ = WorldTextPlace::None;") != std::string::npos);
    size_t scene = 0;
    for (size_t at = r.find("if (worldTextPlace_ == WorldTextPlace::Scene) worldText_->render("); at != std::string::npos;
         at = r.find("if (worldTextPlace_ == WorldTextPlace::Scene) worldText_->render(", at + 1))
        ++scene;
    CHECK(scene == 2);  // the threaded recording and the inline one, never both in a frame
    const bool waterDraws =
        r.find("if (worldTextPlace_ == WorldTextPlace::WaterPass)\n            worldText_->render(currentCmd, perFrameSet, WorldTextWhen::Either);") !=
            std::string::npos ||
        r.find("if (worldTextPlace_ == WorldTextPlace::WaterPass)\r\n            worldText_->render(currentCmd, perFrameSet, WorldTextWhen::Either);") !=
            std::string::npos;
    CHECK(waterDraws);
    // The water's pass block runs on exactly the condition the place took.
    CHECK(r.find("if (waterDrawsInContinuePass() && camera) {") != std::string::npos);
    CHECK(r.find("f.waterInOwnPass = waterDrawsInContinuePass();") != std::string::npos);
}
