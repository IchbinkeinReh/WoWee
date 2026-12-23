#!/bin/bash
# Builds the two self-contained Windows executables a release offers on their
# own: wowee.exe and wowee_vr.exe, each to be copied alone into an installed
# 3.3.5a client folder (drop-in mode, include/core/dropin.hpp).
#
# Both are linked statically (WOWEE_STATIC_RUNTIME) with the minimal LGPL
# FFmpeg of tools/build-ffmpeg-minimal.sh, and carry this client's own files
# (assets, addons, Data) appended by wowee_pack. They import only Windows' own
# DLLs and vulkan-1.dll, the system's Vulkan loader; this script fails if
# either imports anything else.
#
# Usage (MSYS2 UCRT64 or MINGW64 shell, x86-64, the client's build
# dependencies, StormLib and GNU make installed):
#   tools/ci/build_windows_dropin.sh <output dir>
#
# WOWEE_XESS_SDK_DIR, when set (tools/ci/fetch_xess_sdk.sh), builds XeSS in.
# The two still need no DLL: libxess.dll is loaded only if it lies beside them,
# and goes out in a zip of its own with its licence texts, to be unpacked there.
#
# The compiler is CMake's choice from CC / CXX. WOWEE_DROPIN_LINKER, when set
# (CI sets lld with CC=clang, CXX=clang++), is passed as -fuse-ld=<it> for
# every link; with Clang and LLD the two Release links are ThinLTO, which runs
# on every core, where GCC's full LTO through GNU ld ran mostly on one. With
# it set to lld the script also insists the configure came out Clang with
# ThinLTO, so a build that lost either fails rather than linking slowly.
# FFmpeg is not affected: its configure takes no compiler from CC and builds
# with its own default (gcc).
set -euo pipefail

out=$1
src=$(cd "$(dirname "$0")/../.." && pwd)
work=${WOWEE_DROPIN_WORK:-/tmp/wowee-dropin}
mkdir -p "$work" "$out"

# FFmpeg, from the official release tarball at a pinned hash.
FFMPEG_VERSION=9.0.2
FFMPEG_SHA256=8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e
# The FFmpeg build depends only on its version and the two scripts that
# configure it; a prefix stamped with those is reused as it is (CI restores it
# from a cache), which saves most of the job's time.
ffmpeg_stamp="${FFMPEG_VERSION}-$(cat "$0" "$src/tools/build-ffmpeg-minimal.sh" | sha256sum | cut -c1-16)"
if [ -f "$work/ffmpeg/.wowee-stamp" ] && [ "$(cat "$work/ffmpeg/.wowee-stamp")" = "$ffmpeg_stamp" ]; then
    echo "FFmpeg ${FFMPEG_VERSION}: reusing the build in $work/ffmpeg"
else
    rm -rf "$work/ffmpeg" "$work/ffmpeg-build"
    tarball="$work/ffmpeg-${FFMPEG_VERSION}.tar.xz"
    if [ ! -f "$tarball" ]; then
        curl -fsSL --retry 3 -o "$tarball" "https://ffmpeg.org/releases/ffmpeg-${FFMPEG_VERSION}.tar.xz"
    fi
    echo "${FFMPEG_SHA256}  ${tarball}" | sha256sum -c -
    tar -xf "$tarball" -C "$work"
    bash "$src/tools/build-ffmpeg-minimal.sh" "$work/ffmpeg-${FFMPEG_VERSION}" "$work/ffmpeg" "$work/ffmpeg-build"
    echo "$ffmpeg_stamp" > "$work/ffmpeg/.wowee-stamp"
fi

linker=${WOWEE_DROPIN_LINKER:-}
link_args=()
if [ -n "$linker" ]; then
    link_args=(-DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=$linker"
               -DCMAKE_SHARED_LINKER_FLAGS="-fuse-ld=$linker"
               -DCMAKE_MODULE_LINKER_FLAGS="-fuse-ld=$linker")
fi
xess=${WOWEE_XESS_SDK_DIR:-}
xess_args=()
if [ -n "$xess" ]; then
    xess=$(cygpath -m "$xess")
    xess_args=(-DWOWEE_XESS_SDK_DIR="$xess")
fi
cmake -S "$src" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DWOWEE_STATIC_RUNTIME=ON \
    -DWOWEE_BUILD_TESTS=OFF \
    -DWOWEE_BUILD_VR=ON \
    -DWOWEE_FFMPEG_ROOT="$work/ffmpeg" \
    ${xess_args[@]+"${xess_args[@]}"} \
    ${link_args[@]+"${link_args[@]}"}
if [ -n "$xess" ]; then
    grep -q -- '-DWOWEE_HAS_XESS=1' "$work/build/build.ninja"
fi
if [ "$linker" = lld ]; then
    # The compiler from CC / CXX, the LTO from the LLD flag (CMakeLists.txt,
    # "LTO: on"): a build that lost either would still pass, only slower.
    grep -q 'set(CMAKE_CXX_COMPILER_ID "Clang")' "$work"/build/CMakeFiles/*/CMakeCXXCompiler.cmake
    grep -q -- '-flto=thin' "$work/build/build.ninja"
fi
cmake --build "$work/build" --parallel "$(nproc)" --target wowee_dropin wowee_vr_dropin

# Only Windows' own DLLs and the Vulkan loader. Anything else would have to
# sit beside the exe, which is what these two are not to need.
allowed='^(advapi32|bcrypt|crypt32|gdi32|imm32|kernel32|msvcrt|ole32|oleaut32|setupapi|shell32|user32|version|winmm|ws2_32|vulkan-1|api-ms-win-[a-z0-9-]+|ucrtbase|dwmapi|shlwapi|hid|cfgmgr32|mfplat|mfuuid|uuid|dxgi|d3d11|dbghelp|psapi|iphlpapi|userenv|ntdll|secur32|comdlg32|winhttp|wininet|dnsapi|rpcrt4|powrprof|mf|mfreadwrite|evr|strmiids)\.dll$'
for exe in wowee.exe wowee_vr.exe; do
    f="$work/build/dropin/$exe"
    test -s "$f"
    bad=$(objdump -p "$f" | awk '/DLL Name:/ { print tolower($3) }' | sort -u | grep -Ev "$allowed" || true)
    if [ -n "$bad" ]; then
        echo "$exe imports DLLs that are not Windows' own:" >&2
        echo "$bad" >&2
        exit 1
    fi
    echo "$exe imports: $(objdump -p "$f" | awk '/DLL Name:/ { print $3 }' | sort -u | tr '\n' ' ')"
    cp "$f" "$out/$exe"
done
if [ -n "$xess" ]; then
    # Under the names the installed client has them by (CMakeLists.txt).
    rm -rf "$work/xess"
    mkdir -p "$work/xess"
    cp "$xess/bin/libxess.dll" "$work/xess/libxess.dll"
    cp "$xess/LICENSE.txt" "$work/xess/libxess-LICENSE.txt"
    cp "$xess/third-party-programs.txt" "$work/xess/libxess-third-party-programs.txt"
    zip=$(cd "$out" && pwd)/wowee-dropin-xess.zip
    rm -f "$zip"
    (cd "$work/xess" && cmake -E tar cf "$zip" --format=zip -- \
        libxess.dll libxess-LICENSE.txt libxess-third-party-programs.txt)
fi
ls -l "$out"
