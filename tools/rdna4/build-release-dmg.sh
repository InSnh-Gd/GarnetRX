#!/bin/bash
# Build a self-contained, ad-hoc signed macOS compressed .dmg + companion .zip installer for Garnet.
# Usage:
#   bash tools/rdna4/build-release-dmg.sh <release_payload_dir> <out_dir> [version] [media_ext_appex]
# Optional env:
#   GARNET_DMG_FORMAT  hdiutil read-only image format: ULMO (default, LZMA), ULFO (LZFSE), or UDZO (zlib)
#   SIGN               Set SIGN=1 with GARNET_SIGN_CA_DIR to CA-sign garnetctl and Garnet.app via rcodesign
#   GARNET_SIGN_CA_DIR Local Root CA directory for AMFIAnchor signing (falls back to SIGN_IDENTITY / ad-hoc when unset)
#   SIGN_IDENTITY      Fallback codesign identity when GARNET_SIGN_CA_DIR is unset (default: -)
set -euo pipefail
umask 022

usage() {
    cat <<'EOF'
Usage: build-release-dmg.sh <release_payload_dir> <out_dir> [version] [media_ext_appex]
  <release_payload_dir>  Verified RDNA4_RELEASE=1 payload directory
  <out_dir>              Output directory for .dmg, .dmg.sha256, .zip, and .zip.sha256
  [version]              Optional override (defaults to GARNET_VERSION in MANIFEST.txt)
  [media_ext_appex]      Optional path to GarnetVideoDecoder.appex outside <release_payload_dir>
                         (or set GARNET_MEDIA_EXT_SRC; auto-detects sibling ../GarnetVideoDecoder.appex)
EOF
}

if [ "${1:-}" = "-h" ] || [ "${1:-}" = "--help" ]; then
    usage
    exit 0
fi
[ "$#" -ge 2 ] && [ "$#" -le 4 ] || { usage >&2; exit 2; }
[ "$(uname -s)" = Darwin ] || { echo "build-release-dmg.sh: must run on macOS (requires swiftc, codesign, hdiutil, zip)" >&2; exit 1; }

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=$(cd "$SCRIPT_DIR/../.." && pwd)
PAYLOAD_DIR=$(cd "$1" && pwd)
OUT_DIR=$2
mkdir -p "$OUT_DIR"
OUT_DIR=$(cd "$OUT_DIR" && pwd)

MANIFEST="$PAYLOAD_DIR/MANIFEST.txt"
[ -f "$MANIFEST" ] || { echo "Missing MANIFEST.txt in $PAYLOAD_DIR" >&2; exit 1; }

VERSION=${3:-$(awk -F= '$1=="GARNET_VERSION"{print $2; exit}' "$MANIFEST")}
[ -n "$VERSION" ] || { echo "Cannot determine GARNET_VERSION from $MANIFEST" >&2; exit 1; }

TARGET_SILICON=$(awk -F= '$1=="TARGET_SILICON"{print $2; exit}' "$MANIFEST")
case "$TARGET_SILICON" in
    navi44)
        SILICON_TAG="Navi44"
        QUICKSTART_HEADER="Garnet ${VERSION} for Navi 44"
        SUPPORTED_GPU_EN="RX 9060 XT 8 GB and 16 GB (1002:7590) are formally supported on bare-metal x86_64 macOS 26.x. RX 9060 (1002:7590 rev 0xC7) remains experimental pending hardware testing."
        SUPPORTED_GPU_ZH='- 适用于运行 macOS 26.x 的 x86_64 物理机：RX 9060 XT 8 GB / 16 GB（1002:7590）已正式支持；RX 9060（1002:7590 rev 0xC7）仍为实验性支持，尚未实机验证。'
        ;;
    navi48)
        SILICON_TAG="Navi48"
        QUICKSTART_HEADER="Garnet ${VERSION} for Navi 48"
        SUPPORTED_GPU_EN="RX 9070 XT (1002:7550 rev 0xC0), RX 9070 (1002:7550 rev 0xC3), and RX 9070 GRE (1002:7550 rev 0xC2) are formally supported on bare-metal x86_64 macOS 26.x. Unverified 1002:7550 revisions and non-kicker Radeon AI PRO R9700 / R9700S (1002:7551 rev 0xC0/0xC1) remain experimental pending hardware testing; on those cards, enable experimental Navi 48 support in Garnet.app or pass --experimental-navi48 to garnetctl install."
        SUPPORTED_GPU_ZH='- 适用于运行 macOS 26.x 的 x86_64 物理机：RX 9070 XT（1002:7550 rev 0xC0）、RX 9070（1002:7550 rev 0xC3）与 RX 9070 GRE（1002:7550 rev 0xC2）已正式支持；未验证的 1002:7550 步进与非 kicker 版 Radeon AI PRO R9700 / R9700S（1002:7551 rev 0xC0/0xC1）仍为实验性支持，安装时请在 Garnet.app 中开启实验性 Navi 48 支持或给 garnetctl install 加上 --experimental-navi48。'
        ;;
    rdna4)
        SILICON_TAG="RDNA4"
        QUICKSTART_HEADER="Garnet ${VERSION} for RDNA 4"
        SUPPORTED_GPU_EN="RX 9060 XT 8 GB / 16 GB (1002:7590), RX 9070 XT (1002:7550 rev 0xC0), RX 9070 (1002:7550 rev 0xC3), and RX 9070 GRE (1002:7550 rev 0xC2) are formally supported on bare-metal x86_64 macOS 26.x. RX 9060 (1002:7590 rev 0xC7), unverified 1002:7550 revisions, and non-kicker Radeon AI PRO R9700 / R9700S (1002:7551 rev 0xC0/0xC1) remain experimental pending hardware testing; on unverified Navi 48 cards, enable experimental Navi 48 support in Garnet.app or pass --experimental-navi48 to garnetctl install."
        SUPPORTED_GPU_ZH='- 适用于运行 macOS 26.x 的 x86_64 物理机：RX 9060 XT 8 GB / 16 GB（1002:7590）、RX 9070 XT（1002:7550 rev 0xC0）、RX 9070（1002:7550 rev 0xC3）与 RX 9070 GRE（1002:7550 rev 0xC2）已正式支持；RX 9060（1002:7590 rev 0xC7）、未验证的 1002:7550 步进与非 kicker 版 Radeon AI PRO R9700 / R9700S（1002:7551 rev 0xC0/0xC1）仍为实验性支持；使用未实机验证的 Navi 48 显卡时，请在 Garnet.app 中开启实验性 Navi 48 支持或给 garnetctl install 加上 --experimental-navi48。'
        ;;
    *)
        echo "build-release-dmg.sh: unsupported TARGET_SILICON in $MANIFEST: $TARGET_SILICON" >&2
        exit 1
        ;;
