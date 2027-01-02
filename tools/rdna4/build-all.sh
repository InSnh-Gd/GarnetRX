#!/bin/bash
# Build one matched standalone Garnet payload for install-native.sh; never install or load it.
# Usage: MKSDK=... GARNET_LAYOUT_OUT=... GARNET_KC_WORK=... [other inputs] build-all.sh OUT_DIR
set -euo pipefail
export LC_ALL=C
export PYTHONDONTWRITEBYTECODE=1
fail() { printf 'build-all.sh: %s\n' "$*" >&2; exit 1; }
[ "${GARNET_BUILD_ALL_LIB_ONLY:-0}" = 1 ] || { [ "$#" -eq 1 ] && [ -n "$1" ]; } || fail 'Usage: build-all.sh OUT_DIR'
repo=$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/../.." && pwd -P)
. "$repo/tools/rdna4/dep-common.sh"
. "$repo/tools/rdna4/pgo-common.sh"
dep_reject_retired
helper="$repo/tools/rdna4/build_identity.py"
normalize_input_label() {
    printf '%s' "$1" | tr '[:lower:]' '[:upper:]'
}
record_input() {
    local label target
    label=$(normalize_input_label "$1")
    target=$2
    shift 2
    python3 "$helper" input "$label" "$target" "$@" > "$work/input-$label.txt" \
        || fail "cannot record input identity: $label"
    cat "$work/input-$label.txt" >> "$input_identities"
}
resolve_vk_header_dir() {
    local req_header=$1 mesa_src=$2
    shift 2
    if [ -n "$mesa_src" ] && [ -f "$mesa_src/include/vulkan/vulkan.h" ] && [ -f "$mesa_src/include/$req_header" ]; then
        (cd "$mesa_src/include" && pwd -P)
        return 0
    fi
    local flag candidate
    while [ "$#" -gt 0 ]; do
        flag=$1
        shift
        candidate=
        case "$flag" in
            -I|-isystem)
                if [ "$#" -gt 0 ]; then
                    candidate=$1
                    shift
                fi
                ;;
            -I?*)
                candidate=${flag#-I}
                ;;
            -isystem?*)
                candidate=${flag#-isystem}
                ;;
        esac
        if [ -n "$candidate" ] && [ -f "$candidate/vulkan/vulkan.h" ] && [ -f "$candidate/$req_header" ]; then
            (cd "$candidate" && pwd -P)
            return 0
        fi
    done
    return 1
}
resolve_vk_include_dir() {
    resolve_vk_header_dir vulkan/vulkan.h "$@"
}
resolve_vk_layer_include_dir() {
    resolve_vk_header_dir vulkan/vk_layer.h "$@"
}
resolve_metal_backend() {
    local raw=${1:-}
    case "$raw" in
        ''|native) printf 'native\n' ;;
        m2v) printf 'm2v\n' ;;
        *) fail "GARNET_METAL_BACKEND must be native or m2v: $raw" ;;
    esac
}
resolve_build_va_gva() {
    local release_mode=$1 requested=${2:-}
    case "$requested" in
        0|1) printf '%s\n' "$requested" ;;
        '')
            if [ "$release_mode" = 1 ]; then
                printf '1\n'
            else
                printf '0\n'
            fi
            ;;
        *) return 1 ;;
    esac
}
resolve_build_media_ext() {
    local release_mode=$1 requested=${2:-} makefile_present=${3:-1} vk_present=${4:-1}
    case "$requested" in
        0|1) printf '%s\n' "$requested" ;;
        '')
            if [ "$release_mode" = 1 ]; then
                printf '1\n'
            elif [ "$makefile_present" = 1 ] && [ "$vk_present" = 1 ]; then
                printf '1\n'
            else
                printf '0\n'
            fi
            ;;
        *) return 1 ;;
    esac
}
verify_release_amfianchor_policy() {
    local release_mode=$1 sign_ca_dir=$2 amfi_kext=$3 allow_unbundled=${4:-0}
    case "$allow_unbundled" in
        0|1) ;;
        *) fail "GARNET_ALLOW_UNBUNDLED_AMFIANCHOR must be 0 or 1: $allow_unbundled" ;;
    esac
    if [ "$release_mode" = 1 ] && [ -n "$sign_ca_dir" ] && [ -z "$amfi_kext" ]; then
        if [ "$allow_unbundled" != 1 ]; then
            fail 'RDNA4_RELEASE=1 with GARNET_SIGN_CA_DIR requires GARNET_AMFIANCHOR_KEXT (set GARNET_ALLOW_UNBUNDLED_AMFIANCHOR=1 only for explicit dev/CI opt-out)'
        fi
    fi
}
resolve_release_component_build() {
    local var_name=$1 allow_var=$2 release_mode=$3 requested=${4:-} allow_no=${5:-0} prebuilt=${6:-}
    case "$allow_no" in
        0|1) ;;
        *) fail "$allow_var must be 0 or 1: $allow_no" ;;
    esac
    case "$requested" in
        0|1) ;;
        '')
            if [ "$release_mode" = 1 ] && [ -z "$prebuilt" ] && [ "$allow_no" != 1 ]; then
                requested=1
            else
                requested=0
            fi
            ;;
        *) fail "$var_name must be 0 or 1: $requested" ;;
    esac
    if [ "$release_mode" = 1 ] && [ "$requested" = 0 ] && [ -z "$prebuilt" ] && [ "$allow_no" != 1 ]; then
        fail "RDNA4_RELEASE=1 requires $var_name=1 (set $allow_var=1 only for explicit dev/CI opt-out)"
    fi
    printf '%s\n' "$requested"
}
resolve_release_bootkc() {
    local release_mode=$1 sign_ca_dir=${2:-} requested=${3:-} allow_no=${4:-0}
    case "$allow_no" in
        0|1) ;;
        *) fail "GARNET_ALLOW_NO_BOOTKC must be 0 or 1: $allow_no" ;;
    esac
    case "$requested" in
        0|1) ;;
        '')
            if [ "$release_mode" = 1 ] && [ -n "$sign_ca_dir" ] && [ "$allow_no" != 1 ]; then
                requested=1
            else
                requested=0
            fi
            ;;
        *) fail "GARNET_BUILD_BOOTKC must be 0 or 1: $requested" ;;
    esac
    if [ "$release_mode" = 1 ] && [ -n "$sign_ca_dir" ] && [ "$requested" = 0 ] && [ "$allow_no" != 1 ]; then
        fail 'RDNA4_RELEASE=1 with GARNET_SIGN_CA_DIR requires GARNET_BUILD_BOOTKC=1 (set GARNET_ALLOW_NO_BOOTKC=1 only for explicit dev/CI opt-out)'
    fi
    printf '%s\n' "$requested"
}
verify_release_recover_efi_policy() {
    local release_mode=$1 staged=${2:-0} allow_no=${3:-0}
    case "$allow_no" in
        0|1) ;;
        *) fail "GARNET_ALLOW_NO_RECOVER_EFI must be 0 or 1: $allow_no" ;;
    esac
    if [ "$release_mode" = 1 ] && [ "$staged" != 1 ] && [ "$allow_no" != 1 ]; then
        fail 'RDNA4_RELEASE=1 requires optional/GarnetRecover.efi (provide RDNA4_RECOVER_EFI, install lld-link, or set GARNET_ALLOW_NO_RECOVER_EFI=1 only for explicit dev/CI opt-out)'
    fi
}
resolve_release_pgo_mode() {
    local release_mode=$1 baseline=$2 requested=${3:-} allow_no=${4:-0} var_name=${5:-GARNET_PGO}
    case "$allow_no" in
        0|1) ;;
        *) fail "GARNET_ALLOW_NO_PGO must be 0 or 1: $allow_no" ;;
    esac
    if [ "$release_mode" = 1 ] && [ "$baseline" = 1 ] && [ "$allow_no" != 1 ]; then
        fail 'RDNA4_RELEASE=1 with GARNET_OPT_BASELINE=1 requires GARNET_ALLOW_NO_PGO=1'
    fi
    if [ "$baseline" = 1 ]; then
        printf 'off\n'
        return 0
    fi
    if [ -z "$requested" ]; then
        if [ "$release_mode" = 1 ] && [ "$allow_no" != 1 ]; then
            requested=use
        else
            requested=off
        fi
    fi
    case "$requested" in
        off|generate|use) ;;
        *) fail "$var_name must be off, generate, or use: $requested" ;;
    esac
    if [ "$release_mode" = 1 ] && [ "$requested" != use ] && [ "$allow_no" != 1 ]; then
        fail "RDNA4_RELEASE=1 requires $var_name=use (got $requested; set GARNET_ALLOW_NO_PGO=1 only for explicit dev/CI opt-out)"
    fi
    printf '%s\n' "$requested"
}
verify_release_pgo_profdata() {
    local release_mode=$1 pgo_mode=$2 pgo_dir=${3:-} allow_no=${4:-0}
    if [ "$release_mode" = 1 ] && [ "$allow_no" != 1 ]; then
        [ "$pgo_mode" = use ] || fail "RDNA4_RELEASE=1 requires GARNET_PGO=use"
        [ -n "$pgo_dir" ] && [ -s "$pgo_dir/m2vrt.profdata" ] \
            || fail "RDNA4_RELEASE=1 with GARNET_PGO=use requires non-empty GARNET_PGO_DIR/m2vrt.profdata (got ${pgo_dir:-<unset>})"
    fi
}
verify_release_fsr3_policy() {
    local release_mode=$1 ffx_sdk=${2:-} fsr3_shaders=${3:-} allow_no=${4:-0}
    case "$allow_no" in
        0|1) ;;
        *) fail "GARNET_ALLOW_NO_FSR3 must be 0 or 1: $allow_no" ;;
    esac
    if [ -n "$ffx_sdk" ] || [ -n "$fsr3_shaders" ]; then
        [ -n "$ffx_sdk" ] && [ -n "$fsr3_shaders" ] \
            || fail 'Set both GARNET_FFX_SDK and GARNET_FSR3_SHADERS for built-in FSR 3.1'
    elif [ "$release_mode" = 1 ] && [ "$allow_no" != 1 ]; then
        fail 'RDNA4_RELEASE=1 requires GARNET_FFX_SDK and GARNET_FSR3_SHADERS (set GARNET_ALLOW_NO_FSR3=1 only for explicit dev/CI opt-out)'
    fi
}
verify_release_dep_revs() {
    local release_mode=$1 mesa_rev=$2 mesa_dirty=$3 m2v_rev=$4 m2v_dirty=$5 backend=${6:-m2v}
    if [ "$release_mode" = 1 ]; then
        [ "$mesa_rev" != unknown ] && [ "$mesa_dirty" = 0 ] \
            || fail "RDNA4_RELEASE=1 requires clean pinned mesa_rev (got mesa_rev=$mesa_rev, dirty=$mesa_dirty)"
        if [ "$backend" = m2v ]; then
            [ "$m2v_rev" != unknown ] && [ "$m2v_dirty" = 0 ] \
                || fail "RDNA4_RELEASE=1 requires clean pinned m2v_rev (got m2v_rev=$m2v_rev, dirty=$m2v_dirty)"
        fi
    fi
}
verify_release_clean_tree() {
    local release_mode=$1 tree=$2 changes
    [ "$release_mode" = 1 ] || return 0
    changes=$(git -C "$tree" status --porcelain --untracked-files=normal) \
        || fail "RDNA4_RELEASE=1 cannot read repository status: $tree"
    [ -z "$changes" ] \
        || fail "RDNA4_RELEASE=1 refuses uncommitted changes (commit or remove them):
$changes"
}
resolve_build_uuid() {
    local release_mode=$1 requested=${2:-} tree=$3
    if [ -n "$requested" ]; then
        printf '%s\n' "$requested"
    elif [ "$release_mode" = 1 ]; then
        python3 "$tree/tools/build/sync-version.py" --repo-root "$tree" --print-json \
            | python3 -c 'import json, sys; print(json.load(sys.stdin)["build_uuid"].replace("-", ""))' \
            || fail "RDNA4_RELEASE=1 cannot derive GARNET_BUILD_UUID from $tree"
    elif command -v uuidgen >/dev/null 2>&1; then
        uuidgen | tr -d '-' | tr 'A-F' 'a-f'
    else
        python3 -c 'import uuid; print(uuid.uuid4().hex)'
    fi
}
resolve_xlate_expected_versions() {
    local xlate_hdr=$1 m2v_src=${2:-}
    python3 - "$xlate_hdr" "$m2v_src" <<'PY'
import re, sys
from pathlib import Path

xlate_hdr = Path(sys.argv[1])
m2v_src = Path(sys.argv[2]) if sys.argv[2] else None
hdr_text = xlate_hdr.read_text(encoding="utf-8")
abi_m = re.search(r"^#define\s+RDNA4X_V4_ABI_VERSION\s+(\d+)u?", hdr_text, re.M)
wmma_m = re.search(r"^#define\s+RDNA4X_V4_WMMA_VERSION\s+(\d+)u?", hdr_text, re.M)
if not abi_m or not wmma_m:
    raise SystemExit("missing RDNA4X_V4_ABI_VERSION or RDNA4X_V4_WMMA_VERSION")
abi = int(abi_m.group(1))
wmma = int(wmma_m.group(1))
if m2v_src:
    m2v_hdr = m2v_src / "crates/garnet-m2vrt/garnet_m2vrt.h"
    if m2v_hdr.is_file():
        m_abi = re.search(
            r"^#define\s+GM2VRT_ABI_VERSION\s+(\d+)u?",
            m2v_hdr.read_text(encoding="utf-8"),
            re.M,
        )
        if not m_abi or int(m_abi.group(1)) != 2:
            got = m_abi.group(1) if m_abi else "missing"
            raise SystemExit(f"GM2VRT_ABI_VERSION ({got}) != 2")
    wmma_rs = m2v_src / "crates/garnet-wmma-spv/src/lib.rs"
    if wmma_rs.is_file():
        m_wmma = re.search(
            r"pub\s+const\s+WMMA_VERSION\s*:\s*u32\s*=\s*(\d+)\s*;",
            wmma_rs.read_text(encoding="utf-8"),
        )
        if m_wmma:
            wmma = int(m_wmma.group(1))
print(f"{abi} {wmma}")
PY
}
verify_spvcache_metadata() {
    local release_mode=$1 cache_dir=$2 expected_abi=$3 expected_wmma=$4
    python3 - "$release_mode" "$cache_dir" "$expected_abi" "$expected_wmma" <<'PY'
import json, sys
from pathlib import Path

release_mode = sys.argv[1] == "1"
cache_dir = Path(sys.argv[2])
expected_abi = int(sys.argv[3])
expected_wmma = int(sys.argv[4])
errors = []
for meta_path in sorted(cache_dir.glob("*.meta.json")):
    if meta_path.is_symlink() or not meta_path.is_file():
        errors.append(f"non-regular metadata file: {meta_path}")
        continue
    try:
        doc = json.loads(meta_path.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"invalid JSON in {meta_path.name}: {exc}")
        continue
    if not isinstance(doc, dict):
        errors.append(f"metadata root is not a JSON object: {meta_path.name}")
        continue
    abi = doc.get("abi_version")
    if isinstance(abi, bool) or not isinstance(abi, int) or abi != expected_abi:
        errors.append(f"{meta_path.name}: abi_version={abi!r} (expected {expected_abi})")
    wmma_obj = doc.get("wmma")
    if wmma_obj is not None:
        wver = wmma_obj.get("version") if isinstance(wmma_obj, dict) else None
        if isinstance(wver, bool) or not isinstance(wver, int) or wver != expected_wmma:
            errors.append(f"{meta_path.name}: wmma.version={wver!r} (expected {expected_wmma})")
    if "wmma_version" in doc:
        wver = doc.get("wmma_version")
        if isinstance(wver, bool) or not isinstance(wver, int) or wver != expected_wmma:
            errors.append(f"{meta_path.name}: wmma_version={wver!r} (expected {expected_wmma})")
if errors:
    msg = "; ".join(errors[:5])
    if len(errors) > 5:
        msg += f" (+{len(errors) - 5} more)"
    if release_mode:
        sys.stderr.write(f"build-all.sh: stale or mismatched spvcache metadata: {msg}\n")
        sys.exit(1)
    sys.stderr.write(f"build-all.sh: WARNING: stale or mismatched spvcache metadata: {msg}\n")
PY
}
resolve_opt_pgo_mode() {
    local var_name=$1 baseline=$2 requested=${3:-off}
    if [ "$baseline" = 1 ]; then
        printf 'off\n'
        return 0
    fi
    case "$requested" in
        off|generate|use) printf '%s\n' "$requested" ;;
        *) fail "$var_name must be off, generate, or use: $requested" ;;
    esac
}
resolve_opt_lto_passthrough() {
    local baseline=$1 requested=${2:-thin}
    if [ "$baseline" = 1 ]; then
        printf 'off\n'
        return 0
    fi
    case "$requested" in
        thin|fat|off) printf '%s\n' "$requested" ;;
        *) fail "GARNET_LTO_MODE must be thin, fat, or off: $requested" ;;
    esac
}
verify_media_ext_bundle_layout() {
    local appex_dir=$1 links
    [ -d "$appex_dir" ] && [ ! -L "$appex_dir" ] \
        || fail "GarnetVideoDecoder.appex missing or symlink: $appex_dir"
    [ -f "$appex_dir/Contents/Info.plist" ] && [ ! -L "$appex_dir/Contents/Info.plist" ] \
        || fail "GarnetVideoDecoder.appex missing regular Contents/Info.plist: $appex_dir"
    [ -f "$appex_dir/Contents/MacOS/GarnetVideoDec" ] && [ ! -L "$appex_dir/Contents/MacOS/GarnetVideoDec" ] \
        || fail "GarnetVideoDecoder.appex missing regular executable: $appex_dir"
    [ -f "$appex_dir/Contents/Resources/libvulkan_radeon.dylib" ] && [ ! -L "$appex_dir/Contents/Resources/libvulkan_radeon.dylib" ] \
        || fail "GarnetVideoDecoder.appex missing regular Contents/Resources/libvulkan_radeon.dylib: $appex_dir"
    links=$(find "$appex_dir" -type l -print)
    [ -z "$links" ] || fail "GarnetVideoDecoder.appex must not contain symlinks: $links"
}
verify_media_ext_entitlements() {
    local appex_dir=$1 codesign_bin=${CODESIGN:-codesign} ent
    ent=$("$codesign_bin" -d --entitlements :- "$appex_dir" 2>/dev/null) \
        || fail "Cannot inspect entitlements on GarnetVideoDecoder.appex: $appex_dir"
    printf '%s\n' "$ent" | grep -q 'com.apple.security.app-sandbox' \
        || fail "GarnetVideoDecoder.appex missing com.apple.security.app-sandbox entitlement: $appex_dir"
    printf '%s\n' "$ent" | grep -q 'com.apple.developer.mediaextension.videodecoder' \
        || fail "GarnetVideoDecoder.appex missing com.apple.developer.mediaextension.videodecoder entitlement: $appex_dir"
}
verify_ca_signed() {
    local target=$1 codesign_bin=${CODESIGN:-codesign} rcodesign_bin=${RCODESIGN:-rcodesign}
    local info bin dylib dylib_dir executable_found=0
    [ -e "$target" ] && [ ! -L "$target" ] || fail "CA-signed target missing or symlink: $target"
    info=$("$codesign_bin" -dvv "$target" 2>&1) \
        || fail "codesign -dvv failed on CA-signed target: $target"
    if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
        fail "Target remained ad-hoc signed despite GARNET_SIGN_CA_DIR: $target"
    fi
    printf '%s\n' "$info" | grep -q '^Authority=' \
        || fail "Target missing CA Authority= chain: $target"
    if [ -d "$target" ]; then
        for bin in "$target"/Contents/MacOS/*; do
            [ -f "$bin" ] && [ ! -L "$bin" ] || continue
            "$rcodesign_bin" verify "$bin" >/dev/null \
                || fail "rcodesign verify failed on bundle binary: $bin"
            if [[ "$bin" == *.dylib ]]; then
                info=$("$codesign_bin" -dvv "$bin" 2>&1) \
                    || fail "codesign -dvv failed on bundle dylib: $bin"
                if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
                    fail "Bundle dylib remained ad-hoc signed despite GARNET_SIGN_CA_DIR: $bin"
                fi
                printf '%s\n' "$info" | grep -q '^Authority=' \
                    || fail "Bundle dylib missing CA Authority= chain: $bin"
            else
                executable_found=1
            fi
        done
        [ "$executable_found" = 1 ] || fail "CA-signed bundle missing executable: $target"
        for dylib_dir in "$target/Contents/Resources" "$target/Contents/Frameworks"; do
            [ -d "$dylib_dir" ] || continue
            while IFS= read -r -d '' dylib; do
                "$rcodesign_bin" verify "$dylib" >/dev/null \
                    || fail "rcodesign verify failed on bundle dylib: $dylib"
                info=$("$codesign_bin" -dvv "$dylib" 2>&1) \
                    || fail "codesign -dvv failed on bundle dylib: $dylib"
                if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
                    fail "Bundle dylib remained ad-hoc signed despite GARNET_SIGN_CA_DIR: $dylib"
                fi
                printf '%s\n' "$info" | grep -q '^Authority=' \
                    || fail "Bundle dylib missing CA Authority= chain: $dylib"
            done < <(LC_ALL=C find "$dylib_dir" -maxdepth 2 -type f -name '*.dylib' -print0)
        done
    else
        "$rcodesign_bin" verify "$target" >/dev/null \
            || fail "rcodesign verify failed on CA-signed binary: $target"
    fi
}
verify_va_gva_bundle_layout() {
    local bundle_dir=$1 dup links
    [ -d "$bundle_dir" ] && [ ! -L "$bundle_dir" ] \
        || fail "GarnetVADriver.bundle missing or symlink: $bundle_dir"
    [ -f "$bundle_dir/Contents/Info.plist" ] && [ ! -L "$bundle_dir/Contents/Info.plist" ] \
        || fail "GarnetVADriver.bundle missing regular Contents/Info.plist: $bundle_dir"
    [ -f "$bundle_dir/Contents/MacOS/GarnetVADriver" ] && [ ! -L "$bundle_dir/Contents/MacOS/GarnetVADriver" ] \
        || fail "GarnetVADriver.bundle missing regular executable: $bundle_dir"
    links=$(find "$bundle_dir" -type l -print)
    [ -z "$links" ] || fail "GarnetVADriver.bundle must not contain symlinks: $links"
    dup=$(find "$bundle_dir" \( -name 'libvulkan_radeon.dylib' -o -name 'libgarnet_m2vrt.dylib' -o -name 'libgarnetxlate.dylib' \) -print)
    [ -z "$dup" ] || fail "GarnetVADriver.bundle must load shared /Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib instead of bundling duplicate dylib: $dup"
}
resolve_zink_gallium_dylib() {
    local dir=$1 cand
    local matches=()
    for cand in "$dir"/libgallium-*.dylib; do
        [ -e "$cand" ] || [ -L "$cand" ] || continue
        matches+=("${cand##*/}")
    done
    [ "${#matches[@]}" -eq 1 ] \
        || fail "Expected exactly 1 libgallium-*.dylib in $dir, found ${#matches[@]}"
    local name=${matches[0]}
    [ -f "$dir/$name" ] && [ ! -L "$dir/$name" ] \
        || fail "Invalid non-regular or symlink Gallium dylib: $dir/$name"
    printf '%s\n' "$name"
}
stage_opengl_zink_payload() {
    local src_gl=$1 src_win64=${2:-} dst_gl=$3 gallium_name lib wfile
    [ -d "$src_gl" ] && [ ! -L "$src_gl" ] \
        || fail "OpenGL Zink source directory missing or symlink: $src_gl"
    gallium_name=$(resolve_zink_gallium_dylib "$src_gl")
    mkdir -p "$dst_gl"
    # PayloadVerifier and install-native.sh forbid symlinks inside payload/.
    # Copy only the regular Mach-O libraries; install-native.sh and SystemDiskInstaller
    # recreate libEGL.dylib, libGLESv2.dylib, and libglfw.dylib symlinks at install time.
    for lib in libEGL.1.dylib "$gallium_name" libGLESv2.2.dylib libGLzink.dylib libglfw.3.dylib; do
        [ -f "$src_gl/$lib" ] && [ ! -L "$src_gl/$lib" ] \
            || fail "Missing required OpenGL Zink library in $src_gl: $lib"
        cp "$src_gl/$lib" "$dst_gl/$lib"
        chmod 755 "$dst_gl/$lib"
    done
    if [ -e "$src_gl/garnet-gl-test" ]; then
        [ -f "$src_gl/garnet-gl-test" ] && [ ! -L "$src_gl/garnet-gl-test" ] \
            || fail "Invalid optional/gl/garnet-gl-test source: $src_gl/garnet-gl-test"
        cp "$src_gl/garnet-gl-test" "$dst_gl/garnet-gl-test"
        chmod 755 "$dst_gl/garnet-gl-test"
    fi
    if [ -n "$src_win64" ]; then
        [ -d "$src_win64" ] && [ ! -L "$src_win64" ] \
            || fail "Win64 WGL Zink source directory missing or symlink: $src_win64"
        mkdir -p "$dst_gl/win64"
        for wfile in opengl32.dll libgallium_wgl.dll MANIFEST.sha256; do
            [ -f "$src_win64/$wfile" ] && [ ! -L "$src_win64/$wfile" ] \
                || fail "Missing required Win64 WGL Zink artifact in $src_win64: $wfile"
            cp "$src_win64/$wfile" "$dst_gl/win64/$wfile"
            chmod 644 "$dst_gl/win64/$wfile"
        done
    fi
}
verify_zink_gl_payload_layout() {
    local gl_dir=$1 expect_win64=${2:-0} links lib wfile gallium_name
    [ -d "$gl_dir" ] && [ ! -L "$gl_dir" ] \
        || fail "optional/gl missing or symlink: $gl_dir"
    links=$(find "$gl_dir" -type l -print)
    [ -z "$links" ] || fail "optional/gl must not contain symlinks inside payload: $links"
    gallium_name=$(resolve_zink_gallium_dylib "$gl_dir")
    for lib in libEGL.1.dylib "$gallium_name" libGLESv2.2.dylib libGLzink.dylib libglfw.3.dylib; do
        [ -f "$gl_dir/$lib" ] && [ ! -L "$gl_dir/$lib" ] \
            || fail "optional/gl missing regular library: $lib"
    done
    if [ -e "$gl_dir/garnet-gl-test" ]; then
        [ -f "$gl_dir/garnet-gl-test" ] && [ ! -L "$gl_dir/garnet-gl-test" ] \
            || fail "optional/gl/garnet-gl-test must be a regular file"
    fi
    if [ "$expect_win64" = 1 ]; then
        [ -d "$gl_dir/win64" ] && [ ! -L "$gl_dir/win64" ] \
            || fail "optional/gl/win64 missing or symlink"
        for wfile in opengl32.dll libgallium_wgl.dll MANIFEST.sha256; do
            [ -f "$gl_dir/win64/$wfile" ] && [ ! -L "$gl_dir/win64/$wfile" ] \
                || fail "optional/gl/win64 missing regular file: $wfile"
        done
        if command -v shasum >/dev/null 2>&1; then
            (cd "$gl_dir/win64" && shasum -a 256 -c MANIFEST.sha256 >/dev/null 2>&1) \
                || fail "optional/gl/win64/MANIFEST.sha256 verification failed"
        elif command -v sha256sum >/dev/null 2>&1; then
            (cd "$gl_dir/win64" && sha256sum -c MANIFEST.sha256 >/dev/null 2>&1) \
                || fail "optional/gl/win64/MANIFEST.sha256 verification failed"
        else
            fail "Neither shasum nor sha256sum available to verify optional/gl/win64/MANIFEST.sha256"
        fi
    fi
}
verify_zink_gl_bundle_layout() {
    local bundle_dir=$1 expected_gallium=${2:-} links dup lib bundle_gallium
    [ -d "$bundle_dir" ] && [ ! -L "$bundle_dir" ] \
        || fail "GarnetZinkGLDriver.bundle missing or symlink: $bundle_dir"
    [ -f "$bundle_dir/Contents/Info.plist" ] && [ ! -L "$bundle_dir/Contents/Info.plist" ] \
        || fail "GarnetZinkGLDriver.bundle missing regular Contents/Info.plist: $bundle_dir"
    [ -f "$bundle_dir/Contents/MacOS/GarnetZinkGLDriver" ] && [ ! -L "$bundle_dir/Contents/MacOS/GarnetZinkGLDriver" ] \
        || fail "GarnetZinkGLDriver.bundle missing regular executable: $bundle_dir"
    [ -d "$bundle_dir/Contents/Resources" ] && [ ! -L "$bundle_dir/Contents/Resources" ] \
        || fail "GarnetZinkGLDriver.bundle missing regular Contents/Resources directory: $bundle_dir"
    links=$(find "$bundle_dir" -type l -print)
    [ -z "$links" ] || fail "GarnetZinkGLDriver.bundle must not contain symlinks: $links"
    dup=$(find "$bundle_dir" \( -name 'libvulkan_radeon.dylib' -o -name 'libgarnet_m2vrt.dylib' -o -name 'libgarnetxlate.dylib' \) -print)
    [ -z "$dup" ] || fail "GarnetZinkGLDriver.bundle must load shared /Library/Vulkan/lib instead of bundling duplicate dylib: $dup"
    bundle_gallium=$(resolve_zink_gallium_dylib "$bundle_dir/Contents/Resources")
    if [ -n "$expected_gallium" ] && [ "$bundle_gallium" != "$expected_gallium" ]; then
        fail "GarnetZinkGLDriver.bundle libgallium mismatch: got $bundle_gallium, expected $expected_gallium"
    fi
    for lib in "$bundle_gallium" libEGL.1.dylib libGLESv2.2.dylib libglfw.3.dylib; do
        [ -f "$bundle_dir/Contents/Resources/$lib" ] && [ ! -L "$bundle_dir/Contents/Resources/$lib" ] \
            || fail "GarnetZinkGLDriver.bundle missing regular Contents/Resources/$lib"
    done
}
stage_zink_gl_bundle() {
    local src_gl=$1 dst_bundle=$2 expected_gallium=${3:-}
    local src_bundle="$src_gl/GarnetZinkGLDriver.bundle"
    [ -d "$src_bundle" ] && [ ! -L "$src_bundle" ] \
        || fail "GarnetZinkGLDriver.bundle missing or symlink in OpenGL Zink source directory: $src_bundle"
    mkdir -p "$(dirname "$dst_bundle")"
    rm -rf "$dst_bundle"
    cp -R "$src_bundle" "$dst_bundle"
    verify_zink_gl_bundle_layout "$dst_bundle" "$expected_gallium"
}
verify_afmf_payload_layout() {
    local afmf_dir=$1 links
    [ -d "$afmf_dir" ] && [ ! -L "$afmf_dir" ] \
        || fail "optional/afmf missing or symlink: $afmf_dir"
    links=$(find "$afmf_dir" -type l -print)
    [ -z "$links" ] || fail "optional/afmf must not contain symlinks inside payload: $links"
    [ -f "$afmf_dir/libgarnet_afmf_layer.dylib" ] && [ ! -L "$afmf_dir/libgarnet_afmf_layer.dylib" ] \
        || fail "optional/afmf missing regular library: libgarnet_afmf_layer.dylib"
    [ -f "$afmf_dir/garnet_afmf_layer.json" ] && [ ! -L "$afmf_dir/garnet_afmf_layer.json" ] \
        || fail "optional/afmf missing regular manifest: garnet_afmf_layer.json"
    python3 - "$afmf_dir/garnet_afmf_layer.json" <<'PY' \
        || fail "optional/afmf/garnet_afmf_layer.json failed validation"
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as fh:
    doc = json.load(fh)
layer = doc.get("layer") if isinstance(doc, dict) else None
if not isinstance(layer, dict):
    raise SystemExit(1)
if layer.get("library_path") != "/usr/local/lib/libgarnet_afmf_layer.dylib":
    raise SystemExit(1)
if layer.get("name") != "VK_LAYER_GARNET_afmf":
    raise SystemExit(1)
if layer.get("disable_environment") != {"GARNET_AFMF": "0"}:
    raise SystemExit(1)
PY
}
normalize_dylib_install_name() {
    local dylib=$1 otool_bin=${OTOOL:-otool} int_bin=${INSTALL_NAME_TOOL:-install_name_tool}
    local target="@rpath/$(basename "$dylib")" cur
    cur=$("$otool_bin" -D "$dylib" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')
    if [ -n "$cur" ] && [ "$cur" != "$target" ]; then
        "$int_bin" -id "$target" "$dylib"
    fi
}
verify_metal_bundle_dylib_paths() {
    local bundle_dir=$1 otool_bin=${OTOOL:-otool}
    local bin base cur_id expected_id dep
    local bins=("$bundle_dir/Contents/MacOS/GarnetMetal")
    while IFS= read -r bin; do
        [ -n "$bin" ] && bins+=("$bin")
    done < <(find "$bundle_dir/Contents/Resources" "$bundle_dir/Contents/MacOS" \
        -maxdepth 1 -type f -name '*.dylib' 2>/dev/null | sort)
    for bin in "${bins[@]}"; do
        [ -f "$bin" ] || continue
        base=$(basename "$bin")
        cur_id=$("$otool_bin" -D "$bin" | awk 'NR > 1 && $0 !~ /:$/ { print $1; exit }')
        case "$cur_id" in
            */Users/*|/Users/*)
                fail "Build-host /Users/ path in LC_ID_DYLIB of $bin: $cur_id"
                ;;
        esac
        case "$base" in
            *.dylib)
                expected_id="@rpath/$base"
                [ "$cur_id" = "$expected_id" ] \
                    || fail "Bundled dylib $bin must have LC_ID_DYLIB $expected_id, got: ${cur_id:-<empty>}"
                ;;
        esac
        while IFS= read -r dep; do
            [ -n "$dep" ] || continue
            case "$dep" in
                */Users/*|/Users/*)
                    fail "Build-host /Users/ path in LC_LOAD_DYLIB of $bin: $dep"
                    ;;
                @rpath/*|@loader_path/*) ;;
                */libgarnet_m2vrt.dylib|libgarnet_m2vrt.dylib|\
                */libgarnetxlate.dylib|libgarnetxlate.dylib|\
                */libvulkan_radeon.dylib|libvulkan_radeon.dylib|\
                */libgarnetvt.dylib|libgarnetvt.dylib|\
                */libgarnetfx.dylib|libgarnetfx.dylib)
                    fail "Non-@rpath bundled dylib reference in $bin: $dep"
                    ;;
            esac
        done < <("$otool_bin" -L "$bin" | awk 'NR > 1 && $0 !~ /:$/ { print $1 }')
    done
}
resolve_build_hdau() {
    local raw=${1:-}
    case "$raw" in
        '') printf '1\n';;
        0|1) printf '%s\n' "$raw";;
        *) return 1;;
    esac
}
resolve_build_smc() {
    local raw=${1:-}
    case "$raw" in
        '') printf '1\n';;
        0|1) printf '%s\n' "$raw";;
        *) return 1;;
    esac
}
if [ "${GARNET_BUILD_ALL_LIB_ONLY:-0}" = 1 ]; then
    return 0 2>/dev/null || exit 0
