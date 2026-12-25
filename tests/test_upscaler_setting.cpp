// The "upscaler" setting: how a saved file is read into it, the schema row's
// choices, and the plumbing that keeps a choice this device cannot run greyed
// and refused.

#include <catch_amalgamated.hpp>

#include <string>

#include "test_support.hpp"
#include "ui/settings_schema.hpp"
#include "ui/upscaler_choice.hpp"
#include "rendering/world_text_place.hpp"
#include "rendering/water_sheet.hpp"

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
        const WorldTextPlace placeBefore = worldTextPlaceBeforeLiquid(f);
        // The three places, each asking for its own value, for each half.
        const int drawn = (place == WorldTextPlace::Scene) + (place == WorldTextPlace::WaterPass) +
                          (place == WorldTextPlace::AfterUpscale);
        const int drawnBefore = (placeBefore == WorldTextPlace::Scene) + (placeBefore == WorldTextPlace::WaterPass) +
                                (placeBefore == WorldTextPlace::AfterUpscale);
        if (vlDebug) {
            CHECK(drawn == 0);
            CHECK(drawnBefore == 0);
        } else {
            CHECK(drawn == 1);
            CHECK(drawnBefore == 1);
        }
        // The half under the sheet is drawn before the liquid, in the scene,
        // never over the upscaler's output, which is after everything.
        CHECK(placeBefore != WorldTextPlace::AfterUpscale);
        // Neither half in the scene's pass where the water copies it.
        const bool copiedWithWater = f.waterInOwnPass && f.namesPipelineForWaterPass;
        if (place == WorldTextPlace::Scene) CHECK_FALSE(copiedWithWater);
        if (placeBefore == WorldTextPlace::Scene) CHECK_FALSE(copiedWithWater);
        // Both halves in the same pass as the water whenever the scene is
        // not passed through the upscaler.
        if (!f.sceneThroughUpscaler) CHECK(place == placeBefore);
        ++frames;
    }
    CHECK(frames == 3 * 2 * 2 * 2 * 2 * 2 * 2 * 2);
    WorldTextFrame none;
    CHECK(worldTextPlace(none) == WorldTextPlace::None);
    CHECK(worldTextPlaceBeforeLiquid(none) == WorldTextPlace::None);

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
    CHECK(r.find("worldTextPlace_ = worldTextPlace(textFrame);") != std::string::npos);
    CHECK(r.find("worldTextPlaceBeforeLiquid_ = worldTextPlaceBeforeLiquid(textFrame);") != std::string::npos);
    CHECK(r.find("worldTextPlace_ = WorldTextPlace::None;") != std::string::npos);
    CHECK(r.find("worldTextPlaceBeforeLiquid_ = WorldTextPlace::None;") != std::string::npos);
    const auto count = [&r](const std::string& what) {
        size_t n = 0;
        for (size_t at = r.find(what); at != std::string::npos; at = r.find(what, at + 1)) ++n;
        return n;
    };
    // The threaded recording and the inline one, never both in a frame.
    CHECK(count("if (worldTextPlace_ == WorldTextPlace::Scene)") == 2);
    CHECK(count("if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::Scene)") == 2);
    CHECK(count("if (worldTextPlace_ == WorldTextPlace::WaterPass)") == 1);
    CHECK(count("if (worldTextPlaceBeforeLiquid_ == WorldTextPlace::WaterPass)") == 1);
    CHECK(count("worldText_->render(currentCmd, perFrameSet, WorldTextSide::AfterLiquid, WorldTextWhen::Either);") == 1);
    CHECK(count("worldText_->render(currentCmd, perFrameSet, WorldTextSide::BeforeLiquid, WorldTextWhen::Either);") == 1);
    // The water's pass block runs on exactly the condition the place took.
    CHECK(r.find("if (waterDrawsInContinuePass() && camera) {") != std::string::npos);
    CHECK(r.find("f.waterInOwnPass = waterDrawsInContinuePass();") != std::string::npos);
}

