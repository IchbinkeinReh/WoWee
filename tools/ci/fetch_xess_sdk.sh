#!/bin/bash
# Intel's XeSS SDK for the Windows x86-64 release builds, unpacked where
# CMake's WOWEE_XESS_SDK_DIR takes it. Nothing of it is in this repository: it
# comes from Intel's own release, pinned by its hash, and only what the build
# and the packages need is unpacked - the headers, libxess.dll (shipped
# unmodified) and the two licence texts that have to travel with it.
#
# Usage: tools/ci/fetch_xess_sdk.sh <output dir>
set -euo pipefail

XESS_VERSION=3.0.2
XESS_SHA256=88b8a373f30e33f3558a77a93e634f11b8132fc3047ea1a8edeead32b8471990

out=$1
mkdir -p "$out"
cd "$out"
zip="XeSS_SDK_${XESS_VERSION}.zip"
curl -fsSL --retry 5 --retry-all-errors -o "$zip" \
    "https://github.com/intel/xess/releases/download/v${XESS_VERSION}/${zip}"
echo "${XESS_SHA256}  ${zip}" | sha256sum -c -
cmake -E tar xf "$zip" -- inc/xess bin/libxess.dll LICENSE.txt third-party-programs.txt
rm "$zip"
test -s inc/xess/xess_vk.h
test -s bin/libxess.dll
test -s LICENSE.txt
test -s third-party-programs.txt
echo "XeSS SDK ${XESS_VERSION} in $PWD"