esac

echo "build-release-dmg: verifying release payload $PAYLOAD_DIR..."
python3 -B "$REPO_ROOT/tools/rdna4/build_identity.py" verify-release-payload "$PAYLOAD_DIR"

for req_file in \
    "$REPO_ROOT/LICENSE" \
    "$REPO_ROOT/third-party/THIRD-PARTY-LICENSES.txt" \
    "$REPO_ROOT/third-party/LICENSE-LGPL-3.0" \
    "$REPO_ROOT/third-party/clspv/LICENSES.txt" \
    "$REPO_ROOT/third-party/LICENSE-GPL-3.0" \
    "$PAYLOAD_DIR/LICENSE.amdgpu"
do
    [ -s "$req_file" ] || { echo "Required license file missing or empty: $req_file" >&2; exit 1; }
done

STAGE=$(mktemp -d "${TMPDIR:-/tmp}/garnet-dmg.XXXXXXXX")
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT

MEDIA_EXT_SRC=""
if [ -n "${4:-}" ]; then
    [ ! -L "$4" ] && [ -d "$4" ] || { echo "build-release-dmg.sh: media_ext_appex must be a real directory: $4" >&2; exit 1; }
    MEDIA_EXT_SRC=$(cd "$4" && pwd -P)
    echo "build-release-dmg: embedding MediaExtension from arg ($MEDIA_EXT_SRC)..."
elif [ -n "${GARNET_MEDIA_EXT_SRC:-}" ]; then
    [ ! -L "$GARNET_MEDIA_EXT_SRC" ] && [ -d "$GARNET_MEDIA_EXT_SRC" ] || { echo "build-release-dmg.sh: GARNET_MEDIA_EXT_SRC must be a real directory: $GARNET_MEDIA_EXT_SRC" >&2; exit 1; }
    MEDIA_EXT_SRC=$(cd "$GARNET_MEDIA_EXT_SRC" && pwd -P)
    echo "build-release-dmg: embedding MediaExtension from GARNET_MEDIA_EXT_SRC ($MEDIA_EXT_SRC)..."
elif [ ! -L "$PAYLOAD_DIR/../GarnetVideoDecoder.appex" ] && [ -d "$PAYLOAD_DIR/../GarnetVideoDecoder.appex" ]; then
    MEDIA_EXT_SRC=$(cd "$PAYLOAD_DIR/../GarnetVideoDecoder.appex" && pwd -P)
    echo "build-release-dmg: embedding sibling MediaExtension ($MEDIA_EXT_SRC)..."
elif [ ! -L "$PAYLOAD_DIR/optional/GarnetVideoDecoder.appex" ] && [ -d "$PAYLOAD_DIR/optional/GarnetVideoDecoder.appex" ]; then
    MEDIA_EXT_SRC="$PAYLOAD_DIR/optional/GarnetVideoDecoder.appex"
    echo "build-release-dmg: WARNING: embedding legacy in-payload MediaExtension ($MEDIA_EXT_SRC); rebuild payload with build-all.sh to avoid duplicating libvulkan_radeon.dylib inside Payload/." >&2
fi
if [ -z "$MEDIA_EXT_SRC" ] && [ "$(awk -F= '$1=="BUILD_MEDIA_EXT"{print $2; exit}' "$MANIFEST")" = "1" ]; then
    echo "build-release-dmg.sh: payload MANIFEST.txt has BUILD_MEDIA_EXT=1 but GarnetVideoDecoder.appex was not found at $PAYLOAD_DIR/../GarnetVideoDecoder.appex; pass [media_ext_appex] or set GARNET_MEDIA_EXT_SRC" >&2
    exit 1
fi

if [ "${SIGN:-0}" = "1" ] && [ -z "${GARNET_SIGN_CA_DIR:-}" ]; then
    echo "build-release-dmg.sh: SIGN=1 requires GARNET_SIGN_CA_DIR pointing to Garnet Local Root CA material" >&2
    exit 1
