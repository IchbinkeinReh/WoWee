## AMD FSR 3.1 upscaler (FidelityFX SDK 2.4.0)

The FSR 3.1.6 upscaler and the Vulkan backend from AMD's FidelityFX SDK
v2.4.0, MIT licensed (`license.md`, `3rdpartynotice.md`). The CMake target is
`wowee_fsr3_upscaler`; `src/rendering/fsr3_upscaler.cpp` drives it.

- `Kits/FidelityFX/` - AMD's files, unchanged, at their SDK paths: the
  upscaler (`upscalers/fsr3`, without the FSR 2 and provider files), its HLSL
  shaders, `backend/vk`, and the parts of `api/` they include. Each file
  matches the git hash in the SDK's manifest.
- `compat/` - WoWee's: what the SDK leaves out (`git_hash_branch.h`, a
  `miniz.h` stand-in - the blobs here are not compressed - and the external
  provider type of `ffx_provider.h`), and the MSVC functions it assumes
  (`ffx_wowee_compat.h`, included ahead of each source).
  `ffx_wowee_fsr3_permutation_set.h` is written by the script below.
- `permutations/vk/` - the SPIR-V shader permutations, generated.

The SDK's provider layer (`ffx_api.cpp`) is left out: it needs AMD's
non-public provider registry. WoWee calls the upscaler's own functions
(`ffxFsr3UpscalerContextCreate` and the rest).

### Rebuilding the permutations

    python tools/fsr3/build_fsr3_permutations.py --dxc <dxc with SPIR-V>

DXC 1.10.2611 was used; it is a build tool and not part of the repository.
The script drives `tools/fsr3/ffx_sc.py` (from the FidelityFX-SDK fork's
Linux port of AMD's shader compiler, with the changes listed at its top)
and builds only the permutations WoWee asks for: tone-mapped colour, motion
vectors at the render size without the jitter, reversed depth.
