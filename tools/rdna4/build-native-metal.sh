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
#   - Runs tools/ci/verify-native-zero-spv.py (Mesa dependency graph, link map,
#     full binary/resource byte & symbol scan) BEFORE packaging the bundle.
#
# Usage:
#   build-native-metal.sh --out-dir <dir> [--mesa-src <dir>] [--mesa-build-dir <dir>]
#                         [--native-metal-dir <dir>] [--nir-bundle <file>]...
#                         [--fsr3-sdk <dir>] [--mode release|debug] [--dry-run]
#   build-native-metal.sh --self-check
#
# Env vars:
#   GARNET_MESA_SRC           Mesa 27 source checkout (fallback for --mesa-src)
#   GARNET_MESA_BUILD_DIR     Mesa 27 zero-libvtn build dir (fallback for --mesa-build-dir)
#   GARNET_NATIVEMETAL_SRC    NativeMetal-AMD checkout (fallback for --native-metal-dir)
#   GARNET_FFX_SDK            FidelityFX SDK 2.4.0 checkout (fallback for --fsr3-sdk)
#   GARNET_ALLOW_NO_FSR3=1    Allow a release build without MetalFX support
#   GARNET_OPT_BASELINE=0|1   Omit -march=x86-64-v3 and ThinLTO when 1
#   GARNET_LTO_MODE=off|thin|full  Override LTO mode (default: thin unless baseline=1)
#   GARNET_SIGN_CA_DIR=<dir>  Optional AMFIAnchor CA signing directory
#   GARNET_BUILD_UUID=<hex>   Optional 32-hex build UUID for Contents/Resources/garnet-abi
#   SIGN=0|1                  Sign bundle (default: 1 on Darwin)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd -P)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd -P)"
VERIFIER="${REPO_ROOT}/tools/ci/verify-native-zero-spv.py"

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
  --nir-bundle <file>       Baked GMNIRB1 shader bundle to stage into Resources/ (repeatable)
  --fsr3-sdk <dir>          FidelityFX SDK 2.4.0 checkout or its Kits/FidelityFX folder, needed for
                            MetalFX (or GARNET_FFX_SDK); release builds fail without it
  --mode release|debug      Build profile (default: release)
  --dry-run                 Resolve inputs, export list, and flags without compiling
  --self-check              Run offline Linux/macOS self-check (CLI, exports, zero-SPV gate)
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