fi
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    [ -d "$GARNET_SIGN_CA_DIR" ] || { echo "build-release-dmg.sh: GARNET_SIGN_CA_DIR not found: $GARNET_SIGN_CA_DIR" >&2; exit 1; }
    GARNET_SIGN_CA_DIR=$(cd "$GARNET_SIGN_CA_DIR" && pwd -P)
    for ca_item in leaf.key.pem leaf.cert.pem intermediate.cert.pem root.cert.pem; do
        [ -f "$GARNET_SIGN_CA_DIR/$ca_item" ] && [ ! -L "$GARNET_SIGN_CA_DIR/$ca_item" ] \
            || { echo "build-release-dmg.sh: missing CA signing file: $GARNET_SIGN_CA_DIR/$ca_item" >&2; exit 1; }
    done
    command -v "${RCODESIGN:-rcodesign}" >/dev/null 2>&1 \
        || { echo "build-release-dmg.sh: GARNET_SIGN_CA_DIR requires ${RCODESIGN:-rcodesign}" >&2; exit 1; }
    PINNED_ANCHOR_META=$(python3 -B "$REPO_ROOT/src/garnet-app/scripts/gen_pinned_anchor.py" \
        --certificate "$GARNET_SIGN_CA_DIR/root.cert.pem" --print-only) \
        || { echo "build-release-dmg.sh: failed to derive pinned Root CA anchor from $GARNET_SIGN_CA_DIR/root.cert.pem" >&2; exit 1; }
    PINNED_CA_SKID=$(printf '%s\n' "$PINNED_ANCHOR_META" | awk -F= '$1=="pinned.skid"{print $2; exit}')
    MANIFEST_ANCHOR_ENABLED=$(awk -F= '$1=="TRUST_ANCHOR_ENABLED"{print $2; exit}' "$MANIFEST")
    MANIFEST_ANCHOR_SKID=$(awk -F= '$1=="TRUST_ANCHOR_SKID"{print $2; exit}' "$MANIFEST")
    if [ "$MANIFEST_ANCHOR_ENABLED" = "1" ]; then
        if [ -z "$PINNED_CA_SKID" ] || [ "$PINNED_CA_SKID" != "$MANIFEST_ANCHOR_SKID" ]; then
            echo "build-release-dmg.sh: GARNET_SIGN_CA_DIR Root CA SKID ($PINNED_CA_SKID) does not match payload MANIFEST.txt TRUST_ANCHOR_SKID ($MANIFEST_ANCHOR_SKID)" >&2
            exit 1
        fi
    fi
elif [ "$(awk -F= '$1=="TRUST_ANCHOR_ENABLED"{print $2; exit}' "$MANIFEST")" = "1" ]; then
    echo "build-release-dmg: WARNING: payload has TRUST_ANCHOR_ENABLED=1 but GARNET_SIGN_CA_DIR is unset; Garnet.app and garnetctl will be ad-hoc signed." >&2
fi

APP_BUILD="$STAGE/app-build"
echo "build-release-dmg: building x86_64 Garnet.app + garnetctl (with embedded release payload)..."
make -C "$REPO_ROOT/src/garnet-app" clean all \
    GARNET_EMBED_PAYLOAD="$PAYLOAD_DIR" \
    GARNET_EMBED_MEDIA_EXT="$MEDIA_EXT_SRC" \
    GARNET_SIGN_CA_DIR="${GARNET_SIGN_CA_DIR:-}" \
    SIGN_IDENTITY="${SIGN_IDENTITY:-${SIGN_ID:--}}" \
    RCODESIGN="${RCODESIGN:-rcodesign}" \
    BUILD="$APP_BUILD"

