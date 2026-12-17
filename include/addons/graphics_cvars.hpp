#pragma once

#include <string_view>

namespace wowee::addons {

/// The CVars whose value is part of WoWee's picture: the gx* family (window,
/// resolution, vsync, multisampling...) and the ones bound to a graphics
/// setting or a renderer switch - view distance, ground clutter, particle and
/// weather density, environment detail, texture filtering, specular and the
/// full-screen glow - and the graphics rows kept on a CVar of their own
/// (shadow quality, the death effect). WoWee's own settings own all of them
/// (T696): they are not taken from the WTF files
/// (Config.wtf, RunOnce), and the stored CVars replayed at start do not set
/// them over settings.cfg. `lowerName` is lower case, as the store keeps it.
[[nodiscard]] inline bool cvarDrivesGraphicsSetting(std::string_view lowerName) {
    if (lowerName.substr(0, 2) == "gx") return true;
    constexpr std::string_view kGraphics[] = {
        "farclip",          "groundeffectdensity", "groundeffectdist",     "particledensity",
        "weatherdensity",   "environmentdetail",   "texturefilteringmode", "specular",
        "ffxglow",          "extshadowquality",    "ffxdeath",
    };
    for (std::string_view name : kGraphics)
        if (lowerName == name) return true;
    return false;
}

}  // namespace wowee::addons
