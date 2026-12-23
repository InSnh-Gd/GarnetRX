#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Stage AMD RDNA 4 firmware binaries from a local linux-firmware directory into
# src/garnet/firmware/ (gitignored). Runs strictly offline without network I/O.
#
# Obtain linux-firmware beforehand:
#   git clone https://gitlab.com/kernel-firmware/linux-firmware.git
#
# Invocation:
#   tools/fetch-firmware.sh <linux-firmware-dir>
#   CHIPS="navi44" tools/fetch-firmware.sh <linux-firmware-dir>
#
# A blob whose SHA-256 differs from its pin is removed and the script fails.
# GARNET_ALLOW_FIRMWARE_DRIFT=1 stages it anyway, for trying a newer
# linux-firmware revision.
#
# Firmware images remain subject to AMD's LICENSE.amdgpu redistribution terms.

set -euo pipefail

show_usage() {
    printf 'Usage: %s <linux-firmware-dir>\n' "$0" >&2
    printf 'Clone first: git clone https://gitlab.com/kernel-firmware/linux-firmware.git\n' >&2
}

if [ "$#" -ne 1 ] || [ ! -d "$1" ]; then
    show_usage
    exit 2
fi

FW_ROOT=$1
AMDGPU_SRC="$FW_ROOT/amdgpu"
if [ ! -d "$AMDGPU_SRC" ]; then
    printf 'fetch-firmware.sh: missing amdgpu subdirectory under %s\n' "$FW_ROOT" >&2
    exit 2
fi

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
PROJECT_ROOT=$(cd "$SCRIPT_DIR/.." && pwd)
DEST_DIR="$PROJECT_ROOT/src/garnet/firmware"
mkdir -p "$DEST_DIR"

SELECTED_CHIPS="${CHIPS:-navi48 navi44}"

compute_sha256() {
    local target=$1
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$target" | awk '{print $1}'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$target" | awk '{print $1}'
    else
        printf 'fetch-firmware.sh: neither shasum nor sha256sum is available\n' >&2
        exit 1
    fi
}

chip_requested() {
    local family=$1
    case " $SELECTED_CHIPS " in
        *" $family "*) return 0 ;;
        *) return 1 ;;
    esac
}

stage_image() {
    local stem=$1
    local ref_hash=$2
    local raw_src="$AMDGPU_SRC/$stem.bin"
    local zst_src="$AMDGPU_SRC/$stem.bin.zst"
    local out_file="$DEST_DIR/$stem.bin"
    local size_bytes actual_hash

    if [ -f "$raw_src" ]; then
        cp "$raw_src" "$out_file"
    elif [ -f "$zst_src" ] && command -v zstd >/dev/null 2>&1; then
        zstd -dqf -o "$out_file" "$zst_src"
    else
        printf 'MISSING  %s.bin (absent from %s)\n' "$stem" "$AMDGPU_SRC" >&2
        exit 1
    fi

    size_bytes=$(wc -c < "$out_file" | tr -d '[:space:]')
    actual_hash=$(compute_sha256 "$out_file")

    if [ "$ref_hash" = "-" ]; then
        printf 'staged   %s.bin (%s bytes, sha256 %s; unpinned)\n' "$stem" "$size_bytes" "$actual_hash"
    elif [ "$actual_hash" = "$ref_hash" ]; then
        printf 'verified %s.bin (%s bytes)\n' "$stem" "$size_bytes"
    elif [ "${GARNET_ALLOW_FIRMWARE_DRIFT:-0}" = 1 ]; then
        printf 'WARN     %s.bin digest mismatch (got %s, reference %s), staged anyway\n' \
            "$stem" "$actual_hash" "$ref_hash"
    else
        rm -f "$out_file"
        printf 'FAIL     %s.bin digest mismatch (got %s, reference %s); set GARNET_ALLOW_FIRMWARE_DRIFT=1 to stage it anyway\n' \
            "$stem" "$actual_hash" "$ref_hash" >&2
        exit 1
    fi
}