verify_ca_signed_target() {
    local target=$1 codesign_bin=${CODESIGN:-codesign} rcodesign_bin=${RCODESIGN:-rcodesign}
    local info bin dylib dylib_dir executable_found=0
    [ -e "$target" ] && [ ! -L "$target" ] \
        || { echo "build-release-dmg: CA-signed target missing or symlink: $target" >&2; return 1; }
    info=$("$codesign_bin" -dvv "$target" 2>&1) \
        || { echo "build-release-dmg: codesign -dvv failed on $target" >&2; return 1; }
    if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
        echo "build-release-dmg: $target remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2
        return 1
    fi
    if ! printf '%s\n' "$info" | grep -q '^Authority='; then
        echo "build-release-dmg: $target missing CA Authority= chain" >&2
        return 1
    fi
    if [ -d "$target" ]; then
        for bin in "$target"/Contents/MacOS/*; do
            [ -f "$bin" ] && [ ! -L "$bin" ] || continue
            "$rcodesign_bin" verify "$bin" >/dev/null \
                || { echo "build-release-dmg: rcodesign verify failed on $bin" >&2; return 1; }
            if [[ "$bin" == *.dylib ]]; then
                info=$("$codesign_bin" -dvv "$bin" 2>&1) \
                    || { echo "build-release-dmg: codesign -dvv failed on $bin" >&2; return 1; }
                if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
                    echo "build-release-dmg: $bin remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2
                    return 1
                fi
                printf '%s\n' "$info" | grep -q '^Authority=' \
                    || { echo "build-release-dmg: $bin missing CA Authority= chain" >&2; return 1; }
            else
                executable_found=1
            fi
        done
        [ "$executable_found" = 1 ] \
            || { echo "build-release-dmg: CA-signed bundle missing executable: $target" >&2; return 1; }
        for dylib_dir in "$target/Contents/Resources" "$target/Contents/Frameworks"; do
            [ -d "$dylib_dir" ] || continue
            while IFS= read -r -d '' dylib; do
                "$rcodesign_bin" verify "$dylib" >/dev/null \
                    || { echo "build-release-dmg: rcodesign verify failed on $dylib" >&2; return 1; }
                info=$("$codesign_bin" -dvv "$dylib" 2>&1) \
                    || { echo "build-release-dmg: codesign -dvv failed on $dylib" >&2; return 1; }
                if printf '%s\n' "$info" | grep -q 'Signature=adhoc'; then
                    echo "build-release-dmg: $dylib remained ad-hoc signed despite GARNET_SIGN_CA_DIR" >&2
                    return 1
                fi
                printf '%s\n' "$info" | grep -q '^Authority=' \
                    || { echo "build-release-dmg: $dylib missing CA Authority= chain" >&2; return 1; }
            done < <(LC_ALL=C find "$dylib_dir" -maxdepth 2 -type f -name '*.dylib' -print0)
        done
    else
        "$rcodesign_bin" verify "$target" >/dev/null \
            || { echo "build-release-dmg: rcodesign verify failed on $target" >&2; return 1; }
    fi
}

codesign --verify --deep --strict "$APP_BUILD/Garnet.app"
codesign --verify --strict "$APP_BUILD/Garnet.app/Contents/Resources/garnetctl"
codesign --verify --strict "$APP_BUILD/Garnet.app/Contents/Library/LaunchDaemons/garnet-ctl-helper"
[ -f "$APP_BUILD/Garnet.app/Contents/Library/LaunchDaemons/org.garnet.ctl-helper.plist" ] \
    || { echo "build-release-dmg: embedded org.garnet.ctl-helper.plist missing after app build" >&2; exit 1; }
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    verify_ca_signed_target "$APP_BUILD/Garnet.app"
    verify_ca_signed_target "$APP_BUILD/Garnet.app/Contents/Resources/garnetctl"
    verify_ca_signed_target "$APP_BUILD/Garnet.app/Contents/Library/LaunchDaemons/garnet-ctl-helper"
fi
if [ -n "$MEDIA_EXT_SRC" ]; then
    EMBEDDED_APPEX="$APP_BUILD/Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex"
    [ -d "$EMBEDDED_APPEX" ] || { echo "build-release-dmg: embedded GarnetVideoDecoder.appex missing after app build" >&2; exit 1; }
    codesign --verify --deep --strict "$EMBEDDED_APPEX"
    APPEX_ENT=$(codesign -d --entitlements :- "$EMBEDDED_APPEX" 2>/dev/null) \
        || { echo "build-release-dmg: failed to inspect entitlements on embedded GarnetVideoDecoder.appex" >&2; exit 1; }
    printf '%s\n' "$APPEX_ENT" | grep -q 'com.apple.security.app-sandbox' \
        || { echo "build-release-dmg: embedded GarnetVideoDecoder.appex missing com.apple.security.app-sandbox entitlement" >&2; exit 1; }
    printf '%s\n' "$APPEX_ENT" | grep -q 'com.apple.developer.mediaextension.videodecoder' \
        || { echo "build-release-dmg: embedded GarnetVideoDecoder.appex missing com.apple.developer.mediaextension.videodecoder entitlement" >&2; exit 1; }
    if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
        verify_ca_signed_target "$EMBEDDED_APPEX"
    fi
fi
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    EMBEDDED_PAYLOAD="$APP_BUILD/Garnet.app/Contents/Resources/Payload"
    for shipped_bin in \
        "$EMBEDDED_PAYLOAD/garnetctl" \
        "$EMBEDDED_PAYLOAD/native-bundle-check" \
        "$EMBEDDED_PAYLOAD/mtlprobe-direct" \
        "$EMBEDDED_PAYLOAD/garnettest" \
        "$EMBEDDED_PAYLOAD/coreml-check" \
        "$EMBEDDED_PAYLOAD/garnet-shader-prewarm" \
        "$EMBEDDED_PAYLOAD/optional/opencl/libgarnetopencl.dylib" \
        "$EMBEDDED_PAYLOAD/optional/opencl/clspv" \
        "$EMBEDDED_PAYLOAD/optional/afmf/libgarnet_afmf_layer.dylib" \
        "$EMBEDDED_PAYLOAD/optional/vulkan/libvulkan_radeon.dylib" \
        "$EMBEDDED_PAYLOAD/optional/vulkan/libvulkan.1.dylib" \
        "$EMBEDDED_PAYLOAD/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib" \
        "$EMBEDDED_PAYLOAD/optional/gl/garnet-gl-test"; do
        [ -f "$shipped_bin" ] && [ ! -L "$shipped_bin" ] || continue
        verify_ca_signed_target "$shipped_bin"
    done
    if [ -d "$EMBEDDED_PAYLOAD/optional/gl" ]; then
        while IFS= read -r -d '' gl_dylib; do
            verify_ca_signed_target "$gl_dylib"
        done < <(LC_ALL=C find "$EMBEDDED_PAYLOAD/optional/gl" -maxdepth 1 -type f -name '*.dylib' -print0)
    fi
    for shipped_bundle in \
        "$EMBEDDED_PAYLOAD/Garnet.kext" \
        "$EMBEDDED_PAYLOAD/GarnetHDAU.kext" \
        "$EMBEDDED_PAYLOAD/optional/GarnetPCIBarCompat.kext" \
        "$EMBEDDED_PAYLOAD/optional/SMCGarnetGPU.kext" \
        "$EMBEDDED_PAYLOAD/optional/bootkc/Garnet.kext" \
        "$EMBEDDED_PAYLOAD/optional/bootkc/GarnetHDAU.kext" \
        "$EMBEDDED_PAYLOAD/optional/bootkc/GarnetAccel.kext" \
        "$EMBEDDED_PAYLOAD/optional/GarnetDisplayAudio.driver" \
        "$EMBEDDED_PAYLOAD/optional/GarnetVADriver.bundle" \
        "$EMBEDDED_PAYLOAD/optional/GarnetZinkGLDriver.bundle"; do
        [ -d "$shipped_bundle" ] && [ ! -L "$shipped_bundle" ] || continue
        verify_ca_signed_target "$shipped_bundle"
    done
    for variant_kext in "$EMBEDDED_PAYLOAD"/variants/*/GarnetAccel.kext; do
        [ -d "$variant_kext" ] && [ ! -L "$variant_kext" ] || continue
        verify_ca_signed_target "$variant_kext"
    done
    if [ -f "$EMBEDDED_PAYLOAD/GarnetMetal.bundle.tar" ]; then
        METAL_AUDIT="$STAGE/ca-audit-metal"
        mkdir -p "$METAL_AUDIT"
        tar -xf "$EMBEDDED_PAYLOAD/GarnetMetal.bundle.tar" -C "$METAL_AUDIT"
        verify_ca_signed_target "$METAL_AUDIT/GarnetMetal.bundle"
    fi
fi
(cd "$APP_BUILD/Garnet.app/Contents/Resources/Payload" && shasum -a 256 -c SHA256SUMS >/dev/null) \
    || { echo "build-release-dmg: embedded Payload SHA256SUMS verification failed after app signing" >&2; exit 1; }

DMG_ROOT="$STAGE/dmg-root"
mkdir -p "$DMG_ROOT"
cp -R "$APP_BUILD/Garnet.app" "$DMG_ROOT/Garnet.app"
ln -s /Applications "$DMG_ROOT/Applications"
cp "$REPO_ROOT/LICENSE" "$DMG_ROOT/LICENSE"
cp "$PAYLOAD_DIR/LICENSE.amdgpu" "$DMG_ROOT/LICENSE.amdgpu"
cp "$REPO_ROOT/third-party/THIRD-PARTY-LICENSES.txt" "$DMG_ROOT/THIRD-PARTY-LICENSES.txt"
cp "$REPO_ROOT/third-party/LICENSE-LGPL-3.0" "$DMG_ROOT/LICENSE-LGPL-3.0"
cp "$REPO_ROOT/third-party/clspv/LICENSES.txt" "$DMG_ROOT/LICENSES-clspv.txt"
cp "$REPO_ROOT/third-party/LICENSE-GPL-3.0" "$DMG_ROOT/LICENSE-GPL-3.0"

SIGNING_HEADER_EN="Ad-Hoc Signed App"
if [ -n "${GARNET_SIGN_CA_DIR:-}" ]; then
    SIGNING_HEADER_EN="CA-Signed App"
fi

cat > "$DMG_ROOT/INSTALL-QUICKSTART.txt" <<EOF
${QUICKSTART_HEADER}
=========================================================================================

1. Hardware & BIOS Prerequisites
   - ${SUPPORTED_GPU_EN}
   - Motherboard BIOS: Enable "Above 4G Decoding" and "Re-Size BAR Support", Disable CSM.

   IMPORTANT - macOS Software Update Warning:
   - Before installing any macOS Software Update (including minor/point updates), disable
     Garnet (boot-arg garnet=0) or uninstall it first.
   - Full-BAR users (ResizeAppleGpuBars=-1): garnet=0 does NOT disable GarnetPCIBarCompat.kext
     or revert ResizeAppleGpuBars=-1. Switch OpenCore to 256 MiB Small-BAR (--bar small, setting
     ResizeAppleGpuBars=0 and disabling GarnetPCIBarCompat.kext) BEFORE updating (or use
     GarnetRecover.efi [2] to restore the pre-Garnet config.plist baseline if needed). macOS
     updates rebuild the Kernel Collection and can invalidate GarnetAccel's 15-class layout
     fingerprint and IOPCIFamily UUID until a matching layout variant is verified.

2. Gatekeeper Launch (${SIGNING_HEADER_EN})
   - Drag Garnet.app to /Applications (or run directly from this volume after removing quarantine):
       xattr -dr com.apple.quarantine /Applications/Garnet.app
   - Or right-click Garnet.app -> Open.

3. Install Modes & Strict Kext Separation (DO NOT mix AuxKC and BootKC kexts!)
   - Recommended Mode — Full SIP BootKC (SIP 0x00000000 / <00000000>, SSV Sealed, zero AuxKC):
       * OpenCore EFI/OC/Kexts/ (exact load order): Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext -> (user kexts;
         Lilu.kext -> VirtualSMC.kext -> SMCGarnetGPU.kext if SMC plugin is used) ->
         GarnetPCIBarCompat.kext (Full-BAR only) -> Garnet.kext -> GarnetHDAU.kext -> GarnetAccel.kext (MinKernel=24.0.0, MaxKernel=25.99.99).
         Requires late-binding kext bundles carrying GarnetBootKCLateBind=true (no IOGraphicsFamily / IOAcceleratorFamily2 / Lilu links).
       * macOS Data volume: GarnetMetal.bundle, GarnetVADriver.bundle, native tools/LaunchDaemons,
         OpenCL/AFMF/OpenGL Zink/Vulkan runtimes. Upgrading from an older AuxKC install automatically removes
         legacy /Library/Extensions/Garnet*.kext and strips Garnet entries from AuxKC (preserving third-party kexts).
   - Fallback Mode — AuxKC (SSV-Sealed, SIP 0x0003 / <03000000>):
       * OpenCore EFI/OC/Kexts/: GarnetPCIBarCompat.kext (enabled for Full-BAR 8/16/32 GiB; disable/omit in 256 MiB Small-BAR),
         optional SMCGarnetGPU.kext (placed after VirtualSMC.kext in order Lilu.kext -> VirtualSMC.kext -> SMCGarnetGPU.kext;
         auto-enabled only when both Lilu.kext and VirtualSMC.kext are enabled, otherwise staged with Enabled=false),
         and in AMFIAnchor mode (auto-selected when CA-signed payload + Lilu.kext are present, no amfi=0x80):
         Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext (all before AMFIPass.kext if used).
       * macOS /Library/Extensions/ (AuxKC): ONLY Garnet.kext + GarnetHDAU.kext + GarnetAccel.kext (NEVER place AuxKC builds in EFI/OC/Kexts/).
       * Post-update AuxKC recovery: run sudo garnetctl rebuild-aux (or "Rebuild AuxKC..." in Garnet.app) after macOS 26.x point updates.
   - OpenCore EFI/OC/Tools/: GarnetRecover.efi (registered in Misc -> Tools with FullNvramAccess=true, RealPath=true, TextMode=true; [1] writes zero ESP files, [2] restores validated pre-Garnet baseline on the booted ESP before uninstall).
   - Garnet never auto-mounts your EFI System Partition; OpenCore Assistant only updates or restores a config.plist you explicitly pick (with automatic backup).

4. Quick Install Steps
   a) Open Garnet.app -> "Install / Uninstall" -> check Preflight (and Full-BAR vs 256M Small-BAR recommendation) and select Install Mode
      ("Full SIP BootKC (0x00000000)" [recommended] or "AuxKC (SSV-Sealed, SIP 0x0003)").
   b) Mount your EFI partition, then open Garnet.app -> "OpenCore Assistant": select the matching Install, BAR, and AMFI mode
      (AMFIAnchor is selected automatically when Lilu.kext is detected; Legacy amfi=0x80 remains available in AuxKC mode as a zero-Lilu fallback)
      and click "Configure OpenCore..." (or use read-only Validate / Export). It preserves a one-time config.plist.garnet-pre-garnet
      baseline, stages the required EFI kexts and GarnetRecover.efi, and validates the result while preserving SecureBootModel.
   c) Temporary FS-SIP unlock for installation/upgrade/uninstall:
      * Full SIP BootKC mode: writing or removing /Library/GPUBundles (SF_RESTRICTED) requires Filesystem Protections temporarily unlocked.
        Enable "Keep Filesystem Protection unlocked (0x0002)" in OpenCore Assistant (or run: garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist),
        reboot so 0x0002 takes effect, run Step (d) below to install/upgrade (which also cleans any legacy AuxKC kexts automatically),
        and then re-lock Full SIP with garnetctl sip lock --config /Volumes/EFI/EFI/OC/config.plist (or OpenCore Assistant -> 0x00000000) before daily use.
      * AuxKC mode: if Preflight showed "SIP SETUP NEEDED", reboot once so csr-active-config = <03000000> takes effect.
   d) Click "Install / Upgrade Driver..." (Vulkan ICD is enabled by default and can be unchecked; upgrades automatically migrate app-denylist.txt to /Library/Application Support/Garnet/native and clean up legacy runtime files), then reboot.
   e) AV1/VP9 Hardware Decode (MediaExtension): Garnet.app embeds GarnetVideoDecoder.appex and registers it with macOS automatically on launch and install.
      Because macOS leaves third-party MediaExtensions off by default under SIP, enable Garnet Video Decoder once in
      System Settings -> General -> Login Items & Extensions -> Media Extensions (or click "Open Login Items & Extensions..." inside Garnet.app).

