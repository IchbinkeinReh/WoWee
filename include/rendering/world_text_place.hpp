#pragma once

// Where the names over heads are drawn in a frame: each half in one place, or none.
//
// Three places can draw them - the scene's pass, the water's own pass, and
// over the upscaler's output - and each frame must draw each name in exactly
// one, before the liquid or after it (WorldTextSide). The renderer asks these
// functions at every place, so the condition that takes the names out of one
// place is the condition that puts them in another.

namespace wowee::rendering {

enum class WorldTextPlace {
    None,          ///< no camera, or the volumetric light's debug view
    Scene,         ///< the scene's pass, around the water there
    WaterPass,     ///< the water's own pass, after the copy the water reads, around the water
    AfterUpscale,  ///< over a temporal upscaler's output (or before FXAA on its plain path)
};

struct WorldTextFrame {
    bool camera = false;
    bool volumetricLightDebugView = false;
    /// The scene passes through the temporal path (an upscaler or frame
    /// generation): PostProcessPipeline::scenePassesThroughUpscaler.
    bool sceneThroughUpscaler = false;
    /// The water draws in a pass of its own after the scene's has ended
    /// (Renderer::waterDrawsInContinuePass) - the pass whose start takes the
    /// copy of the scene the water reads.
    bool waterInOwnPass = false;
    /// The names' pipeline is built for that pass (WorldTextRenderer::drawsInWaterPass).
    bool namesPipelineForWaterPass = false;
};

/// Where the half after the liquid is drawn.
[[nodiscard]] constexpr WorldTextPlace worldTextPlace(const WorldTextFrame& f) {
    if (!f.camera || f.volumetricLightDebugView) return WorldTextPlace::None;
    if (f.sceneThroughUpscaler) return WorldTextPlace::AfterUpscale;
    if (f.waterInOwnPass && f.namesPipelineForWaterPass) return WorldTextPlace::WaterPass;
    return WorldTextPlace::Scene;
}

/// The two halves of the names, by the liquid: the client draws a unit's name
/// with its model, in the model pass before the liquid when the model's
/// bounding sphere is wholly below the liquid's plane and the camera is not in
/// a liquid, and in the pass after it otherwise (with the camera in the liquid
/// the liquid goes first). The liquid tests depth and writes none, the names
/// test and write it.
enum class WorldTextSide {
    BeforeLiquid,  ///< a wholly submerged unit's, the camera out of the liquid: under the sheet
    AfterLiquid,   ///< every other: over it, even seen from below
};

/// Whether a unit's name goes before the liquid: its bounding sphere
/// (`centreZ`, `radius`) wholly below the surface over it (`level`, when
/// `liquidOver`), the camera out of the liquid. A sphere that only touches the
/// plane is below (the client keeps it above only for d > -r).
[[nodiscard]] constexpr bool worldTextBeforeLiquid(bool cameraInLiquid, bool liquidOver, float level, float centreZ,
                                                   float radius) {
    return !cameraInLiquid && liquidOver && centreZ - level <= -radius;
}

/// What becomes of a name by the liquid: drawn before it, or after it and
/// with how much of itself. Under the untraced sheet a submerged unit's name
/// is drawn before it and the sheet blends over it, as the client's. The
/// traced water writes its colour whole over what was drawn before it, so
/// there the name is drawn after it, unbent, keeping what the untraced sheet
/// would leave of it: 1 - its alpha there (water_sheet::alpha), the traced
/// water's own colour coming through for the rest.
struct NameByLiquid {
    bool beforeLiquid = false;
    float opacity = 1.0f;
};
/// `submerged`: worldTextBeforeLiquid. `tracedCover`: the untraced sheet's
/// alpha over the name where the traced water is drawn instead
/// (WaterRenderer::tracedSheetCover), negative where it is not.
[[nodiscard]] constexpr NameByLiquid nameByLiquid(bool submerged, float tracedCover) {
    if (!submerged) return {};
    if (tracedCover >= 0.0f) return {false, 1.0f - (tracedCover > 1.0f ? 1.0f : tracedCover)};
    return {true, 1.0f};
}

/// Where the half before the liquid is drawn: just before the liquid, after
/// the copy of the scene it reads - in the water's own pass where it has one,
/// in the scene's otherwise - and in the scene also while an upscaler takes
/// the rest over its output, the sheet over them going through it with them.
[[nodiscard]] constexpr WorldTextPlace worldTextPlaceBeforeLiquid(const WorldTextFrame& f) {
    if (!f.camera || f.volumetricLightDebugView) return WorldTextPlace::None;
    if (f.waterInOwnPass && f.namesPipelineForWaterPass) return WorldTextPlace::WaterPass;
    return WorldTextPlace::Scene;
}

/// Whether text laid out in interface frame `textFrame` may be drawn now,
/// `frameCount` being the interface's frame count (ImGui::GetFrameCount).
/// The scene's pass is recorded before the interface lays out this frame's
/// text, so it draws the last frame's. The water's pass and the after-upscale
/// draw come after the layout in the threaded frame (Application: the world is
/// finished after the interface), so they take this frame's; the water's pass
/// also runs before the layout where the world is finished at once
/// (Renderer::endFrame's fallback, the inline path), and takes the last
/// frame's there. Taking only the last frame's in the water's pass drew no
/// names at all in the threaded frame.
enum class WorldTextWhen { BeforeLayout, AfterLayout, Either };
[[nodiscard]] constexpr bool worldTextFrameUsable(int textFrame, int frameCount, WorldTextWhen when) {
    switch (when) {
        case WorldTextWhen::BeforeLayout: return textFrame == frameCount - 1;
        case WorldTextWhen::AfterLayout: return textFrame == frameCount;
        case WorldTextWhen::Either: return textFrame == frameCount || textFrame == frameCount - 1;
    }
    return false;
}

}  // namespace wowee::rendering
