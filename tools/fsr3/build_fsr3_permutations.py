#!/usr/bin/env python3
"""Rebuilds the SPIR-V permutation headers of AMD's FSR 3.1 upscaler.

    python tools/fsr3/build_fsr3_permutations.py [--dxc PATH] [--jobs N]

The headers in third_party/fsr3/permutations/vk are committed: the CI and
normal builds never run this. It needs DXC with SPIR-V support (1.10.2611
was used), from --dxc or the DXC environment variable, and SPIRV-Tools
(spirv-opt, spirv-val) from --spirv-tools, SPIRV_TOOLS or PATH; both are
build tools only and not part of the repository.

Only the permutations WoWee asks for are built (see ONLY below and
third_party/fsr3/compat/ffx_wowee_fsr3_permutation_set.h, which the
upscaler checks its context flags against at compile time). The key keeps
every option, so the SDK's lookup code stays as AMD wrote it; a key outside
the set points at permutation 0 and is never asked for.
"""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KIT = ROOT / "third_party" / "fsr3" / "Kits" / "FidelityFX"
OUT = ROOT / "third_party" / "fsr3" / "permutations" / "vk"
COMPILER = Path(__file__).resolve().parent / "ffx_sc.py"

PASSES = [
    "autogen_reactive",
    "accumulate",
    "luma_pyramid",
    "prepare_reactivity",
    "prepare_inputs",
    "shading_change",
    "rcas",
    "shading_change_pyramid",
    "luma_instability",
    "debug_view",
]

OPTIONS = [
    "FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE",
    "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT",
    "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS",
    "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS",
    "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH",
    "FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING",
]

# WoWee's inputs: tone-mapped colour, motion vectors at the render size
# without the jitter, reversed depth. The Lanczos table and the sharpening
# stay open: the first depends on the GPU, the second on the setting.
ONLY = {
    "FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT": "0",
    "FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS": "1",
    "FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS": "0",
    "FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH": "1",
}

BASE_ARGS = [
    "-reflection",
    "-E", "CS",
    "-Wno-for-redefinition",
    "-Wno-ambig-lit-shift",
    "-DFFX_GPU=1",
    "-DFFX_HLSL=1",
    "-DFFX_IMPLICIT_SHADER_REGISTER_BINDING_HLSL=0",
    # The two pyramid passes (SPD) reduce through shared memory, not quad
    # reads: DXC gives a compute shader with quad reads the
    # DerivativeGroupLinear mode, which needs VK_KHR_compute_shader_derivatives
    # on the device. Same result, one Vulkan 1.1 device can run.
    "-DFFX_SPD_NO_WAVE_OPERATIONS",
    # The Vulkan backend lays a pipeline out by the reflected bindings:
    # each kind of register gets a range of its own, samplers from 320
    # (its SAMPLER_BINDING_SHIFT).
    "-fvk-t-shift", "0", "0",
    "-fvk-u-shift", "128", "0",
    "-fvk-b-shift", "256", "0",
    "-fvk-s-shift", "320", "0",
]

VARIANTS = {
    "": ["-T", "cs_6_2", "-DFFX_HLSL_SM=62", "-DFFX_HALF=0"],
    "_wave64": ["-T", "cs_6_6", "-DFFX_HLSL_SM=66", "-DFFX_HALF=0", "-DFFX_PREFER_WAVE64=[WaveSize(64)]"],
    "_16bit": ["-T", "cs_6_2", "-DFFX_HLSL_SM=62", "-DFFX_HALF=1", "-enable-16bit-types"],
    "_wave64_16bit": ["-T", "cs_6_6", "-DFFX_HLSL_SM=66", "-DFFX_HALF=1", "-enable-16bit-types",
                      "-DFFX_PREFER_WAVE64=[WaveSize(64)]"],
}


def write_permutation_set(path: Path) -> None:
    lines = [
        "// Written by tools/fsr3/build_fsr3_permutations.py: the option values",
        "// the committed FSR 3.1 permutations were built for. A key outside them",
        "// points at the wrong shader, so the upscaler holds its flags to these.",
        "#pragma once",
        "",
    ]
    for name in OPTIONS:
        if name in ONLY:
            short = name.replace("FFX_FSR3UPSCALER_OPTION_", "")
            lines.append(f"#define WOWEE_FSR3_ONLY_{short} {ONLY[name]}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dxc", default=os.environ.get("DXC"), help="dxc with SPIR-V support (or set DXC)")
    parser.add_argument("--jobs", type=int, default=5, help="DXC processes at once (default 5)")
    parser.add_argument("--spirv-tools", default=os.environ.get("SPIRV_TOOLS"),
                        help="folder with spirv-opt and spirv-val (or set SPIRV_TOOLS; else found on PATH)")
    parser.add_argument("--out", default=str(OUT), help="output directory")
    args = parser.parse_args()
    if not args.dxc or not Path(args.dxc).is_file():
        print("DXC not found: pass --dxc or set DXC", file=sys.stderr)
        return 1
    tools = args.spirv_tools or (os.path.dirname(shutil.which("spirv-opt") or "") or None)
    if not tools or not (Path(tools) / ("spirv-opt" + (".exe" if os.name == "nt" else ""))).is_file():
        print("SPIRV-Tools not found: pass --spirv-tools or set SPIRV_TOOLS", file=sys.stderr)
        return 1

    out = Path(args.out)
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)

    includes = [
        "-I", str(KIT / "api" / "internal" / "gpu"),
        "-I", str(KIT / "upscalers" / "fsr3" / "include" / "gpu"),
    ]
    perm_args = [f"-D{name}={{0,1}}" for name in OPTIONS]
    only_args = [f"-only={name}={value}" for name, value in ONLY.items()]
    # Storage images without a declared format (ffx_sc.py's
    # unformat_storage_images): the HLSL types them by what a texel holds in
    # the shader (float2), which DXC turns into a format (Rg32f) that need not
    # match the image (R16G16_SFLOAT), and every load and store through it
    # would be undefined. Needs the device's shaderStorageImageReadWithoutFormat
    # and ...WriteWithoutFormat (Fsr3Upscaler asks for both).
    only_args.append(f"-unformat-storage-images={tools}")
    shaders = KIT / "upscalers" / "fsr3" / "internal" / "shaders"

    for pass_name in PASSES:
        source = shaders / f"ffx_fsr3upscaler_{pass_name}_pass.hlsl"
        for suffix, variant in VARIANTS.items():
            name = f"ffx_fsr3upscaler_{pass_name}_pass{suffix}"
            cmd = [sys.executable, "-I", str(COMPILER), f"-dxc={args.dxc}", f"-num-threads={args.jobs}",
                   f"-name={name}", f"-output={out}", *BASE_ARGS, *variant, *perm_args, *only_args,
                   *includes, str(source)]
            if subprocess.run(cmd).returncode != 0:
                print(f"failed: {name}", file=sys.stderr)
                return 1

    write_permutation_set(ROOT / "third_party" / "fsr3" / "compat" / "ffx_wowee_fsr3_permutation_set.h")
    total = sum(f.stat().st_size for f in out.iterdir())
    print(f"{len(list(out.iterdir()))} files, {total / (1 << 20):.1f} MiB in {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