5. Emergency Recovery, Boot Watchdog, Kill-Switches & VideoToolbox Helper
   - Automatic boot watchdog:
       Two consecutive incomplete boots auto-park Garnet on the third boot (safe fallback display, zero GPU bring-up).
       Reset in Garnet.app -> "Status & Denylist" ("Reset Watchdog & Re-enable") or run: sudo garnetctl watchdog reset, then reboot once.
   - OpenCore Picker -> "Garnet: Safe Boot & Recovery" (GarnetRecover.efi):
       [1] Safe Boot Once (sets garnet=0 garnet-aux=0 in NVRAM for this boot, keeps GarnetPCIBarCompat active on Full-BAR hosts, zero ESP writes)
       [2] Safe Boot & Uninstall Garnet (restores validated config.plist.garnet-pre-garnet on the booted ESP after saving config.plist.garnet-before-recover, then uninstalls system-disk files on next macOS boot and stays on safe desktop; if no valid baseline exists, leaves ESP untouched for Restore OpenCore)
       [3] Emergency Safe Mode (-x, sets -x garnet=0 garnet-aux=0 to bypass AuxiliaryKernelExtensions.kc completely if macOS panics during kext load (__start), zero ESP writes)
   - Manual boot-arg kill-switches & opt-in flags:
       garnet=0               Disable Garnet primary driver completely
       garnet-aux=0           Disable GarnetAccel / framebuffer integration
       garnet-rebar-compat=0  Disable GarnetPCIBarCompat Full-BAR hook without removing the kext
       garnet-watchdog=0      Bypass automatic boot-failure watchdog auto-park
       garnet-apps-allowlist=1 Restrict app Metal acceleration to the strict allow-list (7 desktop defaults seeded)
       garnet-apps=0          Restrict Metal acceleration to WindowServer only
       garnet-vcn=0           Disable VCN hardware video initialization while keeping graphics enabled
       garnet-vcn-dpg=0       Use static VCN power gating (diagnose dynamic power gating)
       garnet-vt=0            Disable kernel VideoToolbox VCN routing (default ON)
       garnet-gva=0           Disable AppleGVA IORegistry advertisement and VT/replayd MACF allowlist for GarnetVADriver.bundle (default ON)
       garnet-gfxoff=0        Disable default-ON runtime GFXOFF idle GPU power gating
       garnet-s3=0            Disable default-ON ACPI S3 deep sleep and restore the system sleep veto
       garnet-multi-display=0 Disable automatic DP / HDMI multi-display for up to 4 displays (default ON; legacy alias garnet-dual-display=0 still accepted)
       garnet-hdmi-frl=0      Disable HDMI 2.1 Fixed Rate Link modeset and fall back to HDMI 2.0 TMDS <= 600 MHz (default ON)
       garnet-mes-umq=0       Disable MES 12.1 user-mode queues and fall back to KCQ (default ON)
   - Optional VideoToolbox bridge launcher (when libgarnetvt.dylib is bundled):
       /Applications/Garnet.app/Contents/Resources/garnetctl vt-run -- <command> [args...]