fi
if [ "$1" = --label-self-check ]; then
    command -v python3 >/dev/null 2>&1 || fail 'Required tool not found: python3'
    command -v tr >/dev/null 2>&1 || fail 'Required tool not found: tr'
    scratch_base=${TMPDIR:-$repo/temp/scratch}
    mkdir -p "$scratch_base"
    work=$(mktemp -d "${scratch_base%/}/garnet-build-labels.XXXXXX") \
        || fail 'cannot create label self-check directory'
    trap 'rm -rf "$work"' EXIT
    input_identities="$work/input-identities.txt"
    : > "$input_identities"
    printf 'fixture\n' > "$work/fixture"
    for name in Garnet GarnetHDAU GarnetAccel GarnetPCIBarCompat SMCGarnetGPU \
        BootKC_Garnet BootKC_GarnetHDAU BootKC_GarnetAccel; do
        record_input "OUTPUT_${name}_EXECUTABLE" "$work/fixture"
        record_input "OUTPUT_${name}_INFO_PLIST" "$work/fixture"
    done
    for name in native-bundle-check \
        mtlprobe-direct garnettest coreml-check garnet-shader-prewarm; do
        label=${name//-/_}
        record_input "OUTPUT_TOOL_${label}" "$work/fixture"
    done
    for label in GARNET_VT_LIB GARNET_FFX_SDK GARNET_FSR3_SHADERS \
        GARNET_GLFW_SRC GARNET_ZINK_GL_DIR GARNET_WINE_WGL_ZINK_DIR \
        GARNET_VULKAN_LOADER_SRC GARNET_VULKAN_LOADER_DIR \
        OUTPUT_METAL_BUNDLE OUTPUT_METAL_EXECUTABLE OUTPUT_METAL_INFO \
        OUTPUT_METAL_RADV OUTPUT_METAL_XLATE OUTPUT_METAL_VT OUTPUT_METAL_SPVCACHE \
        OUTPUT_METAL_UNSIGNED_EXECUTABLE PAYLOAD_COLLECTOR \
        OUTPUT_RECOVER_EFI OUTPUT_RECOVER_EFI_SIG OUTPUT_ANCHOR_INJECTOR_INFO_PLIST OUTPUT_MEDIA_EXT_APPEX \
        OUTPUT_VA_GVA_BUNDLE OUTPUT_VA_GVA_EXECUTABLE OUTPUT_VA_GVA_INFO_PLIST \
        OUTPUT_OPENGL_ZINK_DIR OUTPUT_OPENGL_WIN64_DIR \
        OUTPUT_GARNETCTL OUTPUT_DISPLAY_AUDIO_DRIVER OUTPUT_OPENCL_LIB OUTPUT_CLSPV OUTPUT_AFMF_LIB; do
        record_input "$label" "$work/fixture"
    done
    if grep -Ev '^[A-Z][A-Z0-9_]*\.' "$input_identities" >/dev/null; then
        fail 'label self-check produced a non-uppercase identity key'
    fi
    mkdir -p "$work/vk/vulkan" "$work/mesa/include/vulkan" "$work/empty"
    : > "$work/vk/vulkan/vulkan.h"
    : > "$work/mesa/include/vulkan/vulkan.h"
    vk_dir=$(cd "$work/vk" && pwd -P)
    mesa_inc=$(cd "$work/mesa/include" && pwd -P)
    [ "$(resolve_vk_include_dir "$work/mesa" -I"$work/vk")" = "$mesa_inc" ] \
        || fail 'resolve_vk_include_dir did not prefer GARNET_MESA_SRC/include'
    [ "$(resolve_vk_include_dir "" -I"$work/empty" -I"$work/vk")" = "$vk_dir" ] \
        || fail 'resolve_vk_include_dir did not resolve -I<dir>'
    [ "$(resolve_vk_include_dir "" -isystem "$work/vk")" = "$vk_dir" ] \
        || fail 'resolve_vk_include_dir did not resolve -isystem <dir>'
    if resolve_vk_include_dir "" -I"$work/empty" >/dev/null; then
        fail 'resolve_vk_include_dir accepted directory without vulkan/vulkan.h'
    fi
    if resolve_vk_layer_include_dir "$work/mesa" -I"$work/vk" >/dev/null; then
        fail 'resolve_vk_layer_include_dir accepted directory without vulkan/vk_layer.h'
    fi
    : > "$work/vk/vulkan/vk_layer.h"
    [ "$(resolve_vk_layer_include_dir "$work/mesa" -I"$work/vk")" = "$vk_dir" ] \
        || fail 'resolve_vk_layer_include_dir did not fall back to -I dir containing vulkan/vk_layer.h'
    : > "$work/mesa/include/vulkan/vk_layer.h"
    [ "$(resolve_vk_layer_include_dir "$work/mesa" -I"$work/vk")" = "$mesa_inc" ] \
        || fail 'resolve_vk_layer_include_dir did not prefer GARNET_MESA_SRC/include when vulkan/vk_layer.h is present'
    [ "$(resolve_build_hdau "")" = 1 ] \
        || fail 'GARNET_BUILD_HDAU must default to 1'
    [ "$(resolve_build_hdau 0)" = 0 ] \
        || fail 'GARNET_BUILD_HDAU=0 opt-out must be honored'
    [ "$(resolve_build_hdau 1)" = 1 ] \
        || fail 'GARNET_BUILD_HDAU=1 must be honored'
    if resolve_build_hdau invalid >/dev/null 2>&1; then
        fail 'resolve_build_hdau accepted invalid value'
    fi
    [ "$(resolve_build_smc "")" = 1 ] \
        || fail 'GARNET_BUILD_SMC must default to 1'
    [ "$(resolve_build_smc 0)" = 0 ] \
        || fail 'GARNET_BUILD_SMC=0 opt-out must be honored'
    [ "$(resolve_build_smc 1)" = 1 ] \
        || fail 'GARNET_BUILD_SMC=1 must be honored'
    if resolve_build_smc invalid >/dev/null 2>&1; then
        fail 'resolve_build_smc accepted invalid value'
    fi
    printf 'build-all hdau/smc policy self-check passed\n'
    [ "$(resolve_build_va_gva 1 "")" = 1 ] \
        || fail 'GARNET_BUILD_VA_GVA must default to 1 under RDNA4_RELEASE=1'
    [ "$(resolve_build_va_gva 1 0)" = 0 ] \
        || fail 'GARNET_BUILD_VA_GVA=0 opt-out must be honored under RDNA4_RELEASE=1'
    [ "$(resolve_build_va_gva 0 "")" = 0 ] \
        || fail 'GARNET_BUILD_VA_GVA must default to 0 under RDNA4_RELEASE=0'
    [ "$(resolve_build_va_gva 0 1)" = 1 ] \
        || fail 'GARNET_BUILD_VA_GVA=1 opt-in must be honored under RDNA4_RELEASE=0'
    if resolve_build_va_gva 1 invalid >/dev/null 2>&1; then
        fail 'resolve_build_va_gva accepted invalid value'
    fi
    mkdir -p "$work/va-ok/Contents/MacOS" "$work/va-ok/Contents/Resources"
    printf 'plist\n' > "$work/va-ok/Contents/Info.plist"
    printf 'bin\n' > "$work/va-ok/Contents/MacOS/GarnetVADriver"
    verify_va_gva_bundle_layout "$work/va-ok"
    printf 'dup\n' > "$work/va-ok/Contents/Resources/libvulkan_radeon.dylib"
    if (verify_va_gva_bundle_layout "$work/va-ok") >/dev/null 2>&1; then
        fail 'verify_va_gva_bundle_layout accepted duplicate libvulkan_radeon.dylib'
    fi
    rm -f "$work/va-ok/Contents/Resources/libvulkan_radeon.dylib"
    printf 'build-all va-gva policy self-check passed\n'
    [ "$(resolve_build_media_ext 1 "" 1 1)" = 1 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT must default to 1 under RDNA4_RELEASE=1'
    [ "$(resolve_build_media_ext 1 "" 0 0)" = 1 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT must default to 1 (fail-closed) under RDNA4_RELEASE=1'
    [ "$(resolve_build_media_ext 1 0 1 1)" = 0 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT=0 opt-out must be honored under RDNA4_RELEASE=1'
    [ "$(resolve_build_media_ext 0 "" 1 1)" = 1 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT must default to 1 when Makefile and Vulkan headers exist'
    [ "$(resolve_build_media_ext 0 "" 0 1)" = 0 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT must auto-skip in dev mode when Makefile is absent'
    [ "$(resolve_build_media_ext 0 "" 1 0)" = 0 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT must auto-skip in dev mode when Vulkan headers are absent'
    [ "$(resolve_build_media_ext 0 0 1 1)" = 0 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT=0 opt-out must be honored under RDNA4_RELEASE=0'
    [ "$(resolve_build_media_ext 0 1 0 0)" = 1 ] \
        || fail 'GARNET_BUILD_MEDIA_EXT=1 opt-in must be honored under RDNA4_RELEASE=0'
    if resolve_build_media_ext 1 invalid 1 1 >/dev/null 2>&1; then
        fail 'resolve_build_media_ext accepted invalid value'
    fi
    mkdir -p "$work/me-ok/Contents/MacOS" "$work/me-ok/Contents/Resources"
    printf 'plist\n' > "$work/me-ok/Contents/Info.plist"
    printf 'bin\n' > "$work/me-ok/Contents/MacOS/GarnetVideoDec"
    printf 'radv\n' > "$work/me-ok/Contents/Resources/libvulkan_radeon.dylib"
    verify_media_ext_bundle_layout "$work/me-ok"
    rm -f "$work/me-ok/Contents/Resources/libvulkan_radeon.dylib"
    if (verify_media_ext_bundle_layout "$work/me-ok") >/dev/null 2>&1; then
        fail 'verify_media_ext_bundle_layout accepted missing libvulkan_radeon.dylib'
    fi
    printf 'radv\n' > "$work/me-ok/Contents/Resources/libvulkan_radeon.dylib"
    ln -s libvulkan_radeon.dylib "$work/me-ok/Contents/Resources/link.dylib"
    if (verify_media_ext_bundle_layout "$work/me-ok") >/dev/null 2>&1; then
        fail 'verify_media_ext_bundle_layout accepted symlink inside appex'
    fi
    rm -f "$work/me-ok/Contents/Resources/link.dylib"
    cat > "$work/mock-codesign" <<'EOF'
#!/bin/sh
printf '%s\n' "${MOCK_ENTITLEMENTS:-}"
EOF
    chmod 755 "$work/mock-codesign"
    CODESIGN="$work/mock-codesign" MOCK_ENTITLEMENTS='<key>com.apple.security.app-sandbox</key><true/><key>com.apple.developer.mediaextension.videodecoder</key><true/>' \
        verify_media_ext_entitlements "$work/me-ok"
    if (CODESIGN="$work/mock-codesign" MOCK_ENTITLEMENTS='<key>com.apple.security.app-sandbox</key><true/>' \
        verify_media_ext_entitlements "$work/me-ok") >/dev/null 2>&1; then
        fail 'verify_media_ext_entitlements accepted missing videodecoder entitlement'
    fi
    if (CODESIGN="$work/mock-codesign" MOCK_ENTITLEMENTS='<key>com.apple.developer.mediaextension.videodecoder</key><true/>' \
        verify_media_ext_entitlements "$work/me-ok") >/dev/null 2>&1; then
        fail 'verify_media_ext_entitlements accepted missing app-sandbox entitlement'
    fi
    printf 'build-all media-ext policy self-check passed\n'
    mkdir -p "$work/zink-src" "$work/win64-src"
    for lib in libEGL.1.dylib libgallium-27.1.0-devel.dylib libGLESv2.2.dylib libGLzink.dylib libglfw.3.dylib; do
        printf '%s\n' "$lib" > "$work/zink-src/$lib"
    done
    printf '#!/bin/sh\nexit 0\n' > "$work/zink-src/garnet-gl-test"
    ln -s libEGL.1.dylib "$work/zink-src/libEGL.dylib"
    ln -s libGLESv2.2.dylib "$work/zink-src/libGLESv2.dylib"
    ln -s libglfw.3.dylib "$work/zink-src/libglfw.dylib"
    printf 'opengl32-fixture\n' > "$work/win64-src/opengl32.dll"
    printf 'gallium-wgl-fixture\n' > "$work/win64-src/libgallium_wgl.dll"
    if command -v shasum >/dev/null 2>&1; then
        (cd "$work/win64-src" && shasum -a 256 opengl32.dll libgallium_wgl.dll > MANIFEST.sha256)
    else
        (cd "$work/win64-src" && sha256sum opengl32.dll libgallium_wgl.dll > MANIFEST.sha256)
    fi
    stage_opengl_zink_payload "$work/zink-src" "$work/win64-src" "$work/staged-gl"
    verify_zink_gl_payload_layout "$work/staged-gl" 1
    [ "$(resolve_zink_gallium_dylib "$work/staged-gl")" = 'libgallium-27.1.0-devel.dylib' ] \
        || fail 'resolve_zink_gallium_dylib did not discover dynamic libgallium version'
    ln -s libglfw.3.dylib "$work/staged-gl/libglfw.dylib"
    if (verify_zink_gl_payload_layout "$work/staged-gl" 1) >/dev/null 2>&1; then
        fail 'verify_zink_gl_payload_layout accepted symlink inside payload optional/gl'
    fi
    rm -f "$work/staged-gl/libglfw.dylib"
    printf 'dup\n' > "$work/staged-gl/libgallium-27.2.0-devel.dylib"
    if (verify_zink_gl_payload_layout "$work/staged-gl" 1) >/dev/null 2>&1; then
        fail 'verify_zink_gl_payload_layout accepted multiple libgallium-*.dylib files'
    fi
    rm -f "$work/staged-gl/libgallium-27.2.0-devel.dylib"
    printf 'tampered\n' > "$work/staged-gl/win64/opengl32.dll"
    if (verify_zink_gl_payload_layout "$work/staged-gl" 1) >/dev/null 2>&1; then
        fail 'verify_zink_gl_payload_layout accepted tampered win64/opengl32.dll'
    fi
    if (stage_zink_gl_bundle "$work/zink-src" "$work/staged-zink-bundle" 'libgallium-27.1.0-devel.dylib') >/dev/null 2>&1; then
        fail 'stage_zink_gl_bundle accepted missing GarnetZinkGLDriver.bundle'
    fi
    mkdir -p "$work/zink-src/GarnetZinkGLDriver.bundle/Contents/MacOS" \
        "$work/zink-src/GarnetZinkGLDriver.bundle/Contents/Resources"
    printf 'plist\n' > "$work/zink-src/GarnetZinkGLDriver.bundle/Contents/Info.plist"
    printf 'exec\n' > "$work/zink-src/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"
    for lib in libEGL.1.dylib libgallium-27.1.0-devel.dylib libGLESv2.2.dylib libglfw.3.dylib; do
        printf '%s\n' "$lib" > "$work/zink-src/GarnetZinkGLDriver.bundle/Contents/Resources/$lib"
    done
    stage_zink_gl_bundle "$work/zink-src" "$work/staged-zink-bundle" 'libgallium-27.1.0-devel.dylib'
    if (verify_zink_gl_bundle_layout "$work/staged-zink-bundle" 'libgallium-27.2.0-devel.dylib') >/dev/null 2>&1; then
        fail 'verify_zink_gl_bundle_layout accepted mismatched libgallium version'
    fi
    printf 'dup\n' > "$work/staged-zink-bundle/Contents/Resources/libvulkan_radeon.dylib"
    if (verify_zink_gl_bundle_layout "$work/staged-zink-bundle" 'libgallium-27.1.0-devel.dylib') >/dev/null 2>&1; then
        fail 'verify_zink_gl_bundle_layout accepted duplicate libvulkan_radeon.dylib'
    fi
    rm -f "$work/staged-zink-bundle/Contents/Resources/libvulkan_radeon.dylib"
    ln -s libEGL.1.dylib "$work/staged-zink-bundle/Contents/Resources/libEGL.dylib"
    if (verify_zink_gl_bundle_layout "$work/staged-zink-bundle" 'libgallium-27.1.0-devel.dylib') >/dev/null 2>&1; then
        fail 'verify_zink_gl_bundle_layout accepted symlink inside bundle'
    fi
    rm -f "$work/staged-zink-bundle/Contents/Resources/libEGL.dylib"
    printf 'build-all opengl-zink staging self-check passed\n'
    mkdir -p "$work/afmf-ok"
    printf 'afmf-dylib-fixture\n' > "$work/afmf-ok/libgarnet_afmf_layer.dylib"
    sed 's|@GARNET_AFMF_LIBRARY_PATH@|/usr/local/lib/libgarnet_afmf_layer.dylib|g' \
        "$repo/src/garnet-afmf/garnet_afmf_layer.json.in" > "$work/afmf-ok/garnet_afmf_layer.json"
    verify_afmf_payload_layout "$work/afmf-ok"
    sed 's|/usr/local/lib/libgarnet_afmf_layer.dylib|/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_afmf_layer.dylib|g' \
        "$work/afmf-ok/garnet_afmf_layer.json" > "$work/afmf-ok/bad-path.json"
    cp "$work/afmf-ok/bad-path.json" "$work/afmf-ok/garnet_afmf_layer.json"
    if (verify_afmf_payload_layout "$work/afmf-ok") >/dev/null 2>&1; then
        fail 'verify_afmf_payload_layout accepted wrong library_path'
    fi
    sed 's|@GARNET_AFMF_LIBRARY_PATH@|/usr/local/lib/libgarnet_afmf_layer.dylib|g; s|VK_LAYER_GARNET_afmf|VK_LAYER_OTHER_afmf|g' \
        "$repo/src/garnet-afmf/garnet_afmf_layer.json.in" > "$work/afmf-ok/garnet_afmf_layer.json"
    if (verify_afmf_payload_layout "$work/afmf-ok") >/dev/null 2>&1; then
        fail 'verify_afmf_payload_layout accepted wrong layer name'
    fi
    sed 's|@GARNET_AFMF_LIBRARY_PATH@|/usr/local/lib/libgarnet_afmf_layer.dylib|g; s|"0"|"1"|g' \
        "$repo/src/garnet-afmf/garnet_afmf_layer.json.in" > "$work/afmf-ok/garnet_afmf_layer.json"
    if (verify_afmf_payload_layout "$work/afmf-ok") >/dev/null 2>&1; then
        fail 'verify_afmf_payload_layout accepted wrong disable_environment'
    fi
    rm -f "$work/afmf-ok/bad-path.json"
    sed 's|@GARNET_AFMF_LIBRARY_PATH@|/usr/local/lib/libgarnet_afmf_layer.dylib|g' \
        "$repo/src/garnet-afmf/garnet_afmf_layer.json.in" > "$work/afmf-ok/garnet_afmf_layer.json"
    ln -s libgarnet_afmf_layer.dylib "$work/afmf-ok/link.dylib"
    if (verify_afmf_payload_layout "$work/afmf-ok") >/dev/null 2>&1; then
        fail 'verify_afmf_payload_layout accepted symlink inside payload optional/afmf'
    fi
    rm -f "$work/afmf-ok/link.dylib"
    printf 'build-all afmf payload gate self-check passed\n'
    # Verify Metal bundle install-name gate ignores file-path header lines under /Users/
    # while rejecting build-host /Users/ or non-@rpath bundled dylib references.
    mock_home="/U""sers/builder"
    metal_chk="${work}${mock_home}/GarnetMetal.bundle"
    mkdir -p "$metal_chk/Contents/MacOS" "$metal_chk/Contents/Resources"
    : > "$metal_chk/Contents/MacOS/GarnetMetal"
    : > "$metal_chk/Contents/Resources/libgarnet_m2vrt.dylib"
    : > "$metal_chk/Contents/Resources/libvulkan_radeon.dylib"
    cat > "$work/mock-otool" <<'EOF'
#!/bin/sh
mode=$1 target=$2 base=$(basename "$target")
printf '%s:\n' "$target"
if [ "$mode" = -D ]; then
    case "$base" in
        libgarnet_m2vrt.dylib) printf '%s\n' "${MOCK_M2VRT_ID:-@rpath/libgarnet_m2vrt.dylib}" ;;
        *.dylib) printf '@rpath/%s\n' "$base" ;;
    esac
else
    case "$base" in
        GarnetMetal)
            printf '\t@rpath/libvulkan_radeon.dylib (compatibility version 0.0.0)\n'
            printf '\t%s (compatibility version 0.0.0)\n' "${MOCK_M2VRT_DEP:-@rpath/libgarnet_m2vrt.dylib}"
            printf '\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0)\n'
            ;;
        *.dylib)
            printf '\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0)\n'
            ;;
    esac
fi
EOF
    chmod 755 "$work/mock-otool"
    OTOOL="$work/mock-otool" verify_metal_bundle_dylib_paths "$metal_chk"
    if (OTOOL="$work/mock-otool" MOCK_M2VRT_ID="${mock_home}/target/release/libgarnet_m2vrt.dylib" \
        verify_metal_bundle_dylib_paths "$metal_chk") >/dev/null 2>&1; then
        fail 'verify_metal_bundle_dylib_paths accepted /Users/ LC_ID_DYLIB'
    fi
    if (OTOOL="$work/mock-otool" MOCK_M2VRT_DEP="${mock_home}/target/release/libgarnet_m2vrt.dylib" \
        verify_metal_bundle_dylib_paths "$metal_chk") >/dev/null 2>&1; then
        fail 'verify_metal_bundle_dylib_paths accepted /Users/ LC_LOAD_DYLIB'
    fi
    if (OTOOL="$work/mock-otool" MOCK_M2VRT_DEP="target/release/libgarnet_m2vrt.dylib" \
        verify_metal_bundle_dylib_paths "$metal_chk") >/dev/null 2>&1; then
        fail 'verify_metal_bundle_dylib_paths accepted non-@rpath libgarnet_m2vrt.dylib'
    fi
    printf 'build-all metal dylib-path gate self-check passed\n'
    if (verify_release_amfianchor_policy 1 /ca "" 0) >/dev/null 2>&1; then
        fail 'verify_release_amfianchor_policy accepted unbundled AMFIAnchor in release CA build'
    fi
    verify_release_amfianchor_policy 1 /ca /path/AMFIAnchor.kext 0
    verify_release_amfianchor_policy 1 /ca "" 1
    verify_release_amfianchor_policy 0 /ca "" 0
    verify_release_amfianchor_policy 1 "" "" 0
    if (verify_release_amfianchor_policy 1 /ca "" invalid) >/dev/null 2>&1; then
        fail 'verify_release_amfianchor_policy accepted invalid opt-out value'
    fi
    printf 'build-all amfianchor release policy self-check passed\n'
    [ "$(resolve_opt_pgo_mode GARNET_PGO 0 "")" = off ] \
        || fail 'resolve_opt_pgo_mode default must be off'
    [ "$(resolve_opt_pgo_mode GARNET_PGO 0 use)" = use ] \
        || fail 'resolve_opt_pgo_mode must pass through use'
    [ "$(resolve_opt_pgo_mode GARNET_METAL_PGO 1 use)" = off ] \
        || fail 'resolve_opt_pgo_mode must force off under GARNET_OPT_BASELINE=1'
    if (resolve_opt_pgo_mode GARNET_METAL_PGO 0 bogus) >/dev/null 2>&1; then
        fail 'resolve_opt_pgo_mode accepted invalid mode'
    fi
    [ "$(resolve_opt_lto_passthrough 0 "")" = thin ] \
        || fail 'resolve_opt_lto_passthrough default must be thin'
    [ "$(resolve_opt_lto_passthrough 0 fat)" = fat ] \
        || fail 'resolve_opt_lto_passthrough must pass through fat'
    [ "$(resolve_opt_lto_passthrough 1 fat)" = off ] \
        || fail 'resolve_opt_lto_passthrough must force off under GARNET_OPT_BASELINE=1'
    if (resolve_opt_lto_passthrough 0 bogus) >/dev/null 2>&1; then
        fail 'resolve_opt_lto_passthrough accepted invalid mode'
    fi
    printf 'build-all opt/pgo passthrough self-check passed\n'
    [ "$(resolve_metal_backend "")" = native ] \
        || fail 'resolve_metal_backend default must be native'
    [ "$(resolve_metal_backend native)" = native ] \
        || fail 'resolve_metal_backend must accept native'
    [ "$(resolve_metal_backend m2v)" = m2v ] \
        || fail 'resolve_metal_backend must accept m2v'
    if (resolve_metal_backend bogus) >/dev/null 2>&1; then
        fail 'resolve_metal_backend accepted invalid backend'
    fi
    printf 'build-all metal backend selector self-check passed\n'
    mkdir -p "$work/ca-ok.bundle/Contents/MacOS" "$work/ca-ok.bundle/Contents/Resources"
    printf 'ca\n' > "$work/ca-ok.bundle/Contents/MacOS/GarnetMetal"
    printf 'ca\n' > "$work/ca-ok.bundle/Contents/MacOS/libgarnetvt.dylib"
    printf 'ca\n' > "$work/ca-ok.bundle/Contents/Resources/libvulkan_radeon.dylib"
    printf 'ca\n' > "$work/ca-ok.bundle/Contents/Resources/libgarnetfx.dylib"
    mkdir -p "$work/ca-ok.kext/Contents/MacOS"
    printf 'ca\n' > "$work/ca-ok.kext/Contents/MacOS/Garnet"
    printf 'ca\n' > "$work/ca-tool"
    cat > "$work/mock-ca-codesign" <<'EOF'
#!/bin/sh
target=$2
if [ -d "$target" ]; then
    target_tag=$(basename "$target")
else
    target_tag=$(basename "$target")
fi
if [ "$target_tag" = "${MOCK_ADHOC_TARGET:-}" ]; then
    printf 'Signature=adhoc\n' >&2
    exit 0
fi
if [ "$target_tag" = "${MOCK_NO_AUTH_TARGET:-}" ]; then
    printf 'Format=Mach-O thin (x86_64)\n' >&2
    exit 0
fi
printf 'Authority=Garnet Local Code Signing\n' >&2
EOF
    cat > "$work/mock-ca-rcodesign" <<'EOF'
#!/bin/sh
[ "$1" = verify ] && [ -f "$2" ] && [ "$(basename "$2")" != "${MOCK_BAD_VERIFY:-}" ]
EOF
    chmod 755 "$work/mock-ca-codesign" "$work/mock-ca-rcodesign"
    CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" verify_ca_signed "$work/ca-tool"
    CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" verify_ca_signed "$work/ca-ok.bundle"
    CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" verify_ca_signed "$work/ca-ok.kext"
    if (CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" MOCK_ADHOC_TARGET="ca-ok.kext" \
        verify_ca_signed "$work/ca-ok.kext") >/dev/null 2>&1; then
        fail 'verify_ca_signed accepted ad-hoc kext bundle'
    fi
    if (CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" MOCK_ADHOC_TARGET="ca-tool" \
        verify_ca_signed "$work/ca-tool") >/dev/null 2>&1; then
        fail 'verify_ca_signed accepted ad-hoc standalone binary'
    fi
    if (CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" MOCK_ADHOC_TARGET="libgarnetfx.dylib" \
        verify_ca_signed "$work/ca-ok.bundle") >/dev/null 2>&1; then
        fail 'verify_ca_signed accepted ad-hoc inner bundle dylib'
    fi
    if (CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" MOCK_NO_AUTH_TARGET="ca-tool" \
        verify_ca_signed "$work/ca-tool") >/dev/null 2>&1; then
        fail 'verify_ca_signed accepted binary missing Authority='
    fi
    if (CODESIGN="$work/mock-ca-codesign" RCODESIGN="$work/mock-ca-rcodesign" MOCK_BAD_VERIFY="libgarnetvt.dylib" \
        verify_ca_signed "$work/ca-ok.bundle") >/dev/null 2>&1; then
        fail 'verify_ca_signed accepted bundle dylib failing rcodesign verify'
    fi
    printf 'build-all ca-signing verification self-check passed\n'
    printf 'build-all label self-check passed\n'
    exit 0
fi
[ "$(uname -s)" = Darwin ] || fail 'macOS is required'
dep_load_lock "$repo/deps/deps.lock"
out=$(dep_output "$1" "$repo")

require_dir() { [ -n "$2" ] && [ -d "$2" ] || fail "$1 must name an existing directory: $2"; }
require_file() { [ -n "$2" ] && [ -f "$2" ] || fail "$1 must name an existing file: $2"; }
absolute_file() { printf '%s/%s\n' "$(cd "$(dirname "$1")" && pwd -P)" "$(basename "$1")"; }
plist_value() { /usr/libexec/PlistBuddy -c "Print :$2" "$1"; }
require_dir MKSDK "${MKSDK:-}"
require_dir GARNET_LAYOUT_OUT "${GARNET_LAYOUT_OUT:-}"
require_dir GARNET_KC_WORK "${GARNET_KC_WORK:-}"
require_dir GARNET_KC_WORK/kc "$GARNET_KC_WORK/kc"
require_dir GARNET_KC_WORK/kexts "$GARNET_KC_WORK/kexts"
[ -z "${RDNA4_FB_KEXT:-}" ] || fail 'RDNA4_FB_KEXT is obsolete; standalone Garnet builds directly from src/garnet'
[ -z "${RDNA4_DISPLAY_SRC:-}" ] || fail 'RDNA4_DISPLAY_SRC is obsolete; standalone Garnet builds directly from src/garnet'
[ -z "${RDNA4_LILU_KEXT:-}" ] || fail 'RDNA4_LILU_KEXT is obsolete; standalone Garnet requires no Lilu dependency'
MKSDK=$(cd "$MKSDK" && pwd -P)
GARNET_LAYOUT_OUT=$(cd "$GARNET_LAYOUT_OUT" && pwd -P)
GARNET_KC_WORK=$(cd "$GARNET_KC_WORK" && pwd -P)
CHIPS=${CHIPS:-navi44}
for chip in $CHIPS; do
    case "$chip" in navi44|navi48) ;; *) fail "CHIPS contains unsupported chip: $chip";; esac
done
RDNA4_RELEASE=${RDNA4_RELEASE:-0}
case "$RDNA4_RELEASE" in
    0|1) ;;
    *) fail "RDNA4_RELEASE must be 0 or 1: $RDNA4_RELEASE";;
esac
verify_release_clean_tree "$RDNA4_RELEASE" "$repo"
if [ "$RDNA4_RELEASE" = 1 ]; then
    case "$CHIPS" in
        navi44) RELEASE_TARGET_SILICON=navi44; RELEASE_TARGET_PCI_IDS=1002:7590 ;;
        navi48) RELEASE_TARGET_SILICON=navi48; RELEASE_TARGET_PCI_IDS=1002:7550,1002:7551 ;;
        'navi48 navi44'|'navi44 navi48')
            CHIPS='navi48 navi44'
            RELEASE_TARGET_SILICON=rdna4
            RELEASE_TARGET_PCI_IDS=1002:7590,1002:7550,1002:7551
            ;;
        *) fail "Unsupported release CHIPS '$CHIPS'. Use navi44, navi48, or 'navi48 navi44'." ;;
    esac
    RDNA4_BUILD_PCIBARCOMPAT=${RDNA4_BUILD_PCIBARCOMPAT:-1}
    [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ] || fail "RDNA4_RELEASE=1 requires RDNA4_BUILD_PCIBARCOMPAT=1"
