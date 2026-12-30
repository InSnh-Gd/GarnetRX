#!/usr/bin/env bash
# Build standalone Mesa 27 zero-libvtn static compiler & runtime libraries
# (libnir, libaco, libamd_common with Darwin ac_darwin_* on macOS, libaddrlib,
# libcompiler, libmesa_util*, libblake3) in Release and/or Debug configurations,
# and auto-generate garnet_mesa_abi_flags.h from compile_commands.json.
#
# Usage:
#   build-nir-aco.sh [MESA_SRC] OUT_DIR [--mode release|debug|both]
#
# Env vars:
#   GARNET_MESA_SRC           Fallback Mesa source path if only OUT_DIR is given.
#   GARNET_MESA_BUILD_MODE    Default build mode (both|release|debug). Default: both.
#   GARNET_OPT_BASELINE=0|1   Omit -march=x86-64-v3 on x86_64 release builds.
#   GARNET_METAL_PGO=off|generate|use  PGO mode of the release archives (default: off).
#   GARNET_METAL_PGO_DIR=<dir>         Holds native-metal.profdata when GARNET_METAL_PGO=use.
#   MESON / NINJA             Optional meson / ninja binary overrides.
set -euo pipefail
. "$(cd "$(dirname "$0")" && pwd -P)/pgo-common.sh"

MESON_BIN="${MESON:-meson}"
NINJA_BIN="${NINJA:-ninja}"

usage() {
    echo "usage: build-nir-aco.sh [MESA_SRC] OUT_DIR [--mode release|debug|both]" >&2
    exit 1
}

MODE="${GARNET_MESA_BUILD_MODE:-both}"
POSITIONAL=()
while [ "$#" -gt 0 ]; do
    case "$1" in
        --mode)
            [ "$#" -ge 2 ] || usage
            MODE="$2"
            shift 2
            ;;
        -h|--help)
            usage
            ;;
        *)
            POSITIONAL+=("$1")
            shift
            ;;
    esac
done

case "${#POSITIONAL[@]}" in
    1)
        SRC="${GARNET_MESA_SRC:?set GARNET_MESA_SRC or pass MESA_SRC}"
        OUT="${POSITIONAL[0]}"
        ;;
    2)
        SRC="${POSITIONAL[0]}"
        OUT="${POSITIONAL[1]}"
        ;;
    *)
        usage
        ;;
esac

case "$MODE" in
    release) MODES=(release) ;;
    debug)   MODES=(debug) ;;
    both)    MODES=(release debug) ;;
    *)
        echo "error: invalid --mode '$MODE' (expected release, debug, or both)" >&2
        exit 1
        ;;
esac

PGO_MODE="${GARNET_METAL_PGO:-off}"
[ "${GARNET_OPT_BASELINE:-0}" != "1" ] || PGO_MODE=off
garnet_pgo_set_flags "$PGO_MODE" "${GARNET_METAL_PGO_DIR:-}/$GARNET_NATIVE_PROFDATA_NAME"
if [ "$PGO_MODE" != off ]; then
    case "$("${CC:-cc}" --version 2>/dev/null)" in
        *clang*) ;;
        *) echo "error: GARNET_METAL_PGO=$PGO_MODE needs Clang, but CC is ${CC:-cc}" >&2; exit 1 ;;
    esac
fi

SRC=$(cd "$SRC" && pwd -P)
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd -P)

MESA_COMMIT=$(git -C "$SRC" rev-parse --short=12 HEAD 2>/dev/null || echo "unknown")
UNAME_S=$(uname -s)
UNAME_M=$(uname -m)

PLATFORM_OPT="-Dplatforms="
EXTRA_PLATFORM_MESON_ARGS=()
if [ "$UNAME_S" = "Darwin" ]; then
    PLATFORM_OPT="-Dplatforms=macos"
    EXTRA_PLATFORM_MESON_ARGS+=("-Dzstd=disabled")
fi

AMD_LLVM_OPT="-Damd-use-llvm=false"
if grep -q "'amd-options'" "$SRC/meson.options" 2>/dev/null; then
    AMD_LLVM_OPT="-Damd-options="
fi