6. Licenses & LGPL-3.0 Section 4 Corresponding-Source Notice
   - Garnet is licensed under the MIT License (see LICENSE). Bundled AMD GPU firmware is
     redistributed under LICENSE.amdgpu. Third-party attributions are in THIRD-PARTY-LICENSES.txt.
   - Pure-native GarnetMetal.bundle (0.4.0-alpha) does not bundle or load libgarnet_m2vrt.dylib
     (zero metal2vulkan and zero runtime SPIR-V inside GarnetMetal.bundle).
   - Standalone GarnetVulkan.bundle (libvulkan_radeon.dylib) provides native Vulkan 1.4 and
     Zink OpenGL 4.6 under Mesa/MIT licensing.
   - If a legacy m2v compatibility build includes libgarnet_m2vrt.dylib (GNU LGPL-3.0-or-later),
     verbatim copies of LICENSE-LGPL-3.0 and LICENSE-GPL-3.0 are included on this disk image;
     corresponding source is available at:
       https://github.com/InSnh-Gd/metal2vulkan  (branch: garnet-v030-runtime; pinned commit in deps/deps.lock and MANIFEST.txt)
     and per LGPL-3.0 Section 4(d)(1) you may replace it with a compatible rebuild.

-----------------------------------------------------------------------------------------
快速安装提示（简体中文）
${SUPPORTED_GPU_ZH}
- 在主板 BIOS 中开启 Above 4G Decoding 和 Re-Size BAR，关闭 CSM。
- 重要提示（macOS 系统更新警告）：在安装任何 macOS 系统更新（包括小版本更新）之前，请先通过启动参数 garnet=0 禁用 Garnet 或先卸载驱动。若启用了 Full-BAR（ResizeAppleGpuBars=-1），仅加 garnet=0 不会禁用 GarnetPCIBarCompat.kext 或恢复 ResizeAppleGpuBars=-1，请务必在更新前先切回 256 MiB Small-BAR（--bar small，设为 ResizeAppleGpuBars=0 并禁用 GarnetPCIBarCompat.kext），或使用 GarnetRecover.efi [2] 恢复安装前基线配置。系统更新会重建 Kernel Collection，可能导致 GarnetAccel 的 15 类布局指纹与 IOPCIFamily UUID 失效，需等待对应版本变体验证后再重新启用。
- 首次打开如遇 Gatekeeper 提示，执行：xattr -dr com.apple.quarantine /Applications/Garnet.app 或右键“打开”。
- 安装模式与严格路径区分：
  * 推荐：完整 SIP BootKC 模式（日常运行 SIP 0x00000000 / <00000000>，零 AuxKC）：使用带 GarnetBootKCLateBind=true 的延迟绑定 Garnet.kext、GarnetHDAU.kext 与 GarnetAccel.kext，按 Lilu -> AMFIAnchor -> GarnetAnchorInjector -> 用户 kext（可选 Lilu -> VirtualSMC -> SMCGarnetGPU）-> GarnetPCIBarCompat -> Garnet -> GarnetHDAU -> GarnetAccel 顺序放入 EFI/OC/Kexts/。由于数据卷安装/升级/卸载需写入受 SIP 保护的 /Library/GPUBundles，请先临时解锁文件系统保护（执行 garnetctl sip unlock-fs --config <config.plist> 设为 0x0002 或在 OpenCore Assistant 勾选保持 0x0002），重启后执行安装/升级（从旧版 AuxKC 升级时会自动清理 /Library/Extensions/Garnet*.kext 并剥离 AuxKC），完成后再执行 garnetctl sip lock --config <config.plist>（或重新配置为 0x00000000）锁回完整 SIP。
  * 回退：AuxKC 模式（SIP 0x0003 / <03000000>，保持 SSV 密封）：EFI/OC/Kexts/ 放 GarnetPCIBarCompat.kext（Full-BAR 启用）、信任锚模式下的 Lilu -> AMFIAnchor -> GarnetAnchorInjector.kext，以及可选的 SMCGarnetGPU.kext（顺序 Lilu -> VirtualSMC -> SMCGarnetGPU，仅在 Lilu 与 VirtualSMC 均启用时自动启用，否则 Enabled=false）；Garnet.kext、GarnetHDAU.kext 与 GarnetAccel.kext 仅由 Garnet.app 装入 /Library/Extensions/ 并重建 AuxKC，切勿将 AuxKC 版 kext 放入 EFI。小版本更新后可用 sudo garnetctl rebuild-aux 一键重建 AuxKC。
  * GarnetRecover.efi 放 EFI/OC/Tools/。
