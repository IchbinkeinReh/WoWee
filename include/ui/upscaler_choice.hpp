#pragma once

// The "upscaler" setting's stored values, and how a saved file is read into
// one (SettingsPanel, GameScreen::loadSettings). Header-only, so the tests
// check the same code the client runs.

namespace wowee {
namespace ui {

/// Stored by index, so a value once given keeps its meaning (SettingDesc::choices).
/// kUpscalerFsr runs FSR 3.1. 3 was FSR 1, kept for the phones' reduced
/// render resolution until FSR 3.1 had been seen running; it is gone, and a
/// saved 3 is read as kUpscalerFsr.
inline constexpr int kUpscalerOff = 0;
inline constexpr int kUpscalerFsr = 1;
inline constexpr int kUpscalerXess = 2;
inline constexpr int kUpscalerChoices = 3;
inline constexpr int kUpscalerRetiredFsr1 = 3;

/// The upscaler a saved file asks for, each value -1 where the file does not
/// have that key. Its own "upscaler" wins, a retired FSR 1 read as FSR 3.1.
/// Only a file without one is read by the keys before it: upscaling_mode 1
/// (FSR 1) and 2 (FSR 2.2) are both the FSR entry now, as is the oldest
/// files' fsr=1 - so the old upscaling_mode=2 is never taken for the new
/// XeSS, which only the upscaler key can name.
constexpr int upscalerFromSaved(int upscaler, int legacyUpscalingMode, int legacyFsr) {
    if (upscaler == kUpscalerRetiredFsr1) return kUpscalerFsr;
    if (upscaler >= 0) return upscaler < kUpscalerChoices ? upscaler : kUpscalerOff;
    if (legacyUpscalingMode == 1 || legacyUpscalingMode == 2) return kUpscalerFsr;
    if (legacyUpscalingMode <= 0 && legacyFsr > 0) return kUpscalerFsr;
    return kUpscalerOff;
}

}  // namespace ui
}  // namespace wowee