collect_nativemetal_sources() {
    local nm_dir="$1"
    local cdir="${nm_dir}/amd/compiler"
    [ -d "${cdir}" ] || fail "NativeMetal-AMD compiler directory not found: ${cdir}"
    NM_SRCS=(
        "${cdir}/gm_mtlb_parser.cpp"
        "${cdir}/bitcode/gm_bitcode_stream.cpp"
        "${cdir}/bitcode/gm_bitcode_tables.cpp"
        "${cdir}/bitcode/gm_bitcode_func.cpp"
        "${cdir}/gm_air_metadata.cpp"
        "${cdir}/gm_air_mpp.cpp"
        "${cdir}/gm_air_log.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_driver.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_stitch.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_types_args.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_constants.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_mem_cast.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_tex_img.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_intrinsics.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_icb_render.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_wmma_tensor.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_simd_matrix.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_tensor_ops.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_tensor_matmul.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_tensor_products.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_tensor_conv.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_mesh_tess_tile.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_log.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_rt.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_rt_cm.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_insts.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_ptr_prepass.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_cfg.cpp"
        "${cdir}/air_to_nir/gm_air_to_nir_sccp.cpp"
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
    [ -f "${VERIFIER}" ] || fail "missing zero-SPV verifier: ${VERIFIER}"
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

    # 5. Verify Pieces 1 & 2 integration via tools/ci/verify-native-zero-spv.py
    #    using synthetic clean and poisoned Darwin ld64 link maps + bundles.
    python3 - "${work}" "${VERIFIER}" "${REPO_ROOT}/src/garnet-metal/Info.plist" <<'PY'
import os
import struct
import subprocess
import sys
from pathlib import Path

work = Path(sys.argv[1])
verifier = Path(sys.argv[2])
info_plist = Path(sys.argv[3])


def make_macho64(dylibs, symbols, extra=b""):
    load_cmds = bytearray()
    ncmds = 0
    for d in dylibs:
        raw = d.encode("utf-8") + b"\x00"
        cmdsize = (24 + len(raw) + 7) & ~7
        load_cmds += struct.pack("<IIIIII", 0x0C, cmdsize, 24, 2, 0x10000, 0x10000)
        load_cmds += raw + b"\x00" * (cmdsize - 24 - len(raw))
        ncmds += 1
    sym_cmd_off = len(load_cmds)
    load_cmds += b"\x00" * 24
    ncmds += 1
    payload = extra + b"\x00" * ((8 - len(extra) % 8) % 8)
    symoff = 32 + len(load_cmds) + len(payload)
    strtab = bytearray(b"\x00")
    nlists = bytearray()
    for s in symbols:
        idx = len(strtab)
        strtab += s.encode("utf-8") + b"\x00"
        nlists += struct.pack("<IBBHQ", idx, 0x0F, 1, 0, 0x1000)
    stroff = symoff + len(nlists)
    load_cmds[sym_cmd_off : sym_cmd_off + 24] = struct.pack(
        "<IIIIII", 0x02, 24, symoff, len(symbols), stroff, len(strtab)
    )
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000007, 3, 8, ncmds, len(load_cmds), 0, 0)
    return bytes(hdr + load_cmds + payload + nlists + strtab)


# Clean bundle + clean ld64 link map -> MUST PASS
clean_map = work / "GarnetMetal.clean.map"
clean_map.write_text(
    "# Path: /tmp/GarnetMetal.bundle/Contents/MacOS/GarnetMetal\n"
    "# Arch: x86_64\n"
    "# Object files:\n"
    "[  0] linker synthesized\n"
    "[  1] obj/gm_native_mem.o\n"
    "[  2] mesa/release/src/compiler/nir/libnir.a(nir.c.o)\n"
    "[  3] mesa/release/src/amd/compiler/libaco.a(aco_interface.cpp.o)\n"
    "[  4] mesa/release/src/amd/common/libamd_common.a(ac_darwin_drm.c.o)\n"
    "[  5] /System/Library/Frameworks/Metal.framework/Metal\n"
    "# Symbols:\n"
    "0x00001000 0x00000040 [  1] _OBJC_CLASS_$_GarnetDevice\n",
    encoding="utf-8",
)

bundle = work / "GarnetMetal.bundle"
(bundle / "Contents/MacOS").mkdir(parents=True)
(bundle / "Contents/Resources").mkdir(parents=True)
(bundle / "Contents/Info.plist").write_bytes(info_plist.read_bytes())
(bundle / "Contents/MacOS/GarnetMetal").write_bytes(
    make_macho64(
        ["/System/Library/Frameworks/Metal.framework/Metal", "/usr/lib/libSystem.B.dylib"],
        ["_OBJC_CLASS_$_GarnetDevice", "_OBJC_METACLASS_$_GarnetDevice"],
    )
)
(bundle / "Contents/Resources/garnet-abi").write_bytes(b"GRNA" + b"\x00" * 28)
(bundle / "Contents/Resources/builtin.gmnirb1").write_bytes(b"GMNIRB1\x00clean")

r = subprocess.run(
    [
        sys.executable,
        str(verifier),
        "--no-external-tools",
        "--link-map",
        str(clean_map),
        "--scan-bundle",
        str(bundle),
    ],
    capture_output=True,
    text=True,
    check=False,
)
assert r.returncode == 0, f"clean self-check failed:\n{r.stdout}\n{r.stderr}"

# Poisoned link map -> MUST FAIL
bad_map = work / "GarnetMetal.bad.map"
bad_map.write_text(
    "# Object files:\n"
    "[  1] mesa/src/compiler/spirv/libvtn.a(spirv_to_nir.c.o)\n",
    encoding="utf-8",
)
r_bad_map = subprocess.run(
    [sys.executable, str(verifier), "--no-external-tools", "--link-map", str(bad_map)],
    capture_output=True,
    text=True,
    check=False,
)
assert r_bad_map.returncode != 0, "poisoned link map unexpectedly passed"

# Poisoned bundle (SPIR-V LE magic) -> MUST FAIL
(bundle / "Contents/Resources/poison.gmnirb1").write_bytes(
    b"GMNIRB1\x00" + struct.pack("<I", 0x07230203)
)
r_bad_spv = subprocess.run(
    [sys.executable, str(verifier), "--no-external-tools", "--scan-bundle", str(bundle)],
    capture_output=True,
    text=True,
    check=False,
)
assert r_bad_spv.returncode != 0, "poisoned SPIR-V bundle unexpectedly passed"
(bundle / "Contents/Resources/poison.gmnirb1").unlink()

# Poisoned bundle (Mach-O LC_LOAD_DYLIB libvulkan_radeon.dylib) -> MUST FAIL
(bundle / "Contents/MacOS/GarnetMetal").write_bytes(
    make_macho64(["@rpath/libvulkan_radeon.dylib"], ["_OBJC_CLASS_$_GarnetDevice"])
)
r_bad_dylib = subprocess.run(
    [sys.executable, str(verifier), "--no-external-tools", "--scan-bundle", str(bundle)],
    capture_output=True,
    text=True,
    check=False,
)
assert r_bad_dylib.returncode != 0, "poisoned libvulkan_radeon dylib bundle unexpectedly passed"
PY

    # 4. Verify pure-native file size limits, M3 test registrations, and manifest self-test.
    local manifest_checker="${REPO_ROOT}/tools/ci/verify-native-manifests.py"
    [ -f "${manifest_checker}" ] || fail "missing manifest checker: ${manifest_checker}"
    python3 "${manifest_checker}" --self-test
    python3 "${manifest_checker}" --repo-root "${REPO_ROOT}"

    printf 'build-native-metal.sh: SELF-CHECK PASS (exports, CLI guards, Mesa archive checks, manifest gate, zero-SPV Pieces 1 & 2 verified)\n'
}

