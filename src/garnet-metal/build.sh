#!/usr/bin/env bash
# build.sh - Modular build script for GarnetMetal.bundle.
# Compatible with both zsh (invoked by tools/rdna4/build-all.sh) and bash.
# Compiles the Core C and PM4 modules alongside the GarnetMetal
# Objective-C compilation units, stages Contents/Resources/{libvulkan_radeon,
# libgarnet_m2vrt}.dylib + spvcache + optional Contents/MacOS/libgarnetvt.dylib,
# and produces build/GarnetMetal.bundle + build/GarnetMetal.bundle.tar.
#
# Optimization env vars:
#   GARNET_OPT_BASELINE=0|1         Disable x86-64-v3, core -O3, math opts, ThinLTO, PGO, and order_file.
#   GARNET_METAL_PGO=off|generate|use  Opt-in Apple Clang PGO for x86_64 GarnetMetal.bundle (default: off).
#   GARNET_METAL_PGO_DIR=<dir>      Directory holding profraw/ and garnet-metal.profdata (outside repo).
#   GARNET_METAL_ORDER_FILE=<file>  Optional ld64 symbol order file (-Wl,-order_file,<file>).
#   GARNET_DRY_RUN=0|1              Print resolved per-arch compiler/linker flags and exit without compiling.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [ -f "${REPO_ROOT}/tools/rdna4/dep-common.sh" ]; then
    # shellcheck source=../../tools/rdna4/dep-common.sh
    . "${REPO_ROOT}/tools/rdna4/dep-common.sh"
fi
if [ -f "${REPO_ROOT}/tools/rdna4/opt-metrics.sh" ]; then
    # shellcheck source=../../tools/rdna4/opt-metrics.sh
    . "${REPO_ROOT}/tools/rdna4/opt-metrics.sh"
fi

RDNA4_LAZY="${RDNA4_LAZY:-1}"
RDNA4_9D="${RDNA4_9D:-1}"
RDNA4_RELEASE="${RDNA4_RELEASE:-0}"
SIGN="${SIGN:-1}"
BUILD_ARM64_SANITY="${BUILD_ARM64_SANITY:-0}"
GARNET_OPT_BASELINE="${GARNET_OPT_BASELINE:-0}"
GARNET_METAL_PGO="${GARNET_METAL_PGO:-off}"
GARNET_METAL_PGO_DIR="${GARNET_METAL_PGO_DIR:-}"
GARNET_METAL_ORDER_FILE="${GARNET_METAL_ORDER_FILE:-}"
GARNET_DRY_RUN="${GARNET_DRY_RUN:-0}"

if [ "${GARNET_OPT_BASELINE}" = "1" ]; then
    GARNET_METAL_PGO="off"
    GARNET_METAL_ORDER_FILE=""
fi
case "${GARNET_METAL_PGO}" in
    off|generate|use) ;;
    *)
        echo "ERROR: invalid GARNET_METAL_PGO=${GARNET_METAL_PGO} (expected off|generate|use)" >&2
        exit 1
        ;;
esac
METAL_PGO_DIR=""
METAL_PGO_PROFDATA=""
if [ "${GARNET_METAL_PGO}" != "off" ]; then
    if [ -z "${GARNET_METAL_PGO_DIR}" ]; then
        echo "ERROR: GARNET_METAL_PGO=${GARNET_METAL_PGO} requires GARNET_METAL_PGO_DIR" >&2
        exit 1
    fi
    if command -v dep_output >/dev/null 2>&1; then
        METAL_PGO_DIR="$(dep_output "${GARNET_METAL_PGO_DIR}" "${REPO_ROOT}")"
    else
        METAL_PGO_DIR="${GARNET_METAL_PGO_DIR}"
    fi
    if [ "${GARNET_METAL_PGO}" = "use" ]; then
        METAL_PGO_PROFDATA="${METAL_PGO_DIR}/garnet-metal.profdata"
        if [ ! -s "${METAL_PGO_PROFDATA}" ]; then
            echo "ERROR: GARNET_METAL_PGO=use requires non-empty ${METAL_PGO_PROFDATA} (run tools/rdna4/train-pgo-metal.sh first)" >&2
            exit 1
        fi
    fi
fi
if [ -n "${GARNET_METAL_ORDER_FILE}" ]; then
    if [ ! -s "${GARNET_METAL_ORDER_FILE}" ]; then
        echo "ERROR: GARNET_METAL_ORDER_FILE must name an existing non-empty file: ${GARNET_METAL_ORDER_FILE}" >&2
        exit 1
    fi
