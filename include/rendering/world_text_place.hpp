#pragma once

// Where the names over heads are drawn in a frame: one place, or none.
//
// Three places can draw them - the scene's pass (with the selection circle),
// the water's own pass just before the water, and over the upscaler's output -
// and each frame must draw them in exactly one. The renderer asks this one
// function at every place, so the condition that takes the names out of one
// place is the condition that puts them in another.

namespace wowee::rendering {

enum class WorldTextPlace {
    None,          ///< no camera, or the volumetric light's debug view
    Scene,         ///< the scene's pass, after its geometry
    WaterPass,     ///< the water's own pass, after the copy the water reads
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

[[nodiscard]] constexpr WorldTextPlace worldTextPlace(const WorldTextFrame& f) {
    if (!f.camera || f.volumetricLightDebugView) return WorldTextPlace::None;
    if (f.sceneThroughUpscaler) return WorldTextPlace::AfterUpscale;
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