- 手动挂载 EFI 分区后，在“OpenCore Assistant”选择对应模式点击“Configure OpenCore...”即可自动保存首次基线备份并更新 config.plist（检测到 Lilu.kext 且载荷带 CA 签名时默认启用无 amfi=0x80 的 AMFIAnchor 模式，AuxKC 模式保留 Legacy amfi=0x80 回退），程序绝不自动挂载 ESP。
- AV1/VP9 硬件解码（MediaExtension）：Garnet.app 默认内嵌 GarnetVideoDecoder.appex，并在启动和安装后自动向 macOS 注册。由于 macOS 在 SIP 下默认关闭第三方媒体扩展，请将 Garnet.app 拖入 /Applications 打开一次，并在“系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展”中启用 Garnet Video Decoder（或直接在 Garnet.app 内点击“Open Login Items & Extensions...”）。
- 应急恢复与看门狗：连续两次启动未完成时，第三次启动会自动停用加速进入安全桌面，可在“Status & Denylist”点击重置或执行 sudo garnetctl watchdog reset 后重启；
  也可在 OpenCore 启动菜单选择“Garnet: Safe Boot & Recovery”：[1] 单次安全启动（仅写 NVRAM，保留 Full-BAR 兼容，不改 ESP），[2] 安全启动并卸载（在启动 ESP 校验后恢复基线并先备份，再卸载系统盘文件）。