fi
RAW_JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
if command -v garnet_opt_lto_threads >/dev/null 2>&1; then
    JOBS="$(garnet_opt_lto_threads "${RAW_JOBS}")"
else
    JOBS="${RAW_JOBS}"
fi

# Accept both tools/rdna4/build-all.sh and standalone env var names.
RADV_LIB="${GARNET_RADV_LIB:-${RADV_DYLIB:-}}"
M2VRT_LIB="${GARNET_M2VRT_LIB:-${M2VRT_DYLIB:-${GARNET_XLATE_LIB:-${XLATE_DYLIB:-}}}}"
VT_LIB="${GARNET_VT_LIB:-${VT_DYLIB:-}}"
VK_INC_RAW="${RDNA4_VK_INC:-${VULKAN_INC:-${MESA_DIR:+${MESA_DIR}/include}}}"

OUT_DIR="${GARNET_METAL_OUT:-${SCRIPT_DIR}/build}"
STAGE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/garnet-metal-stage.XXXXXX")"
trap 'rm -rf "${STAGE_ROOT}"' EXIT

# Verify external embedded dylibs when provided (skipped in dry-run).
if [ "${GARNET_DRY_RUN}" != "1" ]; then
    if [ -n "${RADV_LIB}" ]; then
        [ -f "${RADV_LIB}" ] || { echo "ERROR: RADV dylib not found: ${RADV_LIB}" >&2; exit 1; }
        if [ -x "${REPO_ROOT}/tools/rdna4/radv-guard.sh" ]; then
            bash "${REPO_ROOT}/tools/rdna4/radv-guard.sh" verify "${REPO_ROOT}" "${RADV_LIB}"
        fi
    fi
    if [ -n "${M2VRT_LIB}" ]; then
        [ -f "${M2VRT_LIB}" ] || { echo "ERROR: libgarnet_m2vrt dylib not found: ${M2VRT_LIB}" >&2; exit 1; }
        if [ -x "${REPO_ROOT}/tools/rdna4/m2vrt-guard.sh" ]; then
            bash "${REPO_ROOT}/tools/rdna4/m2vrt-guard.sh" verify "${REPO_ROOT}" "${M2VRT_LIB}"
        fi
    fi
    if [ -n "${VT_LIB}" ]; then
        [ -f "${VT_LIB}" ] || { echo "ERROR: libgarnetvt dylib not found: ${VT_LIB}" >&2; exit 1; }
        nm -gU "${VT_LIB}" | grep -q '_garnet_vt_attach_metal_v2' || {
            echo "ERROR: libgarnetvt.dylib missing _garnet_vt_attach_metal_v2" >&2
            exit 1
        }
    fi
fi

# Build Vulkan include flag string (accepts both "-I/path ..." and bare "/path").
VK_INC_FLAGS=""
if [ -n "${VK_INC_RAW}" ]; then
    case "${VK_INC_RAW}" in
        -I*|-isystem*) VK_INC_FLAGS="${VK_INC_RAW}" ;;
        *)             VK_INC_FLAGS="-I${VK_INC_RAW}" ;;
    esac
fi

FSR3_ENABLED=0
FSR_PIN="${REPO_ROOT}/third-party/fidelityfx-fsr3"
FSR_SDK=""
FSR_OBJC_FLAGS=""
if [ -n "${GARNET_FFX_SDK:-}" ] || [ -n "${GARNET_FSR3_SHADERS:-}" ]; then
    if [ -z "${GARNET_FFX_SDK:-}" ] || [ -z "${GARNET_FSR3_SHADERS:-}" ]; then
        echo "ERROR: set both GARNET_FFX_SDK and GARNET_FSR3_SHADERS for built-in FSR 3.1" >&2
        exit 1
    fi
    FSR3_ENABLED=1
    FSR_OBJC_FLAGS="-DGARNET_BUILTIN_FSR3=1 -I${STAGE_ROOT}"
fi