else
    RDNA4_BUILD_PCIBARCOMPAT=${RDNA4_BUILD_PCIBARCOMPAT:-0}
fi
case "$RDNA4_BUILD_PCIBARCOMPAT" in
    0|1) ;;
    *) fail "RDNA4_BUILD_PCIBARCOMPAT must be 0 or 1: $RDNA4_BUILD_PCIBARCOMPAT";;
esac
GARNET_METAL_BACKEND=$(resolve_metal_backend "${GARNET_METAL_BACKEND:-}")
if [ -n "${GARNET_RADV_LIB:-}" ]; then
    require_file GARNET_RADV_LIB "$GARNET_RADV_LIB"
    GARNET_RADV_LIB=$(absolute_file "$GARNET_RADV_LIB")
else
    require_dir 'GARNET_MESA_SRC (or set GARNET_RADV_LIB)' "${GARNET_MESA_SRC:-}"
fi
if [ -n "${GARNET_MESA_SRC:-}" ]; then
    GARNET_MESA_SRC=$(cd "$GARNET_MESA_SRC" && pwd -P)
    if [ -n "${GARNET_RADV_LIB:-}" ]; then
        dep_checkout "$GARNET_MESA_SRC" "$MESA_COMMIT"
    fi
fi
if [ "$GARNET_METAL_BACKEND" = native ]; then
    require_dir 'GARNET_NATIVEMETAL_SRC (required for pure-native GarnetMetal.bundle)' "${GARNET_NATIVEMETAL_SRC:-}"
    GARNET_NATIVEMETAL_SRC=$(cd "$GARNET_NATIVEMETAL_SRC" && pwd -P)
    if [ -n "${NATIVEMETAL_AMD_COMMIT:-}" ]; then
        dep_checkout "$GARNET_NATIVEMETAL_SRC" "$NATIVEMETAL_AMD_COMMIT"
    fi
    if [ -n "${GARNET_MESA_BUILD_DIR:-}" ]; then
        require_dir GARNET_MESA_BUILD_DIR "$GARNET_MESA_BUILD_DIR"
        GARNET_MESA_BUILD_DIR=$(cd "$GARNET_MESA_BUILD_DIR" && pwd -P)
    else
        require_dir 'GARNET_MESA_SRC (required to build zero-libvtn Mesa NIR/ACO archives)' "${GARNET_MESA_SRC:-}"
    fi
