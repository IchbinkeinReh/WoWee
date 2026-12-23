## AMD FSR 3.1 upscaler (FidelityFX SDK 2.4.0)

The FSR 3.1.6 upscaler and the Vulkan backend from AMD's FidelityFX SDK
v2.4.0, MIT licensed (`license.md`, `3rdpartynotice.md`). The CMake target is
`wowee_fsr3_upscaler`; `src/rendering/fsr3_upscaler.cpp` drives it.

- `Kits/FidelityFX/` - AMD's files at their SDK paths, unchanged but for two
  lines marked WoWee (`__declspec` and the context size outside Windows): the
  upscaler (`upscalers/fsr3`, without the FSR 2 and provider files), its HLSL
  shaders, `backend/vk`, and the parts of `api/` they include. Every
  other file matches the git hash in the SDK's manifest.
- `compat/` - WoWee's: what the SDK leaves out (`git_hash_branch.h`, a
  `miniz.h` stand-in - the blobs here are not compressed - and the external
  provider type of `ffx_provider.h`), and the MSVC functions it assumes
  (`ffx_wowee_compat.h`, included ahead of each source).
  `ffx_wowee_fsr3_permutation_set.h` is written by the script below.
- `permutations/vk/` - the SPIR-V shader permutations, generated.

The SDK's provider layer (`ffx_api.cpp`) is left out: it needs AMD's
non-public provider registry. WoWee calls the upscaler's own functions
(`ffxFsr3UpscalerContextCreate` and the rest), and so makes the three
images the provider layer would share with it (dilated depth and motion,
the previous frame's nearest depth): `Fsr3Upscaler` in
`src/rendering/fsr3_upscaler.cpp`.

### Rebuilding the permutations

    python tools/fsr3/build_fsr3_permutations.py --dxc <dxc with SPIR-V> --spirv-tools <dir>

DXC 1.10.2611 and SPIRV-Tools 2026.4 (spirv-opt, spirv-val; MSYS2's
mingw-w64-x86_64-spirv-tools) were used; both are build tools and not part
of the repository. Two things differ from AMD's own build:

- The pyramid passes reduce through shared memory, not quad reads
  (`FFX_SPD_NO_WAVE_OPERATIONS`): DXC gives a compute shader with quad
  reads a mode that needs VK_KHR_compute_shader_derivatives.
- Storage images carry no format, except those an atomic reaches. DXC
  derives a storage image's format from the texel type in the HLSL
  (`float2` becomes Rg32f), which is not the format of the image FSR 3.1
  makes (R16G16_SFLOAT), and every access through such a mismatch is
  undefined. The shaders therefore need shaderStorageImageReadWithoutFormat
  and shaderStorageImageWriteWithoutFormat; without them `Fsr3Upscaler`
  does not start and the picture is scaled plainly. Every module is
  checked with spirv-val.

The script drives `tools/fsr3/ffx_sc.py` (from the FidelityFX-SDK fork's
Linux port of AMD's shader compiler, with the changes listed at its top)
and builds only the permutations WoWee asks for: tone-mapped colour, motion
vectors at the render size without the jitter, reversed depth.

## AMD FSR 3 frame generation (FidelityFX SDK 2.4.0, Windows)

From the same SDK, MIT licensed: frame interpolation, optical flow and the
Vulkan frame generation swap chain. Its sources go into
`wowee_fsr3_upscaler` on Windows only (the swap chain uses Windows' threads
and events), the backend built with `FFX_FRAMEGENERATION` for the swap
chain's hooks; `wowee_fsr3_framegen` names it; `src/rendering/frame_generation.cpp` drives it, and is a
stub that says so elsewhere.

- `Kits/FidelityFX/framegeneration/` - AMD's files at their SDK paths
  (without the DX12 ones), unchanged but for the lines marked WoWee: the
  wait callback's cast in `FrameInterpolationSwapchainVK.cpp`; `ULL` for
  MSVC's `ui64` in the two providers' ids; in
  `FrameInterpolationSwapchainVK_UiComposition.cpp` a line width of 1 and
  `ffxWoweeReleaseUiComposition`, which frees its pipelines while their
  device stands (AMD's freed them on the next device, after a device loss,
  on the destroyed one); and the interpolation's output written with four
  components in `ffx_frameinterpolation_callbacks_hlsl.h`. Beside them, from `api/`:
  `internal/ffx_query_fallback.cpp`, `include/vk/ffx_api_vk.hpp`; and from
  `upscalers/fsr3/include/gpu/` the FSR 2 and 3 resource headers the frame
  generation shaders include.
- `framegeneration/internal/ffx_framegeneration_internal.h` - WoWee's: the
  two version structs the SDK's own copy shares with its DX12 swap chain.
- `compat/ffx_wowee_api.cpp` - WoWee's: `ffxCreateContext`, `ffxConfigure`,
  `ffxQuery`, `ffxDispatch` and `ffxDestroyContext` over the two providers
  here (the frame generation swap chain and frame generation), in place of
  AMD's provider registry (`ffx_api.cpp`, left out as for the upscaler).
- `compat/ffx_wowee_fsr3_framegen_permutation_set.h` and the
  `ffx_frameinterpolation_*` and `ffx_opticalflow_*` headers in
  `permutations/vk/` - generated:

      python tools/fsr3/build_fsr3_framegen_permutations.py --dxc <dxc> --spirv-tools <dir>

  The same tools and storage image treatment as the upscaler's; the
  permutations built are motion vectors at the render size without the
  jitter and reversed depth. The swap chain's own two shaders come compiled
  with the SDK.