BASE_TARGETS=(
    src/compiler/nir/libnir.a
    src/amd/compiler/libaco.a
    src/amd/common/libamd_common.a
    src/amd/addrlib/libaddrlib.a
    src/compiler/libcompiler.a
    src/util/libmesa_util.a
    src/util/libmesa_util_simd.a
    src/c11/impl/libmesa_util_c11.a
    src/util/blake3/libblake3.a
)

OPTIONAL_TARGETS=(
    src/util/libmesa_util_clflush.a
    src/util/libmesa_util_clflushopt.a
)

generate_abi_header() {
    local bdir="$1"
    local mode="$2"
    local out_hdr="$bdir/garnet_mesa_abi_flags.h"
    python3 - "$bdir/compile_commands.json" "$out_hdr" "$mode" "$MESA_COMMIT" "$UNAME_S" <<'PY'
import hashlib
import json
import shlex
import sys
from pathlib import Path

cc_path = Path(sys.argv[1])
out_hdr = Path(sys.argv[2])
mode = sys.argv[3]
commit = sys.argv[4]
uname_s = sys.argv[5]

entries = json.loads(cc_path.read_text())
nir_entry = None
darwin_entry = None
for e in entries:
    out_rel = e.get("output", "")
    src_file = e.get("file", "")
    if nir_entry is None and out_rel.startswith("src/compiler/nir/libnir.a.p/") and src_file.endswith("/nir.c"):
        nir_entry = e
    if darwin_entry is None and out_rel.startswith("src/amd/common/libamd_common.a.p/") and src_file.endswith("/ac_darwin_drm.c"):
        darwin_entry = e
if nir_entry is None:
    raise SystemExit("error: could not locate libnir nir.c entry in compile_commands.json")

args = shlex.split(nir_entry["command"])
defs = []
seen = set()
has_ndebug = False
def collect_defs(cmd_args, allow_only=None):
    global has_ndebug
    for a in cmd_args:
        if not a.startswith("-D"):
            continue
        body = a[2:]
        if not body:
            continue
        if "=" in body:
            name, val = body.split("=", 1)
        else:
            name, val = body, "1"
        if allow_only is not None and name not in allow_only:
            continue
        if name == "NDEBUG":
            has_ndebug = True
        if name in seen:
            continue
        seen.add(name)
        defs.append((name, val))

collect_defs(args)
if uname_s == "Darwin":
    if darwin_entry is not None:
        collect_defs(shlex.split(darwin_entry["command"]), allow_only={"HAVE_AMDGPU_DARWIN", "HAVE_TSERVER"})
    elif "HAVE_AMDGPU_DARWIN" not in seen:
        seen.add("HAVE_AMDGPU_DARWIN")
        defs.append(("HAVE_AMDGPU_DARWIN", "1"))

if mode == "debug" and has_ndebug:
    raise SystemExit("error: Debug Mesa build unexpectedly defined NDEBUG (nir_validate_shader would be a no-op)")
if mode == "release" and not has_ndebug:
    raise SystemExit("error: Release Mesa build unexpectedly omitted NDEBUG")

# Compute deterministic 64-bit ABI hash over sorted defines + build mode + Mesa commit.
h = hashlib.sha256()
h.update(f"mode={mode}\ncommit={commit}\n".encode())
for name, val in sorted(defs):
    h.update(f"{name}={val}\n".encode())
abi_hash = int(h.hexdigest()[:16], 16)

lines = [
    "/* Auto-generated by tools/rdna4/build-nir-aco.sh from Mesa compile_commands.json.",
    f" * Build type: {mode} | Mesa commit: {commit}",
    " * Include this header BEFORE any Mesa NIR/ACO/AMD header to lock C/C++20 struct ABI.",
    " */",
    "#ifndef GARNET_MESA_ABI_FLAGS_H",
    "#define GARNET_MESA_ABI_FLAGS_H",
    "",
    f'#define GARNET_MESA_BUILD_TYPE "{mode}"',
    f'#define GARNET_MESA_COMMIT "{commit}"',
    f"#define GARNET_MESA_BUILD_DEBUG {1 if mode == 'debug' else 0}",
    f"#define GARNET_MESA_ABI_HASH 0x{abi_hash:016x}ULL",
    "",
]

if mode == "debug":
    lines += [
        "#ifdef NDEBUG",
        '#error "garnet_mesa_abi_flags.h (debug): compile without -DNDEBUG so nir_validate_shader stays active"',
        "#endif",
        "",
    ]

for name, val in defs:
    # Skip compiler-private or libc feature-test macros that should not be redefined if already set.
    lines.append(f"#ifndef {name}")
    lines.append(f"#define {name} {val}")
    lines.append("#endif")

lines += [
    "",
    "/* Lock endianness macro expected by Mesa util/u_endian.h on x86_64/arm64 hosts. */",
    "#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)",
    "#ifndef UTIL_ARCH_LITTLE_ENDIAN",
    "#define UTIL_ARCH_LITTLE_ENDIAN 1",
    "#endif",
    "#ifndef UTIL_ARCH_BIG_ENDIAN",
    "#define UTIL_ARCH_BIG_ENDIAN 0",
    "#endif",
    "#endif",
    "",
    "#endif /* GARNET_MESA_ABI_FLAGS_H */",
    "",
]
out_hdr.write_text("\n".join(lines))
print(f"Generated {out_hdr} ({len(defs)} defines, debug={mode == 'debug'}, hash=0x{abi_hash:016x})")
PY
}