CORE_LIST="${STAGE_ROOT}/core_srcs.txt"
cat > "${CORE_LIST}" <<EOF
${SCRIPT_DIR}/core/gm_gate_policy.c
${SCRIPT_DIR}/core/gm_vk_device.c
${SCRIPT_DIR}/core/gm_memory_pool.c
${SCRIPT_DIR}/core/gm_bytes_ring.c
${SCRIPT_DIR}/core/gm_managed_lifecycle.c
${SCRIPT_DIR}/core/gm_texture_format.c
${SCRIPT_DIR}/core/gm_surface_display.c
${SCRIPT_DIR}/core/gm_shader_cache.c
${SCRIPT_DIR}/core/gm_pipeline_core.c
${SCRIPT_DIR}/core/gm_mlx_wmma.c
${SCRIPT_DIR}/core/gm_binding_encode.c
${SCRIPT_DIR}/core/gm_draw_dirty.c
${SCRIPT_DIR}/core/gm_command_sched.c
${SCRIPT_DIR}/core/gm_render_compute_encode.c
${SCRIPT_DIR}/core/gm_sdma_blit.c
${SCRIPT_DIR}/core/gm_states_residency.c
${SCRIPT_DIR}/core/gm_timeline_sync.c
${SCRIPT_DIR}/core/gm_dynamic_render.c
${SCRIPT_DIR}/core/gm_shader_object.c
${SCRIPT_DIR}/core/gm_desc_buffer.c
${SCRIPT_DIR}/core/gm_hotpath_dispatch.c
${SCRIPT_DIR}/core/gm_hazard.c
${SCRIPT_DIR}/core/gm_pretranslate.c
${SCRIPT_DIR}/core/gm_frame_pacing.c
${SCRIPT_DIR}/pm4/gm_pm4_shader_cache.c
${SCRIPT_DIR}/pm4/gm_pm4_compute.c
${SCRIPT_DIR}/pm4/gm_pm4_ws2d.c
${SCRIPT_DIR}/pm4/gm_pm4_blit.c
${SCRIPT_DIR}/pm4/gm_pm4_gfx3d.c
${REPO_ROOT}/src/garnet-fx/garnet_plugin_host.c
${REPO_ROOT}/src/garnet-fx/garnet_fx_loader.c
EOF

OBJC_LIST="${STAGE_ROOT}/objc_srcs.txt"
cat > "${OBJC_LIST}" <<EOF
${SCRIPT_DIR}/garnet_backend.m
${SCRIPT_DIR}/garnet_resources.m
${SCRIPT_DIR}/garnet_textures.m
${SCRIPT_DIR}/garnet_heaps.m
${SCRIPT_DIR}/garnet_states_residency.m
${SCRIPT_DIR}/garnet_surface.m
${SCRIPT_DIR}/garnet_shaders.m
${SCRIPT_DIR}/garnet_spvcache.m
${SCRIPT_DIR}/garnet_binary_archive.m
${SCRIPT_DIR}/garnet_dynlib_vft.m
${SCRIPT_DIR}/garnet_pipelines.m
${SCRIPT_DIR}/garnet_compute_pipelines.m
${SCRIPT_DIR}/garnet_pipeline_bindings.m
${SCRIPT_DIR}/garnet_commands.m
${SCRIPT_DIR}/garnet_command_buffer.m
${SCRIPT_DIR}/garnet_counters.m
${SCRIPT_DIR}/garnet_logstate.m
${SCRIPT_DIR}/garnet_render_encoder.m
${SCRIPT_DIR}/garnet_mlx_wmma.m
${SCRIPT_DIR}/garnet_compute_blit_encoder.m
${SCRIPT_DIR}/garnet_arguments.m
${SCRIPT_DIR}/garnet_argument_encoder.m
${SCRIPT_DIR}/garnet_argument_summary.m
${SCRIPT_DIR}/garnet_argument_summary_owners.m
${SCRIPT_DIR}/garnet_icb.m
${SCRIPT_DIR}/garnet_icb_execute.m
${SCRIPT_DIR}/garnet_dgc_execute.m
${SCRIPT_DIR}/garnet_io_queue.m
${SCRIPT_DIR}/garnet_sparse.m
${SCRIPT_DIR}/garnet_rt_runtime.m
${SCRIPT_DIR}/garnet_rt_accel.m
${SCRIPT_DIR}/garnet_rt_plan.m
${SCRIPT_DIR}/garnet_rt_encoder.m
${SCRIPT_DIR}/garnet_mesh.m
${SCRIPT_DIR}/garnet_device.m
${SCRIPT_DIR}/garnet_mtl4_cmd.m
${SCRIPT_DIR}/garnet_mtl4_enc.m
${SCRIPT_DIR}/garnet_mtl4_compiler.m
${SCRIPT_DIR}/garnet_mtl4_ml.m
${SCRIPT_DIR}/garnet_metalfx.m
${SCRIPT_DIR}/garnet_fsr3_metal.m
EOF

if [ -f "${SCRIPT_DIR}/garnet_video_device.m" ]; then
    printf '%s\n' "${SCRIPT_DIR}/garnet_video_device.m" >> "${OBJC_LIST}"
elif [ -n "${VT_LIB}" ]; then
    echo "ERROR: VT_LIB is set (${VT_LIB}) but ${SCRIPT_DIR}/garnet_video_device.m is missing" >&2
    exit 1
fi