- 常用启动参数开关：garnet=0、garnet-aux=0、garnet-rebar-compat=0、garnet-watchdog=0、garnet-apps-allowlist=1、garnet-apps=0、garnet-vcn=0、garnet-vcn-dpg=0、garnet-vt=0、garnet-gva=0、garnet-gfxoff=0、garnet-s3=0、garnet-multi-display=0、garnet-hdmi-frl=0、garnet-mes-umq=0；若载荷包含 libgarnetvt.dylib，可通过 garnetctl vt-run -- <command> 启用 VideoToolbox 桥接。
- 许可证与 LGPL-3.0 第 4 条声明：Garnet 主体采用 MIT 许可（见 LICENSE），AMD 固件见 LICENSE.amdgpu，第三方声明见 THIRD-PARTY-LICENSES.txt。0.4.0-alpha 纯原生 GarnetMetal.bundle 不包含也不加载 libgarnet_m2vrt.dylib（零 metal2vulkan、零运行时 SPIR-V）；独立的 GarnetVulkan.bundle（libvulkan_radeon.dylib）按 Mesa/MIT 许可提供原生 Vulkan 1.4 与 Zink OpenGL 4.6。本镜像仍随附完整 LICENSE-LGPL-3.0 与 LICENSE-GPL-3.0 文本；若构建包含旧版 m2v 兼容运行时 libgarnet_m2vrt.dylib，其对应源码位于 https://github.com/InSnh-Gd/metal2vulkan（garnet-v030-runtime 分支，具体提交记录于 deps/deps.lock 与 MANIFEST.txt），可按 LGPL-3.0 §4(d)(1) 自行编译并替换接口兼容版本。
EOF

find "$DMG_ROOT" \( -name '.DS_Store' -o -name '._*' \) -delete
xattr -cr "$DMG_ROOT" 2>/dev/null || true

DMG_NAME="Garnet-${VERSION}-${SILICON_TAG}-macOS26.dmg"
DMG_PATH="$OUT_DIR/$DMG_NAME"
ZIP_NAME="Garnet-${VERSION}-${SILICON_TAG}-macOS26.zip"
ZIP_PATH="$OUT_DIR/$ZIP_NAME"
rm -f "$DMG_PATH" "$DMG_PATH.sha256" "$ZIP_PATH" "$ZIP_PATH.sha256"

DMG_FORMAT=${GARNET_DMG_FORMAT:-ULMO}
case "$DMG_FORMAT" in
    ULMO|ULFO|UDZO) ;;
    *)
        echo "build-release-dmg.sh: unsupported GARNET_DMG_FORMAT: $DMG_FORMAT (expected ULMO, ULFO, or UDZO)" >&2
        exit 2
        ;;
esac

# Give APFS image creation explicit headroom above du -sm so macOS 26 hdiutil
# does not under-estimate container metadata space and fail with ENOSPC.
DMG_SRC_MB=$(du -sm "$DMG_ROOT" | awk '{print $1}')
DMG_SIZE_MB=$((DMG_SRC_MB + 128))
echo "build-release-dmg: creating compressed ${DMG_FORMAT} image $DMG_PATH (container ${DMG_SIZE_MB} MiB)..."
hdiutil create \
    -volname "Garnet-${VERSION}-${SILICON_TAG}" \
    -srcfolder "$DMG_ROOT" \
    -size "${DMG_SIZE_MB}m" \
    -ov -format "$DMG_FORMAT" \
    "$DMG_PATH"

echo "build-release-dmg: verifying DMG..."
hdiutil verify "$DMG_PATH"

echo "build-release-dmg: creating companion ZIP $ZIP_PATH..."
(
    cd "$OUT_DIR"
    shasum -a 256 "$DMG_NAME" > "${DMG_NAME}.sha256"
    zip -q -0 -X "$ZIP_NAME" "$DMG_NAME" "${DMG_NAME}.sha256"
    unzip -tq "$ZIP_NAME"
    shasum -a 256 "$ZIP_NAME" > "${ZIP_NAME}.sha256"
)

DMG_BYTES=$(stat -f %z "$DMG_PATH")
ZIP_BYTES=$(stat -f %z "$ZIP_PATH")
DMG_MIB=$(awk -v b="$DMG_BYTES" 'BEGIN { printf "%.2f MiB (%.2f MB)", b / 1048576, b / 1000000 }')
ZIP_MIB=$(awk -v b="$ZIP_BYTES" 'BEGIN { printf "%.2f MiB (%.2f MB)", b / 1048576, b / 1000000 }')

echo "build-release-dmg: PASS"
echo "  DMG:        $DMG_PATH — $DMG_BYTES bytes ($DMG_MIB)"
echo "  DMG SHA256: $(cat "$DMG_PATH.sha256")"
echo "  ZIP:        $ZIP_PATH — $ZIP_BYTES bytes ($ZIP_MIB)"
echo "  ZIP SHA256: $(cat "$ZIP_PATH.sha256")"