verify_zero_vtn_meson() {
    local bdir="$1"
    python3 - "$bdir" "$MESON_BIN" <<'PY'
import json
import subprocess
import sys

bdir = sys.argv[1]
meson_bin = sys.argv[2]
targets = json.loads(subprocess.check_output([meson_bin, "introspect", "--targets", bdir]))
wanted = {
    "nir",
    "aco",
    "amd_common",
    "addrlib",
    "compiler",
    "mesa_util",
    "mesa_util_simd",
    "mesa_util_c11",
    "mesa_util_clflush",
    "mesa_util_clflushopt",
    "blake3",
}
checked = 0
for t in targets:
    if t.get("type") != "static library" or t.get("name") not in wanted:
        continue
    checked += 1
    for block in t.get("target_sources", []):
        for s in block.get("sources", []):
            if "src/compiler/spirv" in s or "libvtn" in s:
                raise SystemExit(f"FAIL: target {t['name']} includes SPIR-V source {s}")
        for p in block.get("parameters", []):
            if "libvtn" in p or "compiler/spirv" in p:
                raise SystemExit(f"FAIL: target {t['name']} references SPIR-V param {p}")

if checked < 8:
    raise SystemExit(f"FAIL: expected at least 8 compiler static targets, inspected only {checked}")
print(f"Meson dep proof PASS: {checked} compiler static targets have 0 spirv/libvtn dependencies")
PY
}