else
    if [ -n "${GARNET_M2VRT_LIB:-}" ]; then
        GARNET_XLATE_LIB="$GARNET_M2VRT_LIB"
    fi
    if [ -n "${GARNET_XLATE_LIB:-}" ]; then
        require_file GARNET_M2VRT_LIB "$GARNET_XLATE_LIB"
        GARNET_XLATE_LIB=$(absolute_file "$GARNET_XLATE_LIB")
        GARNET_M2VRT_LIB="$GARNET_XLATE_LIB"
    else
        require_dir 'GARNET_M2V_SRC (or set GARNET_M2VRT_LIB)' "${GARNET_M2V_SRC:-}"
        GARNET_M2V_SRC=$(cd "$GARNET_M2V_SRC" && pwd -P)
    fi
fi
if [ -z "${RDNA4_VK_INC:-}" ]; then
    [ -n "${GARNET_MESA_SRC:-}" ] || fail 'Set RDNA4_VK_INC to Vulkan include flags, or set GARNET_MESA_SRC for its include directory'
    RDNA4_VK_INC="-I$GARNET_MESA_SRC/include"
fi
GARNET_BUILD_VT=${GARNET_BUILD_VT:-}
case "$GARNET_BUILD_VT" in
    ''|0|1) ;;
    *) fail "GARNET_BUILD_VT must be empty, 0, or 1: $GARNET_BUILD_VT";;
esac
GARNET_BUILD_VA_GVA=$(resolve_build_va_gva "$RDNA4_RELEASE" "${GARNET_BUILD_VA_GVA:-}") \
    || fail "GARNET_BUILD_VA_GVA must be empty, 0, or 1: ${GARNET_BUILD_VA_GVA:-}"
GARNET_BUILD_MEDIA_EXT=${GARNET_BUILD_MEDIA_EXT:-}
case "$GARNET_BUILD_MEDIA_EXT" in
    ''|0|1) ;;
    *) fail "GARNET_BUILD_MEDIA_EXT must be empty, 0, or 1: $GARNET_BUILD_MEDIA_EXT";;
esac
GARNET_ALLOW_NO_OPENCL=${GARNET_ALLOW_NO_OPENCL:-0}
GARNET_ALLOW_NO_CLSPV=${GARNET_ALLOW_NO_CLSPV:-0}
GARNET_ALLOW_NO_ZINK=${GARNET_ALLOW_NO_ZINK:-0}
GARNET_ALLOW_NO_BOOTKC=${GARNET_ALLOW_NO_BOOTKC:-0}
GARNET_ALLOW_NO_PGO=${GARNET_ALLOW_NO_PGO:-0}
GARNET_ALLOW_NO_FSR3=${GARNET_ALLOW_NO_FSR3:-0}
GARNET_ALLOW_NO_VULKAN_LOADER=${GARNET_ALLOW_NO_VULKAN_LOADER:-0}
GARNET_ALLOW_NO_RECOVER_EFI=${GARNET_ALLOW_NO_RECOVER_EFI:-0}
case "$GARNET_ALLOW_NO_RECOVER_EFI" in
    0|1) ;;
    *) fail "GARNET_ALLOW_NO_RECOVER_EFI must be 0 or 1: $GARNET_ALLOW_NO_RECOVER_EFI" ;;
esac
GARNET_ALLOW_NO_BVH8=${GARNET_ALLOW_NO_BVH8:-0}
case "$GARNET_ALLOW_NO_BVH8" in
    0|1) ;;
    *) fail "GARNET_ALLOW_NO_BVH8 must be 0 or 1: $GARNET_ALLOW_NO_BVH8" ;;
esac
GARNET_BUILD_BOOTKC=$(resolve_release_bootkc "$RDNA4_RELEASE" "${GARNET_SIGN_CA_DIR:-}" "${GARNET_BUILD_BOOTKC:-}" "$GARNET_ALLOW_NO_BOOTKC")
GARNET_BUILD_HDAU=$(resolve_build_hdau "${GARNET_BUILD_HDAU:-}") \
    || fail "GARNET_BUILD_HDAU must be 0 or 1: ${GARNET_BUILD_HDAU:-}"
GARNET_BUILD_SMC=$(resolve_build_smc "${GARNET_BUILD_SMC:-}") \
    || fail "GARNET_BUILD_SMC must be 0 or 1: ${GARNET_BUILD_SMC:-}"
GARNET_BOOTKC_EXTERNAL_FW=${GARNET_BOOTKC_EXTERNAL_FW:-0}
case "$GARNET_BOOTKC_EXTERNAL_FW" in
    0|1) ;;
    *) fail "GARNET_BOOTKC_EXTERNAL_FW must be 0 or 1: $GARNET_BOOTKC_EXTERNAL_FW";;
esac
GARNET_BUILD_ZINK_GL=$(resolve_release_component_build GARNET_BUILD_ZINK_GL GARNET_ALLOW_NO_ZINK "$RDNA4_RELEASE" "${GARNET_BUILD_ZINK_GL:-}" "$GARNET_ALLOW_NO_ZINK" "${GARNET_ZINK_GL_DIR:-}")
GARNET_BUILD_WINE_WGL_ZINK=${GARNET_BUILD_WINE_WGL_ZINK:-0}
case "$GARNET_BUILD_WINE_WGL_ZINK" in
    0|1) ;;
    *) fail "GARNET_BUILD_WINE_WGL_ZINK must be 0 or 1: $GARNET_BUILD_WINE_WGL_ZINK";;
esac
GARNET_BUILD_GARNETCTL=${GARNET_BUILD_GARNETCTL:-1}
case "$GARNET_BUILD_GARNETCTL" in
    0|1) ;;
    *) fail "GARNET_BUILD_GARNETCTL must be 0 or 1: $GARNET_BUILD_GARNETCTL";;
esac
GARNET_BUILD_DISPLAY_AUDIO=${GARNET_BUILD_DISPLAY_AUDIO:-1}
case "$GARNET_BUILD_DISPLAY_AUDIO" in
    0|1) ;;
    *) fail "GARNET_BUILD_DISPLAY_AUDIO must be 0 or 1: $GARNET_BUILD_DISPLAY_AUDIO";;
esac
GARNET_BUILD_OPENCL=$(resolve_release_component_build GARNET_BUILD_OPENCL GARNET_ALLOW_NO_OPENCL "$RDNA4_RELEASE" "${GARNET_BUILD_OPENCL:-}" "$GARNET_ALLOW_NO_OPENCL" "${GARNET_OPENCL_LIB:-}")
if [ "$GARNET_BUILD_OPENCL" = 1 ] || [ -n "${GARNET_OPENCL_LIB:-}" ]; then
    GARNET_BUILD_CLSPV=$(resolve_release_component_build GARNET_BUILD_CLSPV GARNET_ALLOW_NO_CLSPV "$RDNA4_RELEASE" "${GARNET_BUILD_CLSPV:-}" "$GARNET_ALLOW_NO_CLSPV" "${GARNET_CLSPV_BIN:-}")
elif [ "${GARNET_BUILD_CLSPV:-0}" != 0 ] || [ -n "${GARNET_CLSPV_BIN:-}" ]; then
    fail 'GARNET_BUILD_CLSPV=1 and GARNET_CLSPV_BIN need the OpenCL library (GARNET_BUILD_OPENCL=1 or GARNET_OPENCL_LIB)'
else
    GARNET_BUILD_CLSPV=0
fi
if [ -n "${GARNET_CLSPV_BIN:-}" ]; then
    require_file GARNET_CLSPV_BIN "$GARNET_CLSPV_BIN"
    [ -n "${CLSPV_COMMIT:-}" ] || fail 'deps/deps.lock is missing CLSPV_COMMIT'
    dep_verify_rev "$GARNET_CLSPV_BIN" "$(dep_clspv_id "$repo")" "$CLSPV_COMMIT" GARNET_ALLOW_STALE_CLSPV
elif [ "$GARNET_BUILD_CLSPV" = 1 ]; then
    require_dir 'GARNET_CLSPV_SRC (required for GARNET_BUILD_CLSPV=1)' "${GARNET_CLSPV_SRC:-}"
    GARNET_CLSPV_SRC=$(cd "$GARNET_CLSPV_SRC" && pwd -P)
fi
GARNET_BUILD_VULKAN_LOADER=$(resolve_release_component_build GARNET_BUILD_VULKAN_LOADER GARNET_ALLOW_NO_VULKAN_LOADER "$RDNA4_RELEASE" "${GARNET_BUILD_VULKAN_LOADER:-}" "$GARNET_ALLOW_NO_VULKAN_LOADER" "${GARNET_VULKAN_LOADER_DIR:-}")
GARNET_BUILD_AFMF=${GARNET_BUILD_AFMF:-1}
case "$GARNET_BUILD_AFMF" in
    0|1) ;;
    *) fail "GARNET_BUILD_AFMF must be 0 or 1: $GARNET_BUILD_AFMF";;
esac
if [ -n "${GARNET_VULKAN_LOADER_DIR:-}" ]; then
    require_dir GARNET_VULKAN_LOADER_DIR "$GARNET_VULKAN_LOADER_DIR"
    GARNET_VULKAN_LOADER_DIR=$(cd "$GARNET_VULKAN_LOADER_DIR" && pwd -P)
elif [ "$GARNET_BUILD_VULKAN_LOADER" = 1 ]; then
    require_dir 'GARNET_VULKAN_LOADER_SRC (required for GARNET_BUILD_VULKAN_LOADER=1)' "${GARNET_VULKAN_LOADER_SRC:-}"
    GARNET_VULKAN_LOADER_SRC=$(cd "$GARNET_VULKAN_LOADER_SRC" && pwd -P)
fi
if [ -n "${GARNET_ZINK_GL_DIR:-}" ]; then
    require_dir GARNET_ZINK_GL_DIR "$GARNET_ZINK_GL_DIR"
    GARNET_ZINK_GL_DIR=$(cd "$GARNET_ZINK_GL_DIR" && pwd -P)
elif [ "$GARNET_BUILD_ZINK_GL" = 1 ]; then
    require_dir 'GARNET_MESA_SRC (required for GARNET_BUILD_ZINK_GL=1)' "${GARNET_MESA_SRC:-}"
    require_dir 'GARNET_GLFW_SRC (required for GARNET_BUILD_ZINK_GL=1)' "${GARNET_GLFW_SRC:-}"
    GARNET_GLFW_SRC=$(cd "$GARNET_GLFW_SRC" && pwd -P)
fi
if [ -n "${GARNET_WINE_WGL_ZINK_DIR:-}" ]; then
    require_dir GARNET_WINE_WGL_ZINK_DIR "$GARNET_WINE_WGL_ZINK_DIR"
    GARNET_WINE_WGL_ZINK_DIR=$(cd "$GARNET_WINE_WGL_ZINK_DIR" && pwd -P)
elif [ "$GARNET_BUILD_WINE_WGL_ZINK" = 1 ]; then
    require_dir 'GARNET_MESA_SRC (required for GARNET_BUILD_WINE_WGL_ZINK=1)' "${GARNET_MESA_SRC:-}"
fi
if { [ -n "${GARNET_WINE_WGL_ZINK_DIR:-}" ] || [ "$GARNET_BUILD_WINE_WGL_ZINK" = 1 ]; } \
    && [ -z "${GARNET_ZINK_GL_DIR:-}" ] && [ "$GARNET_BUILD_ZINK_GL" != 1 ]; then
    fail 'Win64 WGL Zink (GARNET_WINE_WGL_ZINK_DIR or GARNET_BUILD_WINE_WGL_ZINK=1) requires native OpenGL Zink (GARNET_ZINK_GL_DIR or GARNET_BUILD_ZINK_GL=1)'
fi
if [ -n "${GARNET_VT_LIB:-}" ]; then
    require_file GARNET_VT_LIB "$GARNET_VT_LIB"
    GARNET_VT_LIB=$(absolute_file "$GARNET_VT_LIB")
fi
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    verify_release_fsr3_policy "$RDNA4_RELEASE" "${GARNET_FFX_SDK:-}" "${GARNET_FSR3_SHADERS:-}" "$GARNET_ALLOW_NO_FSR3"
    if [ -n "${GARNET_FFX_SDK:-}" ] || [ -n "${GARNET_FSR3_SHADERS:-}" ]; then
        require_dir GARNET_FFX_SDK "$GARNET_FFX_SDK"
        require_dir GARNET_FSR3_SHADERS "$GARNET_FSR3_SHADERS"
        GARNET_FFX_SDK=$(cd "$GARNET_FFX_SDK" && pwd -P)
        GARNET_FSR3_SHADERS=$(cd "$GARNET_FSR3_SHADERS" && pwd -P)
    fi
else
    if [ -n "${GARNET_FFX_SDK:-}" ]; then
        require_dir GARNET_FFX_SDK "$GARNET_FFX_SDK"
        GARNET_FFX_SDK=$(cd "$GARNET_FFX_SDK" && pwd -P)
    elif [ "$RDNA4_RELEASE" = 1 ] && [ "$GARNET_ALLOW_NO_FSR3" != 1 ]; then
        fail 'RDNA4_RELEASE=1 requires GARNET_FFX_SDK (set GARNET_ALLOW_NO_FSR3=1 only for explicit dev/CI opt-out)'
    fi
    if [ -n "${GARNET_FSR3_SHADERS:-}" ]; then
        require_dir GARNET_FSR3_SHADERS "$GARNET_FSR3_SHADERS"
        GARNET_FSR3_SHADERS=$(cd "$GARNET_FSR3_SHADERS" && pwd -P)
    fi
    if [ -n "${GARNET_BVH8_NIR_BUNDLE:-}" ]; then
        require_file GARNET_BVH8_NIR_BUNDLE "$GARNET_BVH8_NIR_BUNDLE"
        GARNET_BVH8_NIR_BUNDLE=$(absolute_file "$GARNET_BVH8_NIR_BUNDLE")
    fi
    if [ -n "${GARNET_FSR3_NIR_BUNDLE:-}" ]; then
        require_file GARNET_FSR3_NIR_BUNDLE "$GARNET_FSR3_NIR_BUNDLE"
        GARNET_FSR3_NIR_BUNDLE=$(absolute_file "$GARNET_FSR3_NIR_BUNDLE")
    fi
fi
GARNET_OPT_BASELINE=${GARNET_OPT_BASELINE:-0}
case "$GARNET_OPT_BASELINE" in
    0|1) ;;
    *) fail "GARNET_OPT_BASELINE must be 0 or 1: $GARNET_OPT_BASELINE" ;;
esac
GARNET_LTO_MODE=$(resolve_opt_lto_passthrough "$GARNET_OPT_BASELINE" "${GARNET_LTO_MODE:-thin}")
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    GARNET_PGO=$(resolve_release_pgo_mode "$RDNA4_RELEASE" "$GARNET_OPT_BASELINE" "${GARNET_PGO:-}" "$GARNET_ALLOW_NO_PGO")
    verify_release_pgo_profdata "$RDNA4_RELEASE" "$GARNET_PGO" "${GARNET_PGO_DIR:-}" "$GARNET_ALLOW_NO_PGO"
    GARNET_METAL_PGO=$(resolve_opt_pgo_mode GARNET_METAL_PGO "$GARNET_OPT_BASELINE" "${GARNET_METAL_PGO:-off}")
else
    GARNET_PGO=off
    GARNET_METAL_PGO=$(resolve_release_pgo_mode "$RDNA4_RELEASE" "$GARNET_OPT_BASELINE" "${GARNET_METAL_PGO:-}" \
        "$GARNET_ALLOW_NO_PGO" GARNET_METAL_PGO)
    if [ "$GARNET_METAL_PGO" != off ]; then
        # Both are needed to train a profile or to check that a given one still fits.
        require_dir 'GARNET_MESA_SRC (required for GARNET_METAL_PGO)' "${GARNET_MESA_SRC:-}"
        [ "$GARNET_METAL_PGO" != generate ] || fail 'GARNET_METAL_PGO=generate builds a training bundle; use tools/rdna4/train-pgo-native-metal.sh'
        if [ -n "${GARNET_METAL_PGO_DIR:-}" ]; then
            garnet_pgo_verify_identity "$GARNET_METAL_PGO_DIR" "$repo" "$GARNET_MESA_SRC" "$GARNET_NATIVEMETAL_SRC" \
                || fail 'GARNET_METAL_PGO_DIR does not fit this build (unset it to train a new profile)'
            GARNET_METAL_PGO_DIR=$(cd "$GARNET_METAL_PGO_DIR" && pwd -P)
        elif [ -n "${GARNET_MESA_BUILD_DIR:-}" ]; then
            fail 'GARNET_MESA_BUILD_DIR cannot match a newly trained profile; unset it, or set GARNET_METAL_PGO_DIR to the profile it was built with'
        fi
    fi
