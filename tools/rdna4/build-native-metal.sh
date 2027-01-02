#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# build-native-metal.sh - Pure-native macOS static-link builder for GarnetMetal.bundle.
#
# Builds a self-contained x86_64 GarnetMetal.bundle with ZERO libvtn, ZERO
# libvulkan_radeon.dylib, ZERO libgarnet_m2vrt.dylib, and ZERO runtime SPIR-V:
#   - Compiles NativeMetal-AMD C++20 compiler (AIR -> NIR -> ACO -> GFX12 ISA)
#     and src/garnet-metal/native/ runtime with -fvisibility=hidden.
#   - Statically links Mesa 27 zero-libvtn archives (libnir.a, libaco.a,
#     libamd_common.a, libamdgpu_addrlib.a / libaddrlib.a, libcompiler.a,
#     libmesa_util*.a, libblake3.a) locked by garnet_mesa_abi_flags.h.
#   - Enforces an explicit ld64 exported symbol list (-Wl,-exported_symbols_list)
#     and emits a complete ld64 link map (-Wl,-map).
#
# Usage:
#   build-native-metal.sh --out-dir <dir> [--mesa-src <dir>] [--mesa-build-dir <dir>]
#                         [--native-metal-dir <dir>] [--vt-lib <dylib>]
#                         [--bvh8-bundle <file>] [--fsr3-bundle <file>]
#                         [--nir-bundle <file>]... [--fsr3-sdk <dir>]
#                         [--mode release|debug] [--dry-run]
#   build-native-metal.sh --self-check
#
# Env vars:
#   GARNET_MESA_SRC           Mesa 27 source checkout (fallback for --mesa-src)
#   GARNET_MESA_BUILD_DIR     Mesa 27 zero-libvtn build dir (fallback for --mesa-build-dir)
#   GARNET_NATIVEMETAL_SRC    NativeMetal-AMD checkout (fallback for --native-metal-dir)
#   GARNET_VT_LIB             Optional thin x86_64 libgarnetvt.dylib (fallback for --vt-lib)
#   GARNET_BVH8_NIR_BUNDLE    Baked bvh8_gfx12.gmnirb1 bundle (fallback for --bvh8-bundle)
#   GARNET_FSR3_NIR_BUNDLE    Baked fsr3_gfx12.gmnirb1 bundle (fallback for --fsr3-bundle)
#   GARNET_FFX_SDK            FidelityFX SDK 2.4.0 checkout (fallback for --fsr3-sdk)
#   GARNET_ALLOW_NO_BVH8=1    Allow a release build without bvh8_gfx12.gmnirb1
#   GARNET_ALLOW_NO_FSR3=1    Allow a release build without MetalFX support / fsr3_gfx12.gmnirb1
#   GARNET_OPT_BASELINE=0|1   Omit -march=x86-64-v3 and ThinLTO when 1
#   GARNET_LTO_MODE=off|thin|full  Override LTO mode (default: thin unless baseline=1)
#   GARNET_METAL_PGO=off|generate|use  Clang PGO of the bundle and its Mesa archives (default: off).
#                             generate builds an instrumented bundle for train-pgo-native-metal.sh only.
#   GARNET_METAL_PGO_DIR=<dir>  Trained profile (native-metal.profdata + native-metal.identity) for use
#   GARNET_SIGN_CA_DIR=<dir>  Optional AMFIAnchor CA signing directory
#   GARNET_BUILD_UUID=<hex>   Optional 32-hex build UUID for Contents/Resources/garnet-abi
#   SIGN=0|1                  Sign bundle (default: 1 on Darwin)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd -P)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd -P)"
. "${SCRIPT_DIR}/pgo-common.sh"

fail() {
    printf 'build-native-metal.sh: ERROR: %s\n' "$*" >&2
    exit 1
}

usage() {
    cat >&2 <<'EOF'
Usage:
  build-native-metal.sh --out-dir <dir> [options]
  build-native-metal.sh --self-check

Options:
  --out-dir <dir>           Output directory for GarnetMetal.bundle (must be outside repo)
  --mesa-src <dir>          Mesa 27 source checkout (or GARNET_MESA_SRC)
  --mesa-build-dir <dir>    Mesa 27 zero-libvtn build dir (or GARNET_MESA_BUILD_DIR)
  --native-metal-dir <dir>  NativeMetal-AMD checkout (or GARNET_NATIVEMETAL_SRC)
  --vt-lib <dylib>          Optional x86_64 libgarnetvt.dylib to sign and stage in Contents/MacOS/
  --bvh8-bundle <file>      Baked bvh8_gfx12.gmnirb1 to verify and stage into Resources/
  --fsr3-bundle <file>      Baked fsr3_gfx12.gmnirb1 to verify and stage into Resources/
  --nir-bundle <file>       Baked GMNIRB1 shader bundle to verify and stage into Resources/ (repeatable)
  --fsr3-sdk <dir>          FidelityFX SDK 2.4.0 checkout or its Kits/FidelityFX folder, needed for
                            MetalFX (or GARNET_FFX_SDK); release builds fail without it
  --mode release|debug      Build profile (default: release)
  --dry-run                 Resolve inputs, export list, and flags without compiling
  --self-check              Run offline Linux/macOS self-check (CLI, exports, manifests)
  -h, --help                Show this help
EOF
}

# Explicit public symbol export list for pure-native GarnetMetal.bundle.
# Keeps all Mesa NIR/ACO/AMD and NativeMetal-AMD C++ symbols hidden from host processes.
emit_export_list() {
    local dst="$1"
    cat > "${dst}" <<'EOF'
_OBJC_CLASS_$_GarnetDevice
_OBJC_METACLASS_$_GarnetDevice
EOF
}

validate_export_list() {
    local exp_file="$1"
    [ -s "${exp_file}" ] || fail "symbol export list is missing or empty: ${exp_file}"
    local count=0
    local line
    while IFS= read -r line; do
        [ -n "${line}" ] || continue
        case "${line}" in
            \#*) continue ;;
            _OBJC_CLASS_\$_GarnetDevice|_OBJC_METACLASS_\$_GarnetDevice)
                count=$((count + 1))
                ;;
            *)
                fail "unexpected symbol in pure-native export list: ${line}"
                ;;
        esac
    done < "${exp_file}"
    [ "${count}" -eq 2 ] || fail "export list must contain exactly 2 GarnetDevice ObjC symbols (got ${count})"
}