arch_opt_flags() {
    local arch="$1"
    local march_flag="" core_opt="-O2" objc_opt="-O2" math_flags="" lto_compile="" lto_link="" lto_mode="off"
    local pgo_mode="off" pgo_compile="" pgo_link="" order_file=""
    local lto_cache="${GARNET_LTO_CACHE_DIR:-${OUT_DIR}/.lto-cache-${arch}}"
    if [ "${GARNET_OPT_BASELINE}" != "1" ]; then
        if [ "${arch}" = "x86_64" ]; then
            march_flag="-march=x86-64-v3"
            pgo_mode="${GARNET_METAL_PGO}"
            if [ "${pgo_mode}" = "generate" ]; then
                pgo_compile="-fprofile-instr-generate=${METAL_PGO_DIR}/profraw/metal-%p-%m.profraw"
                pgo_link="-fprofile-instr-generate"
            elif [ "${pgo_mode}" = "use" ]; then
                pgo_compile="-fprofile-instr-use=${METAL_PGO_PROFDATA} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date"
            fi
            order_file="${GARNET_METAL_ORDER_FILE}"
        fi
        # -O3 on pure-C hot core modules only; keep -O2 on ObjC .m to avoid ARC bloat.
        core_opt="-O3"
        math_flags="-fno-math-errno -fno-trapping-math"
        lto_compile="-flto=thin"
        lto_link="-flto=thin -Wl,-cache_path_lto,${lto_cache}"
        lto_mode="thin"
    fi
    GM_ARCH_MARCH="${march_flag}"
    GM_CORE_OPT="${core_opt}"
    GM_OBJC_OPT="${objc_opt}"
    GM_MATH_FLAGS="${math_flags}"
    GM_LTO_COMPILE="${lto_compile}"
    GM_LTO_LINK="${lto_link}"
    GM_LTO_CACHE="${lto_cache}"
    GM_LTO_MODE="${lto_mode}"
    GM_PGO_MODE="${pgo_mode}"
    GM_PGO_COMPILE="${pgo_compile}"
    GM_PGO_LINK="${pgo_link}"
    GM_ORDER_FILE="${order_file}"
}

