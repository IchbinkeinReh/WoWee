#pragma once

// A doodad in its fade, drawn whole in the transparent pass (drawnFaded):
// how its opaque and alpha key layers are blended.
//
// The client keys a faded model's alpha key batch as it keys an opaque one.
// The reference is 224/255 of the batch's alpha, and the alpha the batch
// outputs is the texture's times that same alpha, so the texels
// kept are the texture's over 224/255 at any fade. It then blends what it kept
// by that alpha (alpha blend for opaque and alpha key). A kept leaf is nearly solid, times the fade.
//
// Here the opaque pass keeps a leaf by its sharpened key (m2.frag): that alpha
// goes to alpha-to-coverage on the cutout pipeline. With MSAA it gives a
// coverage ramp at the edge; with one sample it gives whatever coverage that
// sample count gives. The faded pipeline does the same, but with one sample
// it uses no alpha-to-coverage (the driver dithered it over neighbouring
// pixels) and cuts the key where its ramp crosses half (kHardKey):
//   - the shader outputs the same alpha as the opaque pass, so the coverage
//     is the opaque pass's at every sample count, by the same hardware rule;
//   - the blend weighs what is covered by the fade, a blend constant set per
//     draw (src CONSTANT_ALPHA, dst ONE_MINUS_CONSTANT_ALPHA).
// At a fade of 1 the picture is the opaque pass's. Below that, the same crown
// is paler. Before this, the sharpened ramp went into the blend itself:
// every thin fragment of the ramp, which the opaque pass draws solid with one
// sample, was drawn nearly clear, and kept writing depth. The crown was full
// of holes through the whole band and closed at once when the band ended.
//
// The client writes depth for these batches unless the material says not to
// (material flag 0x10), and lays no depth first: a depth-only copy of a
// batch is made only for an instance flagged 0x40.
// So, as there, the leaves of one batch drawn later are hidden behind the
// ones drawn first where they overlap.

#include <algorithm>

namespace wowee::rendering::m2_fade_blend {

/// The alpha a faded batch's fragment outputs: the opaque pass's, from which
/// alpha-to-coverage takes its coverage. The sharpened key for an alpha key
/// batch, solid for an opaque one.
inline float fragmentAlpha(bool alphaKey, float sharpenedKey) {
    return alphaKey ? std::clamp(sharpenedKey, 0.0f, 1.0f) : 1.0f;
}

/// The blend constant a faded batch is drawn with: the instance's fade.
inline float blendConstant(float instanceFade) {
    return std::clamp(instanceFade, 0.0f, 1.0f);
}

/// One covered sample of the faded batch over what was there.
inline float blendSample(float src, float dst, float constant) {
    return src * constant + dst * (1.0f - constant);
}

}  // namespace wowee::rendering::m2_fade_blend
