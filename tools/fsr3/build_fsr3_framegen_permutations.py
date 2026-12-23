#!/usr/bin/env python3
"""Rebuilds the SPIR-V permutation headers of AMD's FSR 3 frame generation.

    python tools/fsr3/build_fsr3_framegen_permutations.py [--dxc PATH] [--jobs N]

The frame interpolation and optical flow passes of AMD's FSR SDK 2.4.0, as
build_fsr3_permutations.py builds the upscaler's: the headers it writes to
third_party/fsr3/permutations/vk are committed, and neither the build nor the
CI runs this. It needs DXC with SPIR-V support (1.10.2611 was used) and
SPIRV-Tools (spirv-opt, spirv-val); both are build tools only.

Only the permutations WoWee asks for are built (ONLY below, and
third_party/fsr3/compat/ffx_wowee_fsr3_framegen_permutation_set.h, which the
frame generation checks its context flags against at compile time): motion
vectors at the render size without the jitter, reversed depth, tone-mapped
colour. The frame generation swap chain's own two shaders come compiled with
the SDK.
"""

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_fsr3_permutations as upscaler  # noqa: E402  (BASE_ARGS, VARIANTS)

ROOT = Path(__file__).resolve().parents[2]
KIT = ROOT / "third_party" / "fsr3" / "Kits" / "FidelityFX"
OUT = ROOT / "third_party" / "fsr3" / "permutations" / "vk"
COMPILER = Path(__file__).resolve().parent / "ffx_sc.py"
SHADERS = KIT / "framegeneration" / "fsr3" / "internal" / "shaders"

EFFECTS = [
    {
        "prefix": "ffx_frameinterpolation_",
        "passes": [
            "reconstruct_and_dilate",
            "disocclusion_mask",
            "reconstruct_previous_depth",
            "setup",
            "game_motion_vector_field",
            "optical_flow_vector_field",
            "",  # ffx_frameinterpolation_pass
            "compute_game_vector_field_inpainting_pyramid",
            "compute_inpainting_pyramid",
            "inpainting",
            "debug_view",
        ],
        "options": [
            "FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS",
            "FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS",
            "FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH",
        ],
        # Motion vectors at the render size, without the jitter; reversed depth.
        "only": {
            "FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS": "1",
            "FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS": "0",
            "FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH": "1",
        },
    },
    {
        "prefix": "ffx_opticalflow_",
        "passes": [
            "compute_luminance_pyramid",
            "compute_optical_flow_advanced_pass_v5",
            "compute_scd_divergence",
            "filter_optical_flow_pass_v5",
            "generate_scd_histogram",
            "prepare_luma",
            "scale_optical_flow_advanced_pass_v5",
        ],
        "options": ["FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT"],
        # The swap chain's colour is tone-mapped.
        "only": {"FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT": "0"},
    },
]


def shader_name(prefix: str, pass_name: str) -> str:
    """The SDK's file and header name of a pass: most end in _pass, the
    optical flow's v5 passes carry it inside their names, and the frame
    interpolation pass itself is ffx_frameinterpolation_pass."""
    if not pass_name:
        return prefix + "pass"
    if pass_name.endswith("_v5"):
        return prefix + pass_name
    return f"{prefix}{pass_name}_pass"


def write_permutation_set(path: Path) -> None:
    lines = [
        "// Written by tools/fsr3/build_fsr3_framegen_permutations.py: the option",
        "// values the committed frame generation permutations were built for. A",
        "// key outside them points at the wrong shader, so the frame generation",
        "// holds its flags to these.",
        "#pragma once",
        "",
    ]
    for effect in EFFECTS:
        for name in effect["options"]:
            if name in effect["only"]:
                short = name.replace("FFX_", "").replace("_OPTION", "")
                lines.append(f"#define WOWEE_FSR3_ONLY_{short} {effect['only'][name]}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dxc", default=os.environ.get("DXC"), help="dxc with SPIR-V support (or set DXC)")
    parser.add_argument("--jobs", type=int, default=5, help="DXC processes at once (default 5)")
    parser.add_argument("--spirv-tools", default=os.environ.get("SPIRV_TOOLS"),
                        help="folder with spirv-opt and spirv-val (or set SPIRV_TOOLS; else found on PATH)")
    parser.add_argument("--out", default=str(OUT), help="output directory (the upscaler's headers stay)")
    args = parser.parse_args()
    if not args.dxc or not Path(args.dxc).is_file():
        print("DXC not found: pass --dxc or set DXC", file=sys.stderr)
        return 1
    tools = args.spirv_tools or (os.path.dirname(shutil.which("spirv-opt") or "") or None)
    if not tools or not (Path(tools) / ("spirv-opt" + (".exe" if os.name == "nt" else ""))).is_file():
        print("SPIRV-Tools not found: pass --spirv-tools or set SPIRV_TOOLS", file=sys.stderr)
        return 1

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for effect in EFFECTS:
        for old in out.glob(effect["prefix"] + "*"):
            old.unlink()

    includes = [
        "-I", str(KIT / "api" / "internal" / "gpu"),
        "-I", str(KIT / "framegeneration" / "fsr3" / "include" / "gpu"),
    ]
    count = 0
    for effect in EFFECTS:
        perm_args = [f"-D{name}={{0,1}}" for name in effect["options"]]
        only_args = [f"-only={name}={value}" for name, value in effect["only"].items()]
        # Storage images without a declared format, as the upscaler's
        # (build_fsr3_permutations.py says why).
        only_args.append(f"-unformat-storage-images={tools}")
        for pass_name in effect["passes"]:
            base = shader_name(effect["prefix"], pass_name)
            source = SHADERS / f"{base}.hlsl"
            for suffix, variant in upscaler.VARIANTS.items():
                name = f"{base}{suffix}"
                cmd = [sys.executable, "-I", str(COMPILER), f"-dxc={args.dxc}", f"-num-threads={args.jobs}",
                       f"-name={name}", f"-output={out}", *upscaler.BASE_ARGS, *variant, *perm_args,
                       *only_args, *includes, str(source)]
                if subprocess.run(cmd).returncode != 0:
                    print(f"failed: {name}", file=sys.stderr)
                    return 1
                count += 1

    write_permutation_set(ROOT / "third_party" / "fsr3" / "compat" / "ffx_wowee_fsr3_framegen_permutation_set.h")
    print(f"{count} shaders written to {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