fi
# build.sh consumes a whitespace-separated flag string, without shell re-parsing.
read -r -a vk_flags <<< "$RDNA4_VK_INC"
[ "${#vk_flags[@]}" -gt 0 ] || fail 'RDNA4_VK_INC must contain Vulkan include flags'
me_makefile_present=0
[ -f "$repo/src/garnet-media-ext/Makefile" ] && me_makefile_present=1
me_vk_present=0
me_vk_include=
if me_vk_include=$(resolve_vk_include_dir "${GARNET_MESA_SRC:-}" "${vk_flags[@]}"); then
    me_vk_present=1
fi
GARNET_BUILD_MEDIA_EXT=$(resolve_build_media_ext "$RDNA4_RELEASE" "$GARNET_BUILD_MEDIA_EXT" "$me_makefile_present" "$me_vk_present") \
    || fail "GARNET_BUILD_MEDIA_EXT must be empty, 0, or 1: $GARNET_BUILD_MEDIA_EXT"
for command in make clang codesign otool install_name_tool file find strings tar shasum git xcrun zsh python3 tr; do
    command -v "$command" >/dev/null 2>&1 || fail "Required tool not found: $command"
done
[ -x /usr/libexec/PlistBuddy ] || fail 'Required tool not found: /usr/libexec/PlistBuddy'
if [ "${SIGN:-0}" = 1 ] && [ -z "${GARNET_SIGN_CA_DIR:-}" ]; then
    fail 'SIGN=1 requires GARNET_SIGN_CA_DIR pointing to Garnet Local Root CA material'
fi
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    require_dir GARNET_SIGN_CA_DIR "$GARNET_SIGN_CA_DIR"
    GARNET_SIGN_CA_DIR=$(cd "$GARNET_SIGN_CA_DIR" && pwd -P)
    for ca_item in leaf.key.pem leaf.cert.pem intermediate.cert.pem root.cert.pem; do
        require_file "CA signing file ($ca_item)" "$GARNET_SIGN_CA_DIR/$ca_item"
    done
    command -v "${RCODESIGN:-rcodesign}" >/dev/null 2>&1 || fail "GARNET_SIGN_CA_DIR requires ${RCODESIGN:-rcodesign}"
fi
if [ -n "${GARNET_AMFIANCHOR_KEXT:-}" ]; then
    [ -n "${GARNET_SIGN_CA_DIR:-}" ] || fail 'GARNET_AMFIANCHOR_KEXT requires GARNET_SIGN_CA_DIR'
    require_dir GARNET_AMFIANCHOR_KEXT "$GARNET_AMFIANCHOR_KEXT"
    GARNET_AMFIANCHOR_KEXT=$(cd "$GARNET_AMFIANCHOR_KEXT" && pwd -P)
fi
GARNET_ALLOW_UNBUNDLED_AMFIANCHOR=${GARNET_ALLOW_UNBUNDLED_AMFIANCHOR:-0}
verify_release_amfianchor_policy "$RDNA4_RELEASE" "${GARNET_SIGN_CA_DIR:-}" "${GARNET_AMFIANCHOR_KEXT:-}" "$GARNET_ALLOW_UNBUNDLED_AMFIANCHOR"
if [ "$GARNET_BUILD_BOOTKC" = 1 ] && [ -z "${GARNET_SIGN_CA_DIR:-}" ]; then
    fail 'GARNET_BUILD_BOOTKC=1 requires GARNET_SIGN_CA_DIR'
fi
if [ -n "${RDNA4_RECOVER_EFI:-}" ]; then
    require_file RDNA4_RECOVER_EFI "$RDNA4_RECOVER_EFI"
    RDNA4_RECOVER_EFI=$(absolute_file "$RDNA4_RECOVER_EFI")
fi
collector="$repo/tools/rdna4/collect-installed.sh"
require_file 'Build identity helper' "$helper"
require_file 'Collector script' "$collector"
if [ "$RDNA4_RELEASE" = 1 ]; then
    fp_exporter="$repo/tools/ioaccel-layout/export_fingerprint.py"
    amd_license=${RDNA4_AMD_FIRMWARE_LICENSE:-$repo/src/garnet/firmware/LICENSE.amdgpu}
    default_denylist="$repo/tools/rdna4/default-app-denylist.txt"
    vulkan_icd_src="$repo/tools/rdna4/optional/vulkan/radeon_icd.x86_64.json"
    radv_app_src="$repo/tools/rdna4/radv-app.sh"
    require_file 'Fingerprint exporter' "$fp_exporter"
    require_file 'AMD firmware redistribution license (LICENSE.amdgpu)' "$amd_license"
    [ -s "$amd_license" ] || fail "LICENSE.amdgpu must be non-empty: $amd_license"
    require_file 'Default app denylist' "$default_denylist"
    require_file 'Optional Vulkan ICD template' "$vulkan_icd_src"
    require_file 'Optional radv-app wrapper' "$radv_app_src"
fi
if [ -n "${RDNA4_EXTRA_VARIANTS_DIR:-}" ]; then
    [ "$RDNA4_RELEASE" = 1 ] || fail 'RDNA4_EXTRA_VARIANTS_DIR requires RDNA4_RELEASE=1'
    require_dir RDNA4_EXTRA_VARIANTS_DIR "$RDNA4_EXTRA_VARIANTS_DIR"
    RDNA4_EXTRA_VARIANTS_DIR=$(cd "$RDNA4_EXTRA_VARIANTS_DIR" && pwd -P)
fi
printf '#include <vulkan/vulkan.h>\n' | clang -arch x86_64 "${vk_flags[@]}" -E -x c - >/dev/null \
    || fail 'RDNA4_VK_INC does not resolve Vulkan headers'
[ ! -e "$out/payload" ] && [ ! -L "$out/payload" ] || fail 'OUT_DIR/payload already exists; choose a fresh OUT_DIR'
[ ! -e "$out/GarnetVideoDecoder.appex" ] && [ ! -L "$out/GarnetVideoDecoder.appex" ] || fail 'OUT_DIR/GarnetVideoDecoder.appex already exists; choose a fresh OUT_DIR'
mkdir -p "$out/work"
out=$(cd "$out" && pwd -P)
work="$out/work"
export TMPDIR="${TMPDIR:-$work}"
require_dir TMPDIR "$TMPDIR"
input_identities="$work/input-identities.txt"
: > "$input_identities"
python3 "$helper" local-source --repo "$repo" \
    --output "$work/LOCAL-SOURCE-MANIFEST.txt" > "$work/local-source-identity.txt" \
    || fail 'cannot record deterministic local source snapshot'

metal_cache="$repo/src/garnet-metal/spvcache"
metal_spv_count=0
metal_meta_count=0
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    require_dir 'Metal shader cache' "$metal_cache"
    # Empty spvcache is valid under ABI v4 (WindowServer translates in-process); when populated,
    # verify every .spv/.v.spv/.f.spv has a matching .meta.json and vice versa.
    metal_spv_count=$(find "$metal_cache" -maxdepth 1 -type f -name '*.spv' | wc -l | tr -d ' ')
    metal_meta_count=$(find "$metal_cache" -maxdepth 1 -type f -name '*.meta.json' | wc -l | tr -d ' ')
    while IFS= read -r spv_file; do
        [ -z "$spv_file" ] && continue
        stem=${spv_file%.v.spv}
        stem=${stem%.f.spv}
        stem=${stem%.spv}
        [ -f "$stem.meta.json" ] || fail "Metal shader cache entry missing metadata: $spv_file"
    done < <(find "$metal_cache" -maxdepth 1 -type f -name '*.spv')
    while IFS= read -r meta_file; do
        [ -z "$meta_file" ] && continue
        stem=${meta_file%.meta.json}
        [ -f "$stem.spv" ] || [ -f "$stem.v.spv" ] || fail "Metal shader cache metadata missing SPIR-V: $meta_file"
    done < <(find "$metal_cache" -maxdepth 1 -type f -name '*.meta.json')
    if [ "$metal_meta_count" -gt 0 ]; then
        read -r expected_spv_abi expected_spv_wmma < <(
            resolve_xlate_expected_versions "$repo/src/garnet-metal/garnet_m2vrt_bind.h" "${GARNET_M2V_SRC:-}"
        ) || fail 'cannot resolve expected translator ABI/WMMA versions for spvcache validation'
        verify_spvcache_metadata "$RDNA4_RELEASE" "$metal_cache" "$expected_spv_abi" "$expected_spv_wmma"
    fi
fi
record_input MKSDK "$MKSDK"
record_input GARNET_LAYOUT_OUT "$GARNET_LAYOUT_OUT"
record_input GARNET_KC_WORK "$GARNET_KC_WORK"
if [ -n "${GARNET_MESA_SRC:-}" ]; then
    record_input GARNET_MESA_SRC "$GARNET_MESA_SRC"
fi
if [ "$GARNET_METAL_BACKEND" = native ]; then
    record_input GARNET_NATIVEMETAL_SRC "$GARNET_NATIVEMETAL_SRC"
elif [ -z "${GARNET_XLATE_LIB:-}" ]; then
    record_input GARNET_M2V_SRC "$GARNET_M2V_SRC" --exclude target
fi
if [ -n "${RDNA4_EXTRA_VARIANTS_DIR:-}" ]; then
    record_input RDNA4_EXTRA_VARIANTS_DIR "$RDNA4_EXTRA_VARIANTS_DIR"
fi
if [ -n "${GARNET_FFX_SDK:-}" ]; then
    record_input GARNET_FFX_SDK "$GARNET_FFX_SDK"
fi
if [ -n "${GARNET_FSR3_SHADERS:-}" ]; then
    record_input GARNET_FSR3_SHADERS "$GARNET_FSR3_SHADERS"
fi
if [ -n "${GARNET_GLFW_SRC:-}" ]; then
    record_input GARNET_GLFW_SRC "$GARNET_GLFW_SRC"
fi
if [ -n "${GARNET_VULKAN_LOADER_SRC:-}" ]; then
    record_input GARNET_VULKAN_LOADER_SRC "$GARNET_VULKAN_LOADER_SRC"
fi
if [ -n "${GARNET_VULKAN_LOADER_DIR:-}" ]; then
    record_input GARNET_VULKAN_LOADER_DIR "$GARNET_VULKAN_LOADER_DIR"
fi
if [ -n "${GARNET_ZINK_GL_DIR:-}" ]; then
    record_input GARNET_ZINK_GL_DIR "$GARNET_ZINK_GL_DIR"
fi
if [ -n "${GARNET_WINE_WGL_ZINK_DIR:-}" ]; then
    record_input GARNET_WINE_WGL_ZINK_DIR "$GARNET_WINE_WGL_ZINK_DIR"
fi
printf 'build-all.sh: starting sequential build (global build concurrency limit 2)\n' >&2

if [ -z "${GARNET_RADV_LIB:-}" ]; then
    GARNET_RADV_LIB=$(GARNET_OPT_BASELINE="$GARNET_OPT_BASELINE" \
        bash "$repo/tools/rdna4/build-radv.sh" "$GARNET_MESA_SRC" "$work/radv")
else
    bash "$repo/tools/rdna4/radv-guard.sh" verify "$repo" "$GARNET_RADV_LIB"
fi
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    if [ -z "${GARNET_XLATE_LIB:-}" ]; then
        GARNET_XLATE_LIB=$(GARNET_OPT_BASELINE="$GARNET_OPT_BASELINE" \
            GARNET_LTO_MODE="$GARNET_LTO_MODE" \
            GARNET_PGO="$GARNET_PGO" \
            GARNET_PGO_DIR="${GARNET_PGO_DIR:-}" \
            bash "$repo/tools/rdna4/build-m2vrt.sh" "$GARNET_M2V_SRC" "$work/m2vrt")
    else
        bash "$repo/tools/rdna4/m2vrt-guard.sh" verify "$repo" "$GARNET_XLATE_LIB"
    fi
    GARNET_M2VRT_LIB="$GARNET_XLATE_LIB"
else
    GARNET_XLATE_LIB=""
    GARNET_M2VRT_LIB=""
fi
if [ -z "${GARNET_VT_LIB:-}" ] && [ "${GARNET_BUILD_VT:-}" != 0 ] \
    && { [ "$RDNA4_RELEASE" = 1 ] || [ "${GARNET_BUILD_VT:-}" = 1 ]; } \
    && [ -f "$repo/src/garnet-vt/Makefile" ]; then
    if vt_vk_include=$(resolve_vk_include_dir "${GARNET_MESA_SRC:-}" "${vk_flags[@]}"); then
        make -C "$repo/src/garnet-vt" all "BUILD=$work/vt" "VK_INCLUDE=$vt_vk_include" >&2
        GARNET_VT_LIB="$work/vt/libgarnetvt.dylib"
    elif [ "${GARNET_BUILD_VT:-}" = 1 ]; then
        fail 'GARNET_BUILD_VT=1 requires GARNET_MESA_SRC or a Vulkan include directory in RDNA4_VK_INC'
    fi
fi
media_ext_appex=
if [ "$GARNET_BUILD_MEDIA_EXT" = 1 ]; then
    require_file 'MediaExtension Makefile' "$repo/src/garnet-media-ext/Makefile"
    [ -n "$me_vk_include" ] \
        || fail 'GARNET_BUILD_MEDIA_EXT=1 requires GARNET_MESA_SRC or a Vulkan include directory in RDNA4_VK_INC'
    me_make_sign=1
    [ -z "${GARNET_SIGN_CA_DIR:-}" ] || me_make_sign=0
    make -C "$repo/src/garnet-media-ext" all "BUILD=$work/media-ext" \
        "VK_INCLUDE=$me_vk_include" "RADV_LIB=$GARNET_RADV_LIB" "SIGN=$me_make_sign" >&2
    media_ext_appex="$work/media-ext/GarnetVideoDecoder.appex"
    verify_media_ext_bundle_layout "$media_ext_appex"
fi
va_gva_bundle=
if [ "$GARNET_BUILD_VA_GVA" = 1 ]; then
    require_file 'VA-GVA Makefile' "$repo/src/garnet-va-gva/Makefile"
    gva_vk_include=$(resolve_vk_include_dir "${GARNET_MESA_SRC:-}" "${vk_flags[@]}") \
        || fail 'GARNET_BUILD_VA_GVA=1 requires GARNET_MESA_SRC or a Vulkan include directory in RDNA4_VK_INC'
    # Omit RADV_LIB so GarnetVADriver.bundle loads the shared GarnetVulkan.bundle copy.
    va_make_sign=1
    [ -z "${GARNET_SIGN_CA_DIR:-}" ] || va_make_sign=0
    make -C "$repo/src/garnet-va-gva" all "BUILD=$work/va-gva" \
        "VK_INCLUDE=$gva_vk_include" "RADV_LIB=" "SIGN=$va_make_sign" >&2
    va_gva_bundle="$work/va-gva/GarnetVADriver.bundle"
    verify_va_gva_bundle_layout "$va_gva_bundle"
fi
zink_gl_dir=
if [ -n "${GARNET_ZINK_GL_DIR:-}" ]; then
    zink_gl_dir="$GARNET_ZINK_GL_DIR"
elif [ "$GARNET_BUILD_ZINK_GL" = 1 ]; then
    zink_gl_sign=0
    [ -z "${GARNET_SIGN_CA_DIR:-}" ] || zink_gl_sign=1
    SIGN="$zink_gl_sign" bash "$repo/tools/rdna4/build-zink-gl.sh" \
        --mesa-dir "$GARNET_MESA_SRC" \
        --glfw-dir "$GARNET_GLFW_SRC" \
        --out-dir "$work/zink-gl" >&2
    zink_gl_dir="$work/zink-gl"
fi
wine_wgl_zink_dir=
if [ -n "${GARNET_WINE_WGL_ZINK_DIR:-}" ]; then
    bash "$repo/tools/rdna4/build-wine-wgl-zink.sh" --verify-only "$GARNET_WINE_WGL_ZINK_DIR" >&2
    wine_wgl_zink_dir="$GARNET_WINE_WGL_ZINK_DIR"
elif [ "$GARNET_BUILD_WINE_WGL_ZINK" = 1 ]; then
    bash "$repo/tools/rdna4/build-wine-wgl-zink.sh" \
        --mesa-dir "$GARNET_MESA_SRC" \
        --out-dir "$work/wine-wgl-zink" >&2
    wine_wgl_zink_dir="$work/wine-wgl-zink"
fi
garnetctl_bin=
if [ -n "${GARNET_GARNETCTL_BIN:-}" ]; then
    require_file GARNET_GARNETCTL_BIN "$GARNET_GARNETCTL_BIN"
    garnetctl_bin=$(absolute_file "$GARNET_GARNETCTL_BIN")
elif [ "$GARNET_BUILD_GARNETCTL" = 1 ]; then
    make -C "$repo/src/garnet-app" cli "BUILD=$work/garnet-app" \
        "GARNET_SIGN_CA_DIR=${GARNET_SIGN_CA_DIR:-}" "RCODESIGN=${RCODESIGN:-rcodesign}" >&2
    garnetctl_bin="$work/garnet-app/garnetctl"
fi
display_audio_driver=
if [ -n "${GARNET_DISPLAY_AUDIO_DRIVER:-}" ]; then
    require_dir GARNET_DISPLAY_AUDIO_DRIVER "$GARNET_DISPLAY_AUDIO_DRIVER"
    display_audio_driver=$(cd "$GARNET_DISPLAY_AUDIO_DRIVER" && pwd -P)
elif [ "$GARNET_BUILD_DISPLAY_AUDIO" = 1 ]; then
    RCODESIGN="${RCODESIGN:-rcodesign}" make -C "$repo/src/garnet-display-audio" bundle "BUILD=$work/display-audio" \
        "GARNET_SIGN_CA_DIR=${GARNET_SIGN_CA_DIR:-}" >&2
    display_audio_driver="$work/display-audio/GarnetDisplayAudio.driver"
fi
opencl_lib=
opencl_icd=
if [ -n "${GARNET_OPENCL_LIB:-}" ]; then
    require_file GARNET_OPENCL_LIB "$GARNET_OPENCL_LIB"
    opencl_lib=$(absolute_file "$GARNET_OPENCL_LIB")
    opencl_icd="$repo/src/garnet-opencl/garnet.icd"
elif [ "$GARNET_BUILD_OPENCL" = 1 ]; then
    ocl_vk_include=$(resolve_vk_include_dir "${GARNET_MESA_SRC:-}" "${vk_flags[@]}") \
        || fail 'GARNET_BUILD_OPENCL=1 requires GARNET_MESA_SRC or a Vulkan include directory in RDNA4_VK_INC'
    RCODESIGN="${RCODESIGN:-rcodesign}" make -C "$repo/src/garnet-opencl" lib "BUILD=$work/opencl" \
        "VK_INCLUDE=$ocl_vk_include" "GARNET_SIGN_CA_DIR=${GARNET_SIGN_CA_DIR:-}" >&2
    opencl_lib="$work/opencl/libgarnetopencl.dylib"
    opencl_icd="$work/opencl/garnet.icd"
fi
clspv_bin=
if [ -n "${GARNET_CLSPV_BIN:-}" ]; then
    clspv_bin=$(absolute_file "$GARNET_CLSPV_BIN")
elif [ "$GARNET_BUILD_CLSPV" = 1 ]; then
    bash "$repo/tools/rdna4/build-clspv.sh" "$GARNET_CLSPV_SRC" "$work/clspv" >&2
    clspv_bin="$work/clspv/clspv"
fi
afmf_lib=
afmf_json=
if [ -n "${GARNET_AFMF_LIB:-}" ]; then
    require_file GARNET_AFMF_LIB "$GARNET_AFMF_LIB"
    afmf_lib=$(absolute_file "$GARNET_AFMF_LIB")
    make -C "$repo/src/garnet-afmf" manifest "BUILD=$work/afmf" \
        "STAGE_LIB_PATH=/usr/local/lib/libgarnet_afmf_layer.dylib" >&2
    afmf_json="$work/afmf/garnet_afmf_layer.json"
elif [ "$GARNET_BUILD_AFMF" = 1 ]; then
    afmf_vk_include=$(resolve_vk_layer_include_dir "${GARNET_MESA_SRC:-}" "${vk_flags[@]}") \
        || fail 'GARNET_BUILD_AFMF=1 requires GARNET_MESA_SRC or a Vulkan include directory containing vulkan/vk_layer.h in RDNA4_VK_INC'
    RCODESIGN="${RCODESIGN:-rcodesign}" make -C "$repo/src/garnet-afmf" all "BUILD=$work/afmf" \
        "VK_INCLUDE=$afmf_vk_include" \
        "STAGE_LIB_PATH=/usr/local/lib/libgarnet_afmf_layer.dylib" \
        "GARNET_SIGN_CA_DIR=${GARNET_SIGN_CA_DIR:-}" >&2
    afmf_lib="$work/afmf/libgarnet_afmf_layer.dylib"
    afmf_json="$work/afmf/garnet_afmf_layer.json"
fi
vulkan_loader_lib=
vulkan_mvk_bridge=
if [ -n "${GARNET_VULKAN_LOADER_DIR:-}" ]; then
    if [ -f "$GARNET_VULKAN_LOADER_DIR/lib/libvulkan.1.dylib" ]; then
        vulkan_loader_lib="$GARNET_VULKAN_LOADER_DIR/lib/libvulkan.1.dylib"
    else
        vulkan_loader_lib="$GARNET_VULKAN_LOADER_DIR/libvulkan.1.dylib"
    fi
    vulkan_mvk_bridge="$GARNET_VULKAN_LOADER_DIR/garnet-mvk-bridge/libMoltenVK.dylib"
    require_file 'Prebuilt Vulkan-Loader (libvulkan.1.dylib)' "$vulkan_loader_lib"
    require_file 'Prebuilt MoltenVK re-export bridge (libMoltenVK.dylib)' "$vulkan_mvk_bridge"
