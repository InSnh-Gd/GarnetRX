#!/bin/bash
# Build signed x86_64 userspace tools without generating files in the repository.
# Usage: build-native-tools.sh OUT_DIR
#
# Optimization env vars:
#   GARNET_OPT_BASELINE=0|1   Omit -march=x86-64-v3 and ThinLTO for baseline builds.
#   GARNET_DRY_RUN=0|1        Print resolved compiler flags and exit without compiling.
set -euo pipefail
fail() { printf 'build-native-tools.sh: %s\n' "$*" >&2; exit 1; }
[ "$#" -eq 1 ] && [ -n "$1" ] || fail 'Usage: build-native-tools.sh OUT_DIR'
repo=$(cd "$(dirname "$0")/../.." && pwd -P)
. "$repo/tools/rdna4/opt-metrics.sh"

BASELINE="${GARNET_OPT_BASELINE:-0}"
DRY_RUN="${GARNET_DRY_RUN:-0}"

# Resolve even a not-yet-created output directory before allowing any writes.
resolve_output() {
    local path=$1 suffix=
    case "$path" in /*) ;; *) path="$PWD/$path";; esac
    while [ ! -d "$path" ]; do
        [ ! -e "$path" ] && [ ! -L "$path" ] || fail "Not a directory: $path"
        suffix="/$(basename "$path")$suffix"
        path=$(dirname "$path")
    done
    path=$(cd "$path" && pwd -P)
    # Reject traversal in the suffix rather than checking a misleading prefix.
    case "$suffix/" in */../*|*/./*) fail 'OUT_DIR must not contain unresolved . or .. components';; esac
    printf '%s%s\n' "${path%/}" "$suffix"
}
out=$(resolve_output "$1")
case "$out/" in "$repo/"*) fail 'OUT_DIR must be outside the repository';; esac

common=(-arch x86_64 -mmacosx-version-min=12.0 -O2 -Wall -Wextra)
lto_mode="off"
lto_cache="${GARNET_LTO_CACHE_DIR:-$out/.lto-cache}"
if [ "$BASELINE" != "1" ]; then
    common+=(-march=x86-64-v3 -flto=thin "-Wl,-cache_path_lto,$lto_cache")
    lto_mode="thin"
fi

if [ "$DRY_RUN" = "1" ]; then
    printf 'DRY_RUN=1\n'
    printf 'GARNET_OPT_BASELINE=%s\n' "$BASELINE"
    printf 'LTO_MODE=%s\n' "$lto_mode"
    printf 'COMMON_FLAGS=%s\n' "${common[*]}"
    exit 0
fi

[ "$(uname -s)" = Darwin ] || fail 'macOS is required'
mkdir -p "$out"
out=$(cd "$out" && pwd -P)
if [ "$BASELINE" != "1" ]; then
    mkdir -p "$lto_cache"
fi
export TMPDIR="$out/"
for command in clang codesign file; do
    command -v "$command" >/dev/null 2>&1 || fail "Required tool not found: $command"
done
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    [ -d "$GARNET_SIGN_CA_DIR" ] || fail "GARNET_SIGN_CA_DIR not found: $GARNET_SIGN_CA_DIR"
    GARNET_SIGN_CA_DIR=$(cd "$GARNET_SIGN_CA_DIR" && pwd -P)
    for ca_item in leaf.key.pem leaf.cert.pem intermediate.cert.pem root.cert.pem; do
        [ -f "$GARNET_SIGN_CA_DIR/$ca_item" ] && [ ! -L "$GARNET_SIGN_CA_DIR/$ca_item" ] \
            || fail "Missing CA signing file: $GARNET_SIGN_CA_DIR/$ca_item"
    done
    command -v "${RCODESIGN:-rcodesign}" >/dev/null 2>&1 \
        || fail "GARNET_SIGN_CA_DIR requires ${RCODESIGN:-rcodesign}"
fi
scratch=$(mktemp -d "$out/.native-tools.XXXXXXXX")
trap 'rm -rf "$scratch"' EXIT

build_tool() {
    local name=$1 source=$2 description
    shift 2
    if garnet_opt_run_timed "$name" clang "${common[@]}" -Werror "$@" "$source" -o "$scratch/$name" >"$scratch/clang.log" 2>&1; then
        cat "$scratch/clang.log" >&2
    else
        cat "$scratch/clang.log" >&2
        # Only existing warning diagnostics justify relaxing -Werror for this file.
        grep -Eq '\[-Werror([,=]|\])|warnings? treated as errors' "$scratch/clang.log" || fail "Compilation failed: $source"
        printf 'build-native-tools.sh: %s: retrying without -Werror for this source only\n' "$source" >&2
        garnet_opt_run_timed "$name" clang "${common[@]}" "$@" "$source" -o "$scratch/$name"
    fi
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        RCODESIGN="${RCODESIGN:-rcodesign}" bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$scratch/$name"
        if codesign -dvv "$scratch/$name" 2>&1 | grep -q 'Signature=adhoc'; then
            fail "$name remained ad-hoc signed despite GARNET_SIGN_CA_DIR"
        fi
    else
        codesign --force --sign - "$scratch/$name"
    fi
    codesign --verify --strict "$scratch/$name"
    description=$(file "$scratch/$name")
    printf '%s\n' "$description" >&2
    case "$description" in *x86_64*) ;; *) fail "$name is not x86_64";; esac
    mv -f "$scratch/$name" "$out/$name"
    garnet_opt_report_binary "$name" "$out/$name" "$lto_mode" off
}

build_tool native-bundle-check "$repo/tools/rdna4/native/native-bundle-check.m" \
    -fobjc-arc -framework Foundation
# Preserve the probe's ARC and framework flags; use the shared deployment/optimization flags.
build_tool mtlprobe-direct "$repo/tools/native/mtlprobe/mtlprobe-direct.m" \
    -fobjc-arc -framework Metal -framework Foundation -framework IOKit \
    -framework CoreGraphics -framework ImageIO -framework IOSurface
build_tool garnettest "$repo/tools/rdna4/native/garnettest.c" \
    -I "$repo/src/garnet/src" -framework IOKit -framework CoreFoundation
build_tool garnet-framepath "$repo/tools/rdna4/native/garnet-framepath.cpp" \
    -std=c++17 -lc++ -I "$repo/src/garnet/src" -framework IOKit -framework CoreFoundation
build_tool coreml-check "$repo/tools/rdna4/native/coreml-check.m" \
    -fobjc-arc -framework CoreML -framework Foundation -framework Metal
build_tool garnet-shader-prewarm "$repo/tools/rdna4/native/garnet-shader-prewarm.m" \
    -I "$repo/tools/rdna4/native" -fobjc-arc -framework Metal -framework Foundation -framework IOKit
printf '%s\n' "$out"
