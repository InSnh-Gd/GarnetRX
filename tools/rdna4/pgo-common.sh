#!/usr/bin/env bash
# Shared Clang PGO flags for the native GarnetMetal.bundle and the Mesa archives linked into it.
# Bash 3.2 compatible; sourced, never run directly.

# Name of the merged profile inside GARNET_METAL_PGO_DIR.
GARNET_NATIVE_PROFDATA_NAME="native-metal.profdata"

# Sets PGO_CFLAGS and PGO_LDFLAGS for MODE (off|generate|use).
garnet_pgo_set_flags() {
    local mode="$1" profdata="${2:-}"
    PGO_CFLAGS=()
    PGO_LDFLAGS=()
    [ "${mode}" != "off" ] || return 0
    # Name static functions by file name only, so a profile still matches when the checkouts
    # or the build directory move.
    PGO_CFLAGS=(-mllvm -static-func-full-module-prefix=false)
    case "${mode}" in
        generate)
            # The bundle encodes and compiles on many threads; plain counters lose updates.
            PGO_CFLAGS+=(-fprofile-generate -fprofile-update=atomic)
            PGO_LDFLAGS=(-fprofile-generate)
            ;;
        use)
            if [ ! -s "${profdata}" ]; then
                printf 'pgo-common.sh: ERROR: PGO mode use needs a non-empty profile (got %s); run tools/rdna4/train-pgo-native-metal.sh\n' \
                    "${profdata:-<unset>}" >&2
                return 1
            fi
            PGO_CFLAGS+=("-fprofile-use=${profdata}" -Wno-profile-instr-unprofiled)
            ;;
        *)
            printf 'pgo-common.sh: ERROR: invalid PGO mode %s (expected off, generate or use)\n' "${mode}" >&2
            return 1
            ;;
    esac
}

# One line naming the profile state of a build. build-nir-aco.sh stores it next to the archives and
# build-native-metal.sh compares it, so archives built without the profile cannot slip in.
garnet_pgo_tag() {
    if [ "$1" = "use" ]; then
        printf 'use %s\n' "$(python3 -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$2")"
    else
        printf '%s\n' "$1"
    fi
}

# Everything a profile depends on. Clang drops the counts of a function that changed without failing the
# build, so a profile is only accepted for the exact sources and compiler that produced it.
garnet_pgo_identity() {
    local repo="$1" mesa_src="$2" nm_src="$3"
    printf 'CLANG=%s\n' "$(clang++ --version | head -n 1)"
    printf 'MESA=%s\n' "$(git -C "${mesa_src}" rev-parse HEAD)"
    python3 - "${repo}" "${mesa_src}" "${nm_src}" <<'PY'
import hashlib, subprocess, sys
from pathlib import Path

repo, mesa, nm = map(Path, sys.argv[1:4])

def digest(base, dirs):
    h = hashlib.sha256()
    for f in sorted(p for d in dirs for p in (base / d).rglob("*") if p.suffix in {".c", ".cpp", ".h", ".m", ".mm"}):
        h.update(f"{f.relative_to(base)}\0{hashlib.sha256(f.read_bytes()).hexdigest()}\n".encode())
    return h.hexdigest()

diff = subprocess.run(["git", "-C", str(mesa), "diff", "HEAD"], check=True, capture_output=True).stdout
print("MESA_DIFF=" + hashlib.sha256(diff).hexdigest())
print("COMPILER=" + digest(nm, ["air/compiler", "amd/compiler"]))
print("RUNTIME=" + digest(repo, ["src/garnet-metal/native", "src/garnet-metal/core"]))
PY
}

garnet_pgo_verify_identity() {
    local pgo_dir="$1" want
    shift
    want="$(garnet_pgo_identity "$@")" || return 1
    if [ ! -f "${pgo_dir}/native-metal.identity" ] || ! printf '%s\n' "${want}" | cmp -s - "${pgo_dir}/native-metal.identity"; then
        printf 'pgo-common.sh: ERROR: the profile in %s was trained with other sources or another compiler; run tools/rdna4/train-pgo-native-metal.sh again\n' \
            "${pgo_dir}" >&2
        printf '%s\n' "${want}" | diff "${pgo_dir}/native-metal.identity" - >&2 || true
        return 1
    fi
}

garnet_pgo_total_count() {
    "$1" show --detailed-summary "$2" | awk -F': *' '/^Total count:/ { print $2; exit }'
}

# Merges the shader compiler profile and the GPU workload profile with equal total weight. Compiling runs
# billions of blocks and encoding only millions, so a plain merge would mark all encoding code as cold.
garnet_pgo_merge_balanced() {
    local tool="$1" compiler="$2" gpu="$3" out="$4" c g
    c="$(garnet_pgo_total_count "${tool}" "${compiler}")"
    g="$(garnet_pgo_total_count "${tool}" "${gpu}")"
    if [ "${c:-0}" -le 0 ] || [ "${g:-0}" -le 0 ]; then
        printf 'pgo-common.sh: ERROR: empty profile (compiler=%s, gpu=%s)\n' "${c:-none}" "${g:-none}" >&2
        return 1
    fi
    "${tool}" merge -o "${out}" \
        "-weighted-input=$((g > c ? g / c : 1)),${compiler}" \
        "-weighted-input=$((c > g ? c / g : 1)),${gpu}"
}