build_arch() {
    local arch="$1"
    local out_bin="$2"
    local dsym_out="${3:-}"
    local obj_dir="${STAGE_ROOT}/obj-${arch}"

    arch_opt_flags "${arch}"

    if [ "${GARNET_DRY_RUN}" = "1" ]; then
        printf 'ARCH=%s BASELINE=%s CORE_OPT=%s OBJC_OPT=%s DEBUG_INFO=-gline-tables-only MARCH=%s LTO_COMPILE=%s LTO_LINK=%s DEAD_STRIP=off MATH_FLAGS=%s PGO_MODE=%s PGO_COMPILE=%s PGO_LINK=%s ORDER_FILE=%s\n' \
            "${arch}" "${GARNET_OPT_BASELINE}" "${GM_CORE_OPT}" "${GM_OBJC_OPT}" \
            "${GM_ARCH_MARCH:-none}" "${GM_LTO_COMPILE:-none}" "${GM_LTO_LINK:-none}" \
            "${GM_MATH_FLAGS:-none}" "${GM_PGO_MODE}" "${GM_PGO_COMPILE:-none}" \
            "${GM_PGO_LINK:-none}" "${GM_ORDER_FILE:-none}"
        return 0
    fi

    mkdir -p "${obj_dir}"
    if [ -n "${GM_LTO_COMPILE}" ]; then
        mkdir -p "${GM_LTO_CACHE}"
    fi
    if [ "${GM_PGO_MODE}" = "generate" ] && [ -n "${METAL_PGO_DIR}" ]; then
        mkdir -p "${METAL_PGO_DIR}/profraw"
    fi

    export GM_ARCH="${arch}"
    export GM_OBJDIR="${obj_dir}"
    export GM_SCRIPT_DIR="${SCRIPT_DIR}"
    export GM_REPO_ROOT="${REPO_ROOT}"
    export GM_VK_INC_FLAGS="${VK_INC_FLAGS}"
    export GM_LAZY="${RDNA4_LAZY}"
    export GM_9D="${RDNA4_9D}"
    export GM_RELEASE="${RDNA4_RELEASE}"
    export GM_FSR_OBJC_FLAGS="${FSR_OBJC_FLAGS}"
    export GM_ARCH_MARCH GM_CORE_OPT GM_OBJC_OPT GM_MATH_FLAGS GM_LTO_COMPILE GM_PGO_COMPILE

    local minver_flag=""
    if [ "${arch}" = "x86_64" ]; then
        minver_flag="-mmacosx-version-min=12.0"
    fi
    export GM_MINVER_FLAG="${minver_flag}"
    local fsr_host="${obj_dir}/fsr3-host"
    local fsr_dispatch="${obj_dir}/fsr3-dispatch"
    if [ "${FSR3_ENABLED}" = "1" ]; then
        set -- -arch "${arch}" -fvisibility=hidden
        [ -n "${GM_ARCH_MARCH}" ] && set -- "$@" "${GM_ARCH_MARCH}"
        [ -n "${minver_flag}" ] && set -- "$@" "${minver_flag}"
        CXX=clang++ bash "${FSR_PIN}/build-host.sh" "${FSR_SDK}" "${fsr_host}" "$@"
        make -C "${REPO_ROOT}/src/garnet-fx/tests" BUILD="${fsr_dispatch}" FFX_SDK="${FSR_SDK}" \
            CPPFLAGS="${VK_INC_FLAGS}" \
            CFLAGS="-std=c11 -O2 -fvisibility=hidden -arch ${arch} ${GM_ARCH_MARCH} ${minver_flag}" \
            hlsl-runtime
        export GM_FSR_PIN="${FSR_PIN}"
        export GM_FSR_HOST="${fsr_host}"
        for effect in backend upscaler framegen; do
            sh -c '
                set -eu
                effect="$1"
                # shellcheck disable=SC2086
                exec clang++ ${GM_VK_INC_FLAGS} -arch "${GM_ARCH}" ${GM_ARCH_MARCH} ${GM_MINVER_FLAG} -std=c++17 \
                    -O2 ${GM_MATH_FLAGS} -gline-tables-only ${GM_LTO_COMPILE} -Wall -Wextra -Werror -fvisibility=hidden \
                    -fno-c++-static-destructors \
                    -Wno-unknown-pragmas -include "${GM_FSR_PIN}/host-compat.h" \
                    -isystem "${GM_FSR_HOST}" -isystem "${GM_FSR_HOST}/include" -isystem "${GM_FSR_HOST}/src/shared" \
                    -I"${GM_REPO_ROOT}/src/garnet-fx" -I"${GM_REPO_ROOT}/sdk/include" \
                    -c "${GM_REPO_ROOT}/src/garnet-fx/garnet_fsr3_${effect}.cpp" \
                    -o "${GM_OBJDIR}/garnet_fsr3_${effect}.o"
            ' _ "${effect}"
        done
    fi
    for ml_src in garnet_mlfg garnet_mlfg_weights; do
        sh -c '
            set -eu
            ml_src="$1"
            # shellcheck disable=SC2086
            exec clang++ ${GM_VK_INC_FLAGS} -arch "${GM_ARCH}" ${GM_ARCH_MARCH} ${GM_MINVER_FLAG} -std=c++17 \
                -O2 ${GM_MATH_FLAGS} -gline-tables-only ${GM_LTO_COMPILE} -Wall -Wextra -Werror -fvisibility=hidden \
                -fno-c++-static-destructors \
                -I"${GM_REPO_ROOT}/src/garnet-fx" -I"${GM_REPO_ROOT}/sdk/include" \
                -c "${GM_REPO_ROOT}/src/garnet-fx/${ml_src}.cpp" \
                -o "${GM_OBJDIR}/${ml_src}.o"
        ' _ "${ml_src}"
    done

    xargs -P "${JOBS}" -n 1 sh -c '
        set -eu
        src="$1"
        base="$(basename "${src}" .c)"
        # shellcheck disable=SC2086
        exec clang -arch "${GM_ARCH}" ${GM_ARCH_MARCH} -std=c11 ${GM_CORE_OPT} ${GM_MATH_FLAGS} -gline-tables-only ${GM_LTO_COMPILE} ${GM_PGO_COMPILE} \
            -fvisibility=hidden -Wall -Wextra -Werror -DGM_HAS_VULKAN=1 \
            -I"${GM_SCRIPT_DIR}" -I"${GM_SCRIPT_DIR}/core" -I"${GM_SCRIPT_DIR}/pm4" \
            -I"${GM_REPO_ROOT}/src/garnet/src" -I"${GM_REPO_ROOT}/src/garnet-fx" \
            -I"${GM_REPO_ROOT}/sdk/include" ${GM_VK_INC_FLAGS} \
            -DGARNET_METAL_MODULAR_BUILD=1 \
            -DRDNA4_LAZY="${GM_LAZY}" -DRDNA4_9D="${GM_9D}" -DRDNA4_RELEASE="${GM_RELEASE}" \
            -c "${src}" -o "${GM_OBJDIR}/core_${base}.o"
    ' _ < "${CORE_LIST}"

    xargs -P "${JOBS}" -n 1 sh -c '
        set -eu
        src="$1"
        base="$(basename "${src}" .m)"
        # shellcheck disable=SC2086
        exec clang -arch "${GM_ARCH}" ${GM_ARCH_MARCH} -fobjc-arc ${GM_OBJC_OPT} ${GM_MATH_FLAGS} -gline-tables-only ${GM_LTO_COMPILE} ${GM_PGO_COMPILE} \
            -fvisibility=hidden \
            -I"${GM_SCRIPT_DIR}" -I"${GM_SCRIPT_DIR}/core" -I"${GM_SCRIPT_DIR}/pm4" \
            -I"${GM_REPO_ROOT}/src/garnet/src" -I"${GM_REPO_ROOT}/src/garnet-fx" \
            -I"${GM_REPO_ROOT}/sdk/include" ${GM_VK_INC_FLAGS} ${GM_FSR_OBJC_FLAGS} \
            -DGARNET_METAL_MODULAR_BUILD=1 \
            -DRDNA4_LAZY="${GM_LAZY}" -DRDNA4_9D="${GM_9D}" -DRDNA4_RELEASE="${GM_RELEASE}" \
            -c "${src}" -o "${GM_OBJDIR}/${base}.o"
    ' _ < "${OBJC_LIST}"

    # Keep -Wl,-dead_strip OFF so NSPrincipalClass GarnetDevice, its 4 cross-TU ObjC
    # categories, and C constructors/destructors are never stripped.
    set -- -arch "${arch}" -bundle -fvisibility=hidden
    if [ -n "${GM_LTO_COMPILE}" ]; then
        set -- "$@" "${GM_LTO_COMPILE}" "-Wl,-cache_path_lto,${GM_LTO_CACHE}"
    fi
    if [ -n "${GM_PGO_LINK}" ]; then
        set -- "$@" "${GM_PGO_LINK}"
    fi
    if [ -n "${GM_ORDER_FILE}" ]; then
        set -- "$@" "-Wl,-order_file,${GM_ORDER_FILE}"
    fi
    for obj in "${obj_dir}"/*.o; do
        set -- "$@" "${obj}"
    done
    if [ "${FSR3_ENABLED}" = "1" ]; then
        set -- "$@" "${fsr_dispatch}/libgarnet-fsr3-dispatch.a" "${fsr_host}/libgarnet-fsr3-host.a"
    fi
    if [ "${arch}" = "x86_64" ] && [ -n "${RADV_LIB}" ]; then
        set -- "$@" "${RADV_LIB}"
        if [ -n "${M2VRT_LIB}" ]; then
            set -- "$@" "${M2VRT_LIB}"
        fi
    else
        set -- "$@" -Wl,-undefined,dynamic_lookup
    fi
    set -- "$@" \
        -Wl,-rpath,@loader_path/../Resources \
        -Wl,-rpath,@loader_path \
        -framework Foundation -framework Metal -framework IOSurface \
        -framework IOKit -framework CoreFoundation -framework QuartzCore \
        -framework CoreVideo -lpthread -ldl -lc++ -framework MetalFX
    if command -v garnet_opt_run_timed >/dev/null 2>&1; then
        garnet_opt_run_timed "GarnetMetal.${arch}" clang "$@" -o "${out_bin}"
    else
        clang "$@" -o "${out_bin}"
    fi

    # Extract .dSYM before strip -x and before STAGE_ROOT deletion so crash logs stay symbolizable.
    if [ -n "${dsym_out}" ] && command -v dsymutil >/dev/null 2>&1; then
        mkdir -p "$(dirname "${dsym_out}")"
        rm -rf "${dsym_out}"
        dsymutil "${out_bin}" -o "${dsym_out}"
    fi

    strip -x "${out_bin}"
    if command -v garnet_opt_report_binary >/dev/null 2>&1; then
        garnet_opt_report_binary "GarnetMetal.${arch}" "${out_bin}" "${GM_LTO_MODE}" "${GM_PGO_MODE}"
    fi
}

if [ "${GARNET_DRY_RUN}" = "1" ]; then
    build_arch x86_64 "${STAGE_ROOT}/GarnetMetal-x86_64"
    if [ "${BUILD_ARM64_SANITY}" = "1" ]; then
        build_arch arm64 "${STAGE_ROOT}/GarnetMetal-arm64"
    fi
    exit 0
fi

BUNDLE="${STAGE_ROOT}/GarnetMetal.bundle"
mkdir -p "${BUNDLE}/Contents/MacOS" "${BUNDLE}/Contents/Resources/spvcache"
cp "${SCRIPT_DIR}/Info.plist" "${BUNDLE}/Contents/Info.plist"

if [ "${FSR3_ENABLED}" = "1" ]; then
    FSR_SDK="$(cd "${GARNET_FFX_SDK}" && pwd -P)"
    bash "${REPO_ROOT}/src/garnet-fx/tests/check-hlsl-formats.sh" "${GARNET_FSR3_SHADERS}"
    bash "${FSR_PIN}/stage-shaders.sh" "${GARNET_FSR3_SHADERS}" \
        "${BUNDLE}/Contents/Resources/fsr3" "${STAGE_ROOT}/garnet_fsr3_manifest.inc"
fi

build_arch x86_64 "${BUNDLE}/Contents/MacOS/GarnetMetal" "${OUT_DIR}/GarnetMetal.bundle.dSYM"

if [ -n "${RADV_LIB}" ]; then
    cp "${RADV_LIB}" "${BUNDLE}/Contents/Resources/libvulkan_radeon.dylib"
fi
if [ -n "${M2VRT_LIB}" ]; then
    cp "${M2VRT_LIB}" "${BUNDLE}/Contents/Resources/libgarnet_m2vrt.dylib"
fi
if [ -d "${SCRIPT_DIR}/spvcache" ]; then
    find "${SCRIPT_DIR}/spvcache" -maxdepth 1 -type f \( -name '*.spv' -o -name '*.meta.json' \) \
        -exec cp {} "${BUNDLE}/Contents/Resources/spvcache/" \;
fi
if [ -n "${VT_LIB}" ]; then
    install -m 755 "${VT_LIB}" "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
fi

# Generate 32-byte read-only userspace G-ABI descriptor inside the signed bundle seal.
GABI_UC="$(awk '/^#define[[:space:]]+RDNA4_UC_ABI_VERSION[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetUserClientABI.h")"
GABI_NATIVE_MAJOR="$(awk '/^#define[[:space:]]+GARNET_NATIVE_ABI_VERSION[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetNativeABI.h")"
GABI_NATIVE_MINOR="$(awk '/^#define[[:space:]]+GARNET_NATIVE_ABI_MINOR[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetNativeABI.h")"
GABI_UUID="${GARNET_BUILD_UUID:-00000000000000000000000000000000}"
GABI_OUT="${BUNDLE}/Contents/Resources/garnet-abi"
python3 "${REPO_ROOT}/tools/rdna4/build_identity.py" garnet-abi \
    --uc "${GABI_UC}" \
    --native-major "${GABI_NATIVE_MAJOR}" \
    --native-min-minor "${GABI_NATIVE_MINOR}" \
    --build-uuid "${GABI_UUID}" \
    --out "${GABI_OUT}" >/dev/null
python3 -c 'import sys; from pathlib import Path; b = Path(sys.argv[1]).read_bytes(); assert len(b) == 32 and b[:4] == b"GRNA", f"invalid garnet-abi: len={len(b)} magic={b[:4]!r}"' "${GABI_OUT}"

normalize_bundle_dylib_paths() {
    local bundle="$1"
    local bundle_bin="${bundle}/Contents/MacOS/GarnetMetal"
    local otool_bin="${OTOOL:-otool}"
    local int_bin="${INSTALL_NAME_TOOL:-install_name_tool}"
    local dylib_list="${STAGE_ROOT}/bundled_dylibs.txt"
    local target_list="${STAGE_ROOT}/bundle_targets.txt"
    local deps_list="${STAGE_ROOT}/bundle_deps.txt"
    local dylib base target_id old_id target_bin dep

    find "${bundle}/Contents/Resources" "${bundle}/Contents/MacOS" \
        -maxdepth 1 -type f -name '*.dylib' 2>/dev/null | sort > "${dylib_list}"
    printf '%s\n' "${bundle_bin}" > "${target_list}"
    cat "${dylib_list}" >> "${target_list}"

    while IFS= read -r dylib; do
        [ -n "${dylib}" ] || continue
        base="$(basename "${dylib}")"
        target_id="@rpath/${base}"
        old_id="$("${otool_bin}" -D "${dylib}" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')"
        if [ -n "${old_id}" ] && [ "${old_id}" != "${target_id}" ]; then
            "${int_bin}" -id "${target_id}" "${dylib}"
        fi
        while IFS= read -r target_bin; do
            [ -f "${target_bin}" ] || continue
            "${otool_bin}" -L "${target_bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1 }' > "${deps_list}"
            while IFS= read -r dep; do
                [ -n "${dep}" ] || continue
                [ "${dep}" = "${target_id}" ] && continue
                case "${dep}" in
                    @rpath/*|@loader_path/*) continue ;;
                esac
                if [ -n "${old_id}" ] && [ "${dep}" = "${old_id}" ]; then
                    "${int_bin}" -change "${dep}" "${target_id}" "${target_bin}"
                else
                    case "${dep}" in
                        */"${base}"|"${base}")
                            "${int_bin}" -change "${dep}" "${target_id}" "${target_bin}"
                            ;;
                    esac
                fi
            done < "${deps_list}"
        done < "${target_list}"
    done < "${dylib_list}"
}