for mode in "${MODES[@]}"; do
    bdir="$OUT/$mode"
    echo "=== Configuring Mesa 27 standalone compiler ($mode) in $bdir ==="
    rm -rf "$bdir"

    MESON_OPT_ARGS=()
    if [ "$mode" = "release" ] && [ "${GARNET_OPT_BASELINE:-0}" != "1" ]; then
        opt_cflags=("${PGO_CFLAGS[@]+"${PGO_CFLAGS[@]}"}")
        [ "$UNAME_M" != "x86_64" ] || opt_cflags+=(-march=x86-64-v3)
        if [ "${#opt_cflags[@]}" -gt 0 ]; then
            meson_list=$(printf "'%s'," "${opt_cflags[@]}")
            MESON_OPT_ARGS+=("-Dc_args=[${meson_list%,}]" "-Dcpp_args=[${meson_list%,}]")
        fi
        if [ "${#PGO_LDFLAGS[@]}" -gt 0 ]; then
            meson_list=$(printf "'%s'," "${PGO_LDFLAGS[@]}")
            MESON_OPT_ARGS+=("-Dc_link_args=[${meson_list%,}]" "-Dcpp_link_args=[${meson_list%,}]")
        fi
    fi

    "$MESON_BIN" setup "$bdir" "$SRC" \
        -Dbuildtype="$mode" \
        "${MESON_OPT_ARGS[@]+"${MESON_OPT_ARGS[@]}"}" \
        "${EXTRA_PLATFORM_MESON_ARGS[@]}" \
        -Dgallium-drivers= \
        -Dvulkan-drivers=amd \
        "$PLATFORM_OPT" \
        -Dvideo-codecs= \
        -Dllvm=disabled \
        "$AMD_LLVM_OPT" \
        -Dglx=disabled \
        -Degl=disabled \
        -Dgbm=disabled \
        -Dopengl=false \
        -Dgles1=disabled \
        -Dgles2=disabled \
        -Dspirv-tools=disabled \
        -Dvalgrind=disabled \
        -Dlibunwind=disabled \
        -Dxmlconfig=disabled \
        -Dbuild-tests=false \
        -Dbuild-aco-tests=false \
        -Dshader-cache=disabled

    BUILD_TARGETS=("${BASE_TARGETS[@]}")
    for cand in "${OPTIONAL_TARGETS[@]}"; do
        if "$NINJA_BIN" -C "$bdir" -t query "$cand" >/dev/null 2>&1; then
            BUILD_TARGETS+=("$cand")
        fi
    done

    "$NINJA_BIN" -C "$bdir" "${BUILD_TARGETS[@]}"

    if [ -e "$bdir/src/compiler/spirv/libvtn.a" ]; then
        echo "FAIL: forbidden SPIR-V library libvtn.a was built in $bdir" >&2
        exit 1
    fi

    if [ "$UNAME_S" = "Darwin" ]; then
        if [ "$UNAME_M" = "x86_64" ] && command -v lipo >/dev/null 2>&1; then
            for rel in "${BUILD_TARGETS[@]}"; do
                ar_archs=$(lipo -archs "$bdir/$rel" 2>/dev/null || true)
                if [ "$ar_archs" != "x86_64" ]; then
                    echo "FAIL: $bdir/$rel is not thin x86_64 (got '$ar_archs')" >&2
                    exit 1
                fi
            done
        fi
        if command -v nm >/dev/null 2>&1; then
            nm_file="$bdir/.amd_common.nm"
            nm "$bdir/src/amd/common/libamd_common.a" > "$nm_file" 2>/dev/null || true
            for sym in acd_device_initialize acd_umq_submit_ex acd_kext_open; do
                if ! grep -qE " [Tt] _?${sym}$" "$nm_file"; then
                    rm -f "$nm_file"
                    echo "FAIL: Darwin libamd_common.a is missing expected symbol ${sym}" >&2
                    exit 1
                fi
            done
            rm -f "$nm_file"
            echo "Darwin ac_darwin_* proof PASS: libamd_common.a contains acd_device_initialize, acd_umq_submit_ex, acd_kext_open"
        fi
    fi

    verify_zero_vtn_meson "$bdir"
    generate_abi_header "$bdir" "$mode"

    if [ "$mode" = "debug" ]; then
        if command -v nm >/dev/null 2>&1; then
            nir_nm_file="$bdir/.nir.nm"
            nm "$bdir/src/compiler/nir/libnir.a" > "$nir_nm_file" 2>/dev/null || true
            if ! grep -qE ' [Tt] _?nir_validate_shader$' "$nir_nm_file"; then
                rm -f "$nir_nm_file"
                echo "FAIL: debug libnir.a is missing non-no-op nir_validate_shader symbol" >&2
                exit 1
            fi
            rm -f "$nir_nm_file"
            echo "Debug validation proof PASS: nir_validate_shader is a real symbol in libnir.a"
        fi
    fi

    pgo_tag=off
    [ "$mode" != "release" ] || pgo_tag=$(garnet_pgo_tag "$PGO_MODE" "${GARNET_METAL_PGO_DIR:-}/$GARNET_NATIVE_PROFDATA_NAME")
    printf '%s\n' "$pgo_tag" > "$bdir/garnet_mesa_pgo.txt"

    # Write ordered archive manifest for downstream linkers.
    {
        for rel in "${BUILD_TARGETS[@]}"; do
            echo "$bdir/$rel"
        done
    } > "$bdir/garnet_mesa_compiler_libs.txt"

    echo "=== Built $mode zero-libvtn Mesa compiler libraries OK: $bdir ==="
done