elif [ "$GARNET_BUILD_VULKAN_LOADER" = 1 ]; then
    SIGN=0 bash "$repo/tools/rdna4/build-vulkan-loader.sh" \
        "$GARNET_VULKAN_LOADER_SRC" "$work/vulkan-loader" >&2
    vulkan_loader_lib="$work/vulkan-loader/lib/libvulkan.1.dylib"
    vulkan_mvk_bridge="$work/vulkan-loader/garnet-mvk-bridge/libMoltenVK.dylib"
    require_file 'Built Vulkan-Loader (libvulkan.1.dylib)' "$vulkan_loader_lib"
    require_file 'Built MoltenVK re-export bridge (libMoltenVK.dylib)' "$vulkan_mvk_bridge"
fi
mesa_rev=unknown; mesa_dirty=unknown
m2v_rev=unknown; m2v_dirty=unknown
if dep_read_rev "$GARNET_RADV_LIB.garnet-rev" mesa; then
    mesa_rev=$REV_COMMIT; mesa_dirty=$REV_DIRTY
fi
if [ "$GARNET_METAL_BACKEND" = m2v ] && dep_read_rev "$GARNET_XLATE_LIB.garnet-rev" metal2vulkan; then
    m2v_rev=$REV_COMMIT; m2v_dirty=$REV_DIRTY
fi
verify_release_dep_revs "$RDNA4_RELEASE" "$mesa_rev" "$mesa_dirty" "$m2v_rev" "$m2v_dirty" "$GARNET_METAL_BACKEND"
record_input GARNET_RADV_LIB "$GARNET_RADV_LIB"
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    record_input GARNET_XLATE_LIB "$GARNET_XLATE_LIB"
fi
if [ -n "${GARNET_VT_LIB:-}" ]; then
    record_input GARNET_VT_LIB "$GARNET_VT_LIB"
fi
GARNET_BUILD_UUID=$(resolve_build_uuid "$RDNA4_RELEASE" "${GARNET_BUILD_UUID:-}" "$repo")
case "$GARNET_BUILD_UUID" in
    *[!0-9a-f]*) fail "GARNET_BUILD_UUID must be 32 lowercase hex characters: $GARNET_BUILD_UUID";;
esac
[ "${#GARNET_BUILD_UUID}" -eq 32 ] || fail "GARNET_BUILD_UUID must be 32 lowercase hex characters: $GARNET_BUILD_UUID"
if [ "$RDNA4_RELEASE" = 1 ] && [ "$GARNET_BUILD_UUID" = "00000000000000000000000000000000" ]; then
    fail 'RDNA4_RELEASE=1 forbids all-zero GARNET_BUILD_UUID'
fi
export GARNET_BUILD_UUID

export GARNET_RADV_LIB GARNET_M2VRT_LIB GARNET_XLATE_LIB GARNET_VT_LIB RDNA4_VK_INC GARNET_KC_WORK GARNET_FFX_SDK GARNET_FSR3_SHADERS
make -C "$repo/src/garnet" all "CHIPS=$CHIPS" "MKSDK=$MKSDK" "BUILD=$work/garnet" \
    "GARNET_BUILD_UUID=$GARNET_BUILD_UUID" "RDNA4_RELEASE=$RDNA4_RELEASE" >&2
if [ "$GARNET_BUILD_HDAU" = 1 ]; then
    make -C "$repo/src/garnet-hdau" all "MKSDK=$MKSDK" "BUILD=$work/hdau" >&2
fi
GARNET_MKSDK="$MKSDK" make -C "$repo/src/garnet-accel" all "MKSDK=$MKSDK" \
    "GARNET_LAYOUT_OUT=$GARNET_LAYOUT_OUT" "GARNET_KC_WORK=$GARNET_KC_WORK" "BUILD=$work/accel" \
    "GARNET_BUILD_UUID=$GARNET_BUILD_UUID" "RDNA4_RELEASE=$RDNA4_RELEASE" >&2
if [ "$GARNET_BUILD_BOOTKC" = 1 ]; then
    bootkc_fw_src="$repo/src/garnet/firmware"
    bootkc_embed_fw=1
    [ "$GARNET_BOOTKC_EXTERNAL_FW" = 1 ] && bootkc_embed_fw=0
    make -C "$repo/src/garnet" all "CHIPS=navi48 navi44" "MKSDK=$MKSDK" "BUILD=$work/bootkc-garnet" \
        "FW_DIR=$bootkc_fw_src" GARNET_BOOTKC_LATEBIND=1 "GARNET_EMBED_FW=$bootkc_embed_fw" \
        "GARNET_BUILD_UUID=$GARNET_BUILD_UUID" "RDNA4_RELEASE=$RDNA4_RELEASE" >&2
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        make -C "$repo/src/garnet-hdau" bootkc "MKSDK=$MKSDK" "BUILD=$work/bootkc-hdau" >&2
    fi
    make -C "$repo/src/garnet-accel" all "MKSDK=$MKSDK" "BUILD=$work/bootkc-accel" \
        "GARNET_LAYOUT_OUT=$GARNET_LAYOUT_OUT" "GARNET_KC_WORK=$GARNET_KC_WORK" \
        GARNET_BOOTKC_LATEBIND=1 "GARNET_BUILD_UUID=$GARNET_BUILD_UUID" "RDNA4_RELEASE=$RDNA4_RELEASE" >&2
fi
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    make -C "$repo/src/garnet-pci-compat" all "MKSDK=$MKSDK" "BUILD=$work/pcibarcompat" SIGN=1 >&2
fi
if [ "$GARNET_BUILD_SMC" = 1 ]; then
    make -C "$repo/src/garnet-smc" all "MKSDK=$MKSDK" "BUILD=$work/smc" SIGN=1 >&2
fi
if [ "$GARNET_METAL_BACKEND" = native ]; then
    if [ "$GARNET_METAL_PGO" = use ] && [ -z "${GARNET_METAL_PGO_DIR:-}" ]; then
        printf 'build-all.sh: training the GarnetMetal.bundle profile\n' >&2
        GARNET_METAL_PGO_DIR=$(GARNET_ALLOW_NO_FSR3="$GARNET_ALLOW_NO_FSR3" GARNET_ALLOW_NO_BVH8="$GARNET_ALLOW_NO_BVH8" \
            GARNET_LTO_MODE="$GARNET_LTO_MODE" GARNET_MESA_SRC="$GARNET_MESA_SRC" \
            GARNET_NATIVEMETAL_SRC="$GARNET_NATIVEMETAL_SRC" \
            bash "$repo/tools/rdna4/train-pgo-native-metal.sh" "$work/native-metal-pgo")
    fi
    export GARNET_METAL_PGO GARNET_METAL_PGO_DIR="${GARNET_METAL_PGO_DIR:-}"
    mesa_nir_aco_dir="${GARNET_MESA_BUILD_DIR:-}"
    if [ -z "$mesa_nir_aco_dir" ]; then
        GARNET_OPT_BASELINE="$GARNET_OPT_BASELINE" \
            bash "$repo/tools/rdna4/build-nir-aco.sh" "$GARNET_MESA_SRC" "$work/mesa-nir-aco" --mode release >&2
        mesa_nir_aco_dir="$work/mesa-nir-aco/release"
    fi
    native_metal_args=(
        --out-dir "$work/native-metal"
        --mesa-src "$GARNET_MESA_SRC"
        --mesa-build-dir "$mesa_nir_aco_dir"
        --native-metal-dir "$GARNET_NATIVEMETAL_SRC"
        --mode release
    )
    [ -z "${GARNET_VT_LIB:-}" ] || native_metal_args+=(--vt-lib "$GARNET_VT_LIB")
    [ -z "${GARNET_FFX_SDK:-}" ] || native_metal_args+=(--fsr3-sdk "$GARNET_FFX_SDK")
    [ -z "${GARNET_BVH8_NIR_BUNDLE:-}" ] || native_metal_args+=(--bvh8-bundle "$GARNET_BVH8_NIR_BUNDLE")
    [ -z "${GARNET_FSR3_NIR_BUNDLE:-}" ] || native_metal_args+=(--fsr3-bundle "$GARNET_FSR3_NIR_BUNDLE")
    (
        unset GARNET_RADV_LIB GARNET_M2VRT_LIB GARNET_XLATE_LIB
        SIGN=1 GARNET_SIGN_CA_DIR="" \
            GARNET_OPT_BASELINE="$GARNET_OPT_BASELINE" \
            GARNET_LTO_MODE="$GARNET_LTO_MODE" \
            GARNET_ALLOW_NO_FSR3="$GARNET_ALLOW_NO_FSR3" \
            GARNET_ALLOW_NO_BVH8="$GARNET_ALLOW_NO_BVH8" \
            GARNET_BUILD_UUID="$GARNET_BUILD_UUID" \
            bash "$repo/tools/rdna4/build-native-metal.sh" "${native_metal_args[@]}"
    ) >&2
    metal_bundle_tar_src="$work/native-metal/GarnetMetal.bundle.tar"
else
    SIGN=1 GARNET_SIGN_CA_DIR="" RDNA4_RELEASE="$RDNA4_RELEASE" \
        GARNET_OPT_BASELINE="$GARNET_OPT_BASELINE" \
        GARNET_METAL_PGO="$GARNET_METAL_PGO" \
        GARNET_METAL_PGO_DIR="${GARNET_METAL_PGO_DIR:-}" \
        GARNET_METAL_ORDER_FILE="${GARNET_METAL_ORDER_FILE:-}" \
        zsh "$repo/src/garnet-metal/build.sh" >&2
    metal_bundle_tar_src="$repo/src/garnet-metal/build/GarnetMetal.bundle.tar"
fi
bash "$repo/tools/rdna4/build-native-tools.sh" "$work/tools" >&2

payload="$out/payload"
mkdir "$payload"
cp -R "$work/garnet/Garnet.kext" "$payload/"
if [ "$GARNET_BUILD_HDAU" = 1 ]; then
    cp -R "$work/hdau/GarnetHDAU.kext" "$payload/"
fi
if [ "$GARNET_BUILD_BOOTKC" = 1 ]; then
    mkdir -p "$payload/optional/bootkc"
    cp -R "$work/bootkc-garnet/Garnet.kext" "$work/bootkc-accel/GarnetAccel.kext" "$payload/optional/bootkc/"
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        cp -R "$work/bootkc-hdau/GarnetHDAU.kext" "$payload/optional/bootkc/"
    fi
    if [ "$GARNET_BOOTKC_EXTERNAL_FW" = 1 ]; then
        mkdir -p "$payload/firmware"
        cp "$work/bootkc-garnet/firmware/manifest.sha256" "$payload/firmware/"
        while read -r digest blob; do
            cp "$bootkc_fw_src/$blob" "$payload/firmware/"
        done < "$payload/firmware/manifest.sha256"
        (cd "$payload/firmware" && shasum -a 256 -c manifest.sha256 >&2)
    fi
fi
release_layout_id=
release_short_id=
if [ "$RDNA4_RELEASE" = 1 ]; then
    if [ -n "${RDNA4_VERIFIED_BUILD:-}" ]; then
        verified_build=$RDNA4_VERIFIED_BUILD
    else
        verified_build=$(sw_vers -buildVersion)
    fi
    [ -n "$verified_build" ] || fail 'Cannot determine verified build version (set RDNA4_VERIFIED_BUILD or ensure sw_vers -buildVersion is non-empty)'
    release_layout_id=$(python3 "$fp_exporter" \
        --layout-out "$GARNET_LAYOUT_OUT" \
        --gates-dir "$repo/src/garnet-accel/gates" \
        --out "$work/layout-fingerprint.json" \
        --variants-index "$work/variants-index.json" \
        --verified-build "$verified_build" \
        --print-layout-id) || fail 'Failed to export GarnetAccel layout fingerprint'
    [ -n "$release_layout_id" ] || fail 'Empty layoutId from export_fingerprint.py'
    release_short_id=${release_layout_id:0:16}
    accel_rel="variants/$release_short_id/GarnetAccel.kext"
    accel_kext="$payload/$accel_rel"
    mkdir -p "$payload/variants/$release_short_id" "$payload/optional/vulkan"
    cp -R "$work/accel/GarnetAccel.kext" "$accel_kext"
    cp "$work/layout-fingerprint.json" "$payload/layout-fingerprint.json"
    cp "$work/layout-fingerprint.json" "$payload/variants/$release_short_id/layout-fingerprint.json"
    cp "$work/variants-index.json" "$payload/variants/index.json"
    cp "$amd_license" "$payload/LICENSE.amdgpu"
    cp "$default_denylist" "$payload/default-app-denylist.txt"
    cp "$vulkan_icd_src" "$payload/optional/vulkan/radeon_icd.x86_64.json"
    cp "$radv_app_src" "$payload/optional/vulkan/radv-app.sh"
    chmod 755 "$payload/optional/vulkan/radv-app.sh"
    if [ -n "${RDNA4_EXTRA_VARIANTS_DIR:-}" ]; then
        python3 "$helper" merge-variants \
            --extra-dir "$RDNA4_EXTRA_VARIANTS_DIR" \
            --payload "$payload" >&2 \
            || fail 'Failed to merge RDNA4_EXTRA_VARIANTS_DIR'
    fi
else
    accel_rel=GarnetAccel.kext
    accel_kext="$payload/$accel_rel"
    cp -R "$work/accel/GarnetAccel.kext" "$accel_kext"
fi
staged_media_ext=
if [ -n "$media_ext_appex" ]; then
    # Stage GarnetVideoDecoder.appex as a sibling of $payload (never inside $payload/optional/)
    # so Garnet.app embeds it only in Contents/PlugIns/ without duplicating libvulkan_radeon.dylib inside Payload/.
    staged_media_ext="$out/GarnetVideoDecoder.appex"
    cp -R "$media_ext_appex" "$staged_media_ext"
fi
if [ -n "$va_gva_bundle" ]; then
    mkdir -p "$payload/optional"
    cp -R "$va_gva_bundle" "$payload/optional/GarnetVADriver.bundle"
fi
zink_gl_gallium=
if [ -n "$zink_gl_dir" ]; then
    stage_opengl_zink_payload "$zink_gl_dir" "$wine_wgl_zink_dir" "$payload/optional/gl"
    verify_zink_gl_payload_layout "$payload/optional/gl" "$([ -n "$wine_wgl_zink_dir" ] && printf 1 || printf 0)"
    zink_gl_gallium=$(resolve_zink_gallium_dylib "$payload/optional/gl")
    stage_zink_gl_bundle "$zink_gl_dir" "$payload/optional/GarnetZinkGLDriver.bundle" "$zink_gl_gallium"
fi
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    mkdir -p "$payload/optional"
    cp -R "$work/pcibarcompat/GarnetPCIBarCompat.kext" "$payload/optional/"
fi
if [ "$GARNET_BUILD_SMC" = 1 ]; then
    mkdir -p "$payload/optional"
    cp -R "$work/smc/SMCGarnetGPU.kext" "$payload/optional/"
fi
recover_efi_staged=0
if [ -n "${RDNA4_RECOVER_EFI:-}" ]; then
    mkdir -p "$payload/optional"
    cp "$RDNA4_RECOVER_EFI" "$payload/optional/GarnetRecover.efi"
    recover_efi_staged=1
elif command -v "${LLD_LINK:-lld-link}" >/dev/null 2>&1; then
    make -C "$repo/src/garnet-recover-efi" efi BUILD="$work/recover-efi" LLD_LINK="${LLD_LINK:-lld-link}" >&2
    mkdir -p "$payload/optional"
    cp "$work/recover-efi/GarnetRecover.efi" "$payload/optional/GarnetRecover.efi"
    recover_efi_staged=1
fi
verify_release_recover_efi_policy "$RDNA4_RELEASE" "$recover_efi_staged" "$GARNET_ALLOW_NO_RECOVER_EFI"
if [ -n "$garnetctl_bin" ]; then
    install -m 755 "$garnetctl_bin" "$payload/garnetctl"
fi
if [ -n "$display_audio_driver" ]; then
    mkdir -p "$payload/optional"
    cp -R "$display_audio_driver" "$payload/optional/GarnetDisplayAudio.driver"
fi
if [ -n "$opencl_lib" ]; then
    mkdir -p "$payload/optional/opencl"
    install -m 755 "$opencl_lib" "$payload/optional/opencl/libgarnetopencl.dylib"
    install -m 644 "$opencl_icd" "$payload/optional/opencl/garnet.icd"
fi
[ -z "$clspv_bin" ] || install -m 755 "$clspv_bin" "$payload/optional/opencl/clspv"
if [ -n "$afmf_lib" ]; then
    mkdir -p "$payload/optional/afmf"
    install -m 755 "$afmf_lib" "$payload/optional/afmf/libgarnet_afmf_layer.dylib"
    install -m 644 "$afmf_json" "$payload/optional/afmf/garnet_afmf_layer.json"
fi
mkdir -p "$payload/optional/vulkan"
install -m 755 "$GARNET_RADV_LIB" "$payload/optional/vulkan/libvulkan_radeon.dylib"
normalize_dylib_install_name "$payload/optional/vulkan/libvulkan_radeon.dylib"
codesign --force --sign - "$payload/optional/vulkan/libvulkan_radeon.dylib"
if [ -n "$vulkan_loader_lib" ]; then
    mkdir -p "$payload/optional/vulkan/garnet-mvk-bridge"
    install -m 755 "$vulkan_loader_lib" "$payload/optional/vulkan/libvulkan.1.dylib"
    install -m 755 "$vulkan_mvk_bridge" "$payload/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
fi
if [ "$RDNA4_RELEASE" = 1 ] && [ "$GARNET_ALLOW_NO_VULKAN_LOADER" != 1 ]; then
    [ -f "$payload/optional/vulkan/libvulkan.1.dylib" ] && [ ! -L "$payload/optional/vulkan/libvulkan.1.dylib" ] \
        || fail 'RDNA4_RELEASE=1 requires payload optional/vulkan/libvulkan.1.dylib (set GARNET_ALLOW_NO_VULKAN_LOADER=1 only for explicit dev/CI opt-out)'
    [ -f "$payload/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib" ] && [ ! -L "$payload/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib" ] \
        || fail 'RDNA4_RELEASE=1 requires payload optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib (set GARNET_ALLOW_NO_VULKAN_LOADER=1 only for explicit dev/CI opt-out)'
fi
cp "$metal_bundle_tar_src" "$payload/GarnetMetal.bundle.tar"
cp "$work/LOCAL-SOURCE-MANIFEST.txt" "$payload/"
tools=(native-bundle-check mtlprobe-direct garnettest coreml-check garnet-shader-prewarm)
for name in "${tools[@]}"; do cp "$work/tools/$name" "$payload/"; done
for name in install-native.sh uninstall-native.sh deploy-common.sh \
    recover-uninstall.sh collect-installed.sh \
    com.garnet.recovery.plist; do
    cp "$repo/tools/rdna4/$name" "$payload/"
done
chmod 755 "$payload/recover-uninstall.sh"
require_file 'Payload collector' "$payload/collect-installed.sh"
record_input PAYLOAD_COLLECTOR "$payload/collect-installed.sh"

check_identity() {
    local plist="$1/Contents/Info.plist"
    [ "$(plist_value "$plist" CFBundleIdentifier)" = "$2" ] || fail "Wrong CFBundleIdentifier: $1"
    [ "$(plist_value "$plist" CFBundleExecutable)" = "$3" ] || fail "Wrong CFBundleExecutable: $1"
    require_file 'Bundle executable' "$1/Contents/MacOS/$3"
}
check_identity "$payload/Garnet.kext" org.garnet.driver Garnet
if [ "$GARNET_BUILD_HDAU" = 1 ]; then
    check_identity "$payload/GarnetHDAU.kext" org.garnet.hdau GarnetHDAU
fi
check_identity "$accel_kext" org.garnet.accel GarnetAccel
if [ "$GARNET_BUILD_BOOTKC" = 1 ]; then
    check_identity "$payload/optional/bootkc/Garnet.kext" org.garnet.driver Garnet
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        check_identity "$payload/optional/bootkc/GarnetHDAU.kext" org.garnet.hdau GarnetHDAU
    fi
    check_identity "$payload/optional/bootkc/GarnetAccel.kext" org.garnet.accel GarnetAccel
fi
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    check_identity "$payload/optional/GarnetPCIBarCompat.kext" org.garnet.pcibarcompat GarnetPCIBarCompat
fi
if [ "$GARNET_BUILD_SMC" = 1 ]; then
    check_identity "$payload/optional/SMCGarnetGPU.kext" org.garnet.smc SMCGarnetGPU
fi
if [ -n "$staged_media_ext" ]; then
    check_identity "$staged_media_ext" org.garnet.app.videodecoder GarnetVideoDec
fi
if [ -n "$va_gva_bundle" ]; then
    check_identity "$payload/optional/GarnetVADriver.bundle" org.garnet.GarnetVADriver GarnetVADriver
    verify_va_gva_bundle_layout "$payload/optional/GarnetVADriver.bundle"