# Verify a baked GMNIRB1 shader container: regular non-symlink file, >= 128B header,
# exact 'GMNIRB1\0' magic, format_version == 1, entry_count > 0, and zero SPIR-V magic.
verify_gmnirb1_bundle() {
    local path="$1"
    [ -f "${path}" ] && [ ! -L "${path}" ] || fail "invalid GMNIRB1 bundle (must be regular non-symlink file): ${path}"
    python3 - "${path}" <<'PY' || fail "GMNIRB1 verification failed: ${path}"
import struct, sys
from pathlib import Path

p = Path(sys.argv[1])
data = p.read_bytes()
if len(data) < 128:
    sys.stderr.write(f"truncated GMNIRB1 header ({len(data)} bytes < 128): {p}\n")
    sys.exit(1)
if data[:8] != b"GMNIRB1\x00":
    sys.stderr.write(f"invalid GMNIRB1 magic {data[:8]!r}: {p}\n")
    sys.exit(1)
fmt_ver, entry_count = struct.unpack_from("<II", data, 8)
if fmt_ver != 1:
    sys.stderr.write(f"unsupported GMNIRB1 format version {fmt_ver} (expected 1): {p}\n")
    sys.exit(1)
if entry_count == 0 or entry_count > 8192:
    sys.stderr.write(f"invalid GMNIRB1 entry count {entry_count}: {p}\n")
    sys.exit(1)
if len(data) < 128 + entry_count * 128:
    sys.stderr.write(f"truncated GMNIRB1 TOC ({len(data)} bytes for {entry_count} entries): {p}\n")
    sys.exit(1)
# Fail closed if any little-endian or big-endian SPIR-V magic word appears in the container.
for magic in (b"\x03\x02\x23\x07", b"\x07\x23\x02\x03"):
    if magic in data:
        sys.stderr.write(f"forbidden SPIR-V magic found in GMNIRB1 container: {p}\n")
        sys.exit(1)
PY
}

verify_required_nir_bundles() {
    local mode="$1" res_dir="$2" has_fsr3="$3" allow_no_bvh8="$4" allow_no_fsr3="$5"
    [ "${mode}" = "release" ] || return 0
    if [ "${allow_no_bvh8}" != "1" ]; then
        [ -f "${res_dir}/bvh8_gfx12.gmnirb1" ] \
            || fail "release mode requires baked bvh8_gfx12.gmnirb1 (--bvh8-bundle / GARNET_BVH8_NIR_BUNDLE / --nir-bundle; set GARNET_ALLOW_NO_BVH8=1 to override)"
    fi
    if [ "${has_fsr3}" = "1" ] && [ "${allow_no_fsr3}" != "1" ]; then
        [ -f "${res_dir}/fsr3_gfx12.gmnirb1" ] \
            || fail "release mode with FSR3 SDK requires baked fsr3_gfx12.gmnirb1 (--fsr3-bundle / GARNET_FSR3_NIR_BUNDLE / --nir-bundle; set GARNET_ALLOW_NO_FSR3=1 to override)"
    fi
}

# Resolve Mesa 27 zero-libvtn static archives from a Mesa build directory.
# Populates global MESA_ARCHIVES array and MESA_ABI_HEADER path.
resolve_mesa_archives() {
    local bdir="$1"
    MESA_ARCHIVES=()
    MESA_ABI_HEADER="${bdir}/garnet_mesa_abi_flags.h"

    [ -d "${bdir}" ] || fail "Mesa build directory not found: ${bdir}"
    [ -f "${MESA_ABI_HEADER}" ] || fail "missing ${MESA_ABI_HEADER} (run tools/rdna4/build-nir-aco.sh first)"

    # Hard fail-closed guard: refuse any Mesa build directory containing libvtn.a.
    if [ -e "${bdir}/src/compiler/spirv/libvtn.a" ]; then
        fail "forbidden SPIR-V archive present in Mesa build dir: ${bdir}/src/compiler/spirv/libvtn.a"
    fi

    local manifest="${bdir}/garnet_mesa_compiler_libs.txt"
    if [ -f "${manifest}" ]; then
        local line
        while IFS= read -r line; do
            [ -n "${line}" ] || continue
            case "${line}" in
                *libvtn*|*spirv*|*radv*|*vulkan_radeon*|*garnet_m2vrt*|*garnetxlate*)
                    fail "forbidden library entry in ${manifest}: ${line}"
                    ;;
            esac
            [ -f "${line}" ] || fail "missing Mesa archive listed in manifest: ${line}"
            MESA_ARCHIVES+=("${line}")
        done < "${manifest}"
    else
        local req_rel
        for req_rel in \
            src/compiler/nir/libnir.a \
            src/amd/compiler/libaco.a \
            src/amd/common/libamd_common.a \
            src/compiler/libcompiler.a \
            src/util/libmesa_util.a \
            src/util/libmesa_util_simd.a \
            src/c11/impl/libmesa_util_c11.a \
            src/util/blake3/libblake3.a; do
            [ -f "${bdir}/${req_rel}" ] || fail "missing required Mesa archive: ${bdir}/${req_rel}"
            MESA_ARCHIVES+=("${bdir}/${req_rel}")
        done

        # Support both Mesa naming variants for AMD addrlib.
        if [ -f "${bdir}/src/amd/addrlib/libamdgpu_addrlib.a" ]; then
            MESA_ARCHIVES+=("${bdir}/src/amd/addrlib/libamdgpu_addrlib.a")
        elif [ -f "${bdir}/src/amd/addrlib/libaddrlib.a" ]; then
            MESA_ARCHIVES+=("${bdir}/src/amd/addrlib/libaddrlib.a")
        else
            fail "missing required Mesa addrlib archive (libamdgpu_addrlib.a or libaddrlib.a) in ${bdir}/src/amd/addrlib"
        fi

        local opt_rel
        for opt_rel in \
            src/util/libmesa_util_clflush.a \
            src/util/libmesa_util_clflushopt.a; do
            if [ -f "${bdir}/${opt_rel}" ]; then
                MESA_ARCHIVES+=("${bdir}/${opt_rel}")
            fi
        done
    fi

    [ "${#MESA_ARCHIVES[@]}" -ge 9 ] || fail "resolved too few Mesa static archives (${#MESA_ARCHIVES[@]})"
}