TEST_CASE("the names over heads go about the liquid as the client's model passes", "[settings][upscaler][names]") {
    // Seen from under the water, a unit's name over the surface was drawn
    // before the water's sheet in the water's pass; the sheet, nearer the
    // eye, then covered it (plain and MSAA). The client draws the liquid
    // first with the camera in it, every name after it; with the camera
    // above, a wholly submerged unit's name goes under the sheet, the rest
    // over it.
    using namespace wowee::rendering;
    // Stonebull Lake, where it was seen: the surface at -15.036.
    constexpr float level = -15.036f;
    // The camera in the liquid: every name after it, wherever the unit is.
    CHECK_FALSE(worldTextBeforeLiquid(true, true, level, -17.5f, 0.7f));
    CHECK_FALSE(worldTextBeforeLiquid(true, true, level, -14.0f, 0.7f));
    // Above it: a sphere wholly under the surface before it...
    CHECK(worldTextBeforeLiquid(false, true, level, -17.5f, 0.7f));
    // ...touching the plane from below still under (kept above only for d > -r)...
    CHECK(worldTextBeforeLiquid(false, true, 0.0f, -1.0f, 1.0f));
    // ...one through the surface, as a swimmer's head, or out of the
    // water, after it.
    CHECK_FALSE(worldTextBeforeLiquid(false, true, level, -15.4f, 0.8f));
    CHECK_FALSE(worldTextBeforeLiquid(false, true, level, -10.0f, 0.8f));
    // No liquid over the unit: after.
    CHECK_FALSE(worldTextBeforeLiquid(false, false, 0.0f, -17.5f, 0.7f));

    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    // In each place that draws the water, the half before it, the water,
    // the half after it: the threaded recording, the inline one, the
    // water's own pass (where the copy is taken just before).
    const auto inOrder = [&r](size_t from, const char* before, const char* water, const char* after) {
        const size_t b = r.find(before, from);
        const size_t w = r.find(water, from);
        const size_t a = r.find(after, from);
        REQUIRE(b != std::string::npos);
        REQUIRE(w != std::string::npos);
        REQUIRE(a != std::string::npos);
        CHECK(b < w);
        CHECK(w < a);
        return a;
    };
    const size_t post = r.find("VkCommandBuffer cmd = beginSecondary(SEC_POST);");
    REQUIRE(post != std::string::npos);
    inOrder(post, "worldText_->render(cmd, perFrameSet, WorldTextSide::BeforeLiquid);",
            "waterRenderer->render(cmd, perFrameSet", "worldText_->render(cmd, perFrameSet, WorldTextSide::AfterLiquid);");
    const size_t cut = r.find("        cutSceneForWater();\r\n");
    const size_t cutLf = r.find("        cutSceneForWater();\n");
    const size_t inlineAt = cut != std::string::npos ? cut : cutLf;
    REQUIRE(inlineAt != std::string::npos);
    inOrder(inlineAt, "worldText_->render(currentCmd, perFrameSet, WorldTextSide::BeforeLiquid);",
            "waterRenderer->render(currentCmd, perFrameSet", "worldText_->render(currentCmd, perFrameSet, WorldTextSide::AfterLiquid);");
    const size_t capture = r.find("        captureSceneForWater();");
    REQUIRE(capture != std::string::npos);
    const size_t after = inOrder(capture, "WorldTextSide::BeforeLiquid, WorldTextWhen::Either);",
                                 "waterRenderer->render(currentCmd, perFrameSet", "WorldTextSide::AfterLiquid, WorldTextWhen::Either);");
    // Before the spell circle's part on the liquids, as the model pass
    // before the circle's part on them.
    CHECK(after < r.find("blobShadowRenderer->renderSpellTargetLiquid(currentCmd", capture));
    // Not with the selection circle any more.
    const size_t sel = r.find("VkCommandBuffer cmd = beginSecondary(SEC_SELECTION);");
    REQUIRE(sel != std::string::npos);
    CHECK(r.find("worldText_->render(", sel) > r.find("vkEndCommandBuffer(cmd);", sel));
    // The rule asked with the camera's liquid, of the unit's model's sphere.
    CHECK(r.find("const bool submerged = worldTextBeforeLiquid(cameraInLiquid_, over") != std::string::npos);
    const std::string n = wowee::test::slurp("src/ui/game_screen_names.cpp");
    CHECK(n.find("appRenderer->nameByLiquidAt(centre, radius, anchor)") != std::string::npos);
    CHECK(n.find("worldText->swapText(nameTriangles, atlas->TexData, nameRuns, beforeLiquidVertices);") != std::string::npos);

    // Each half of a text drawn once, from regions of their own: the scene's
    // half under the sheet may be the last layout's while the upscaler's
    // output takes this frame's.
    const std::string w = wowee::test::slurp("src/rendering/world_text_renderer.cpp");
    CHECK(w.find("stageText(fontTexture, when, side, 0)") != std::string::npos);
    CHECK(w.find("stageText(fontTexture, WorldTextWhen::AfterLayout, WorldTextSide::AfterLiquid, 1)") != std::string::npos);
    CHECK(w.find("if (drawn) return;") != std::string::npos);
    CHECK(w.find("if (drawnAfter_ || !overlayPipeline_") != std::string::npos);
    // Neither clears the text: the other half may still be drawn from it.
    CHECK(w.find(" clear();") == std::string::npos);
}

