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