# The Mesa archives must carry the same profile as the bundle they are linked into.
verify_mesa_pgo_tag() {
    local bdir="$1" want="$2" have="off"
    [ ! -f "${bdir}/garnet_mesa_pgo.txt" ] || have="$(cat "${bdir}/garnet_mesa_pgo.txt")"
    [ "${have}" = "${want}" ] ||
        fail "Mesa archives in ${bdir} have PGO state '${have}', the bundle needs '${want}'; rebuild them with build-nir-aco.sh"
}

collect_nativemetal_sources() {
    local nm_dir="$1"
    local adir="${nm_dir}/air/compiler"
    local cdir="${nm_dir}/amd/compiler"
    [ -d "${adir}" ] || fail "NativeMetal-AMD AIR compiler directory not found: ${adir}"
    [ -d "${cdir}" ] || fail "NativeMetal-AMD compiler directory not found: ${cdir}"
    NM_SRCS=(
        "${adir}/nm_mtlb_parser.cpp"
        "${adir}/bitcode/nm_bitcode_stream.cpp"
        "${adir}/bitcode/nm_bitcode_tables.cpp"
        "${adir}/bitcode/nm_bitcode_func.cpp"
        "${adir}/nm_air_metadata.cpp"
        "${adir}/nm_air_mpp.cpp"
        "${adir}/nm_air_log.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_driver.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_stitch.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_types_args.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_constants.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_mem_cast.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_tex_img.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_intrinsics.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_icb_render.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_wmma_tensor.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_simd_matrix.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_tensor_ops.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_tensor_matmul.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_tensor_products.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_tensor_conv.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_mesh_tess_tile.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_log.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_rt.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_rt_cm.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_insts.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_ptr_prepass.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_sccp.cpp"
        "${adir}/air_to_nir/nm_air_to_nir_cfg.cpp"
        "${cdir}/aco_bridge/gm_mesa_aco_target_partial.cpp"
        "${cdir}/aco_bridge/gm_mesa_aco_descriptors.cpp"
        "${cdir}/aco_bridge/gm_mesa_aco_compile.cpp"
        "${cdir}/aco_bridge/gm_mesa_aco_fsr3.cpp"
        "${cdir}/aco_bridge/gm_mesa_aco_rt.cpp"
        "${cdir}/gfx_bridge/gm_mesa_gfx_abi_io.cpp"
        "${cdir}/gfx_bridge/gm_mesa_gfx_ordered.cpp"
        "${cdir}/gfx_bridge/gm_mesa_gfx_lower.cpp"
        "${cdir}/gfx_bridge/gm_mesa_gfx_mesh_tess.cpp"
        "${cdir}/gfx_bridge/gm_mesa_gfx_parts.cpp"
        "${cdir}/meta_compute/gm_nir_meta_blit.cpp"
        "${cdir}/meta_compute/gm_nir_meta_mtl4.cpp"
        "${cdir}/meta_compute/gm_nir_meta_ai_fx.cpp"
        "${cdir}/meta_compute/gm_nir_meta_icb.cpp"
        "${cdir}/gm_nir_meta_gfx.cpp"
    )
    local s
    for s in "${NM_SRCS[@]}"; do
        [ -f "${s}" ] || fail "missing NativeMetal-AMD compiler source: ${s}"
    done
}

collect_garnet_native_sources() {
    local native_dir="${REPO_ROOT}/src/garnet-metal/native"
    [ -d "${native_dir}" ] || fail "Garnet native runtime directory not found: ${native_dir}"
    GARNET_NATIVE_SRCS=()
    local f
    for f in "${native_dir}"/gm_native_*.cpp "${native_dir}"/gm_native_*.mm "${native_dir}"/gm_native_*.m; do
        [ -f "${f}" ] || continue
        GARNET_NATIVE_SRCS+=("${f}")
    done
    GARNET_NATIVE_SRCS+=("${REPO_ROOT}/src/garnet-metal/core/gm_gate_policy.c")
    [ "${#GARNET_NATIVE_SRCS[@]}" -gt 0 ] || fail "no gm_native_*.cpp sources found in ${native_dir}"
}