# ---------------------------------------------------------------------------
# Argument parsing
# ---------------------------------------------------------------------------

OUT_DIR=""
MESA_SRC="${GARNET_MESA_SRC:-}"
MESA_BUILD_DIR="${GARNET_MESA_BUILD_DIR:-}"
NATIVEMETAL_SRC="${GARNET_NATIVEMETAL_SRC:-}"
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
if [ "${BASELINE}" = "1" ] || [ "${BUILD_MODE}" = "debug" ]; then
    LTO_MODE="off"
fi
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

if [ "${DRY_RUN}" = "1" ]; then
    printf 'MODE=%s BASELINE=%s LTO_MODE=%s VISIBILITY=-fvisibility=hidden EXPORT_LIST=GarnetDevice_only\n' \
        "${BUILD_MODE}" "${BASELINE}" "${LTO_MODE}"
    printf 'FSR3_SDK=%s\n' "${FSR3_SDK:-none}"
    printf 'OPT_FLAGS=%s\n' "${OPT_FLAGS[*]}"
    printf 'ZERO_SPV_GATE=%s\n' "${VERIFIER}"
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
collect_nativemetal_sources "${NATIVEMETAL_SRC}"
collect_garnet_native_sources

for cmd in clang clang++ python3 strip nm codesign tar; do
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
    -I"${NATIVEMETAL_SRC}/amd/compiler"
    -I"${NATIVEMETAL_SRC}/amd/compiler/aco_bridge"
    -I"${NATIVEMETAL_SRC}/amd/compiler/air_to_nir"
    -I"${NATIVEMETAL_SRC}/amd/compiler/bitcode"
    -I"${NATIVEMETAL_SRC}/amd/compiler/gfx_bridge"
    -I"${NATIVEMETAL_SRC}/amd/compiler/meta_compute"
)

