#!/usr/bin/env bash
# Train the Clang PGO profile of the native GarnetMetal.bundle and its Mesa archives.
#
# Builds an instrumented copy, compiles macOS's own shader libraries with it (no GPU), then runs Metal
# workloads that load the instrumented bundle straight from OUT_DIR. Nothing is installed. The merged
# profile and the identity of the sources and compiler it belongs to land in OUT_DIR:
#   native-metal.profdata, native-metal.identity
# Point GARNET_METAL_PGO_DIR at OUT_DIR to reuse them; build-all.sh runs this script for releases.
#
# Usage: train-pgo-native-metal.sh [--dry-run] OUT_DIR
# Env:   GARNET_MESA_SRC, GARNET_NATIVEMETAL_SRC and the optional inputs of build-native-metal.sh
#        LLVM_PROFDATA   llvm-profdata of the clang in use (default: xcrun --find llvm-profdata)
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/pgo-common.sh"

DRY_RUN=0
[ "${1:-}" != --dry-run ] || { DRY_RUN=1; shift; }
[ "$#" -eq 1 ] && [ -n "$1" ] || dep_fail 'usage: train-pgo-native-metal.sh [--dry-run] OUT_DIR'
OUT=$(dep_output "$1" "$repo")
MESA=${GARNET_MESA_SRC:?set GARNET_MESA_SRC}
NM=${GARNET_NATIVEMETAL_SRC:?set GARNET_NATIVEMETAL_SRC}

# Each loads the bundle given as its argument (or GARNET_TEST_BUNDLE) and fails on a wrong result.
WORKLOADS=(garnet_perf_bench test-render-pass-merge test-icb-gpu test-tessellation)

if [ "$DRY_RUN" = 1 ]; then
    printf 'PROFDATA_OUT=%s/%s\nWORKLOADS=%s\n' "$OUT" "$GARNET_NATIVE_PROFDATA_NAME" "${WORKLOADS[*]}"
    exit 0
fi
[ "$(uname -s)" = Darwin ] || dep_fail 'training needs macOS and an RDNA 4 GPU'
LLVM_PROFDATA=${LLVM_PROFDATA:-$(xcrun --find llvm-profdata)}

# build-native-metal.sh refuses the libraries of the other backend.
unset GARNET_RADV_LIB GARNET_M2VRT_LIB GARNET_XLATE_LIB GARNET_MESA_BUILD_DIR
export GARNET_OPT_BASELINE=0 GARNET_METAL_PGO=generate SIGN=1 GARNET_SIGN_CA_DIR=""
# Tools that merely link instrumented code must not drop profiles into the working directory.
export LLVM_PROFILE_FILE=/dev/null

mkdir -p "$OUT"
rm -rf "$OUT/raw" "$OUT/tools" "$OUT/shaders" "$OUT/$GARNET_NATIVE_PROFDATA_NAME" "$OUT/native-metal.identity"
mkdir -p "$OUT/raw" "$OUT/tools" "$OUT/shaders"

identity=$(garnet_pgo_identity "$repo" "$MESA" "$NM")
bash "$repo/tools/rdna4/build-nir-aco.sh" "$MESA" "$OUT/mesa" --mode release >&2
bash "$repo/tools/rdna4/build-native-metal.sh" --out-dir "$OUT/bundle" --mesa-src "$MESA" \
    --mesa-build-dir "$OUT/mesa/release" --native-metal-dir "$NM" --mode release >&2
BUNDLE="$OUT/bundle/GarnetMetal.bundle"

# 1. Offline compiler: the shader libraries every Mac has, read in place.
n=0
while IFS= read -r lib; do
    n=$((n + 1))
    ln -s "$lib" "$OUT/shaders/$n.metallib"
done < <(find /System/Library/Frameworks /System/Library/PrivateFrameworks -name '*.metallib' \
    \( -path '*/QuartzCore.framework/*' -o -path '*/SkyLight.framework/*' -o -path '*/RenderBox.framework/*' \
    -o -path '*/CoreImage.framework/*' -o -path '*/MetalPerformanceShaders.framework/*' \) 2>/dev/null | LC_ALL=C sort)
[ "$n" -gt 0 ] || dep_fail 'no system shader libraries found'
shards=$(($(sysctl -n hw.ncpu) / 2))
[ "$shards" -gt 0 ] || shards=1
pids=()
for ((i = 0; i < shards; i++)); do
    LLVM_PROFILE_FILE="$OUT/raw/compiler-%p-%m.profraw" "$OUT/bundle/compile-corpus" \
        --frameworks "$OUT/shaders" --shard "$i/$shards" --max-per-file 20 --synth-bindings \
        > "$OUT/raw/compiler-$i.log" 2>&1 &
    pids+=($!)
done
for pid in "${pids[@]}"; do
    # 1 only says that a few Apple-silicon-only entries are unsupported.
    wait "$pid" || [ "$?" -eq 1 ] || dep_fail "the shader compiler crashed; see $OUT/raw/compiler-*.log"
done
grep -hE '^(Kernel|VS/FS):.* pass=[1-9]' "$OUT"/raw/compiler-*.log >&2 \
    || dep_fail "no system shader compiled; see $OUT/raw/compiler-*.log"

# 2. Metal workloads on the GPU, with the shader cache off so pipelines are really compiled.
tests="$repo/src/garnet-metal/tests"
clang -arch x86_64 -fobjc-arc -O2 -framework Foundation -framework CoreGraphics -framework Metal \
    "$repo/tools/native/garnet-perf-bench/garnet_perf_bench.m" -o "$OUT/tools/garnet_perf_bench"
for w in "${WORKLOADS[@]:1}"; do
    bash "$tests/run-metal-test.sh" --iokit --build-only "$w" "$OUT/tools" >&2
done
for w in "${WORKLOADS[@]}"; do
    arg=$BUNDLE
    [ "$w" != garnet_perf_bench ] || arg=--run-bench
    LLVM_PROFILE_FILE="$OUT/raw/gpu-$w-%p-%m.profraw" GARNET_TEST_BUNDLE="$BUNDLE" GARNET_NATIVE_DISK_CACHE=0 \
        "$OUT/tools/$w" "$arg" > "$OUT/raw/gpu-$w.log" 2>&1 \
        || dep_fail "training workload $w failed; see $OUT/raw/gpu-$w.log"
    ls "$OUT/raw/gpu-$w-"*.profraw >/dev/null 2>&1 \
        || dep_fail "$w wrote no profile; it did not run the instrumented bundle"
done

"$LLVM_PROFDATA" merge -o "$OUT/raw/compiler.profdata" "$OUT"/raw/compiler-*.profraw
"$LLVM_PROFDATA" merge -o "$OUT/raw/gpu.profdata" "$OUT"/raw/gpu-*.profraw
garnet_pgo_merge_balanced "$LLVM_PROFDATA" "$OUT/raw/compiler.profdata" "$OUT/raw/gpu.profdata" \
    "$OUT/$GARNET_NATIVE_PROFDATA_NAME" || exit 1
printf '%s\n' "$identity" > "$OUT/native-metal.identity"
"$LLVM_PROFDATA" show "$OUT/$GARNET_NATIVE_PROFDATA_NAME" >&2
printf '%s\n' "$OUT"