resolve_output_dir() {
    local path="$1"
    local suffix=""
    case "${path}" in
        /*) ;;
        *) path="${PWD}/${path}" ;;
    esac
    while [ ! -d "${path}" ]; do
        [ ! -e "${path}" ] && [ ! -L "${path}" ] || fail "not a directory: ${path}"
        suffix="/$(basename "${path}")${suffix}"
        path="$(dirname "${path}")"
    done
    path="$(cd "${path}" && pwd -P)"
    case "${suffix}/" in
        */../*|*/./*) fail "--out-dir must not contain unresolved . or .. components" ;;
    esac
    printf '%s%s\n' "${path%/}" "${suffix}"
}

run_self_check() {
    command -v python3 >/dev/null 2>&1 || fail "python3 is required for --self-check"

    local work
    work="$(mktemp -d "${TMPDIR:-/tmp}/garnet-native-metal-selfcheck.XXXXXX")"
    trap 'rm -rf "${work}"' RETURN

    # 1. Verify symbol export list generation & validation.
    local exp_file="${work}/GarnetMetal.exports"
    emit_export_list "${exp_file}"
    validate_export_list "${exp_file}"

    local bad_exp="${work}/bad.exports"
    printf '_OBJC_CLASS_$_GarnetDevice\n_nir_shader_create\n' > "${bad_exp}"
    if (validate_export_list "${bad_exp}") 2>/dev/null; then
        fail "self-check: bad symbol export list unexpectedly passed"
    fi

    # 2. Verify CLI fails closed on unknown or legacy Vulkan/m2vrt flags.
    if bash "${SCRIPT_DIR}/build-native-metal.sh" --unknown-flag 2>/dev/null; then
        fail "self-check: unknown flag unexpectedly succeeded"
    fi
    if bash "${SCRIPT_DIR}/build-native-metal.sh" --radv-lib /tmp/fake.dylib 2>/dev/null; then
        fail "self-check: forbidden --radv-lib flag unexpectedly succeeded"
    fi
    if bash "${SCRIPT_DIR}/build-native-metal.sh" --m2vrt-lib /tmp/fake.dylib 2>/dev/null; then
        fail "self-check: forbidden --m2vrt-lib flag unexpectedly succeeded"
    fi

    # 3. Verify Mesa archive resolution (both libamdgpu_addrlib.a and libaddrlib.a) & libvtn refusal.
    local mock_mesa="${work}/mesa-build"
    local rel
    for rel in \
        src/compiler/nir/libnir.a \
        src/amd/compiler/libaco.a \
        src/amd/common/libamd_common.a \
        src/amd/addrlib/libamdgpu_addrlib.a \
        src/compiler/libcompiler.a \
        src/util/libmesa_util.a \
        src/util/libmesa_util_simd.a \
        src/c11/impl/libmesa_util_c11.a \
        src/util/blake3/libblake3.a; do
        mkdir -p "$(dirname "${mock_mesa}/${rel}")"
        printf '!<arch>\n' > "${mock_mesa}/${rel}"
    done
    printf '#define GARNET_MESA_ABI_HASH 0x1ULL\n' > "${mock_mesa}/garnet_mesa_abi_flags.h"
    resolve_mesa_archives "${mock_mesa}"

    # Switch addrlib name to libaddrlib.a and verify alias resolution passes.
    mv "${mock_mesa}/src/amd/addrlib/libamdgpu_addrlib.a" "${mock_mesa}/src/amd/addrlib/libaddrlib.a"
    resolve_mesa_archives "${mock_mesa}"

    # Poison Mesa build dir with libvtn.a and verify fail-closed rejection.
    mkdir -p "${mock_mesa}/src/compiler/spirv"
    printf '!<arch>\n' > "${mock_mesa}/src/compiler/spirv/libvtn.a"
    if (resolve_mesa_archives "${mock_mesa}") 2>/dev/null; then
        fail "self-check: Mesa build dir containing libvtn.a unexpectedly passed"
    fi
    rm -f "${mock_mesa}/src/compiler/spirv/libvtn.a"

    # 4. Verify pure-native runtime source discovery in current checkout.
    collect_garnet_native_sources

    # 5. Verify GMNIRB1 bundle validation & release-mode required bundle gates.
    local mock_nir_dir="${work}/nir-check"
    mkdir -p "${mock_nir_dir}"
    python3 - "${mock_nir_dir}" <<'PY'
import struct, sys
from pathlib import Path

d = Path(sys.argv[1])
valid = bytearray(256)
valid[0:8] = b"GMNIRB1\x00"
struct.pack_into("<II", valid, 8, 1, 1)
(d / "bvh8_gfx12.gmnirb1").write_bytes(bytes(valid))
(d / "fsr3_gfx12.gmnirb1").write_bytes(bytes(valid))

bad_magic = bytearray(valid)
bad_magic[0:8] = b"BADMAG1\x00"
(d / "bad_magic.gmnirb1").write_bytes(bytes(bad_magic))

bad_spirv = bytearray(valid)
bad_spirv[200:204] = b"\x03\x02\x23\x07"
(d / "bad_spirv.gmnirb1").write_bytes(bytes(bad_spirv))

(d / "truncated.gmnirb1").write_bytes(b"GMNIRB1\x00" + b"\x00" * 32)
PY
    verify_gmnirb1_bundle "${mock_nir_dir}/bvh8_gfx12.gmnirb1"
    verify_gmnirb1_bundle "${mock_nir_dir}/fsr3_gfx12.gmnirb1"
    if (verify_gmnirb1_bundle "${mock_nir_dir}/bad_magic.gmnirb1") 2>/dev/null; then
        fail "self-check: bad GMNIRB1 magic unexpectedly passed"
    fi
    if (verify_gmnirb1_bundle "${mock_nir_dir}/bad_spirv.gmnirb1") 2>/dev/null; then
        fail "self-check: GMNIRB1 containing SPIR-V magic unexpectedly passed"
    fi
    if (verify_gmnirb1_bundle "${mock_nir_dir}/truncated.gmnirb1") 2>/dev/null; then
        fail "self-check: truncated GMNIRB1 unexpectedly passed"
    fi
    verify_required_nir_bundles release "${mock_nir_dir}" 1 0 0
    rm -f "${mock_nir_dir}/fsr3_gfx12.gmnirb1"
    if (verify_required_nir_bundles release "${mock_nir_dir}" 1 0 0) 2>/dev/null; then
        fail "self-check: missing fsr3_gfx12.gmnirb1 unexpectedly passed in release mode"
    fi
    verify_required_nir_bundles release "${mock_nir_dir}" 1 0 1
    rm -f "${mock_nir_dir}/bvh8_gfx12.gmnirb1"
    if (verify_required_nir_bundles release "${mock_nir_dir}" 0 0 0) 2>/dev/null; then
        fail "self-check: missing bvh8_gfx12.gmnirb1 unexpectedly passed in release mode"
    fi
    verify_required_nir_bundles release "${mock_nir_dir}" 0 1 0

    # 6. Verify native file size limits, native test registrations, and manifest self-test.
    local manifest_checker="${REPO_ROOT}/tools/ci/verify-native-manifests.py"
    [ -f "${manifest_checker}" ] || fail "missing manifest checker: ${manifest_checker}"
    python3 "${manifest_checker}" --self-test
    python3 "${manifest_checker}" --repo-root "${REPO_ROOT}"

    printf 'build-native-metal.sh: SELF-CHECK PASS (exports, CLI guards, Mesa archive checks, GMNIRB1 checks, manifest gate verified)\n'
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

OUT_DIR=""
MESA_SRC="${GARNET_MESA_SRC:-}"
MESA_BUILD_DIR="${GARNET_MESA_BUILD_DIR:-}"
NATIVEMETAL_SRC="${GARNET_NATIVEMETAL_SRC:-}"
VT_LIB="${GARNET_VT_LIB:-}"
BVH8_BUNDLE="${GARNET_BVH8_NIR_BUNDLE:-}"
FSR3_BUNDLE="${GARNET_FSR3_NIR_BUNDLE:-}"
FSR3_SDK="${GARNET_FFX_SDK:-}"
BUILD_MODE="release"
DRY_RUN=0
SELF_CHECK=0
NIR_BUNDLES=()

while [ "$#" -gt 0 ]; do
    case "$1" in
        --out-dir)
            [ "$#" -ge 2 ] || fail "--out-dir requires a value"
            OUT_DIR="$2"
            shift 2
            ;;
        --mesa-src)
            [ "$#" -ge 2 ] || fail "--mesa-src requires a value"
            MESA_SRC="$2"
            shift 2
            ;;
        --mesa-build-dir)
            [ "$#" -ge 2 ] || fail "--mesa-build-dir requires a value"
            MESA_BUILD_DIR="$2"
            shift 2
            ;;
        --native-metal-dir)
            [ "$#" -ge 2 ] || fail "--native-metal-dir requires a value"
            NATIVEMETAL_SRC="$2"
            shift 2
            ;;
        --vt-lib)
            [ "$#" -ge 2 ] || fail "--vt-lib requires a value"
            VT_LIB="$2"
            shift 2
            ;;
        --bvh8-bundle)
            [ "$#" -ge 2 ] || fail "--bvh8-bundle requires a value"
            BVH8_BUNDLE="$2"
            shift 2
            ;;
        --fsr3-bundle)
            [ "$#" -ge 2 ] || fail "--fsr3-bundle requires a value"
            FSR3_BUNDLE="$2"
            shift 2
            ;;
        --nir-bundle)
            [ "$#" -ge 2 ] || fail "--nir-bundle requires a value"
            NIR_BUNDLES+=("$2")
            shift 2
            ;;
        --fsr3-sdk)
            [ "$#" -ge 2 ] || fail "--fsr3-sdk requires a value"
            FSR3_SDK="$2"
            shift 2
            ;;
        --mode)
            [ "$#" -ge 2 ] || fail "--mode requires release or debug"
            BUILD_MODE="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --self-check)
            SELF_CHECK=1
            shift
            ;;
        --radv-lib|--m2vrt-lib|--xlate-lib|--spvcache)
            fail "forbidden legacy flag '$1': pure-native GarnetMetal.bundle forbids RADV, m2vrt, xlate, and spvcache"
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            fail "unknown argument: $1"
            ;;
    esac
done

if [ "${SELF_CHECK}" = "1" ]; then
    run_self_check
    exit 0
fi

case "${BUILD_MODE}" in
    release|debug) ;;
    *) fail "invalid --mode '${BUILD_MODE}' (expected release or debug)" ;;
esac

# Fail closed if legacy runtime dylib env vars are forced into pure-native build.
if [ -n "${GARNET_RADV_LIB:-}" ] || [ -n "${GARNET_M2VRT_LIB:-}" ] || [ -n "${GARNET_XLATE_LIB:-}" ]; then
    fail "GARNET_RADV_LIB / GARNET_M2VRT_LIB / GARNET_XLATE_LIB must be unset for pure-native static builds"
fi

[ -n "${OUT_DIR}" ] || fail "--out-dir is required (or pass --self-check)"
OUT_DIR="$(resolve_output_dir "${OUT_DIR}")"
case "${OUT_DIR}/" in
    "${REPO_ROOT}/"*) fail "--out-dir must be outside the repository: ${OUT_DIR}" ;;
esac

if [ -n "${FSR3_SDK}" ]; then
    [ ! -d "${FSR3_SDK}/Kits/FidelityFX" ] || FSR3_SDK="${FSR3_SDK}/Kits/FidelityFX"
    [ -f "${FSR3_SDK}/upscalers/fsr3/include/ffx_fsr3upscaler.h" ] ||
        fail "not a FidelityFX SDK 2.4.0 checkout: ${FSR3_SDK}"
    FSR3_SDK="$(cd "${FSR3_SDK}" && pwd -P)"
elif [ "${BUILD_MODE}" = "release" ] && [ "${GARNET_ALLOW_NO_FSR3:-0}" != "1" ] && [ "${DRY_RUN}" != "1" ]; then
    fail "--fsr3-sdk or GARNET_FFX_SDK is required in release mode; without it MetalFX does not work (GARNET_ALLOW_NO_FSR3=1 to build anyway)"
fi

BASELINE="${GARNET_OPT_BASELINE:-0}"
LTO_MODE="${GARNET_LTO_MODE:-thin}"
PGO_MODE="${GARNET_METAL_PGO:-off}"
if [ "${BASELINE}" = "1" ] || [ "${BUILD_MODE}" = "debug" ]; then
    LTO_MODE="off"
    PGO_MODE="off"
fi
PGO_DIR="${GARNET_METAL_PGO_DIR:-}"
PGO_PROFDATA="${PGO_DIR}/${GARNET_NATIVE_PROFDATA_NAME}"
garnet_pgo_set_flags "${PGO_MODE}" "${PGO_PROFDATA}" || exit 1
SIGN="${SIGN:-1}"

OPT_FLAGS=()
LTO_LINK_FLAGS=()
if [ "${BUILD_MODE}" = "debug" ]; then
    OPT_FLAGS+=(-O1 -g)
else
    OPT_FLAGS+=(-O2 -gline-tables-only -DNDEBUG)
    if [ "${BASELINE}" != "1" ]; then
        OPT_FLAGS+=(-march=x86-64-v3)
    fi
fi

case "${LTO_MODE}" in
    off|none) LTO_MODE="off" ;;
    thin)
        OPT_FLAGS+=(-flto=thin)
        LTO_LINK_FLAGS+=(-flto=thin "-Wl,-cache_path_lto,${OUT_DIR}/.lto-cache-native")
        ;;
    full|fat)
        OPT_FLAGS+=(-flto=full)
        LTO_LINK_FLAGS+=(-flto=full)
        ;;
    *) fail "invalid GARNET_LTO_MODE='${LTO_MODE}' (expected off|thin|full)" ;;
esac

OPT_FLAGS+=("${PGO_CFLAGS[@]+"${PGO_CFLAGS[@]}"}")

if [ "${DRY_RUN}" = "1" ]; then
    printf 'MODE=%s BASELINE=%s LTO_MODE=%s PGO_MODE=%s VISIBILITY=-fvisibility=hidden EXPORT_LIST=GarnetDevice_only\n' \
        "${BUILD_MODE}" "${BASELINE}" "${LTO_MODE}" "${PGO_MODE}"
    printf 'FSR3_SDK=%s VT_LIB=%s BVH8_BUNDLE=%s FSR3_BUNDLE=%s\n' \
        "${FSR3_SDK:-none}" "${VT_LIB:-none}" "${BVH8_BUNDLE:-none}" "${FSR3_BUNDLE:-none}"
    printf 'OPT_FLAGS=%s\n' "${OPT_FLAGS[*]}"
    exit 0
fi

[ "$(uname -s)" = "Darwin" ] || fail "macOS (Darwin) host is required to link GarnetMetal.bundle (use --self-check on Linux)"
[ -n "${MESA_SRC}" ] || fail "--mesa-src or GARNET_MESA_SRC is required"
[ -n "${MESA_BUILD_DIR}" ] || fail "--mesa-build-dir or GARNET_MESA_BUILD_DIR is required"
[ -n "${NATIVEMETAL_SRC}" ] || fail "--native-metal-dir or GARNET_NATIVEMETAL_SRC is required"

MESA_SRC="$(cd "${MESA_SRC}" && pwd -P)"
MESA_BUILD_DIR="$(cd "${MESA_BUILD_DIR}" && pwd -P)"
NATIVEMETAL_SRC="$(cd "${NATIVEMETAL_SRC}" && pwd -P)"

resolve_mesa_archives "${MESA_BUILD_DIR}"
if [ "${PGO_MODE}" = "use" ]; then
    garnet_pgo_verify_identity "${PGO_DIR}" "${REPO_ROOT}" "${MESA_SRC}" "${NATIVEMETAL_SRC}" || exit 1
fi
verify_mesa_pgo_tag "${MESA_BUILD_DIR}" "$(garnet_pgo_tag "${PGO_MODE}" "${PGO_PROFDATA}")"
collect_nativemetal_sources "${NATIVEMETAL_SRC}"
collect_garnet_native_sources

for cmd in clang clang++ python3 strip nm otool codesign tar; do
    command -v "${cmd}" >/dev/null 2>&1 || fail "required tool not found: ${cmd}"
done

JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
STAGE_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/garnet-native-metal-stage.XXXXXX")"
trap 'rm -rf "${STAGE_ROOT}"' EXIT

OBJ_DIR="${STAGE_ROOT}/obj"
BUNDLE="${STAGE_ROOT}/GarnetMetal.bundle"
EXPORTS_FILE="${STAGE_ROOT}/GarnetMetal.exports"
LINK_MAP="${STAGE_ROOT}/GarnetMetal.link.map"

mkdir -p "${OBJ_DIR}" "${BUNDLE}/Contents/MacOS" "${BUNDLE}/Contents/Resources"
if [ "${LTO_MODE}" = "thin" ]; then
    mkdir -p "${OUT_DIR}/.lto-cache-native"
fi

emit_export_list "${EXPORTS_FILE}"
validate_export_list "${EXPORTS_FILE}"

MESA_INC_FLAGS=(
    -include "${MESA_ABI_HEADER}"
    -I"${MESA_BUILD_DIR}"
    -I"${MESA_SRC}/include"
    -I"${MESA_SRC}/include/darwin"
    -I"${MESA_SRC}/src"
    -I"${MESA_SRC}/src/compiler"
    -I"${MESA_SRC}/src/compiler/nir"
    -I"${MESA_SRC}/src/amd"
    -I"${MESA_SRC}/src/amd/common"
    -I"${MESA_SRC}/src/amd/compiler"
    -I"${MESA_SRC}/src/amd/addrlib/inc"
    -I"${MESA_SRC}/src/util"
    -I"${MESA_BUILD_DIR}/src"
    -I"${MESA_BUILD_DIR}/src/compiler"
    -I"${MESA_BUILD_DIR}/src/compiler/nir"
    -I"${MESA_BUILD_DIR}/src/amd/common"
    -I"${MESA_BUILD_DIR}/src/amd/compiler"
    -I"${MESA_BUILD_DIR}/src/util"
    -I"${MESA_BUILD_DIR}/src/util/format"
)

NM_INC_FLAGS=(
    -I"${NATIVEMETAL_SRC}/air/compiler"
    -I"${NATIVEMETAL_SRC}/air/compiler/air_to_nir"
    -I"${NATIVEMETAL_SRC}/air/compiler/bitcode"
    -I"${NATIVEMETAL_SRC}/amd/compiler"
    -I"${NATIVEMETAL_SRC}/amd/compiler/aco_bridge"
    -I"${NATIVEMETAL_SRC}/amd/compiler/gfx_bridge"
    -I"${NATIVEMETAL_SRC}/amd/compiler/meta_compute"
)

# Part of every shader cache key, so cached machine code never outlives the compiler that made it.
AIR_COMPILER_DIGEST="$(cd "${NATIVEMETAL_SRC}" &&
    find air/compiler amd/compiler -type f \( -name '*.cpp' -o -name '*.h' \) -print0 | LC_ALL=C sort -z |
    xargs -0 shasum -a 256 | shasum -a 256 | cut -c1-16)"
[ "${#AIR_COMPILER_DIGEST}" -eq 16 ] || fail "cannot digest the AIR compiler sources"

COMMON_CFLAGS=(
    -arch x86_64
    -mmacosx-version-min=12.0
    -fvisibility=hidden
    -Wall -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
    -Wno-c99-designator
    -DHAVE_AMDGPU_DARWIN=1
    -DNM_AIR_HAS_MESA=1
    -DGARNET_PURE_NATIVE_METAL=1
    -DGARNET_AIR_COMPILER_DIGEST='"'"${AIR_COMPILER_DIGEST}"'"'
    "${OPT_FLAGS[@]}"
)

FSR3_FLAGS=()
FSR3_ARCHIVES=()
if [ -n "${FSR3_SDK}" ]; then
    echo "=== Building the FidelityFX host library ==="
    FSR3_HOST="${STAGE_ROOT}/fsr3-host"
    CXX=clang++ bash "${REPO_ROOT}/third-party/fidelityfx-fsr3/build-host.sh" "${FSR3_SDK}" "${FSR3_HOST}" \
        -arch x86_64 -mmacosx-version-min=12.0 -fvisibility=hidden -fvisibility-inlines-hidden
    FSR3_ARCHIVES+=("${FSR3_HOST}/libgarnet-fsr3-host.a")
    FSR3_FLAGS+=(-DGARNET_NATIVE_FSR3=1 -isystem "${FSR3_HOST}" -I"${REPO_ROOT}/third-party/fidelityfx-fsr3")
else
    echo "WARNING: building without the FidelityFX SDK; MetalFX will be unavailable" >&2
fi

compile_unit() {
    local src="$1"
    local obj="$2"
    shift 2
    local extra=()
    case "${src}" in
        *.c)
            clang -std=gnu11 "${COMMON_CFLAGS[@]}" "$@" -c "${src}" -o "${obj}"
            return
            ;;
        *.mm) extra+=(-fobjc-arc) ;;
        *.m)
            clang -std=gnu11 -fobjc-arc "${COMMON_CFLAGS[@]}" "$@" -c "${src}" -o "${obj}"
            return
            ;;
    esac
    clang++ -std=c++20 -fvisibility-inlines-hidden -fno-c++-static-destructors "${COMMON_CFLAGS[@]}" "${extra[@]+"${extra[@]}"}" "$@" -c "${src}" -o "${obj}"
}

echo "=== Compiling NativeMetal-AMD C++20 compiler (${#NM_SRCS[@]} units, jobs=${JOBS}) ==="
idx=0
pids=()
for src in "${NM_SRCS[@]}"; do
    base="$(basename "${src}" .cpp)"
    obj="${OBJ_DIR}/nm_${idx}_${base}.o"
    compile_unit "${src}" "${obj}" "${MESA_INC_FLAGS[@]}" "${NM_INC_FLAGS[@]}" &
    pids+=($!)
    if [ "${#pids[@]}" -ge "${JOBS}" ]; then
        wait "${pids[0]}"
        pids=("${pids[@]:1}")
    fi
    idx=$((idx + 1))
done
for pid in "${pids[@]+"${pids[@]}"}"; do
    wait "${pid}"
done

echo "=== Compiling src/garnet-metal/native runtime (${#GARNET_NATIVE_SRCS[@]} units, jobs=${JOBS}) ==="
idx=0
pids=()
for src in "${GARNET_NATIVE_SRCS[@]}"; do
    base="$(basename "${src}")"
    base="${base%.*}"
    obj="${OBJ_DIR}/gm_${idx}_${base}.o"
    compile_unit "${src}" "${obj}" \
        "${MESA_INC_FLAGS[@]}" \
        -I"${REPO_ROOT}/src/garnet-metal" \
        -I"${REPO_ROOT}/src/garnet-metal/native" \
        -I"${REPO_ROOT}/src/garnet/src" \
        "${NM_INC_FLAGS[@]}" \
        "${FSR3_FLAGS[@]+"${FSR3_FLAGS[@]}"}" &
    pids+=($!)
    if [ "${#pids[@]}" -ge "${JOBS}" ]; then
        wait "${pids[0]}"
        pids=("${pids[@]:1}")
    fi
    idx=$((idx + 1))
done
for pid in "${pids[@]+"${pids[@]}"}"; do
    wait "${pid}"
done

if [ "${PGO_MODE}" = "generate" ]; then
    echo "=== Linking the offline shader compiler used for training ==="
    compile_unit "${NATIVEMETAL_SRC}/amd/tests/test_corpus_and_oracle.cpp" "${STAGE_ROOT}/corpus.o" \
        "${MESA_INC_FLAGS[@]}" "${NM_INC_FLAGS[@]}"
    mkdir -p "${OUT_DIR}"
    clang++ -arch x86_64 -mmacosx-version-min=12.0 \
        "${LTO_LINK_FLAGS[@]+"${LTO_LINK_FLAGS[@]}"}" "${PGO_LDFLAGS[@]}" "-Wl,-dead_strip" \
        "${STAGE_ROOT}/corpus.o" "${OBJ_DIR}"/nm_*.o "${MESA_ARCHIVES[@]}" \
        -framework IOKit -framework CoreFoundation -lpthread -lz -o "${OUT_DIR}/compile-corpus"
fi

echo "=== Linking pure-native GarnetMetal.bundle (zero libvtn / zero RADV / zero m2vrt) ==="
LINK_OBJS=("${OBJ_DIR}"/*.o)
clang++ \
    -arch x86_64 \
    -mmacosx-version-min=12.0 \
    -bundle \
    -fvisibility=hidden \
    "${LTO_LINK_FLAGS[@]+"${LTO_LINK_FLAGS[@]}"}" \
    "${PGO_LDFLAGS[@]+"${PGO_LDFLAGS[@]}"}" \
    "-Wl,-dead_strip" \
    "-Wl,-exported_symbols_list,${EXPORTS_FILE}" \
    "-Wl,-map,${LINK_MAP}" \
    "${LINK_OBJS[@]}" \
    "${MESA_ARCHIVES[@]}" \
    "${FSR3_ARCHIVES[@]+"${FSR3_ARCHIVES[@]}"}" \
    -framework Foundation \
    -framework Metal \
    -framework IOSurface \
    -framework IOKit \
    -framework CoreFoundation \
    -framework QuartzCore \
    -framework CoreVideo \
    -framework MetalFX \
    -lpthread -ldl -lc++ -lz \
    -o "${BUNDLE}/Contents/MacOS/GarnetMetal"

if command -v dsymutil >/dev/null 2>&1; then
    mkdir -p "${OUT_DIR}"
    rm -rf "${OUT_DIR}/GarnetMetal.bundle.dSYM"
    dsymutil "${BUNDLE}/Contents/MacOS/GarnetMetal" -o "${OUT_DIR}/GarnetMetal.bundle.dSYM"
fi
strip -x "${BUNDLE}/Contents/MacOS/GarnetMetal"

cp "${REPO_ROOT}/src/garnet-metal/Info.plist" "${BUNDLE}/Contents/Info.plist"

# Stage optional VideoToolbox bridge (libgarnetvt.dylib) alongside GarnetMetal in Contents/MacOS/.
if [ -n "${VT_LIB}" ]; then
    [ -f "${VT_LIB}" ] && [ ! -L "${VT_LIB}" ] || fail "invalid --vt-lib (must be regular non-symlink file): ${VT_LIB}"
    if ! nm -gU "${VT_LIB}" 2>/dev/null | grep -Fq '_garnet_vt_attach_metal_v2'; then
        fail "libgarnetvt.dylib missing _garnet_vt_attach_metal_v2: ${VT_LIB}"
    fi
    install -m 755 "${VT_LIB}" "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
    install_name_tool -id "@rpath/libgarnetvt.dylib" "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
fi

# Stage and verify pre-baked GMNIRB1 shader bundles (never .spv / spvcache).
if [ -n "${BVH8_BUNDLE}" ]; then
    verify_gmnirb1_bundle "${BVH8_BUNDLE}"
    cp "${BVH8_BUNDLE}" "${BUNDLE}/Contents/Resources/bvh8_gfx12.gmnirb1"
fi
if [ -n "${FSR3_BUNDLE}" ]; then
    verify_gmnirb1_bundle "${FSR3_BUNDLE}"
    cp "${FSR3_BUNDLE}" "${BUNDLE}/Contents/Resources/fsr3_gfx12.gmnirb1"
fi
for nb in "${NIR_BUNDLES[@]+"${NIR_BUNDLES[@]}"}"; do
    verify_gmnirb1_bundle "${nb}"
    cp "${nb}" "${BUNDLE}/Contents/Resources/$(basename "${nb}")"
done
verify_required_nir_bundles \
    "${BUILD_MODE}" \
    "${BUNDLE}/Contents/Resources" \
    "$([ -n "${FSR3_SDK}" ] && printf 1 || printf 0)" \
    "${GARNET_ALLOW_NO_BVH8:-0}" \
    "${GARNET_ALLOW_NO_FSR3:-0}"

# Stamp 32-byte read-only userspace G-ABI descriptor inside the bundle.
GABI_UC="$(awk '/^#define[[:space:]]+RDNA4_UC_ABI_VERSION[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetUserClientABI.h")"
GABI_NATIVE_MAJOR="$(awk '/^#define[[:space:]]+GARNET_NATIVE_ABI_VERSION[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetNativeABI.h")"
GABI_NATIVE_MINOR="$(awk '/^#define[[:space:]]+GARNET_NATIVE_ABI_MINOR[[:space:]]+/ { gsub(/[uUlL]+$/, "", $3); print $3; exit }' "${REPO_ROOT}/src/garnet/src/GarnetNativeABI.h")"
GABI_UUID="${GARNET_BUILD_UUID:-00000000000000000000000000000000}"
python3 "${REPO_ROOT}/tools/rdna4/build_identity.py" garnet-abi \
    --uc "${GABI_UC}" \
    --native-major "${GABI_NATIVE_MAJOR}" \
    --native-min-minor "${GABI_NATIVE_MINOR}" \
    --build-uuid "${GABI_UUID}" \
    --out "${BUNDLE}/Contents/Resources/garnet-abi" >/dev/null

# Check the final exports before signing.
# clang exports a few profile runtime symbols from an instrumented bundle.
nm -gjU "${BUNDLE}/Contents/MacOS/GarnetMetal" | LC_ALL=C sort > "${STAGE_ROOT}/actual.exports"
if [ "${PGO_MODE}" = "generate" ]; then
    grep '^_OBJC_' "${STAGE_ROOT}/actual.exports" > "${STAGE_ROOT}/objc.exports"
    mv "${STAGE_ROOT}/objc.exports" "${STAGE_ROOT}/actual.exports"
elif otool -l "${BUNDLE}/Contents/MacOS/GarnetMetal" | grep -q '__llvm_prf'; then
    fail "the bundle contains profiling counters; rebuild the Mesa archives with GARNET_METAL_PGO=${PGO_MODE}"
fi
cmp "${EXPORTS_FILE}" "${STAGE_ROOT}/actual.exports" || fail "unexpected GarnetMetal exports"

xattr -cr "${BUNDLE}" 2>/dev/null || true
if [ "${SIGN}" = "1" ]; then
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        bash "${REPO_ROOT}/tools/rdna4/sign-with-anchor.sh" "${GARNET_SIGN_CA_DIR}" "${BUNDLE}"
    else
        if [ -f "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib" ]; then
            codesign --force --sign - "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
            codesign --verify --strict "${BUNDLE}/Contents/MacOS/libgarnetvt.dylib"
        fi
        codesign --force --deep --sign - "${BUNDLE}"
        codesign --verify --deep --strict "${BUNDLE}"
    fi
fi

mkdir -p "${OUT_DIR}"
rm -rf "${OUT_DIR}/GarnetMetal.bundle" "${OUT_DIR}/GarnetMetal.bundle.tar"
cp "${LINK_MAP}" "${OUT_DIR}/GarnetMetal.link.map"
cp -R "${BUNDLE}" "${OUT_DIR}/GarnetMetal.bundle"
if [ "${PGO_MODE}" = "generate" ]; then
    # No tar: installers take the tar, and an instrumented bundle is for training only.
    echo "Instrumented GarnetMetal.bundle for training -> ${OUT_DIR}/GarnetMetal.bundle"
    exit 0
fi
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "${OUT_DIR}/GarnetMetal.bundle.tar" -C "${STAGE_ROOT}" GarnetMetal.bundle

echo "Pure-native GarnetMetal.bundle built and verified -> ${OUT_DIR}/GarnetMetal.bundle"