stage_shared_images() {
    stage_image dcn_4_0_1_dmcub   74b567655ac89bfe03389b660e973dc3c067aebd464c6389a071662cfbe6237f
    stage_image vcn_5_0_0         9a0ab35bf157c835cbbc4a207ba819ea0111e2a65fe7f8c20910ffff3122f903
}

stage_navi44_images() {
    stage_image psp_14_0_2_sos    7b538448b57d4f9dd06b2eea90d4f86a16e65e3027cdecee8db71c2c5f1fa243
    stage_image psp_14_0_2_ta     21b8898e56524240c19a1f834fcea3dde7d98c33044658a1641f0cb3c3b1bddd
    stage_image smu_14_0_2        1b2054e3f710d1ab8dbdf6ff35914ad376b51caa6337831260c955add874b2ee
    stage_image sdma_7_0_0        beaafb53993a106edd392392d5896245ae2a957c6d0f495d0002eec72ad8ad38
    stage_image gc_12_0_0_imu     aa15e5b3156bffc45e0c50bccbcd364fbd3f958531b695b7487a803d780b8328
    stage_image gc_12_0_0_rlc     6436b582734a413456fff3d3c7195e71cc9e78a7ed31ee21c83ffd6fae1ad186
    stage_image gc_12_0_0_me      c288e326b9a5ccccac377455db3c25ace047a42a8e9e5a2239b5554dd2a9a9e7
    stage_image gc_12_0_0_mec     9b0788eb46efa7d53a1d87cfe3031cd403ec1eef04314af2a55257883a4560d1
    stage_image gc_12_0_0_pfp     cb6eb3ce40c79b0ada234b70ed038983627af78287afd7e5e26123dbcf7e79f8
    stage_image gc_12_0_0_uni_mes 309d60ad4a0210f8a68e27cae88beddb22b5ae900d70848b1e8ca0eac9d1decd
}

stage_navi48_images() {
    stage_image psp_14_0_3_sos    23bea01a0c6f36d00759d0765d46cb4cb4aa87398b2fbccacbf547a890c0bf51
    stage_image psp_14_0_3_ta     38d6691bf64232946cd5ce5735363c7c2877830ff640b9b95516403257fe2922
    stage_image smu_14_0_3        3221ef2ddb341570eeb727e1e16f170bfb2ea1230be4a7eb248d0b183fbfbf15
    stage_image sdma_7_0_1        73c29e1c1714ebc95d2221ba56e187910902891593010653bf9518937e414a59
    stage_image gc_12_0_1_imu     b3b301fb636efc77b63ce4d2ced0f90c851d03c19681852faa45598e6f5773fd
    stage_image gc_12_0_1_rlc     6ba4459532246a5c415d3cb33c9b1248294e48f67b827e2accb292a8d1a5c0ec
    stage_image gc_12_0_1_me      5549655093724b3e3b5fa016e8f1ef6ce3976209432230852cd94acbc1c245cb
    stage_image gc_12_0_1_mec     72b25088072d630d115748ee3607d0db481b22a15260af3d0d599e516a0d7abb
    stage_image gc_12_0_1_pfp     6dc9e6d22e0f9ddd04f12eedb5d1f6affae6d76d2993567aafde0e1619071c15
    stage_image gc_12_0_1_uni_mes bf26e0300989ebd011e991d76396e2c1673e1caa502fb6d8413e387eb1456676
}

if chip_requested navi48; then
    stage_navi48_images
fi
if chip_requested navi44; then
    stage_navi44_images
fi
stage_shared_images

if [ -f "$FW_ROOT/LICENSE.amdgpu" ]; then
    cp "$FW_ROOT/LICENSE.amdgpu" "$DEST_DIR/LICENSE.amdgpu"
fi

printf 'Firmware staged in %s\n' "$DEST_DIR"
