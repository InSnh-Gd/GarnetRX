#!/bin/bash
set -euo pipefail
export LC_ALL=C
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired
[ "$#" -eq 1 ] && [ -n "$1" ] || dep_fail 'usage: fetch-deps.sh OUT_DIR'
dep_load_lock "$repo/deps/deps.lock"
out=$(dep_output "$1" "$repo")
mkdir -p "$out"

fetch() {
    local dir="$out/$1" url=$2 pin=$3
    [ ! -L "$dir" ] || dep_fail "checkout path is a symlink: $dir"
    dir=$(dep_output "$dir" "$repo")
    if [ ! -e "$dir" ]; then
        git init -q --template= "$dir"
        git -C "$dir" -c protocol.allow=never -c protocol.https.allow=always -c protocol.file.allow=always \
            fetch -q --depth 1 --no-tags -- "$url" "$pin"
        git -C "$dir" checkout -q --detach FETCH_HEAD
    fi
    dep_checkout "$dir" "$pin"
}

fetch mesa "${GARNET_MESA_FETCH_URL:-$MESA_REPO}" "$MESA_COMMIT"
fetch metal2vulkan "${GARNET_M2V_FETCH_URL:-$M2V_REPO}" "$M2V_COMMIT"
printf 'GARNET_MESA_SRC=%q\nGARNET_M2V_SRC=%q\n' "$out/mesa" "$out/metal2vulkan"
if [ -n "${NATIVEMETAL_AMD_COMMIT:-}" ]; then
    fetch NativeMetal-AMD "${GARNET_NATIVEMETAL_FETCH_URL:-$NATIVEMETAL_AMD_REPO}" "$NATIVEMETAL_AMD_COMMIT"
    printf 'GARNET_NATIVEMETAL_SRC=%q\n' "$out/NativeMetal-AMD"
fi
if [ -n "${VULKAN_LOADER_COMMIT:-}" ]; then
    fetch vulkan-loader "${GARNET_VULKAN_LOADER_FETCH_URL:-$VULKAN_LOADER_REPO}" "$VULKAN_LOADER_COMMIT"
    printf 'GARNET_VULKAN_LOADER_SRC=%q\n' "$out/vulkan-loader"
fi
# LLVM is about 3 GB on disk; GARNET_FETCH_CLSPV=0 leaves the OpenCL compiler out.
if [ -n "${CLSPV_COMMIT:-}" ] && [ "${GARNET_FETCH_CLSPV:-1}" = 1 ]; then
    fetch clspv "${GARNET_CLSPV_FETCH_URL:-$CLSPV_REPO}" "$CLSPV_COMMIT"
    mkdir -p "$out/clspv/third_party" # where clspv expects them, and ignored by its Git
    fetch clspv/third_party/llvm "${GARNET_CLSPV_LLVM_FETCH_URL:-$CLSPV_LLVM_REPO}" "$CLSPV_LLVM_COMMIT"
    fetch clspv/third_party/SPIRV-Headers "${GARNET_CLSPV_SPIRV_HEADERS_FETCH_URL:-$CLSPV_SPIRV_HEADERS_REPO}" \
        "$CLSPV_SPIRV_HEADERS_COMMIT"
    printf 'GARNET_CLSPV_SRC=%q\n' "$out/clspv"
fi
