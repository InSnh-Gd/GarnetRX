#!/bin/bash
# Build the clspv compiler that libgarnetopencl.dylib runs to compile OpenCL C, and print its path.
#
# Usage:
#   bash tools/rdna4/build-clspv.sh [CLSPV_SRC] OUT_DIR
#
# CLSPV_SRC (or GARNET_CLSPV_SRC) is the checkout fetch-deps.sh makes, with LLVM and SPIRV-Headers in
# third_party/. This is a full LLVM and Clang build, about 2 GB in OUT_DIR (measured on Linux). A second run
# with the same OUT_DIR only rebuilds what changed.
#
# Environment:
#   JOBS                       Parallel jobs (default: number of CPUs)
#   MACOSX_DEPLOYMENT_TARGET   Minimum macOS target (default: 14.0)
#
# The result is unsigned; build-all.sh signs it. On Linux the script builds a host binary, for testing.
set -euo pipefail

repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
dep_reject_retired

case "$#" in
    1) SRC=${GARNET_CLSPV_SRC:?set GARNET_CLSPV_SRC or pass CLSPV_SRC}; OUT=$1 ;;
    2) SRC=$1; OUT=$2 ;;
    *) dep_fail 'usage: build-clspv.sh [CLSPV_SRC] OUT_DIR' ;;
esac
for tool in cmake ninja patch python3 strip; do
    command -v "$tool" >/dev/null 2>&1 || dep_fail "Required tool not found in PATH: $tool"
done

dep_load_lock "$repo/deps/deps.lock"
[ -n "${CLSPV_COMMIT:-}" ] || dep_fail 'deps/deps.lock is missing CLSPV_COMMIT'
SRC=$(cd "${SRC:?clspv checkout required}" && pwd -P)
dep_checkout "$SRC/third_party/llvm" "$CLSPV_LLVM_COMMIT"
dep_checkout "$SRC/third_party/SPIRV-Headers" "$CLSPV_SPIRV_HEADERS_COMMIT"
dep_checkout "$SRC" "$CLSPV_COMMIT" # last: dep_write_rev records this one
for commit in "$CLSPV_LLVM_COMMIT" "$CLSPV_SPIRV_HEADERS_COMMIT"; do
    grep -Fq "\"$commit\"" "$SRC/deps.json" || dep_fail "deps.lock and clspv's deps.json disagree: $commit"
done
OUT=$(dep_output "${OUT:?output directory required}" "$repo")
OUT=$(dep_output "$OUT" "$SRC")
mkdir -p "$OUT"

# The patch fixes a silent miscompile, so clspv is never built without it.
rm -rf "$OUT/src"
mkdir "$OUT/src"
(cd "$SRC" && tar -cf - --exclude ./.git --exclude ./third_party .) | tar -xpf - -C "$OUT/src"
patch -d "$OUT/src" -p1 --batch < "$repo/$DEP_CLSPV_PATCH" >&2

cmake_args=(
    -S "$OUT/src" -B "$OUT/build" -G Ninja
    -DCMAKE_BUILD_TYPE=MinSizeRel
    "-DCLSPV_LLVM_SOURCE_DIR=$SRC/third_party/llvm/llvm"
    "-DCLSPV_CLANG_SOURCE_DIR=$SRC/third_party/llvm/clang"
    "-DCLSPV_LIBCLC_SOURCE_DIR=$SRC/third_party/llvm/libclc"
    "-DSPIRV_HEADERS_SOURCE_DIR=$SRC/third_party/SPIRV-Headers"
    -DSPIRV_TOOLS_SOURCE_DIR=not-used # only for spirv-dis
    -DCLSPV_BUILD_SPIRV_DIS=OFF -DCLSPV_BUILD_TESTS=OFF -DENABLE_CLSPV_OPT=OFF
    -DLLVM_ENABLE_ASSERTIONS=OFF
)
# System libraries only: nothing from a package manager.
for lib in ZLIB ZSTD LIBXML2 LIBEDIT CURL HTTPLIB FFI; do cmake_args+=("-DLLVM_ENABLE_$lib=OFF"); done
if [ "$(uname -s)" = Darwin ]; then
    cmake_args+=(
        -DCMAKE_OSX_ARCHITECTURES=x86_64
        "-DCMAKE_OSX_DEPLOYMENT_TARGET=${MACOSX_DEPLOYMENT_TARGET:-14.0}"
        -DCMAKE_EXE_LINKER_FLAGS=-Wl,-dead_strip
    )
else
    cmake_args+=(-DCMAKE_EXE_LINKER_FLAGS=-Wl,--gc-sections)
fi
cmake "${cmake_args[@]}" >&2
cmake --build "$OUT/build" --target clspv --parallel "${JOBS:-$(getconf _NPROCESSORS_ONLN)}" >&2

BIN="$OUT/clspv"
rm -f "$BIN" "$BIN.garnet-rev"
cp "$OUT/build/bin/clspv" "$BIN"
strip "$BIN"
chmod 755 "$BIN"
if [ "$(uname -s)" = Darwin ]; then
    codesign --force -s - "$BIN" >&2 # strip invalidates the linker's signature
    [ "$(lipo -archs "$BIN")" = x86_64 ] || dep_fail "$BIN is not thin x86_64"
    while IFS= read -r dep; do
        case "$dep" in
            /usr/lib/*|/System/Library/*) ;;
            *) dep_fail "$BIN links a library outside the system: $dep" ;;
        esac
    done < <(otool -L "$BIN" | awk 'NR > 1 { print $1 }')
fi

printf 'kernel void k(global float *o) { o[get_global_id(0)] = sin(o[0]); }\n' > "$OUT/smoke.cl"
"$BIN" "$OUT/smoke.cl" -o "$OUT/smoke.spv" >&2
[ "$(od -An -tx4 -N4 "$OUT/smoke.spv" | tr -d ' ')" = 07230203 ] || dep_fail "$BIN does not write SPIR-V"
dep_write_rev "$BIN" "$(dep_clspv_id "$repo")"
printf '%s\n' "$BIN"