verify_bundle_dylib_paths() {
    local bundle="$1"
    local otool_bin="${OTOOL:-otool}"
    local bin_list="${STAGE_ROOT}/verify_bins.txt"
    local deps_list="${STAGE_ROOT}/verify_deps.txt"
    local bin base cur_id expected_id dep

    printf '%s\n' "${bundle}/Contents/MacOS/GarnetMetal" > "${bin_list}"
    find "${bundle}/Contents/Resources" "${bundle}/Contents/MacOS" \
        -maxdepth 1 -type f -name '*.dylib' 2>/dev/null | sort >> "${bin_list}"

    while IFS= read -r bin; do
        [ -f "${bin}" ] || continue
        base="$(basename "${bin}")"
        cur_id="$("${otool_bin}" -D "${bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')"
        case "${cur_id}" in
            */Users/*|/Users/*)
                echo "ERROR: build-host /Users/ path in LC_ID_DYLIB of ${bin}: ${cur_id}" >&2
                return 1
                ;;
        esac
        case "${base}" in
            *.dylib)
                expected_id="@rpath/${base}"
                if [ "${cur_id}" != "${expected_id}" ]; then
                    echo "ERROR: bundled dylib ${bin} must have LC_ID_DYLIB ${expected_id}, got: ${cur_id:-<empty>}" >&2
                    return 1
                fi
                ;;
        esac
        "${otool_bin}" -L "${bin}" | awk 'NR > 1 && $0 !~ /:$/ { print $1 }' > "${deps_list}"
        while IFS= read -r dep; do
            [ -n "${dep}" ] || continue
            case "${dep}" in
                */Users/*|/Users/*)
                    echo "ERROR: build-host /Users/ path in LC_LOAD_DYLIB of ${bin}: ${dep}" >&2
                    return 1
                    ;;
                @rpath/*|@loader_path/*) ;;
                */libgarnet_m2vrt.dylib|libgarnet_m2vrt.dylib|\
                */libvulkan_radeon.dylib|libvulkan_radeon.dylib|\
                */libgarnetvt.dylib|libgarnetvt.dylib|\
                */libgarnetfx.dylib|libgarnetfx.dylib)
                    echo "ERROR: non-@rpath bundled dylib reference in ${bin}: ${dep}" >&2
                    return 1
                    ;;
            esac
        done < "${deps_list}"
    done < "${bin_list}"
}