fi
if [ -n "$zink_gl_dir" ]; then
    check_identity "$payload/optional/GarnetZinkGLDriver.bundle" org.garnet.GarnetZinkGLDriver GarnetZinkGLDriver
    verify_zink_gl_bundle_layout "$payload/optional/GarnetZinkGLDriver.bundle" "$zink_gl_gallium"
fi
if [ -n "$display_audio_driver" ]; then
    check_identity "$payload/optional/GarnetDisplayAudio.driver" org.garnet.GarnetDisplayAudio GarnetDisplayAudio
fi
ensure_signed() {
    local kext=$1
    if codesign --verify --deep --strict "$kext" >/dev/null 2>&1; then
        printf 'build-all.sh: signature verified: %s\n' "$kext" >&2
        return 0
    fi
    printf 'build-all.sh: ad-hoc signing: %s\n' "$kext" >&2
    if [ ! -d "$kext" ] && [ "$(basename "$kext")" = "garnetctl" ]; then
        codesign --force --identifier org.garnet.cli --sign - "$kext" || return 1
    else
        codesign --force --deep --sign - "$kext" || return 1
    fi
    codesign --verify --deep --strict "$kext"
}
ensure_kext_signed() {
    local kext=$1
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$kext" >&2 || return 1
        verify_ca_signed "$kext" || return 1
    else
        ensure_signed "$kext" || return 1
    fi
}
ensure_kext_signed "$payload/Garnet.kext" || fail 'Cannot sign payload kext: Garnet'
if [ "$GARNET_BUILD_HDAU" = 1 ]; then
    ensure_kext_signed "$payload/GarnetHDAU.kext" || fail 'Cannot sign payload kext: GarnetHDAU'
    record_input OUTPUT_GARNETHDAU_EXECUTABLE "$payload/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU"
    record_input OUTPUT_GARNETHDAU_INFO_PLIST "$payload/GarnetHDAU.kext/Contents/Info.plist"
fi
ensure_kext_signed "$accel_kext" || fail 'Cannot sign payload kext: GarnetAccel'
if [ "$GARNET_BUILD_BOOTKC" = 1 ]; then
    ensure_kext_signed "$payload/optional/bootkc/Garnet.kext" || fail 'Cannot sign BootKC kext: Garnet'
    record_input OUTPUT_BOOTKC_GARNET_EXECUTABLE "$payload/optional/bootkc/Garnet.kext/Contents/MacOS/Garnet"
    record_input OUTPUT_BOOTKC_GARNET_INFO_PLIST "$payload/optional/bootkc/Garnet.kext/Contents/Info.plist"
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        ensure_kext_signed "$payload/optional/bootkc/GarnetHDAU.kext" || fail 'Cannot sign BootKC kext: GarnetHDAU'
        record_input OUTPUT_BOOTKC_GARNETHDAU_EXECUTABLE "$payload/optional/bootkc/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU"
        record_input OUTPUT_BOOTKC_GARNETHDAU_INFO_PLIST "$payload/optional/bootkc/GarnetHDAU.kext/Contents/Info.plist"
    fi
    ensure_kext_signed "$payload/optional/bootkc/GarnetAccel.kext" || fail 'Cannot sign BootKC kext: GarnetAccel'
    record_input OUTPUT_BOOTKC_GARNETACCEL_EXECUTABLE "$payload/optional/bootkc/GarnetAccel.kext/Contents/MacOS/GarnetAccel"
    record_input OUTPUT_BOOTKC_GARNETACCEL_INFO_PLIST "$payload/optional/bootkc/GarnetAccel.kext/Contents/Info.plist"
fi
if [ "$GARNET_BUILD_SMC" = 1 ]; then
    ensure_kext_signed "$payload/optional/SMCGarnetGPU.kext" || fail 'Cannot sign payload kext: SMCGarnetGPU'
    record_input OUTPUT_SMCGARNETGPU_EXECUTABLE "$payload/optional/SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU"
    record_input OUTPUT_SMCGARNETGPU_INFO_PLIST "$payload/optional/SMCGarnetGPU.kext/Contents/Info.plist"
fi
python3 "$helper" garnet "$payload/Garnet.kext" > "$work/payload-garnet-identity.txt" \
    || fail 'payload Garnet.kext has the wrong identity'
python3 "$helper" accel "$accel_kext" > "$work/payload-accel-identity.txt" \
    || fail 'payload GarnetAccel.kext has the wrong identity'
if [ "$RDNA4_RELEASE" = 1 ]; then
    for variant_kext in "$payload"/variants/*/GarnetAccel.kext; do
        [ -d "$variant_kext" ] || continue
        [ "$variant_kext" != "$accel_kext" ] || continue
        check_identity "$variant_kext" org.garnet.accel GarnetAccel
        ensure_kext_signed "$variant_kext" || fail "Cannot sign payload variant kext: $variant_kext"
        python3 "$helper" accel "$variant_kext" >/dev/null \
            || fail "payload variant GarnetAccel.kext has the wrong identity: $variant_kext"
    done
fi
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    ensure_kext_signed "$payload/optional/GarnetPCIBarCompat.kext" \
        || fail 'Cannot sign payload kext: GarnetPCIBarCompat'
    python3 "$helper" pcibarcompat "$payload/optional/GarnetPCIBarCompat.kext" \
        > "$work/payload-pcibarcompat-identity.txt" \
        || fail 'payload GarnetPCIBarCompat.kext has the wrong identity'
fi
for legacy in RDNA4Bringup.kext RDNA4Accel.kext RDNA4FB.kext; do
    [ ! -e "$payload/$legacy" ] && [ ! -L "$payload/$legacy" ] || \
        fail "legacy $legacy must not be present in the payload"
done
extracted=$(mktemp -d "$work/bundle-check.XXXXXXXX")
trap 'rm -rf "$extracted"' EXIT
tar -xf "$payload/GarnetMetal.bundle.tar" -C "$extracted"
bundle="$extracted/GarnetMetal.bundle"
check_identity "$bundle" org.garnet.metal GarnetMetal
[ ! -e "$bundle/Contents/Resources/libgarnetxlate.dylib" ] && [ ! -L "$bundle/Contents/Resources/libgarnetxlate.dylib" ] \
    || fail 'Forbidden retired libgarnetxlate.dylib found inside GarnetMetal.bundle'
if [ "$GARNET_METAL_BACKEND" = native ]; then
    for forbidden_native in \
        "$bundle/Contents/Resources/libvulkan_radeon.dylib" \
        "$bundle/Contents/Resources/libgarnet_m2vrt.dylib" \
        "$bundle/Contents/Resources/spvcache"; do
        [ ! -e "$forbidden_native" ] && [ ! -L "$forbidden_native" ] \
            || fail "Pure-native GarnetMetal.bundle must not contain legacy artifact: $forbidden_native"
    done
else
    require_file 'Bundled RADV' "$bundle/Contents/Resources/libvulkan_radeon.dylib"
    require_file 'Bundled M2VRT' "$bundle/Contents/Resources/libgarnet_m2vrt.dylib"
    require_dir 'Bundled Metal shader cache' "$bundle/Contents/Resources/spvcache"
    bundle_spv_count=$(find "$bundle/Contents/Resources/spvcache" -maxdepth 1 -type f -name '*.spv' | wc -l | tr -d ' ')
    bundle_meta_count=$(find "$bundle/Contents/Resources/spvcache" -maxdepth 1 -type f -name '*.meta.json' | wc -l | tr -d ' ')
    [ "$bundle_spv_count" -eq "$metal_spv_count" ] && [ "$bundle_meta_count" -eq "$metal_meta_count" ] || \
        fail 'Bundled Metal shader cache does not match its source asset set'
fi
require_file 'Standalone RADV' "$payload/optional/vulkan/libvulkan_radeon.dylib"
video_bridge="$bundle/Contents/MacOS/libgarnetvt.dylib"
if [ -n "${GARNET_VT_LIB:-}" ]; then
    require_file 'Bundled VideoToolbox bridge' "$video_bridge"
    [ ! -L "$video_bridge" ] || fail 'Bundled VideoToolbox bridge is a symlink'
    install -m 755 "$GARNET_VT_LIB" "$work/libgarnetvt.dylib"
    normalize_dylib_install_name "$work/libgarnetvt.dylib"
    codesign --force --sign - "$work/libgarnetvt.dylib"
    cmp -s "$work/libgarnetvt.dylib" "$video_bridge" || fail 'Bundled VideoToolbox bridge differs from GARNET_VT_LIB'
elif [ -e "$video_bridge" ] || [ -L "$video_bridge" ]; then
    fail 'Bundled VideoToolbox bridge requires GARNET_VT_LIB'
fi
verify_metal_bundle_dylib_paths "$bundle"
record_input OUTPUT_GARNET_EXECUTABLE "$payload/Garnet.kext/Contents/MacOS/$(plist_value "$payload/Garnet.kext/Contents/Info.plist" CFBundleExecutable)"
record_input OUTPUT_GARNET_INFO_PLIST "$payload/Garnet.kext/Contents/Info.plist"
record_input OUTPUT_GARNETACCEL_EXECUTABLE "$accel_kext/Contents/MacOS/$(plist_value "$accel_kext/Contents/Info.plist" CFBundleExecutable)"
record_input OUTPUT_GARNETACCEL_INFO_PLIST "$accel_kext/Contents/Info.plist"
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    executable=$(plist_value "$payload/optional/GarnetPCIBarCompat.kext/Contents/Info.plist" CFBundleExecutable)
    record_input OUTPUT_GARNETPCIBARCOMPAT_EXECUTABLE "$payload/optional/GarnetPCIBarCompat.kext/Contents/MacOS/$executable"
    record_input OUTPUT_GARNETPCIBARCOMPAT_INFO_PLIST "$payload/optional/GarnetPCIBarCompat.kext/Contents/Info.plist"
fi
amfianchor_bundled=0
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    # Dual-track CA trust-anchor signing: sign inner dylibs + bundle and userspace tools via rcodesign,
    # repack GarnetMetal.bundle.tar, and emit Schema-1 codeless GarnetAnchorInjector.kext (public CA only).
    bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$bundle" >&2
    for name in "${tools[@]}"; do
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/$name" >&2
    done
    if [ -n "$staged_media_ext" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" \
            --entitlements "$repo/src/garnet-media-ext/GarnetVideoDecoder.entitlements" \
            "$GARNET_SIGN_CA_DIR" "$staged_media_ext" >&2
    fi
    if [ -n "$va_gva_bundle" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" \
            "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetVADriver.bundle" >&2
    fi
    if [ -n "$zink_gl_dir" ]; then
        for gl_bin in \
            "$payload/optional/gl/$zink_gl_gallium" \
            "$payload/optional/gl/libEGL.1.dylib" \
            "$payload/optional/gl/libGLESv2.2.dylib" \
            "$payload/optional/gl/libGLzink.dylib" \
            "$payload/optional/gl/libglfw.3.dylib"; do
            bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$gl_bin" >&2
        done
        if [ -f "$payload/optional/gl/garnet-gl-test" ]; then
            bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/gl/garnet-gl-test" >&2
        fi
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetZinkGLDriver.bundle" >&2
    fi
    if [ -n "$garnetctl_bin" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/garnetctl" >&2
    fi
    if [ -n "$display_audio_driver" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetDisplayAudio.driver" >&2
    fi
    if [ -n "$opencl_lib" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/opencl/libgarnetopencl.dylib" >&2
    fi
    if [ -n "$clspv_bin" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/opencl/clspv" >&2
    fi
    if [ -n "$afmf_lib" ]; then
        bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/afmf/libgarnet_afmf_layer.dylib" >&2
    fi
    for vk_dylib in \
        "$payload/optional/vulkan/libvulkan_radeon.dylib" \
        "$payload/optional/vulkan/libvulkan.1.dylib" \
        "$payload/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"; do
        if [ -f "$vk_dylib" ] && [ ! -L "$vk_dylib" ]; then
            bash "$repo/tools/rdna4/sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$vk_dylib" >&2
        fi
    done
    (cd "$extracted" && COPYFILE_DISABLE=1 tar --no-xattrs --no-mac-metadata -cf "$payload/GarnetMetal.bundle.tar" GarnetMetal.bundle)
    mkdir -p "$payload/optional"
    python3 "$repo/tools/rdna4/make_anchor_injector.py" generate \
        --certificate "$GARNET_SIGN_CA_DIR/root.cert.pem" \
        --bundle "$payload/optional/GarnetAnchorInjector.kext" \
        --overwrite > "$work/payload-anchor-identity.txt" \
        || fail 'failed to generate GarnetAnchorInjector.kext'
    record_input OUTPUT_ANCHOR_INJECTOR_INFO_PLIST "$payload/optional/GarnetAnchorInjector.kext/Contents/Info.plist"
    if [ -n "${GARNET_AMFIANCHOR_KEXT:-}" ]; then
        cp -R "$GARNET_AMFIANCHOR_KEXT" "$payload/optional/AMFIAnchor.kext"
        ensure_kext_signed "$payload/optional/AMFIAnchor.kext" || fail 'Cannot sign payload kext: AMFIAnchor'
        python3 "$helper" amfianchor "$payload/optional/AMFIAnchor.kext" > "$work/payload-amfianchor-identity.txt" \
            || fail 'GARNET_AMFIANCHOR_KEXT failed identity verification'
        amfianchor_bundled=1
    elif [ "$RDNA4_RELEASE" = 1 ] && [ "$GARNET_ALLOW_UNBUNDLED_AMFIANCHOR" != 1 ]; then
        fail 'RDNA4_RELEASE=1 with GARNET_SIGN_CA_DIR requires AMFIANCHOR_BUNDLED=1 (provide GARNET_AMFIANCHOR_KEXT or set GARNET_ALLOW_UNBUNDLED_AMFIANCHOR=1)'
    fi
    if [ "$recover_efi_staged" = 1 ]; then
        openssl_bin=${GARNET_OPENSSL_BIN:-openssl}
        command -v "$openssl_bin" >/dev/null 2>&1 \
            || fail "Required tool not found for GarnetRecover.efi signing: $openssl_bin"
        "$openssl_bin" cms -sign -binary -outform DER -md sha256 \
            -signer "$GARNET_SIGN_CA_DIR/leaf.cert.pem" \
            -inkey "$GARNET_SIGN_CA_DIR/leaf.key.pem" \
            -certfile "$GARNET_SIGN_CA_DIR/intermediate.cert.pem" \
            -in "$payload/optional/GarnetRecover.efi" \
            -out "$payload/optional/GarnetRecover.efi.p7s" \
            || fail 'Cannot create detached CMS signature for GarnetRecover.efi'
        "$openssl_bin" cms -verify -binary -inform DER -purpose any \
            -CAfile "$GARNET_SIGN_CA_DIR/root.cert.pem" \
            -certfile "$GARNET_SIGN_CA_DIR/intermediate.cert.pem" \
            -content "$payload/optional/GarnetRecover.efi" \
            -in "$payload/optional/GarnetRecover.efi.p7s" \
            >/dev/null \
            || fail 'Detached CMS signature verification failed for GarnetRecover.efi'
        record_input OUTPUT_RECOVER_EFI_SIG "$payload/optional/GarnetRecover.efi.p7s"
    fi
else
    mkdir -p "$work/signed-ref"
    cp "$GARNET_RADV_LIB" "$work/signed-ref/libvulkan_radeon.dylib"
    normalize_dylib_install_name "$work/signed-ref/libvulkan_radeon.dylib"
    codesign --force --sign - "$work/signed-ref/libvulkan_radeon.dylib"
    cmp -s "$work/signed-ref/libvulkan_radeon.dylib" "$payload/optional/vulkan/libvulkan_radeon.dylib" \
        || fail 'Standalone RADV differs from ad-hoc signed GARNET_RADV_LIB'
    if [ "$GARNET_METAL_BACKEND" = m2v ]; then
        cmp -s "$work/signed-ref/libvulkan_radeon.dylib" "$bundle/Contents/Resources/libvulkan_radeon.dylib" \
            || fail 'Bundled RADV differs from ad-hoc signed GARNET_RADV_LIB'
        cp "$GARNET_M2VRT_LIB" "$work/signed-ref/libgarnet_m2vrt.dylib"
        normalize_dylib_install_name "$work/signed-ref/libgarnet_m2vrt.dylib"
        codesign --force --sign - "$work/signed-ref/libgarnet_m2vrt.dylib"
        cmp -s "$work/signed-ref/libgarnet_m2vrt.dylib" "$bundle/Contents/Resources/libgarnet_m2vrt.dylib" \
            || fail 'Bundled M2VRT differs from ad-hoc signed GARNET_M2VRT_LIB'
    fi
fi
record_input OUTPUT_METAL_BUNDLE "$payload/GarnetMetal.bundle.tar"
record_input OUTPUT_METAL_EXECUTABLE "$bundle/Contents/MacOS/GarnetMetal"
record_input OUTPUT_METAL_INFO "$bundle/Contents/Info.plist"
record_input OUTPUT_STANDALONE_RADV "$payload/optional/vulkan/libvulkan_radeon.dylib"
if [ "$GARNET_METAL_BACKEND" = m2v ]; then
    record_input OUTPUT_METAL_RADV "$bundle/Contents/Resources/libvulkan_radeon.dylib"
    record_input OUTPUT_METAL_M2VRT "$bundle/Contents/Resources/libgarnet_m2vrt.dylib"
fi
if [ -d "$bundle/Contents/Resources/spvcache" ]; then
    record_input OUTPUT_METAL_SPVCACHE "$bundle/Contents/Resources/spvcache"
fi
mkdir -p "$work/unsigned"
cp "$bundle/Contents/MacOS/GarnetMetal" "$work/unsigned/GarnetMetal"
codesign --remove-signature "$work/unsigned/GarnetMetal" \
    || fail 'Cannot remove the Metal executable signature for identity comparison'
record_input OUTPUT_METAL_UNSIGNED_EXECUTABLE "$work/unsigned/GarnetMetal"
if [ "$recover_efi_staged" = 1 ]; then
    record_input OUTPUT_RECOVER_EFI "$payload/optional/GarnetRecover.efi"
fi
codesign --verify --deep --strict "$bundle"
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    verify_ca_signed "$bundle"
    for name in "${tools[@]}"; do
        verify_ca_signed "$payload/$name"
    done
    for vk_dylib in \
        "$payload/optional/vulkan/libvulkan_radeon.dylib" \
        "$payload/optional/vulkan/libvulkan.1.dylib" \
        "$payload/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"; do
        if [ -f "$vk_dylib" ] && [ ! -L "$vk_dylib" ]; then
            verify_ca_signed "$vk_dylib"
        fi
    done
fi
if [ -n "$staged_media_ext" ]; then
    codesign --verify --deep --strict "$staged_media_ext"
    verify_media_ext_bundle_layout "$staged_media_ext"
    verify_media_ext_entitlements "$staged_media_ext"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$staged_media_ext"
    fi
fi
if [ -n "$va_gva_bundle" ]; then
    ensure_signed "$payload/optional/GarnetVADriver.bundle" \
        || fail 'Cannot sign payload bundle: GarnetVADriver.bundle'
    codesign --verify --deep --strict "$payload/optional/GarnetVADriver.bundle"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/GarnetVADriver.bundle"
    fi
    verify_va_gva_bundle_layout "$payload/optional/GarnetVADriver.bundle"
    python3 "$helper" vadriver "$payload/optional/GarnetVADriver.bundle" \
        > "$work/payload-vadriver-identity.txt" \
        || fail 'payload GarnetVADriver.bundle has the wrong identity'
fi
if [ -n "$zink_gl_dir" ]; then
    for gl_bin in \
        "$payload/optional/gl/$zink_gl_gallium" \
        "$payload/optional/gl/libEGL.1.dylib" \
        "$payload/optional/gl/libGLESv2.2.dylib" \
        "$payload/optional/gl/libGLzink.dylib" \
        "$payload/optional/gl/libglfw.3.dylib"; do
        ensure_signed "$gl_bin" || fail "Cannot sign payload OpenGL library: $gl_bin"
        codesign --verify --strict "$gl_bin"
        if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
            verify_ca_signed "$gl_bin"
        fi
    done
    if [ -f "$payload/optional/gl/garnet-gl-test" ]; then
        ensure_signed "$payload/optional/gl/garnet-gl-test" \
            || fail 'Cannot sign payload OpenGL self-test: garnet-gl-test'
        codesign --verify --strict "$payload/optional/gl/garnet-gl-test"
        if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
            verify_ca_signed "$payload/optional/gl/garnet-gl-test"
        fi
    fi
    verify_zink_gl_payload_layout "$payload/optional/gl" "$([ -n "$wine_wgl_zink_dir" ] && printf 1 || printf 0)"
    ensure_signed "$payload/optional/GarnetZinkGLDriver.bundle" \
        || fail 'Cannot sign payload bundle: GarnetZinkGLDriver.bundle'
    codesign --verify --deep --strict "$payload/optional/GarnetZinkGLDriver.bundle"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/GarnetZinkGLDriver.bundle"
    fi
    verify_zink_gl_bundle_layout "$payload/optional/GarnetZinkGLDriver.bundle" "$zink_gl_gallium"
    record_input OUTPUT_OPENGL_ZINK_DIR "$payload/optional/gl"
    record_input OUTPUT_OPENGL_ZINK_BUNDLE "$payload/optional/GarnetZinkGLDriver.bundle"
    if [ -n "$wine_wgl_zink_dir" ]; then
        record_input OUTPUT_OPENGL_WIN64_DIR "$payload/optional/gl/win64"
    fi
fi
if [ -n "${GARNET_VT_LIB:-}" ]; then
    record_input OUTPUT_METAL_VT "$video_bridge"
fi
if [ -n "$garnetctl_bin" ]; then
    ensure_signed "$payload/garnetctl" || fail 'Cannot sign payload garnetctl'
    codesign --verify --strict "$payload/garnetctl"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/garnetctl"
    fi
    record_input OUTPUT_GARNETCTL "$payload/garnetctl"
fi
if [ -n "$display_audio_driver" ]; then
    ensure_signed "$payload/optional/GarnetDisplayAudio.driver" \
        || fail 'Cannot sign payload GarnetDisplayAudio.driver'
    codesign --verify --deep --strict "$payload/optional/GarnetDisplayAudio.driver"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/GarnetDisplayAudio.driver"
    fi
    record_input OUTPUT_DISPLAY_AUDIO_DRIVER "$payload/optional/GarnetDisplayAudio.driver"
fi
if [ -n "$opencl_lib" ]; then
    ensure_signed "$payload/optional/opencl/libgarnetopencl.dylib" \
        || fail 'Cannot sign payload libgarnetopencl.dylib'
    codesign --verify --strict "$payload/optional/opencl/libgarnetopencl.dylib"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/opencl/libgarnetopencl.dylib"
    fi
    record_input OUTPUT_OPENCL_LIB "$payload/optional/opencl/libgarnetopencl.dylib"
fi
if [ -n "$clspv_bin" ]; then
    ensure_signed "$payload/optional/opencl/clspv" || fail 'Cannot sign payload clspv'
    codesign --verify --strict "$payload/optional/opencl/clspv"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/opencl/clspv"
    fi
    record_input OUTPUT_CLSPV "$payload/optional/opencl/clspv"
fi
if [ -n "$afmf_lib" ]; then
    verify_afmf_payload_layout "$payload/optional/afmf"
    ensure_signed "$payload/optional/afmf/libgarnet_afmf_layer.dylib" \
        || fail 'Cannot sign payload libgarnet_afmf_layer.dylib'
    codesign --verify --strict "$payload/optional/afmf/libgarnet_afmf_layer.dylib"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed "$payload/optional/afmf/libgarnet_afmf_layer.dylib"
    fi
    record_input OUTPUT_AFMF_LIB "$payload/optional/afmf/libgarnet_afmf_layer.dylib"
fi

check_legacy() {
    # Materialize strings so grep cannot hide a strings failure or cause SIGPIPE.
    strings "$1" > "$work/strings.txt"
    if grep -E 'Navi48Bringup|Navi48Metal|com\.navi48|n48m|RDNA4FB|RDNA4Bringup|RDNA4Accel|RDNA4Metal|as\.vit9696\.Lilu' "$work/strings.txt" >&2; then
        fail "Legacy identifiers in $1"
    else
        [ "$?" -eq 1 ] || fail "Cannot scan strings from $1"
    fi
}
if [ "$RDNA4_RELEASE" = 1 ]; then
    for kext_check in "$payload/Garnet.kext" "$payload"/variants/*/GarnetAccel.kext; do
        [ -d "$kext_check" ] || continue
        executable=$(plist_value "$kext_check/Contents/Info.plist" CFBundleExecutable)
        require_file 'Kext executable' "$kext_check/Contents/MacOS/$executable"
        check_legacy "$kext_check/Contents/MacOS/$executable"
    done
