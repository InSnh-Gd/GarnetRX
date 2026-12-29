#!/bin/bash
# Check the real bundle, then reject foreign backends, wrong m2vrt ABI, retired garnetx_* symbols, and retired libgarnetxlate.dylib without GPU work.
set -euo pipefail
[ "$#" -eq 2 ] || { printf 'Usage: native-bundle-check-test.sh CHECKER BUNDLE\n' >&2; exit 64; }
checker=$1
bundle=$2
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
scratch_root=${TMPDIR:-$repo/temp/scratch}
mkdir -p "$scratch_root"
work=$(mktemp -d "${scratch_root%/}/rdna4-bundle-check.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
"$checker" "$bundle" > "$work/current.log" 2>&1
grep -Fq 'PASS load-only verification; no device instantiated' "$work/current.log"
cp -R "$bundle" "$work/GarnetMetal.bundle"
if [ -f "$bundle/Contents/Resources/libvulkan_radeon.dylib" ]; then
    grep -Fq 'PASS m2vrt ABI: 2' "$work/current.log"
    library="$work/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
else
    grep -Fq 'PASS pure-native GarnetMetal.bundle' "$work/current.log"
    "$checker" --pure-native "$bundle" >/dev/null
    : > "$work/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
    if "$checker" --pure-native "$work/GarnetMetal.bundle" >/dev/null 2>&1; then
        printf 'FAIL: --pure-native accepted bundled libvulkan_radeon.dylib\n' >&2
        exit 1
    fi
    rm -f "$work/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
    : > "$work/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib"
    if "$checker" "$work/GarnetMetal.bundle" >/dev/null 2>&1; then
        printf 'FAIL: pure-native check accepted retired libgarnetxlate.dylib\n' >&2
        exit 1
    fi
    rm -f "$work/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib"
    printf 'PASS bundle verifier: pure-native GarnetMetal.bundle verified; bundled RADV and retired libgarnetxlate.dylib refused\n'
    exit 0
fi
cat > "$work/backend.c" <<'C'
void *vk_icdGetInstanceProcAddr(void) { return 0; }
#ifndef FOREIGN_BACKEND
void radv_darwin_set_service_class(void) {}
#ifndef MISSING_LIMITS
void radv_darwin_get_argument_limits_v1(void) {}
#endif
void radv_darwin_buffer_copy(void) {}
void radv_darwin_buffer_fill(void) {}
#ifndef MISSING_WAIT
void radv_darwin_buffer_wait(void) {}
#endif
#endif
C
cat > "$work/m2vrt.c" <<'C'
#include <stdint.h>
uint32_t gm2vrt_abi_version(void) { return TEST_ABI; }
void gm2vrt_last_error(void) {}
void gm2vrt_clear_last_error(void) {}
void gm2vrt_bytes_free(void) {}
void gm2vrt_instance_create(void) {}
void gm2vrt_device_create(void) {}
void gm2vrt_device_query_caps(void) {}
void gm2vrt_compute_plan_threads(void) {}
void gm2vrt_mtl4_compiler_create(void) {}
void gm2vrt_mtl4_compiler_supports_gpl(void) {}
void gm2vrt_shader_profile_fingerprint(void) {}
void gm2vrt_shader_inspect_air(void) {}
void gm2vrt_air_module_create(void) {}
void gm2vrt_air_module_destroy(void) {}
void gm2vrt_shader_translate_stage(void) {}
void gm2vrt_shader_translate_stage_modules(void) {}
void gm2vrt_shader_translate_matmul2d(void) {}
#ifndef MISSING_SHADER_RENDER
void gm2vrt_shader_translate_render(void) {}
#endif
void gm2vrt_shader_translate_render_linked(void) {}
void gm2vrt_shader_translate_render_modules(void) {}
void gm2vrt_shader_specialize_spirv(void) {}
void gm2vrt_desc_texture_word(void) {}
void gm2vrt_desc_bicubic_texels(void) {}
void gm2vrt_desc_int_channels(void) {}
void gm2vrt_desc_sampler_word(void) {}
void gm2vrt_rt_pipeline_profile(void) {}
void gm2vrt_rt_lower_raygen(void) {}
void gm2vrt_rt_lower_stage(void) {}
void gm2vrt_pipeline_profile_fingerprint(void) {}
void gm2vrt_pipeline_variant_digest(void) {}
void gm2vrt_pipeline_compile_compute(void) {}
void gm2vrt_pipeline_compile_tile(void) {}
void gm2vrt_pipeline_compile_render(void) {}
void gm2vrt_pipeline_compile_mesh(void) {}
#ifdef EXPORT_RETIRED_GARNETX
uint32_t garnetx_abi_version(void) { return 4; }
#endif
C
reject() {
    local code=$1 marker=$2 rc=0
    "$checker" "$work/GarnetMetal.bundle" > "$work/rejected.log" 2>&1 || rc=$?
    [ "$rc" -eq "$code" ]
    grep -Fq "$marker" "$work/rejected.log"
    ! grep -Fq 'PASS NSBundle load:' "$work/rejected.log"
}
for mode in FOREIGN_BACKEND MISSING_LIMITS MISSING_WAIT; do
    clang -arch x86_64 -dynamiclib -D"$mode" "$work/backend.c" -o "$library"
    codesign --force --sign - "$library"
    case "$mode" in
        FOREIGN_BACKEND) reject 4 radv_darwin_set_service_class;;
        MISSING_LIMITS) reject 4 radv_darwin_get_argument_limits_v1;;
        MISSING_WAIT) reject 4 radv_darwin_buffer_wait;;
    esac
done
cp "$bundle/Contents/Resources/libvulkan_radeon.dylib" "$library"
library="$work/GarnetMetal.bundle/Contents/Resources/libgarnet_m2vrt.dylib"
clang -arch x86_64 -dynamiclib -DTEST_ABI=1 "$work/m2vrt.c" -o "$library"
codesign --force --sign - "$library"
reject 4 'm2vrt ABI expected 2, got 1'
clang -arch x86_64 -dynamiclib -DTEST_ABI=2 -DMISSING_SHADER_RENDER "$work/m2vrt.c" -o "$library"
codesign --force --sign - "$library"
reject 4 'gm2vrt_shader_translate_render'
clang -arch x86_64 -dynamiclib -DTEST_ABI=2 -DEXPORT_RETIRED_GARNETX "$work/m2vrt.c" -o "$library"
codesign --force --sign - "$library"
reject 4 'forbidden retired symbol garnetx_abi_version'
cp "$bundle/Contents/Resources/libgarnet_m2vrt.dylib" "$library"
: > "$work/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib"
reject 3 'forbidden retired libgarnetxlate.dylib'
rm -f "$work/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib"
printf 'PASS bundle verifier: native backend & pure gm2vrt ABI v2 accepted; foreign/incomplete backends, ABI 1, missing shader exports, retired garnetx_* symbols, and retired libgarnetxlate.dylib refused before bundle load\n'