normalize_bundle_dylib_paths "${BUNDLE}"
verify_bundle_dylib_paths "${BUNDLE}"

xattr -cr "${BUNDLE}" 2>/dev/null || true
if [ "${SIGN}" = "1" ]; then
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        bash "${REPO_ROOT}/tools/rdna4/sign-with-anchor.sh" "${GARNET_SIGN_CA_DIR}" "${BUNDLE}"
    else
        for dylib in \
            "${BUNDLE}/Contents/Resources/libvulkan_radeon.dylib" \
            "${BUNDLE}/Contents/Resources/libgarnet_m2vrt.dylib" \
            "${BUNDLE}/Contents/Resources/libgarnetfx.dylib" \
            "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"; do
            if [ -f "${dylib}" ]; then
                codesign --force --sign - "${dylib}"
            fi
        done
        codesign --force --sign - "${BUNDLE}"
        codesign --verify --strict "${BUNDLE}"
    fi
fi

mkdir -p "${OUT_DIR}"
rm -rf "${OUT_DIR}/GarnetMetal.bundle" "${OUT_DIR}/GarnetMetal.bundle.tar"
cp -R "${BUNDLE}" "${OUT_DIR}/GarnetMetal.bundle"
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "${OUT_DIR}/GarnetMetal.bundle.tar" -C "${STAGE_ROOT}" GarnetMetal.bundle

if [ "${BUILD_ARM64_SANITY}" = "1" ]; then
    build_arch arm64 "${OUT_DIR}/GarnetMetal-arm64.NOT-SHIPPED"
fi
echo "GarnetMetal.bundle built cleanly -> ${OUT_DIR}/GarnetMetal.bundle"