else
    for kext_check in "$payload/Garnet.kext" "$accel_kext"; do
        executable=$(plist_value "$kext_check/Contents/Info.plist" CFBundleExecutable)
        require_file 'Kext executable' "$kext_check/Contents/MacOS/$executable"
        check_legacy "$kext_check/Contents/MacOS/$executable"
    done
fi
if [ "$GARNET_BUILD_HDAU" = 1 ]; then
    executable=$(plist_value "$payload/GarnetHDAU.kext/Contents/Info.plist" CFBundleExecutable)
    require_file 'Kext executable' "$payload/GarnetHDAU.kext/Contents/MacOS/$executable"
    check_legacy "$payload/GarnetHDAU.kext/Contents/MacOS/$executable"
fi
if [ "$GARNET_BUILD_BOOTKC" = 1 ]; then
    for kext_check in "$payload/optional/bootkc/Garnet.kext" "$payload/optional/bootkc/GarnetAccel.kext"; do
        executable=$(plist_value "$kext_check/Contents/Info.plist" CFBundleExecutable)
        require_file 'BootKC kext executable' "$kext_check/Contents/MacOS/$executable"
        check_legacy "$kext_check/Contents/MacOS/$executable"
    done
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        executable=$(plist_value "$payload/optional/bootkc/GarnetHDAU.kext/Contents/Info.plist" CFBundleExecutable)
        require_file 'BootKC kext executable' "$payload/optional/bootkc/GarnetHDAU.kext/Contents/MacOS/$executable"
        check_legacy "$payload/optional/bootkc/GarnetHDAU.kext/Contents/MacOS/$executable"
    fi
fi
if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    executable=$(plist_value "$payload/optional/GarnetPCIBarCompat.kext/Contents/Info.plist" CFBundleExecutable)
    require_file 'Kext executable' "$payload/optional/GarnetPCIBarCompat.kext/Contents/MacOS/$executable"
    check_legacy "$payload/optional/GarnetPCIBarCompat.kext/Contents/MacOS/$executable"
fi
if [ -n "$staged_media_ext" ]; then
    check_legacy "$staged_media_ext/Contents/MacOS/GarnetVideoDec"
    record_input OUTPUT_MEDIA_EXT_APPEX "$staged_media_ext"
fi
if [ -n "$va_gva_bundle" ]; then
    check_legacy "$payload/optional/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver"
    record_input OUTPUT_VA_GVA_BUNDLE "$payload/optional/GarnetVADriver.bundle"
    record_input OUTPUT_VA_GVA_EXECUTABLE "$payload/optional/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver"
    record_input OUTPUT_VA_GVA_INFO_PLIST "$payload/optional/GarnetVADriver.bundle/Contents/Info.plist"
fi
if [ -n "$zink_gl_dir" ]; then
    check_legacy "$payload/optional/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"
fi
check_legacy "$bundle/Contents/MacOS/GarnetMetal"
check_legacy "$GARNET_RADV_LIB"
for name in "${tools[@]}"; do
    check_legacy "$payload/$name"
    label=${name//-/_}
    record_input "OUTPUT_TOOL_${label}" "$payload/$name"
done
"$payload/native-bundle-check" "$bundle" >&2
python3 "$helper" local-source --repo "$repo" \
    --output "$work/LOCAL-SOURCE-MANIFEST.after.txt" > "$work/local-source-after-identity.txt" \
    || fail 'cannot record post-build local source snapshot'
before_source_digest=$(sed -n 's/^local_source.digest=//p' "$work/local-source-identity.txt")
after_source_digest=$(sed -n 's/^local_source.digest=//p' "$work/local-source-after-identity.txt")
[ -n "$before_source_digest" ] && [ "$before_source_digest" = "$after_source_digest" ] || \
    fail 'local source changed while the payload was being built'

# Checksum documents cannot contain their own hashes. MANIFEST lists the content
# files; SHA256SUMS additionally authenticates MANIFEST and excludes only itself.
while IFS= read -r -d '' path; do
    case "$path" in *$'\n'*|*$'\r'*) fail "Payload filename contains a line break: $path";; esac
done < <(find "$payload" -type f -print0)
(cd "$payload" && find . -type f -print | sort) > "$work/payload-files.txt"
head=$(git -C "$repo" rev-parse HEAD)
description=$(git -C "$repo" describe --always --tags)
dirty=
[ -z "$(git -C "$repo" status --porcelain --untracked-files=normal)" ] || dirty=-dirty
local_source_sha=$(shasum -a 256 "$work/LOCAL-SOURCE-MANIFEST.txt" | awk '{print $1}')
[ -n "$local_source_sha" ] || fail 'Cannot hash LOCAL-SOURCE-MANIFEST.txt'
input_identities_sha=$(shasum -a 256 "$input_identities" | awk '{print $1}')
[ -n "$input_identities_sha" ] || fail 'Cannot hash input identities'
diff_sha=$(git -C "$repo" diff --binary | shasum -a 256 | awk '{print $1}')
status_sha=$(git -C "$repo" status --porcelain=v1 --untracked-files=normal | shasum -a 256 | awk '{print $1}')
[ -n "$diff_sha" ] && [ -n "$status_sha" ] || fail 'Cannot hash repository dirty state'
os_version=$(sw_vers -productVersion)
os_build=$(sw_vers -buildVersion)
clang_version=$(clang --version | sed -n '1p')
make_version=$(make --version | sed -n '1p')
python_version=$(python3 --version 2>&1)
zsh_version=$(zsh --version)
cargo_version=unavailable
if command -v cargo >/dev/null 2>&1; then cargo_version=$(cargo --version); fi
ninja_version=unavailable
if command -v ninja >/dev/null 2>&1; then ninja_version=$(ninja --version); fi
meson_version=unavailable
if command -v meson >/dev/null 2>&1; then meson_version=$(meson --version); fi
manifest_extra=()
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    manifest_extra+=(--trust-anchor-identity "$work/payload-anchor-identity.txt" --amfianchor-bundled "$amfianchor_bundled")
fi
if [ -n "$va_gva_bundle" ]; then
    manifest_extra+=(--vadriver-identity "$work/payload-vadriver-identity.txt")
fi
if [ "$RDNA4_RELEASE" = 1 ]; then
    python3 "$helper" manifest \
        --garnet-identity "$work/payload-garnet-identity.txt" \
        --accel-identity "$work/payload-accel-identity.txt" \
        --pcibarcompat-identity "$work/payload-pcibarcompat-identity.txt" \
        --release-mode 1 \
        --target-silicon "$RELEASE_TARGET_SILICON" \
        --target-pci-ids "$RELEASE_TARGET_PCI_IDS" \
        --default-layout-id "$release_layout_id" \
        --amd-firmware-license LICENSE.amdgpu \
        --default-accel-variant-path "$accel_rel" \
        ${manifest_extra[@]+"${manifest_extra[@]}"} > "$work/delivery-manifest.txt" \
        || fail 'delivery release manifest identity check failed'
elif [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
    python3 "$helper" manifest \
        --garnet-identity "$work/payload-garnet-identity.txt" \
        --accel-identity "$work/payload-accel-identity.txt" \
        --pcibarcompat-identity "$work/payload-pcibarcompat-identity.txt" \
        ${manifest_extra[@]+"${manifest_extra[@]}"} > "$work/delivery-manifest.txt" \
        || fail 'delivery manifest identity check failed'
else
    python3 "$helper" manifest \
        --garnet-identity "$work/payload-garnet-identity.txt" \
        --accel-identity "$work/payload-accel-identity.txt" \
        ${manifest_extra[@]+"${manifest_extra[@]}"} > "$work/delivery-manifest.txt" \
        || fail 'delivery manifest identity check failed'
fi
{
    cat "$work/delivery-manifest.txt"
    printf '#\n# Payload and build provenance\n'
    printf 'REPOSITORY=%s%s\nREPOSITORY_HEAD=%s%s\nCHIPS=%s\nGARNET_BUILD_UUID=%s\n' \
        "$description" "$dirty" "$head" "$dirty" "$CHIPS" "$GARNET_BUILD_UUID"
    cat "$work/local-source-identity.txt"
    printf 'LOCAL_SOURCE_MANIFEST=LOCAL-SOURCE-MANIFEST.txt\n'
    printf 'LOCAL_SOURCE_MANIFEST_SHA256=%s\n' "$local_source_sha"
    printf 'LOCAL_SOURCE_STABLE=PASS\n'
    printf 'INPUT_IDENTITIES_SHA256=%s\n' "$input_identities_sha"
    printf 'REPOSITORY_DIFF_SHA256=%s\n' "$diff_sha"
    printf 'REPOSITORY_STATUS_SHA256=%s\n' "$status_sha"
    printf 'BUILD_UTC=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    printf 'BUILD_HOST_OS=macOS %s (%s)\nBUILD_HOST_ARCH=%s\n' \
        "$os_version" "$os_build" "$(uname -m)"
    printf 'BUILD_CLANG=%s\nBUILD_MAKE=%s\nBUILD_PYTHON=%s\nBUILD_ZSH=%s\n' \
        "$clang_version" "$make_version" "$python_version" "$zsh_version"
    printf 'BUILD_CARGO=%s\nBUILD_NINJA=%s\nBUILD_MESON=%s\n' \
        "$cargo_version" "$ninja_version" "$meson_version"
    printf 'BUILD_GARNET_OPTIONS=CHIPS=%s BUILD=work/garnet\n' "$CHIPS"
    printf 'BUILD_ACCEL_OPTIONS=CHIPS=%s BUILD=work/accel GARNET_LAYOUT_OUT=%s GARNET_KC_WORK=%s\n' \
        "$CHIPS" "$GARNET_LAYOUT_OUT" "$GARNET_KC_WORK"
    if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
        printf 'BUILD_PCIBARCOMPAT_OPTIONS=BUILD=work/pcibarcompat STAGED=optional/GarnetPCIBarCompat.kext LOAD_ORDER=after-IOPCIFamily-before-PCI-config-and-Garnet-via-OpenCore-Kernel-Add-Root DISABLE_BOOT_ARG=garnet-rebar-compat=0\n'
    fi
    printf 'BUILD_METAL_OPTIONS=RDNA4_LAZY=%s RDNA4_9D=%s\n' \
        "${RDNA4_LAZY:-1}" "${RDNA4_9D:-1}"
    printf 'GARNET_OPT_BASELINE=%s\n' "${GARNET_OPT_BASELINE:-0}"
    printf 'GARNET_LTO_MODE=%s\n' "${GARNET_LTO_MODE:-thin}"
    printf 'GARNET_PGO=%s\n' "${GARNET_PGO:-off}"
    printf 'GARNET_METAL_PGO=%s\n' "${GARNET_METAL_PGO:-off}"
    if [ "$GARNET_METAL_BACKEND" = native ] && [ "$GARNET_METAL_PGO" = use ]; then
        printf 'GARNET_METAL_PROFDATA_SHA256=%s\n' "$(shasum -a 256 "$GARNET_METAL_PGO_DIR/$GARNET_NATIVE_PROFDATA_NAME" | cut -d' ' -f1)"
    fi
    if [ -n "${GARNET_FFX_SDK:-}" ]; then
        printf 'BUILD_METAL_FSR3=builtin-hlsl\n'
    else
        printf 'BUILD_METAL_FSR3=none\n'
    fi
    printf 'GARNET_ALLOW_NO_OPENCL=%s\n' "$GARNET_ALLOW_NO_OPENCL"
    printf 'GARNET_ALLOW_NO_CLSPV=%s\n' "$GARNET_ALLOW_NO_CLSPV"
    printf 'GARNET_ALLOW_NO_ZINK=%s\n' "$GARNET_ALLOW_NO_ZINK"
    printf 'GARNET_ALLOW_NO_BOOTKC=%s\n' "$GARNET_ALLOW_NO_BOOTKC"
    printf 'GARNET_ALLOW_NO_PGO=%s\n' "$GARNET_ALLOW_NO_PGO"
    printf 'GARNET_ALLOW_NO_FSR3=%s\n' "$GARNET_ALLOW_NO_FSR3"
    printf 'GARNET_ALLOW_NO_VULKAN_LOADER=%s\n' "$GARNET_ALLOW_NO_VULKAN_LOADER"
    printf 'GARNET_ALLOW_NO_RECOVER_EFI=%s\n' "$GARNET_ALLOW_NO_RECOVER_EFI"
    printf 'GARNET_ALLOW_NO_BVH8=%s\n' "$GARNET_ALLOW_NO_BVH8"
    printf 'BUILD_OPENCL=%s\n' "$([ -n "$opencl_lib" ] && printf 1 || printf 0)"
    printf 'BUILD_CLSPV=%s\n' "$([ -n "$clspv_bin" ] && printf 1 || printf 0)"
    printf 'BUILD_VULKAN_LOADER=%s\n' "$([ -n "$vulkan_loader_lib" ] && printf 1 || printf 0)"
    printf 'BUILD_METAL_SPVCACHE_SOURCE=%s spv=%s meta=%s\n' \
        "$metal_cache" "$metal_spv_count" "$metal_meta_count"
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        printf 'KEXT_SIGNING=amfianchor-ca-rcodesign\n'
        printf 'USERSPACE_SIGNING=amfianchor-ca-rcodesign\n'
    else
        printf 'KEXT_SIGNING=strict-verified-after-ad-hoc-fallback\n'
        printf 'USERSPACE_SIGNING=ad-hoc-amfi-0x80\n'
    fi
    printf 'METAL_BACKEND=%s\n' "$GARNET_METAL_BACKEND"
    printf 'STANDALONE_RADV_PATH=/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib\n'
    printf 'RADV_INPUT=%s\nXLATE_INPUT=%s\n' "$GARNET_RADV_LIB" "${GARNET_XLATE_LIB:-none}"
    printf 'DEPS_LOCK=deps/deps.lock\nMESA_COMMIT=%s\nMESA_DIRTY=%s\nM2V_COMMIT=%s\nM2V_DIRTY=%s\n' \
        "$mesa_rev" "$mesa_dirty" "$m2v_rev" "$m2v_dirty"
    for kext_ver_entry in "Garnet:$payload/Garnet.kext" "GarnetAccel:$accel_kext"; do
        name=${kext_ver_entry%%:*}
        kext_ver_path=${kext_ver_entry#*:}
        version=$(plist_value "$kext_ver_path/Contents/Info.plist" CFBundleVersion)
        [ -n "$version" ] || fail "Missing CFBundleVersion: $name"
        printf '%s_CFBUNDLEVERSION=%s\n' "$name" "$version"
    done
    if [ "$GARNET_BUILD_HDAU" = 1 ]; then
        version=$(plist_value "$payload/GarnetHDAU.kext/Contents/Info.plist" CFBundleVersion)
        [ -n "$version" ] || fail 'Missing CFBundleVersion: GarnetHDAU'
        printf 'GarnetHDAU_CFBUNDLEVERSION=%s\n' "$version"
    fi
    if [ "$GARNET_BUILD_SMC" = 1 ]; then
        version=$(plist_value "$payload/optional/SMCGarnetGPU.kext/Contents/Info.plist" CFBundleVersion)
        [ -n "$version" ] || fail 'Missing CFBundleVersion: SMCGarnetGPU'
        printf 'SMCGarnetGPU_CFBUNDLEVERSION=%s\n' "$version"
    fi
    printf 'BUILD_HDAU=%s\nBUILD_SMC=%s\n' "$GARNET_BUILD_HDAU" "$GARNET_BUILD_SMC"
    if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
        version=$(plist_value "$payload/optional/GarnetPCIBarCompat.kext/Contents/Info.plist" CFBundleVersion)
        [ -n "$version" ] || fail 'Missing CFBundleVersion: GarnetPCIBarCompat'
        printf 'GarnetPCIBarCompat_CFBUNDLEVERSION=%s\n' "$version"
    fi
    if [ -n "$va_gva_bundle" ]; then
        printf 'BUILD_VA_GVA=1\nVA_GVA_RADV_PATH=/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib\n'
    else
        printf 'BUILD_VA_GVA=0\n'
    fi
    if [ -n "$staged_media_ext" ]; then
        printf 'BUILD_MEDIA_EXT=1\n'
    else
        printf 'BUILD_MEDIA_EXT=0\n'
    fi
    if [ -n "$zink_gl_dir" ]; then
        printf 'BUILD_ZINK_GL=1\nOPENGL_GALLIUM_DYLIB=%s\n' "$zink_gl_gallium"
    else
        printf 'BUILD_ZINK_GL=0\n'
    fi
    if [ -n "$wine_wgl_zink_dir" ]; then
        printf 'BUILD_WINE_WGL_ZINK=1\n'
    else
        printf 'BUILD_WINE_WGL_ZINK=0\n'
    fi
    printf '#\n# Input and output build identities\n'
    cat "$input_identities"
    cat "$work/payload-garnet-identity.txt"
    cat "$work/payload-accel-identity.txt"
    if [ "$RDNA4_BUILD_PCIBARCOMPAT" = 1 ]; then
        cat "$work/payload-pcibarcompat-identity.txt"
    fi
    if [ -n "$va_gva_bundle" ]; then
        cat "$work/payload-vadriver-identity.txt"
    fi
    printf '#\n# Payload files\n'
    printf '\nSHA256 content files (SHA256SUMS also covers MANIFEST.txt):\n'
    while IFS= read -r path; do (cd "$payload" && shasum -a 256 "$path"); done < "$work/payload-files.txt"
} > "$payload/MANIFEST.txt"
(cd "$payload" && find . -type f ! -path './SHA256SUMS' -print | sort) > "$work/checksum-files.txt"
(
    cd "$payload"
    while IFS= read -r path; do shasum -a 256 "$path"; done < "$work/checksum-files.txt" > SHA256SUMS
    shasum -a 256 -c SHA256SUMS >&2
)
if [ "$RDNA4_RELEASE" = 1 ]; then
    verify_rel_extra=()
    if [ "$GARNET_ALLOW_UNBUNDLED_AMFIANCHOR" = 1 ]; then
        verify_rel_extra+=(--allow-unbundled-amfianchor)
    fi
    python3 "$helper" verify-release-payload ${verify_rel_extra[@]+"${verify_rel_extra[@]}"} "$payload" >&2 \
        || fail 'Release payload verification failed'
fi
printf '%s\n' "$payload"