# Part of every shader cache key, so cached machine code never outlives the compiler that made it.
AIR_COMPILER_DIGEST="$(cd "${NATIVEMETAL_SRC}/amd/compiler" &&
    find . -type f \( -name '*.cpp' -o -name '*.h' \) -print0 | LC_ALL=C sort -z |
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
    -DGM_AIR_HAS_MESA=1
    -DGM_AIR_USE_MESA_ABI_FLAGS=1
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
        *.mm) extra+=(-fobjc-arc) ;;
        *.m)
            clang -std=gnu11 -fobjc-arc "${COMMON_CFLAGS[@]}" "$@" -c "${src}" -o "${obj}"
            return
            ;;
    esac
    clang++ -std=c++20 -fvisibility-inlines-hidden "${COMMON_CFLAGS[@]}" "${extra[@]+"${extra[@]}"}" "$@" -c "${src}" -o "${obj}"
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

echo "=== Linking pure-native GarnetMetal.bundle (zero libvtn / zero RADV / zero m2vrt) ==="
LINK_OBJS=("${OBJ_DIR}"/*.o)
clang++ \
    -arch x86_64 \
    -mmacosx-version-min=12.0 \
    -bundle \
    -fvisibility=hidden \
    "${LTO_LINK_FLAGS[@]+"${LTO_LINK_FLAGS[@]}"}" \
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

# Stage optional pre-baked GMNIRB1 bundles (never .spv / spvcache).
for nb in "${NIR_BUNDLES[@]+"${NIR_BUNDLES[@]}"}"; do
    [ -f "${nb}" ] && [ ! -L "${nb}" ] || fail "invalid --nir-bundle (must be regular non-symlink file): ${nb}"
    cp "${nb}" "${BUNDLE}/Contents/Resources/$(basename "${nb}")"
done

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

# Check the final exports and every linked Mesa archive before signing.
nm -gjU "${BUNDLE}/Contents/MacOS/GarnetMetal" | LC_ALL=C sort > "${STAGE_ROOT}/actual.exports"
cmp "${EXPORTS_FILE}" "${STAGE_ROOT}/actual.exports" || fail "unexpected GarnetMetal exports"

GRAPH_ARGS=()
for archive in "${MESA_ARCHIVES[@]}"; do
    GRAPH_ARGS+=(--target-archive "${archive}")
done
python3 "${VERIFIER}" \
    --link-map "${LINK_MAP}" \
    --scan-bundle "${BUNDLE}" \
    --meson-build-dir "${MESA_BUILD_DIR}" "${GRAPH_ARGS[@]}"

xattr -cr "${BUNDLE}" 2>/dev/null || true
if [ "${SIGN}" = "1" ]; then
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        bash "${REPO_ROOT}/tools/rdna4/sign-with-anchor.sh" "${GARNET_SIGN_CA_DIR}" "${BUNDLE}"
    else
        codesign --force --deep --sign - "${BUNDLE}"
        codesign --verify --deep --strict "${BUNDLE}"
    fi
fi

mkdir -p "${OUT_DIR}"
rm -rf "${OUT_DIR}/GarnetMetal.bundle" "${OUT_DIR}/GarnetMetal.bundle.tar"
cp "${LINK_MAP}" "${OUT_DIR}/GarnetMetal.link.map"
cp -R "${BUNDLE}" "${OUT_DIR}/GarnetMetal.bundle"
COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "${OUT_DIR}/GarnetMetal.bundle.tar" -C "${STAGE_ROOT}" GarnetMetal.bundle

echo "Pure-native GarnetMetal.bundle built and verified -> ${OUT_DIR}/GarnetMetal.bundle"