TEST_CASE("a submerged unit's name seen from above stays, under the traced water and the untraced", "[settings][upscaler][names]") {
    // Plain mode, ray tracing on, the camera over the water: a thresher's
    // name 36 yd away was gone. The traced water writes its own colour whole
    // over what was drawn before it - the copy, which holds no names - where
    // the client's sheet blends over the name and leaves it, tinted.
    using namespace wowee::rendering;
    // Not submerged: after the liquid, whole.
    CHECK_FALSE(nameByLiquid(false, -1.0f).beforeLiquid);
    CHECK(nameByLiquid(false, 0.5f).opacity == 1.0f);
    // Under the untraced sheet: before it, which blends over it.
    CHECK(nameByLiquid(true, -1.0f).beforeLiquid);
    CHECK(nameByLiquid(true, -1.0f).opacity == 1.0f);
    // Under the traced water: after it, keeping what the sheet would leave.
    CHECK_FALSE(nameByLiquid(true, 0.6f).beforeLiquid);
    CHECK(nameByLiquid(true, 0.6f).opacity == Catch::Approx(0.4f));

    // The sheet's alpha, water.frag's own: the light's river alphas at a few
    // yards under, from 8 yd at a pitch of 35 degrees and from 36 yd away.
    water_sheet::Material river;
    river.lightRamp = true;
    river.closeAlpha = 0.5f;
    river.farAlpha = 0.9f;
    river.waterAlpha = 0.48f;
    const float near = water_sheet::alpha(river, 3.0f, 0.57f, 8.0f);
    const float deep = water_sheet::alpha(river, 30.0f, 0.57f, 8.0f);
    CHECK(near >= 0.15f);
    CHECK(near < deep);
    CHECK(deep <= 0.92f);  // the sheet's clamp: the name never wholly gone
    CHECK(water_sheet::alpha(river, 3.0f, 0.1f, 36.0f) > water_sheet::alpha(river, 3.0f, 0.9f, 36.0f));
    // Faded out far away with the sheet.
    CHECK(water_sheet::alpha(river, 3.0f, 0.5f, 2500.0f) == 0.0f);
    // Twin of the shader: the same expressions.
    const std::string frag = wowee::test::slurp("assets/shaders/water.frag.glsl");
    for (const char* expr : {"float depthFade = max(1.0 - exp(-verticalDepth * 0.15), bodyFloor);",
                             "? mix(push.closeColor.a, push.farColor.a, depthFade)",
                             ": mix(waterAlpha, min(1.0, waterAlpha * 1.5), depthFade);",
                             "float alpha = mix(baseAlpha, min(1.0, baseAlpha * 1.3), fresnel) * alphaScale;",
                             "alpha = clamp(alpha, 0.15, 0.92);",
                             "alpha *= smoothstep(2400.0, 600.0, dist);",
                             "const vec3 F0 = vec3(0.02);"}) {
        INFO(expr);
        CHECK(frag.find(expr) != std::string::npos);
    }
    // The traced water writes itself whole: why the name cannot go under it.
    CHECK(frag.find("if (rtOn) alpha = max(alpha, smoothstep(0.0, 0.08, shoreDepth));") != std::string::npos);

    // Every mode, the camera above, a submerged unit: drawn once, after the
    // copy, and visible.
    for (int traced = 0; traced < 2; ++traced)
    for (int upscaler = 0; upscaler < 3; ++upscaler)
    for (int frameGen = 0; frameGen < 2; ++frameGen)
    for (int msaa : {1, 4})
    for (int offscreen = 0; offscreen < 2; ++offscreen) {
        WorldTextFrame f;
        f.camera = true;
        f.sceneThroughUpscaler = upscaler != 0 || frameGen != 0;
        f.waterInOwnPass = msaa > 1 ? offscreen == 0 : true;
        f.namesPipelineForWaterPass = f.waterInOwnPass;
        const NameByLiquid by = nameByLiquid(true, traced ? water_sheet::alpha(river, 3.0f, 0.57f, 36.0f) : -1.0f);
        const WorldTextPlace place = by.beforeLiquid ? worldTextPlaceBeforeLiquid(f) : worldTextPlace(f);
        CHECK(place != WorldTextPlace::None);
        // Under traced water only ever after it: never overwritten.
        if (traced) CHECK_FALSE(by.beforeLiquid);
        CHECK(by.opacity > 0.0f);
        const bool copiedWithWater = f.waterInOwnPass && f.namesPipelineForWaterPass;
        if (place == WorldTextPlace::Scene) CHECK_FALSE(copiedWithWater);
    }

    // Asked of the water there: traced, water or ocean, not a building's
    // interior water, from above.
    const std::string w = wowee::test::slurp("src/rendering/water_renderer.cpp");
    const size_t fn = w.find("std::optional<float> WaterRenderer::tracedSheetCover(");
    REQUIRE(fn != std::string::npos);
    CHECK(w.find("const WaterSurface* over = tracedSurfaceOver(point, eye, level);", fn) != std::string::npos);
    const size_t over = w.find("const WaterSurface* WaterRenderer::tracedSurfaceOver(");
    REQUIRE(over != std::string::npos);
    CHECK(w.find("if (!rtWaterDrawn()) return nullptr;", over) != std::string::npos);
    CHECK(w.find("if (basicType >= 2 || (over->wmoId != 0 && over->wmoInterior)) return nullptr;", over) !=
          std::string::npos);
    CHECK(w.find("if (eye.z <= level) return nullptr;", over) != std::string::npos);
    CHECK(w.find("return water_sheet::alpha(m, level - point.z, NdotV, dist);", fn) != std::string::npos);
    const std::string r = wowee::test::slurp("src/rendering/renderer.cpp");
    CHECK(r.find("return nameByLiquid(true, cover ? *cover : -1.0f);") != std::string::npos);
    // And the interface draws it with that much of itself, outline included.
    const std::string n = wowee::test::slurp("src/ui/game_screen_names.cpp");
    CHECK(n.find(".color = shown,") != std::string::npos);
    CHECK(n.find("const ImU32 shadow = IM_COL32(0, 0, 0, (job.color >> IM_COL32_A_SHIFT) & 0xFF);") != std::string::npos);
}
