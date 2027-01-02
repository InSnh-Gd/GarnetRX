#!/bin/bash
# Install one matched Garnet payload on x86_64 macOS 26.x.
#   sudo bash install-native.sh [--check] [--mode auxkc|bootkc] [--vm-load-only] ESP_MOUNT
# --check validates and prints the plan without writing anywhere under the target.
# Default --mode auxkc places Garnet.kext and GarnetAccel.kext in /Library/Extensions
# (Aux KC) with SSV-sealed SIP (0x0003). Optional --mode bootkc stages verified
# late-binding BootKC kexts into EFI/OC/Kexts/ with Full SIP (0x00000000), externalized
# firmware under /Library/Application Support/Garnet/firmware/, and zero AuxKC writes.
# Retired RDNA4*/Navi48* components are backup-and-remove only when
# their exact managed identities match. User-installed Lilu, WhateverGreen and
# unrelated extensions are never rewritten. This script never loads a kext.
set -euo pipefail
umask 077
usage() { printf 'Usage: sudo bash install-native.sh [--check] [--mode auxkc|bootkc] [--efi-only] [--vm-load-only] [--reset-boot-args] ESP_MOUNT\n'; }
check=0
profile=native
install_mode=auxkc
efi_only=0
vm_load_only=0
reset_boot_args=0
original_args=("$@")
while [ "$#" -gt 0 ]; do
    case "$1" in
        --help) usage; exit 0;;
        --check) check=1; shift;;
        --efi-only) efi_only=1; shift;;
        --mode)
            [ "$#" -ge 2 ] || { usage >&2; exit 2; }
            case "$2" in
                auxkc|bootkc) install_mode=$2;;
                *) usage >&2; exit 2;;
            esac
            shift 2;;
        --vm-load-only) vm_load_only=1; profile=vm-load-only; shift;;
        --reset-boot-args) reset_boot_args=1; shift;;
        --*) usage >&2; exit 2;;
        *) break;;
    esac
done
if [ "$efi_only" -eq 1 ] && [ "$install_mode" != bootkc ]; then
    fail '--efi-only requires --mode bootkc'
fi
[ "$#" -eq 1 ] || { usage >&2; exit 2; }
work=$(cd "$(dirname "$0")" && pwd)
. "$work/deploy-common.sh"
[ "$(uname -s)" = Darwin ] || fail 'Run in installed macOS'
[ "$(id -u)" -eq 0 ] || fail 'Run with sudo'
product_ver=$(sw_vers -productVersion)
build_ver=$(sw_vers -buildVersion)
case "$product_ver" in
    15|15.*|26|26.*) [ -n "$build_ver" ] || fail "Expected macOS 15.x or 26.x with build version (got ${product_ver:-unknown} / ${build_ver:-unknown})" ;;
    *) fail "Unsupported macOS version: ${product_ver:-unknown} (macOS 15.x or 26.x required)" ;;
esac
cpu_features=$(sysctl -n machdep.cpu.features 2>/dev/null || :)
vmm=0
case " $cpu_features " in *' VMM '*) vmm=1;; esac
[ "$check" -eq 1 ] || [ "$vmm" -eq 0 ] || fail 'Actual installation in a VM is disabled; use --check'
[ "$vm_load_only" -eq 0 ] || [ "$check" -eq 1 ] || fail '--vm-load-only is preflight-only; candidate kexts are not installed or loaded in a VM'

verify_cpu_x86_64_v3() {
    [ "${GARNET_OPT_BASELINE:-0}" != "1" ] || return 0
    local leaf7 ext missing="" tok key val
    leaf7=$(sysctl -n machdep.cpu.leaf7_features 2>/dev/null || :)
    ext=$(sysctl -n machdep.cpu.extfeatures 2>/dev/null || :)
    for tok in AVX1.0 FMA F16C MOVBE POPCNT OSXSAVE; do
        case " $cpu_features " in
            *" $tok "*) ;;
            *) missing="$missing $tok" ;;
        esac
    done
    for tok in AVX2 BMI1 BMI2; do
        case " $leaf7 " in
            *" $tok "*) ;;
            *) missing="$missing $tok" ;;
        esac
    done
    case " $ext " in
        *' LZCNT '*) ;;
        *) missing="$missing LZCNT" ;;
    esac
    # Cross-check only real XNU hw.optional keys (never nonexistent lzcnt/movbe/popcnt).
    for key in hw.optional.avx1_0 hw.optional.avx2_0 hw.optional.bmi1 hw.optional.bmi2 hw.optional.fma hw.optional.f16c; do
        val=$(sysctl -n "$key" 2>/dev/null || :)
        if [ -n "$val" ] && [ "$val" != "1" ]; then
            missing="$missing $key=$val"
        fi
    done
    [ -z "$missing" ] || fail "Unsupported CPU: missing x86_64_v3 feature(s):$missing (Intel Haswell 4th-gen+ or AMD Zen 1+ CPU required)"
}
verify_cpu_x86_64_v3

esp=$(cd "$1" && pwd -P)
oc="$esp/EFI/OC"
config="$oc/config.plist"
[ -f "$config" ] && [ ! -L "$config" ] && [ -f "$oc/OpenCore.efi" ] || fail 'Expected an OpenCore ESP'
refuse_vaulted_opencore "$oc"
plutil -lint "$config" >/dev/null

# Runtime probe for SF_RESTRICTED on an existing /Library/GPUBundles/<bundle> and its Contents/.
# Returns 0 only when both exist as non-symlink directories and ls -lOd shows no restricted flag.
gpubundle_subtree_unrestricted() {  # $1 bundle_path
    local b=$1 ls_bin=${GARNET_LS_BIN:-/bin/ls} flags_out
    [ -d "$b" ] && [ ! -L "$b" ] && [ -d "$b/Contents" ] && [ ! -L "$b/Contents" ] || return 1
    flags_out=$("$ls_bin" -lOd "$b" "$b/Contents" 2>/dev/null || :)
    [ -n "$flags_out" ] || return 1
    case "$flags_out" in
        *restricted*) return 1;;
    esac
    return 0
}

find_swap_garnetctl() {
    local cand
    for cand in \
        "${GARNET_CTL_BIN:-}" \
        "$work/garnetctl" \
        "$support/garnetctl" \
        "$R/Applications/Garnet.app/Contents/Resources/garnetctl"; do
        [ -n "$cand" ] && [ -x "$cand" ] && [ ! -L "$cand" ] || continue
        printf '%s\n' "$cand"
        return 0
    done
    return 1
}

# Only require SIP Filesystem Protections disabled when creating or deleting a top-level
# /Library/GPUBundles/<bundle> directory or when runtime probing reports SF_RESTRICTED.
# EFI-only BootKC updates never touch /Library/GPUBundles and never require FS unlock.
check_gpubundles_sip_for_plan() {
    [ "$efi_only" -eq 0 ] || return 0
    local metal_dst="$R/Library/GPUBundles/$METAL_BUNDLE"
    local va_dst="$R/Library/GPUBundles/$VADRIVER_BUNDLE"
    local zink_dst="$R/Library/GPUBundles/$ZINK_GL_BUNDLE"
    local payload_has_va=0
    local payload_has_zink=0
    if [ -d "$work/optional/$VADRIVER_BUNDLE" ] || [ -L "$work/optional/$VADRIVER_BUNDLE" ]; then
        payload_has_va=1
    fi
    if [ -d "$work/optional/$ZINK_GL_BUNDLE" ] || [ -L "$work/optional/$ZINK_GL_BUNDLE" ]; then
        payload_has_zink=1
    fi
    local swap_ctl=""
    swap_ctl=$(find_swap_garnetctl 2>/dev/null || :)

    local need_fs_unlock=0
    if [ ! -d "$metal_dst" ] || [ -L "$metal_dst" ]; then
        need_fs_unlock=1
    elif ! gpubundle_subtree_unrestricted "$metal_dst" || [ -z "$swap_ctl" ]; then
        need_fs_unlock=1
    fi

    if [ "$payload_has_va" -eq 1 ]; then
        if [ ! -d "$va_dst" ] || [ -L "$va_dst" ]; then
            need_fs_unlock=1
        elif ! gpubundle_subtree_unrestricted "$va_dst" || [ -z "$swap_ctl" ]; then
            need_fs_unlock=1
        fi
    elif [ -e "$va_dst" ] || [ -L "$va_dst" ]; then
        need_fs_unlock=1
    fi

    if [ "$payload_has_zink" -eq 1 ]; then
        if [ ! -d "$zink_dst" ] || [ -L "$zink_dst" ]; then
            need_fs_unlock=1
        elif ! gpubundle_subtree_unrestricted "$zink_dst" || [ -z "$swap_ctl" ]; then
            need_fs_unlock=1
        fi
    elif [ -e "$zink_dst" ] || [ -L "$zink_dst" ]; then
        need_fs_unlock=1
    fi

    # RADV files are replaced one by one, so an existing unrestricted bundle needs no directory swap.
    # Removing GarnetVulkan.bundle on downgrade to an older payload mutates /Library/GPUBundles (SF_RESTRICTED).
    if [ -f "$work/optional/vulkan/libvulkan_radeon.dylib" ]; then
        if ! gpubundle_subtree_unrestricted "$GARNET_VULKAN_BUNDLE_PATH"; then
            need_fs_unlock=1
        fi
    elif [ -e "$GARNET_VULKAN_BUNDLE_PATH" ] || [ -L "$GARNET_VULKAN_BUNDLE_PATH" ]; then
        need_fs_unlock=1
    fi

    if [ "$need_fs_unlock" -eq 1 ]; then
        require_gpubundles_sip_writable install/upgrade
    fi
}

check_gpubundles_sip_for_plan

install_gpubundle_inplace_or_replace() {  # $1 src_bundle, $2 dst_bundle, $3 exec_rel
    local src=$1 dst=$2 exec_rel=$3 swap_ctl="" src_sha dst_sha
    if [ -d "$dst" ] && [ ! -L "$dst" ] && ! sip_fs_protections_disabled && gpubundle_subtree_unrestricted "$dst"; then
        swap_ctl=$(find_swap_garnetctl) || fail "In-place GPUBundle upgrade requires garnetctl swap-dir helper"
        [ ! -L "$dst/Contents" ] && [ -d "$dst/Contents" ] || fail "Invalid target Contents directory: $dst/Contents"
        [ ! -L "$dst/Contents.new" ] || fail "Refusing symlink staging directory: $dst/Contents.new"
        rm -rf "$dst/Contents.new"
        cp -R "$src/Contents" "$dst/Contents.new"
        chown -R root:wheel "$dst/Contents.new"
        chmod -R u=rwX,go=rX "$dst/Contents.new"
        codesign --verify --deep --strict "$src" || fail "Source bundle signature check failed before swap: $src"
        if [ -f "$src/Contents/$exec_rel" ]; then
            src_sha=$(shasum -a 256 "$src/Contents/$exec_rel" | awk '{print $1}')
            dst_sha=$(shasum -a 256 "$dst/Contents.new/$exec_rel" | awk '{print $1}')
            [ "$src_sha" = "$dst_sha" ] || fail "Staged Contents.new SHA-256 mismatch for $exec_rel"
        fi
        "$swap_ctl" install swap-dir "$dst/Contents" "$dst/Contents.new" \
            || fail "Atomic directory swap failed for $dst/Contents <-> $dst/Contents.new"
        note "inplace-upgrade: swapped $dst/Contents via garnetctl install swap-dir (rollback source in $dst/Contents.new)"
        return 0
    fi
    install_item "$src" "$dst"
}

# The payload folder usually belongs to the user, who could change a file between its verification
# and its installation as root, or this script while bash still reads it. Continue from a copy that
# only root can enter; that run removes it.
if [ "$check" -eq 0 ] && [ "$work" != "${GARNET_INSTALL_STAGE:-}/payload" ]; then
    mkdir -p "$R/private/tmp"
    GARNET_INSTALL_STAGE=$(mktemp -d "$R/private/tmp/rdna4-install.XXXXXXXX")
    export GARNET_INSTALL_STAGE
    trap 'rm -rf "$GARNET_INSTALL_STAGE"' EXIT
    cp -R "$work" "$GARNET_INSTALL_STAGE/payload" || fail 'Cannot copy the payload'
    exec bash "$GARNET_INSTALL_STAGE/payload/install-native.sh" "${original_args[@]}"
fi
if [ "$check" -eq 1 ]; then
    stage=$(mktemp -d "${TMPDIR:-/tmp}/rdna4-install-check.XXXXXXXX")
else
    stage=$GARNET_INSTALL_STAGE
fi
cleanup_stage() { rm -rf "$stage"; }
trap cleanup_stage EXIT

manifest=$(delivery_manifest "$work")
accel_rel=$(resolve_payload_accel_relpath "$work") || fail "Missing payload: $ACCEL_BUNDLE"
accel_src="$work/$accel_rel"
required=("$GARNET_BUNDLE" "$accel_rel" "$METAL_BUNDLE.tar"
    native-bundle-check mtlprobe-direct garnettest
    MANIFEST.txt SHA256SUMS "$(basename "$manifest")")
for file in "${required[@]}"; do
    [ -f "$work/$file" ] || [ -d "$work/$file" ] || fail "Missing payload: $file"
done
verify_checksum_coverage() {  # payload, scratch
    local payload=$1 scratch=$2 line hash path
    : > "$scratch/checksum-paths.txt"
    while IFS= read -r line || [ -n "$line" ]; do
        [ -n "$line" ] || fail 'Payload SHA256SUMS contains an empty line'
        hash=${line%% *}
        [ "${#hash}" -eq 64 ] || fail "Payload SHA256SUMS has a malformed hash: $line"
        case "$hash" in *[!0-9a-f]*) fail "Payload SHA256SUMS has a non-lowercase hash: $line";; esac
        path=${line#"$hash  "}
        [ "$path" != "$line" ] || fail "Payload SHA256SUMS has a malformed path: $line"
        case "$path" in ./*) ;; *) fail "Payload SHA256SUMS has a non-relative path: $path";; esac
        case "/$path/" in */../*) fail "Payload SHA256SUMS path escapes the payload: $path";; esac
        printf '%s\n' "$path" >> "$scratch/checksum-paths.txt"
    done < "$payload/SHA256SUMS"
    [ -s "$scratch/checksum-paths.txt" ] || fail 'Payload SHA256SUMS is empty'
    (cd "$payload" && find . -type f ! -path './SHA256SUMS' -print | sort) \
        > "$scratch/payload-files.txt"
    sort "$scratch/checksum-paths.txt" > "$scratch/checksum-paths.sorted"
    cmp -s "$scratch/payload-files.txt" "$scratch/checksum-paths.sorted" \
        || fail 'Payload checksum manifest does not cover every payload file'
}
verify_checksum_coverage "$work" "$stage"
(cd "$work" && shasum -a 256 -c SHA256SUMS >/dev/null 2>&1) \
    || fail 'Payload checksum verification failed'
has_hdau=0
for kext in "$GARNET_BUNDLE" "$accel_rel"; do
    codesign --verify --deep --strict "$work/$kext" || fail "Payload signature failed: $kext"
done
if [ -e "$work/$HDAU_BUNDLE" ] || [ -L "$work/$HDAU_BUNDLE" ]; then
    codesign --verify --deep --strict "$work/$HDAU_BUNDLE" || fail "Payload signature failed: $HDAU_BUNDLE"
    has_hdau=1
fi
has_recovery_plist=0
if [ -f "$work/com.garnet.recovery.plist" ] && [ ! -L "$work/com.garnet.recovery.plist" ]; then
    plutil -lint "$work/com.garnet.recovery.plist" >/dev/null \
        || fail 'Invalid payload com.garnet.recovery.plist'
    has_recovery_plist=1
fi

verify_delivery_manifest "$work" "$manifest"

verify_bootkc_kext() {  # $1 bundle, $2 expected_id, $3 expected_exec, $4 label
    local bundle=$1 expected_id=$2 expected_exec=$3 label=$4 latebind lib val
    verify_bundle_identity "$bundle" "$expected_id" "$expected_exec" "$label"
    latebind=$(bundle_value "$bundle" GarnetBootKCLateBind 2>/dev/null || :)
    [ "$latebind" = true ] || [ "$latebind" = 1 ] \
        || fail "Refusing non-BootKC kext in EFI/OC/Kexts/: $label lacks GarnetBootKCLateBind=true"
    for lib in com.apple.iokit.IOGraphicsFamily com.apple.iokit.IOAcceleratorFamily2 as.vit9696.Lilu; do
        if val=$(bundle_value "$bundle" "OSBundleLibraries:$lib" 2>/dev/null) && [ -n "$val" ]; then
            fail "Refusing BootKC kext $label that declares forbidden library $lib"
        fi
    done
    codesign --verify --deep --strict "$bundle" || fail "BootKC kext signature failed: $label"
    verify_kext_kmod_abi "$bundle" "$expected_exec" "$label"
}

verify_vsmc_plugin_kext() {  # $1 bundle, $2 expected_id, $3 expected_exec, $4 label
    local bundle=$1 expected_id=$2 expected_exec=$3 label=$4
    verify_bundle_identity "$bundle" "$expected_id" "$expected_exec" "$label"
    verify_vsmc_plugin_libs "$bundle" "$label"
    codesign --verify --deep --strict "$bundle" || fail "VirtualSMC plugin kext signature failed: $label"
    verify_kext_kmod_abi "$bundle" "$expected_exec" "$label"
}

kernel_add_count() {  # $1 config -> integer count
    local list
    list=$(kernel_add_list "$1") || return 1
    if [ -z "$list" ]; then
        printf '0\n'
    else
        printf '%s\n' "$list" | wc -l | tr -d ' '
    fi
}

kernel_insert_entry() {  # $1 config, $2 index (empty=append), $3 bundle, $4 exec, $5 minK, $6 maxK, $7 comment, [$8 enabled=true]
    local cfg=$1 idx=$2 bundle=$3 exec_path=$4 min_k=$5 max_k=$6 comment=$7 enabled=${8:-true} target_idx
    if [ -z "$idx" ]; then
        target_idx=$(kernel_add_count "$cfg")
        $buddy -c "Add :Kernel:Add: dict" "$cfg"
    else
        target_idx=$idx
        $buddy -c "Add :Kernel:Add:$target_idx dict" "$cfg"
    fi
    $buddy -c "Add :Kernel:Add:$target_idx:Arch string x86_64" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:BundlePath string $bundle" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:Comment string $comment" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:Enabled bool $enabled" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:ExecutablePath string $exec_path" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:MaxKernel string $max_k" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:MinKernel string $min_k" "$cfg"
    $buddy -c "Add :Kernel:Add:$target_idx:PlistPath string Contents/Info.plist" "$cfg"
}

validate_bootkc_kernel_config() {  # $1 config, $2 use_anchor (0|1), [$3 require_hdau (0|1)]
    local cfg=$1 use_anchor=$2 require_hdau=${3:-0} i b e list
    local lilu_i=-1 amfi_i=-1 inj_i=-1 compat_i=-1 garnet_i=-1 hdau_i=-1 accel_i=-1
    local g_min g_max h_min h_max a_min a_max
    list=$(kernel_add_list "$cfg") || fail 'Cannot read prepared BootKC OpenCore Kernel.Add list'
    while IFS=$'\t' read -r i b e; do
        [ -n "$i" ] || continue
        case "$b" in
            *RDNA4*.kext|Navi48*.kext)
                [ "$e" != true ] || fail "Retired kext remains enabled in Kernel.Add: $b";;
            Lilu.kext) [ "$e" != true ] || [ "$lilu_i" -ge 0 ] || lilu_i=$i;;
            AMFIAnchor.kext) [ "$e" != true ] || [ "$amfi_i" -ge 0 ] || amfi_i=$i;;
            GarnetAnchorInjector.kext) [ "$e" != true ] || [ "$inj_i" -ge 0 ] || inj_i=$i;;
            GarnetPCIBarCompat.kext) [ "$e" != true ] || [ "$compat_i" -ge 0 ] || compat_i=$i;;
            "$GARNET_BUNDLE") [ "$e" != true ] || [ "$garnet_i" -ge 0 ] || garnet_i=$i;;
            "$HDAU_BUNDLE") [ "$e" != true ] || [ "$hdau_i" -ge 0 ] || hdau_i=$i;;
            "$ACCEL_BUNDLE") [ "$e" != true ] || [ "$accel_i" -ge 0 ] || accel_i=$i;;
        esac
    done <<< "$list"
    [ "$garnet_i" -ge 0 ] || fail "BootKC mode requires enabled $GARNET_BUNDLE in Kernel.Add"
    [ "$accel_i" -ge 0 ] || fail "BootKC mode requires enabled $ACCEL_BUNDLE in Kernel.Add"
    [ "$garnet_i" -lt "$accel_i" ] || fail "BootKC order error: $GARNET_BUNDLE must precede $ACCEL_BUNDLE"
    if [ "$require_hdau" -eq 1 ] || [ "$hdau_i" -ge 0 ]; then
        [ "$hdau_i" -ge 0 ] || fail "BootKC mode requires enabled $HDAU_BUNDLE in Kernel.Add after $GARNET_BUNDLE"
        [ "$garnet_i" -lt "$hdau_i" ] || fail "BootKC order error: $GARNET_BUNDLE must precede $HDAU_BUNDLE"
        h_min=$(kernel_get "$cfg" "$hdau_i" MinKernel 2>/dev/null || :)
        h_max=$(kernel_get "$cfg" "$hdau_i" MaxKernel 2>/dev/null || :)
        [ "$h_min" = 24.0.0 ] && [ "$h_max" = 25.99.99 ] \
            || fail "BootKC $HDAU_BUNDLE must use MinKernel=24.0.0 MaxKernel=25.99.99"
    fi
    if [ "$compat_i" -ge 0 ]; then
        [ "$compat_i" -lt "$garnet_i" ] || fail "BootKC order error: GarnetPCIBarCompat.kext must precede $GARNET_BUNDLE"
    fi
    if [ "$use_anchor" -eq 1 ]; then
        [ "$lilu_i" -ge 0 ] && [ "$amfi_i" -ge 0 ] && [ "$inj_i" -ge 0 ] \
            || fail 'BootKC AMFIAnchor mode requires enabled Lilu -> AMFIAnchor -> GarnetAnchorInjector'
        [ "$lilu_i" -lt "$amfi_i" ] && [ "$amfi_i" -lt "$inj_i" ] && [ "$inj_i" -lt "$garnet_i" ] \
            || fail 'BootKC AMFIAnchor load order violation'
    fi
    g_min=$(kernel_get "$cfg" "$garnet_i" MinKernel 2>/dev/null || :)
    g_max=$(kernel_get "$cfg" "$garnet_i" MaxKernel 2>/dev/null || :)
    a_min=$(kernel_get "$cfg" "$accel_i" MinKernel 2>/dev/null || :)
    a_max=$(kernel_get "$cfg" "$accel_i" MaxKernel 2>/dev/null || :)
    [ "$g_min" = 24.0.0 ] && [ "$g_max" = 25.99.99 ] \
        || fail "BootKC $GARNET_BUNDLE must use MinKernel=24.0.0 MaxKernel=25.99.99"
    [ "$a_min" = 24.0.0 ] && [ "$a_max" = 25.99.99 ] \
        || fail "BootKC $ACCEL_BUNDLE must use MinKernel=24.0.0 MaxKernel=25.99.99"
    if [ "$compat_i" -ge 0 ]; then
        local c_min c_max
        c_min=$(kernel_get "$cfg" "$compat_i" MinKernel 2>/dev/null || :)
        c_max=$(kernel_get "$cfg" "$compat_i" MaxKernel 2>/dev/null || :)
        [ "$c_min" = 24.0.0 ] && [ "$c_max" = 25.99.99 ] \
            || fail "BootKC GarnetPCIBarCompat.kext must use MinKernel=24.0.0 MaxKernel=25.99.99"
    fi
}

bootkc_garnet_src=
bootkc_hdau_src=
bootkc_has_hdau=0
bootkc_accel_src=
bootkc_use_anchor=0
bootkc_stage_amfi_src=
bootkc_stage_inj_src=
bootkc_fw_dir="$work/firmware"
bootkc_fw_count=0
bootkc_external_fw=0
legacy_aux_advisory=0
has_smc=0
smc_src="$work/optional/$SMC_BUNDLE"
smc_enabled_in_config=false

if [ -e "$smc_src" ] || [ -L "$smc_src" ]; then
    verify_vsmc_plugin_kext "$smc_src" "$SMC_BUNDLE_ID" "$SMC_EXECUTABLE" "optional $SMC_BUNDLE"
    has_smc=1
fi

if [ "$install_mode" = bootkc ]; then
    if [ -d "$work/optional/bootkc/$GARNET_BUNDLE" ] || [ -L "$work/optional/bootkc/$GARNET_BUNDLE" ]; then
        bootkc_garnet_src="$work/optional/bootkc/$GARNET_BUNDLE"
    else
        bootkc_garnet_src="$work/$GARNET_BUNDLE"
    fi
    if [ -d "$work/optional/bootkc/$HDAU_BUNDLE" ] || [ -L "$work/optional/bootkc/$HDAU_BUNDLE" ]; then
        bootkc_hdau_src="$work/optional/bootkc/$HDAU_BUNDLE"
        bootkc_has_hdau=1
    elif [ -d "$work/$HDAU_BUNDLE" ] || [ -L "$work/$HDAU_BUNDLE" ]; then
        bootkc_hdau_src="$work/$HDAU_BUNDLE"
        bootkc_has_hdau=1
    fi
    if [ -d "$work/optional/bootkc/$ACCEL_BUNDLE" ] || [ -L "$work/optional/bootkc/$ACCEL_BUNDLE" ]; then
        bootkc_accel_src="$work/optional/bootkc/$ACCEL_BUNDLE"
    else
        bootkc_accel_src="$accel_src"
    fi
    verify_bootkc_kext "$bootkc_garnet_src" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" "BootKC $GARNET_BUNDLE"
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        verify_bootkc_kext "$bootkc_hdau_src" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" "BootKC $HDAU_BUNDLE"
        bootkc_g_ver=$(bundle_value "$bootkc_garnet_src" CFBundleVersion) \
            || fail "BootKC $GARNET_BUNDLE has no CFBundleVersion"
        bootkc_h_ver=$(bundle_value "$bootkc_hdau_src" CFBundleVersion) \
            || fail "BootKC $HDAU_BUNDLE has no CFBundleVersion"
        [ "$bootkc_g_ver" = "$bootkc_h_ver" ] \
            || fail "BootKC $GARNET_BUNDLE ($bootkc_g_ver) and $HDAU_BUNDLE ($bootkc_h_ver) CFBundleVersion mismatch"
    fi
    verify_bootkc_kext "$bootkc_accel_src" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" "BootKC $ACCEL_BUNDLE"

    bootkc_garnet_uuid=$(bundle_value "$bootkc_garnet_src" GarnetBuildUUID 2>/dev/null || :)
    bootkc_accel_uuid=$(bundle_value "$bootkc_accel_src" GarnetBuildUUID 2>/dev/null || :)
    [ -n "$bootkc_garnet_uuid" ] && [ -n "$bootkc_accel_uuid" ] \
        || fail "BootKC kexts must declare GarnetBuildUUID in Contents/Info.plist"
    case "$bootkc_garnet_uuid" in
        *[!0-9a-f]*) fail "Malformed GarnetBuildUUID in $GARNET_BUNDLE: $bootkc_garnet_uuid";;
    esac
    [ "${#bootkc_garnet_uuid}" -eq 32 ] \
        || fail "Malformed GarnetBuildUUID in $GARNET_BUNDLE: $bootkc_garnet_uuid"
    [ "$bootkc_garnet_uuid" = "$bootkc_accel_uuid" ] \
        || fail "BootKC kext GarnetBuildUUID mismatch: $GARNET_BUNDLE=$bootkc_garnet_uuid vs $ACCEL_BUNDLE=$bootkc_accel_uuid"

    bootkc_ext_fw_raw=$(bundle_value "$bootkc_garnet_src" GarnetExternalFirmware 2>/dev/null || :)
    if [ "$bootkc_ext_fw_raw" = true ] || [ "$bootkc_ext_fw_raw" = 1 ]; then
        bootkc_external_fw=1
        [ -d "$bootkc_fw_dir" ] && [ ! -L "$bootkc_fw_dir" ] \
            || fail "Full SIP BootKC mode requires externalized firmware directory: $bootkc_fw_dir"
        fw_links=$(find "$bootkc_fw_dir" -type l -print)
        [ -z "$fw_links" ] || fail "Refusing symbolic link inside firmware payload: $fw_links"
        [ -f "$bootkc_fw_dir/manifest.sha256" ] \
            || fail "Full SIP BootKC mode requires firmware/manifest.sha256 in payload"
        bootkc_fw_count=$(find "$bootkc_fw_dir" -maxdepth 1 -type f -name '*.bin' | wc -l | tr -d ' ')
        [ "$bootkc_fw_count" -ge 1 ] \
            || fail "Full SIP BootKC mode requires at least one firmware .bin blob under payload/firmware/"
    elif [ -e "$bootkc_fw_dir" ] || [ -L "$bootkc_fw_dir" ]; then
        fail "BootKC $GARNET_BUNDLE embeds firmware (GarnetExternalFirmware!=true); refusing stray firmware directory: $bootkc_fw_dir"
    fi

    if [ -e "$R/Library/Extensions/$GARNET_BUNDLE" ] || [ -e "$R/Library/Extensions/$HDAU_BUNDLE" ] || [ -e "$R/Library/Extensions/$ACCEL_BUNDLE" ]; then
        legacy_aux_advisory=1
    fi
fi

# Only omit amfi=0x80 (bootkc_use_anchor=1) when the payload itself is CA-signed
# (TRUST_ANCHOR_ENABLED=1 / USERSPACE_SIGNING=amfianchor-ca-rcodesign) and carries
# GarnetAnchorInjector.kext, so installing an ad-hoc payload onto an ESP with old
# anchor kexts never drops amfi=0x80.
payload_trust_anchor=$(awk -F= '$1=="TRUST_ANCHOR_ENABLED"{print $2; exit}' "$work/MANIFEST.txt" 2>/dev/null || :)
payload_userspace_signing=$(awk -F= '$1=="USERSPACE_SIGNING"{print $2; exit}' "$work/MANIFEST.txt" 2>/dev/null || :)
payload_signed_with_anchor=0
if [ "$payload_trust_anchor" = 1 ] && { [ -z "$payload_userspace_signing" ] || [ "$payload_userspace_signing" = amfianchor-ca-rcodesign ]; }; then
    payload_signed_with_anchor=1
fi
has_lilu_efi=0
[ -d "$oc/Kexts/Lilu.kext" ] && [ ! -L "$oc/Kexts/Lilu.kext" ] && has_lilu_efi=1
verify_amfianchor_kext_for_efi() {  # $1 bundle, $2 require_ca_authority(0|1)
    local bundle=$1 require_ca=${2:-0} info
    verify_bundle_identity "$bundle" org.b00t0x.AMFIAnchor AMFIAnchor 'payload AMFIAnchor'
    codesign --verify --deep --strict "$bundle" \
        || fail "AMFIAnchor.kext signature verification failed: $bundle"
    if [ "$require_ca" = 1 ]; then
        info=$(codesign -dvv "$bundle" 2>&1) \
            || fail "codesign -dvv failed on AMFIAnchor.kext: $bundle"
        printf '%s\n' "$info" | grep -q '^Signature=adhoc$' \
            && fail "Refusing ad-hoc signed AMFIAnchor.kext in CA-signed payload: $bundle"
        printf '%s\n' "$info" | grep -q '^Authority=' \
            || fail "Refusing AMFIAnchor.kext missing Authority= signer chain in CA-signed payload: $bundle"
    fi
}
has_amfi=0
if [ -d "$work/optional/AMFIAnchor.kext" ] && [ ! -L "$work/optional/AMFIAnchor.kext" ]; then
    verify_amfianchor_kext_for_efi "$work/optional/AMFIAnchor.kext" "$payload_signed_with_anchor"
    has_amfi=1
    bootkc_stage_amfi_src="$work/optional/AMFIAnchor.kext"
elif [ -d "$oc/Kexts/AMFIAnchor.kext" ] && [ ! -L "$oc/Kexts/AMFIAnchor.kext" ]; then
    has_amfi=1
fi
has_inj_payload=0
if [ -d "$work/optional/GarnetAnchorInjector.kext" ] && [ ! -L "$work/optional/GarnetAnchorInjector.kext" ]; then
    has_inj_payload=1
    bootkc_stage_inj_src="$work/optional/GarnetAnchorInjector.kext"
fi
if [ "$payload_signed_with_anchor" -eq 1 ] && [ "$has_lilu_efi" -eq 1 ] && [ "$has_amfi" -eq 1 ] && [ "$has_inj_payload" -eq 1 ]; then
    bootkc_use_anchor=1
fi
if [ "$install_mode" = bootkc ]; then
    [ "$payload_trust_anchor" = 1 ] && [ "$payload_userspace_signing" = amfianchor-ca-rcodesign ] \
        || fail 'Full SIP BootKC mode requires a CA-signed payload'
    [ "$bootkc_use_anchor" -eq 1 ] \
        || fail 'Full SIP BootKC mode requires Lilu, AMFIAnchor and the payload GarnetAnchorInjector'
fi

garnet_entries=$(kernel_indices_bundle "$config" "$GARNET_BUNDLE") \
    || fail 'Cannot read the OpenCore Kernel.Add list'
garnet_count=0
[ -z "$garnet_entries" ] || garnet_count=$(printf '%s\n' "$garnet_entries" | wc -l | tr -d ' ')
[ "$garnet_count" -le 1 ] || fail "OpenCore config contains duplicate $GARNET_BUNDLE Kernel.Add entries"

# Refuse to overwrite a same-named, mismatched bundle. This is the boundary
# between a managed component and an unrelated file that must be preserved.
managed_bundle() {  # path, id, executable, label
    [ -e "$1" ] || [ -L "$1" ] || return 0
    verify_bundle_identity "$1" "$2" "$3" "$4"
}
managed_bundle "$oc/Kexts/$GARNET_BUNDLE" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" \
    'residual ESP Garnet'
managed_bundle "$oc/Kexts/$HDAU_BUNDLE" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" \
    'ESP GarnetHDAU'
managed_bundle "$oc/Kexts/$SMC_BUNDLE" "$SMC_BUNDLE_ID" "$SMC_EXECUTABLE" \
    'ESP SMCGarnetGPU'
if [ "$install_mode" = bootkc ]; then
    managed_bundle "$oc/Kexts/$ACCEL_BUNDLE" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" \
        'existing ESP GarnetAccel'
else
    managed_bundle "$R/Library/Extensions/$GARNET_BUNDLE" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" \
        'existing Library Garnet'
    managed_bundle "$R/Library/Extensions/$HDAU_BUNDLE" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" \
        'existing Library GarnetHDAU'
    managed_bundle "$R/Library/Extensions/$ACCEL_BUNDLE" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" \
        'existing Library GarnetAccel'
fi
managed_bundle "$R/Library/GPUBundles/$METAL_BUNDLE" "$METAL_BUNDLE_ID" GarnetMetal \
    'existing Library GarnetMetal'
managed_bundle "$R/Library/GPUBundles/$VADRIVER_BUNDLE" "$VADRIVER_BUNDLE_ID" "$VADRIVER_EXECUTABLE" \
    'existing Library GarnetVADriver'
managed_bundle "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" "$ZINK_GL_BUNDLE_ID" "$ZINK_GL_EXECUTABLE" \
    'existing Library GarnetZinkGLDriver'
managed_bundle "$oc/Kexts/RDNA4Bringup.kext" com.rdna4.bringup RDNA4Bringup \
    'legacy ESP RDNA4Bringup'
managed_bundle "$oc/Kexts/RDNA4FB.kext" com.hackintosh.RDNA4FB RDNA4FB \
    'legacy ESP RDNA4FB'
managed_bundle "$oc/Kexts/Navi48Bringup.kext" com.navi48.bringup Navi48Bringup \
    'legacy ESP Navi48Bringup'
verify_legacy_bundles

# Inspect the current Aux KC without changing it (AuxKC mode only; BootKC mode never touches AuxKC).
aux_residual=
if [ "$install_mode" = auxkc ]; then
    aux_before="$stage/aux-before.tsv"
    aux_list "$aux" "$stage/aux-before.plist" > "$aux_before" \
        || fail 'Aux KC inspect failed during preflight; nothing was changed'
    while IFS=$'\t' read -r id path; do
        [ -n "$id" ] || continue
        case " $AUX_OURS " in
            *" $id "*) aux_residual="$aux_residual$id:$path"$'\n';;
            *)
                [ -d "$path" ] && [ ! -L "$path" ] \
                    || fail "Cannot preserve foreign Aux KC extension: $id ($path)";;
        esac
    done < "$aux_before"
fi

next="$stage/config-next.plist"
cp "$config" "$next"

# Remove/disable retired RDNA4/Navi48 entries. User Lilu, WhateverGreen and other external
# entries stay untouched.
kernel_delete_bundle "$next" RDNA4FB.kext || fail 'Cannot remove RDNA4FB.kext'
kernel_delete_bundle "$next" Navi48FB.kext || fail 'Cannot remove Navi48FB.kext'
kernel_delete_bundle "$next" Navi48Accel.kext || fail 'Cannot remove Navi48Accel.kext'
kernel_disable_bundle "$next" RDNA4Bringup.kext || fail 'Cannot disable RDNA4Bringup.kext in Kernel.Add'
kernel_disable_bundle "$next" Navi48Bringup.kext || fail 'Cannot disable Navi48Bringup.kext in Kernel.Add'
kernel_disable_bundle "$next" RDNA4Accel.kext || fail 'Cannot disable RDNA4Accel.kext in Kernel.Add'
retired_scan=$(kernel_add_list "$next") || fail 'Cannot inspect Kernel.Add for retired legacy kexts'
while IFS=$'\t' read -r _ri _rb _re; do
    [ -n "$_rb" ] || continue
    case "$_rb" in
        *RDNA4*.kext|Navi48*.kext)
            [ "$_re" != true ] || kernel_disable_bundle "$next" "$_rb" || fail "Cannot disable retired kext $_rb in Kernel.Add";;
    esac
done <<< "$retired_scan"

if [ "$install_mode" = bootkc ]; then
    had_compat_enabled=0
    compat_list=$(kernel_add_list "$next") || fail 'Cannot read Kernel.Add for BootKC ordering'
    while IFS=$'\t' read -r ci cb ce; do
        if [ "$cb" = GarnetPCIBarCompat.kext ] && [ "$ce" = true ]; then
            had_compat_enabled=1
        fi
    done <<< "$compat_list"
    kernel_delete_bundle "$next" "$GARNET_BUNDLE" || fail "Cannot reset $GARNET_BUNDLE in Kernel.Add"
    kernel_delete_bundle "$next" "$HDAU_BUNDLE" || fail "Cannot reset $HDAU_BUNDLE in Kernel.Add"
    kernel_delete_bundle "$next" "$ACCEL_BUNDLE" || fail "Cannot reset $ACCEL_BUNDLE in Kernel.Add"
    if [ "$bootkc_use_anchor" -eq 1 ]; then
        kernel_delete_bundle "$next" Lilu.kext || fail 'Cannot reorder Lilu.kext'
        kernel_delete_bundle "$next" AMFIAnchor.kext || fail 'Cannot reorder AMFIAnchor.kext'
        kernel_delete_bundle "$next" GarnetAnchorInjector.kext || fail 'Cannot reorder GarnetAnchorInjector.kext'
        kernel_insert_entry "$next" 0 Lilu.kext Contents/MacOS/Lilu "" "" "Lilu (required for AMFIAnchor)"
        kernel_insert_entry "$next" 1 AMFIAnchor.kext Contents/MacOS/AMFIAnchor 20.0.0 25.99.99 "AMFIAnchor trust-anchor engine"
        kernel_insert_entry "$next" 2 GarnetAnchorInjector.kext "" 24.0.0 25.99.99 "Garnet Root CA trust anchor (codeless)"
    fi
    if [ "$had_compat_enabled" -eq 1 ]; then
        kernel_delete_bundle "$next" GarnetPCIBarCompat.kext || fail 'Cannot reorder GarnetPCIBarCompat.kext'
        kernel_insert_entry "$next" "" GarnetPCIBarCompat.kext Contents/MacOS/GarnetPCIBarCompat 24.0.0 25.99.99 "Garnet Full-BAR compatibility"
    fi
    kernel_insert_entry "$next" "" "$GARNET_BUNDLE" "Contents/MacOS/$GARNET_EXECUTABLE" 24.0.0 25.99.99 "Garnet RDNA 4 driver (BootKC late-binding)"
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        kernel_insert_entry "$next" "" "$HDAU_BUNDLE" "Contents/MacOS/$HDAU_EXECUTABLE" 24.0.0 25.99.99 "Garnet HDMI/DP audio driver (BootKC late-binding)"
    fi
    kernel_insert_entry "$next" "" "$ACCEL_BUNDLE" "Contents/MacOS/$ACCEL_EXECUTABLE" 24.0.0 25.99.99 "GarnetAccel trampoline (BootKC late-binding)"
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        note "config: BootKC Full SIP mode ($GARNET_BUNDLE -> $HDAU_BUNDLE -> $ACCEL_BUNDLE staged in Kernel.Add)"
    else
        note "config: BootKC Full SIP mode ($GARNET_BUNDLE -> $ACCEL_BUNDLE staged in Kernel.Add)"
    fi
else
    kernel_delete_bundle "$next" "$GARNET_BUNDLE" || fail "Cannot remove $GARNET_BUNDLE from Kernel.Add"
    kernel_delete_bundle "$next" "$HDAU_BUNDLE" || fail "Cannot remove $HDAU_BUNDLE from Kernel.Add"
    kernel_disable_bundle "$next" "$ACCEL_BUNDLE" || fail "Cannot disable $ACCEL_BUNDLE in Kernel.Add"
    if [ "$bootkc_use_anchor" -eq 1 ]; then
        kernel_delete_bundle "$next" Lilu.kext || fail 'Cannot reorder Lilu.kext'
        kernel_delete_bundle "$next" AMFIAnchor.kext || fail 'Cannot reorder AMFIAnchor.kext'
        kernel_delete_bundle "$next" GarnetAnchorInjector.kext || fail 'Cannot reorder GarnetAnchorInjector.kext'
        kernel_insert_entry "$next" 0 Lilu.kext Contents/MacOS/Lilu "" "" "Lilu (required for AMFIAnchor)"
        kernel_insert_entry "$next" 1 AMFIAnchor.kext Contents/MacOS/AMFIAnchor 20.0.0 25.99.99 "AMFIAnchor trust-anchor engine"
        kernel_insert_entry "$next" 2 GarnetAnchorInjector.kext "" 24.0.0 25.99.99 "Garnet Root CA trust anchor (codeless)"
    fi
    note "config: $GARNET_BUNDLE managed via Aux KC (excluded from Kernel.Add)"
fi
if [ "$has_smc" -eq 1 ]; then
    kernel_delete_bundle "$next" "$SMC_BUNDLE" || fail "Cannot reset $SMC_BUNDLE in Kernel.Add"
    smc_lilu_i=-1
    smc_vsmc_i=-1
    smc_klist=$(kernel_add_list "$next") || fail 'Cannot read Kernel.Add for SMCGarnetGPU placement'
    while IFS=$'\t' read -r si sb se; do
        [ -n "$si" ] || continue
        case "${sb##*/}" in
            Lilu.kext) [ "$se" != true ] || [ "$smc_lilu_i" -ge 0 ] || smc_lilu_i=$si;;
            VirtualSMC.kext) [ "$se" != true ] || [ "$smc_vsmc_i" -ge 0 ] || smc_vsmc_i=$si;;
        esac
    done <<< "$smc_klist"
    if [ "$smc_lilu_i" -ge 0 ] && [ "$smc_vsmc_i" -ge 0 ] && [ "$smc_lilu_i" -lt "$smc_vsmc_i" ]; then
        smc_enabled_in_config=true
        kernel_insert_entry "$next" "$((smc_vsmc_i + 1))" "$SMC_BUNDLE" "Contents/MacOS/$SMC_EXECUTABLE" 20.0.0 25.99.99 "Garnet VirtualSMC GPU sensor plugin" true
        note "config: enabled $SMC_BUNDLE after VirtualSMC.kext (Lilu.kext and VirtualSMC.kext detected)"
    else
        smc_enabled_in_config=false
        kernel_insert_entry "$next" "" "$SMC_BUNDLE" "Contents/MacOS/$SMC_EXECUTABLE" 20.0.0 25.99.99 "Garnet VirtualSMC GPU sensor plugin (requires Lilu + VirtualSMC)" false
        note "config: staged $SMC_BUNDLE with Enabled=false (enable Lilu.kext and VirtualSMC.kext first)"
    fi
fi

$buddy -c 'Print :NVRAM' "$next" >/dev/null 2>&1 || $buddy -c 'Add :NVRAM dict' "$next"
$buddy -c 'Print :NVRAM:Add' "$next" >/dev/null 2>&1 || $buddy -c 'Add :NVRAM:Add dict' "$next"
$buddy -c "Print :NVRAM:Add:$guid" "$next" >/dev/null 2>&1 || $buddy -c "Add :NVRAM:Add:$guid dict" "$next"
old_args=$($buddy -c "Print :NVRAM:Add:$guid:boot-args" "$next" 2>/dev/null) || old_args=
args=$(profile_args "$old_args" "$profile" "$reset_boot_args" "$bootkc_use_anchor")
if $buddy -c "Print :NVRAM:Add:$guid:boot-args" "$next" >/dev/null 2>&1; then
    $buddy -c "Set :NVRAM:Add:$guid:boot-args $args" "$next"
elif [ -n "$args" ]; then
    $buddy -c "Add :NVRAM:Add:$guid:boot-args string $args" "$next"
else
    $buddy -c "Add :NVRAM:Add:$guid:boot-args string" "$next"
fi
$buddy -c "Delete :NVRAM:Add:$guid:csr-active-config" "$next" 2>/dev/null || :
if [ "$install_mode" = bootkc ]; then
    plutil -insert "NVRAM.Add.$guid.csr-active-config" -data AAAAAA== "$next"
else
    plutil -insert "NVRAM.Add.$guid.csr-active-config" -data AwAAAA== "$next"
fi
$buddy -c 'Print :NVRAM:Delete' "$next" >/dev/null 2>&1 || $buddy -c 'Add :NVRAM:Delete dict' "$next"
$buddy -c "Print :NVRAM:Delete:$guid" "$next" >/dev/null 2>&1 || $buddy -c "Add :NVRAM:Delete:$guid array" "$next"
for key in boot-args csr-active-config; do
    found=0
    for ((i=0; ; i++)); do
        item=$($buddy -c "Print :NVRAM:Delete:$guid:$i" "$next" 2>/dev/null) || break
        [ "$item" != "$key" ] || found=1
    done
    [ "$found" -eq 1 ] || $buddy -c "Add :NVRAM:Delete:$guid: string $key" "$next"
done
plutil -lint "$next" >/dev/null
if [ "$install_mode" = bootkc ]; then
    validate_bootkc_kernel_config "$next" "$bootkc_use_anchor" "$bootkc_has_hdau"
else
    validate_kernel_config "$next" "$GARNET_BUNDLE"
fi

extracted="$stage/bundle"
mkdir "$extracted"
tar -xf "$work/$METAL_BUNDLE.tar" -C "$extracted"
verify_bundle_identity "$extracted/$METAL_BUNDLE" "$METAL_BUNDLE_ID" GarnetMetal \
    "payload $METAL_BUNDLE"
codesign --verify --deep --strict "$extracted/$METAL_BUNDLE" \
    || fail "$METAL_BUNDLE signature failed"
require_release_metal_bundle "$extracted/$METAL_BUNDLE"
"$work/native-bundle-check" "$extracted/$METAL_BUNDLE" >/dev/null \
    || fail "$METAL_BUNDLE load-only check failed"

has_vadriver=0
vadriver_src="$work/optional/$VADRIVER_BUNDLE"
if [ -e "$vadriver_src" ] || [ -L "$vadriver_src" ]; then
    verify_vadriver_layout "$vadriver_src" "payload $VADRIVER_BUNDLE"
    codesign --verify --deep --strict "$vadriver_src" \
        || fail "$VADRIVER_BUNDLE signature failed"
    has_vadriver=1
fi

has_zink_gl_bundle=0
zink_bundle_src="$work/optional/$ZINK_GL_BUNDLE"
zink_bundle_gallium_lib=
if [ -e "$zink_bundle_src" ] || [ -L "$zink_bundle_src" ]; then
    verify_zink_gl_bundle_layout "$zink_bundle_src" "payload $ZINK_GL_BUNDLE"
    codesign --verify --deep --strict "$zink_bundle_src" \
        || fail "$ZINK_GL_BUNDLE signature failed"
    for z_cand in "$zink_bundle_src/Contents/Resources"/libgallium-*.dylib; do
        [ -e "$z_cand" ] || continue
        zink_bundle_gallium_lib=${z_cand##*/}
        break
    done
    has_zink_gl_bundle=1
fi

has_vulkan_icd=0
has_vulkan_radv=0
has_vulkan_loader=0
has_vulkan_bridge=0
audio_src="$work/optional/GarnetDisplayAudio.driver"
audio_dst="$R/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver"
has_display_audio=0
if [ -e "$audio_src" ] || [ -L "$audio_src" ]; then
    verify_bundle_identity "$audio_src" org.garnet.GarnetDisplayAudio GarnetDisplayAudio 'payload GarnetDisplayAudio'
    managed_bundle "$audio_dst" org.garnet.GarnetDisplayAudio GarnetDisplayAudio 'existing GarnetDisplayAudio'
    codesign --verify --deep --strict "$audio_src" || fail 'GarnetDisplayAudio signature failed'
    has_display_audio=1
fi

opencl_src="$work/optional/opencl"
opencl_lib_dst="$R/usr/local/lib/libgarnetopencl.dylib"
if [ -L "$R/etc" ]; then
    opencl_root_dir="$R/private/etc/OpenCL"
else
    opencl_root_dir="$R/etc/OpenCL"
fi
opencl_icd_dst="$opencl_root_dir/vendors/garnet.icd"
clspv_dst="$GARNET_SUPPORT_ROOT/bin/clspv" # libgarnetopencl.dylib runs only this one
has_opencl=0
has_clspv=0
if [ -e "$opencl_src" ] || [ -L "$opencl_src" ]; then
    [ -d "$opencl_src" ] && [ ! -L "$opencl_src" ] || fail 'Invalid optional/opencl directory'
    for file in libgarnetopencl.dylib garnet.icd; do
        [ -f "$opencl_src/$file" ] && [ ! -L "$opencl_src/$file" ] || fail "Invalid optional/opencl/$file"
    done
    [ "$(cat "$opencl_src/garnet.icd")" = /usr/local/lib/libgarnetopencl.dylib ] || fail 'Invalid Garnet OpenCL ICD target'
    codesign --verify --strict "$opencl_src/libgarnetopencl.dylib" || fail 'Garnet OpenCL signature failed'
    has_opencl=1
    if [ -e "$opencl_src/clspv" ] || [ -L "$opencl_src/clspv" ]; then
        [ -f "$opencl_src/clspv" ] && [ ! -L "$opencl_src/clspv" ] || fail 'Invalid optional/opencl/clspv'
        codesign --verify --strict "$opencl_src/clspv" || fail 'Garnet OpenCL compiler signature failed'
        has_clspv=1
    fi
fi

verify_afmf_manifest() {  # manifest_json
    awk '
        function skip_ws(    ch) {
            while (pos <= n) {
                ch = substr(src, pos, 1)
                if (ch == " " || ch == "\t" || ch == "\r" || ch == "\n") {
                    pos++
                } else {
                    break
                }
            }
        }
        function parse_string(    out, ch, esc, hex) {
            if (substr(src, pos, 1) != "\"") { err = 1; return "" }
            pos++
            out = ""
            while (pos <= n) {
                ch = substr(src, pos, 1)
                pos++
                if (ch == "\"") { return out }
                if (ch == "\\") {
                    if (pos > n) { err = 1; return "" }
                    esc = substr(src, pos, 1)
                    pos++
                    if (esc == "\"" || esc == "\\" || esc == "/") { out = out esc }
                    else if (esc == "b") { out = out "\b" }
                    else if (esc == "f") { out = out "\f" }
                    else if (esc == "n") { out = out "\n" }
                    else if (esc == "r") { out = out "\r" }
                    else if (esc == "t") { out = out "\t" }
                    else if (esc == "u") {
                        hex = substr(src, pos, 4)
                        if (length(hex) != 4 || hex !~ /^[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]$/) { err = 1; return "" }
                        out = out "\\u" hex
                        pos += 4
                    } else {
                        err = 1; return ""
                    }
                } else if (ch == "\n" || ch == "\r" || ch == "\t" || ch == SUBSEP) {
                    err = 1; return ""
                } else {
                    out = out ch
                }
            }
            err = 1
            return ""
        }
        function parse_value(path,    ch, val, k, kpath) {
            skip_ws()
            if (pos > n) { err = 1; return }
            ch = substr(src, pos, 1)
            if (ch == "\"") {
                val = parse_string()
                if (err) { return }
                str_seen[path]++
                str_val[path] = val
            } else if (ch == "{") {
                obj_seen[path]++
                pos++
                skip_ws()
                if (substr(src, pos, 1) == "}") { pos++; return }
                while (1) {
                    skip_ws()
                    if (substr(src, pos, 1) != "\"") { err = 1; return }
                    k = parse_string()
                    if (err) { return }
                    skip_ws()
                    if (substr(src, pos, 1) != ":") { err = 1; return }
                    pos++
                    kpath = (path == "" ? k : path SUBSEP k)
                    if (path == "layer" SUBSEP "disable_environment") {
                        dis_keys++
                    }
                    parse_value(kpath)
                    if (err) { return }
                    skip_ws()
                    ch = substr(src, pos, 1)
                    if (ch == ",") { pos++; continue }
                    if (ch == "}") { pos++; break }
                    err = 1; return
                }
            } else if (ch == "[") {
                pos++
                skip_ws()
                if (substr(src, pos, 1) == "]") { pos++; return }
                while (1) {
                    parse_value(path SUBSEP "[]")
                    if (err) { return }
                    skip_ws()
                    ch = substr(src, pos, 1)
                    if (ch == ",") { pos++; continue }
                    if (ch == "]") { pos++; break }
                    err = 1; return
                }
            } else if (substr(src, pos, 4) == "true") {
                pos += 4
            } else if (substr(src, pos, 5) == "false") {
                pos += 5
            } else if (substr(src, pos, 4) == "null") {
                pos += 4
            } else if (match(substr(src, pos), /^-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?/)) {
                pos += RLENGTH
            } else {
                err = 1
            }
        }
        { src = src (NR > 1 ? "\n" : "") $0 }
        END {
            n = length(src)
            pos = 1
            err = 0
            dis_keys = 0
            skip_ws()
            if (n == 0 || substr(src, pos, 1) != "{") { exit 1 }
            parse_value("")
            skip_ws()
            if (err || pos <= n) { exit 1 }
            if (obj_seen["layer"] != 1) { exit 1 }
            if (str_seen["layer" SUBSEP "library_path"] != 1 ||
                str_val["layer" SUBSEP "library_path"] != "/usr/local/lib/libgarnet_afmf_layer.dylib") { exit 1 }
            if (str_seen["layer" SUBSEP "name"] != 1 ||
                str_val["layer" SUBSEP "name"] != "VK_LAYER_GARNET_afmf") { exit 1 }
            if (obj_seen["layer" SUBSEP "disable_environment"] != 1 ||
                dis_keys != 1 ||
                str_seen["layer" SUBSEP "disable_environment" SUBSEP "GARNET_AFMF"] != 1 ||
                str_val["layer" SUBSEP "disable_environment" SUBSEP "GARNET_AFMF"] != "0") { exit 1 }
        }
    ' "$1"
}

afmf_src="$work/optional/afmf"
afmf_lib_dst="$R/usr/local/lib/libgarnet_afmf_layer.dylib"
afmf_json_dst="$R/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json"
afmf_usr_local_json_dst="$R/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json"
afmf_skip_usr_local_mirror=0
has_afmf=0
if [ -e "$afmf_src" ] || [ -L "$afmf_src" ]; then
    [ -d "$afmf_src" ] && [ ! -L "$afmf_src" ] || fail 'Invalid optional/afmf directory'
    afmf_links=$(find "$afmf_src" -type l -print)
    [ -z "$afmf_links" ] || fail "Refusing symbolic link inside optional/afmf payload: $afmf_links"
    for file in libgarnet_afmf_layer.dylib garnet_afmf_layer.json; do
        [ -f "$afmf_src/$file" ] && [ ! -L "$afmf_src/$file" ] || fail "Invalid optional/afmf/$file"
    done
    verify_afmf_manifest "$afmf_src/garnet_afmf_layer.json" \
        || fail 'Invalid optional/afmf/garnet_afmf_layer.json manifest'
    codesign --verify --strict "$afmf_src/libgarnet_afmf_layer.dylib" \
        || fail 'Garnet AFMF signature failed'
    for afmf_parent in "$R/usr/local" "$R/usr/local/lib" "$R/Library/Vulkan" \
        "$R/Library/Vulkan/implicit_layer.d"; do
        [ ! -L "$afmf_parent" ] || fail "Refusing symbolic-link AFMF install path: $afmf_parent"
        [ ! -e "$afmf_parent" ] || [ -d "$afmf_parent" ] \
            || fail "Refusing non-directory AFMF install parent path: $afmf_parent"
    done
    for afmf_file_dst in "$afmf_lib_dst" "$afmf_json_dst"; do
        [ ! -L "$afmf_file_dst" ] || fail "Refusing symbolic-link AFMF install path: $afmf_file_dst"
        [ ! -e "$afmf_file_dst" ] || [ -f "$afmf_file_dst" ] \
            || fail "Refusing non-regular AFMF install target: $afmf_file_dst"
    done
    if [ -L "$R/usr/local/share/vulkan" ] || [ -L "$R/usr/local/share/vulkan/implicit_layer.d" ]; then
        afmf_skip_usr_local_mirror=1
        note 'WARN: skipping optional /usr/local/share/vulkan/implicit_layer.d AFMF mirror because a parent Vulkan directory is a symlink (primary AFMF layer installed under /Library/Vulkan/implicit_layer.d)'
    else
        for afmf_parent in "$R/usr/local/share" "$R/usr/local/share/vulkan" \
            "$R/usr/local/share/vulkan/implicit_layer.d"; do
            [ ! -L "$afmf_parent" ] || fail "Refusing symbolic-link AFMF install path: $afmf_parent"
            [ ! -e "$afmf_parent" ] || [ -d "$afmf_parent" ] \
                || fail "Refusing non-directory AFMF install parent path: $afmf_parent"
        done
        [ ! -L "$afmf_usr_local_json_dst" ] || fail "Refusing symbolic-link AFMF install path: $afmf_usr_local_json_dst"
        [ ! -e "$afmf_usr_local_json_dst" ] || [ -f "$afmf_usr_local_json_dst" ] \
            || fail "Refusing non-regular AFMF install target: $afmf_usr_local_json_dst"
    fi
    has_afmf=1
fi

vulkan_icd_src="$work/optional/vulkan/radeon_icd.x86_64.json"
vulkan_radv_src="$work/optional/vulkan/libvulkan_radeon.dylib"
vulkan_loader_src="$work/optional/vulkan/libvulkan.1.dylib"
vulkan_bridge_src="$work/optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
if [ -f "$vulkan_icd_src" ] && [ ! -L "$vulkan_icd_src" ]; then
    has_vulkan_icd=1
fi
if [ -f "$vulkan_radv_src" ] && [ ! -L "$vulkan_radv_src" ]; then
    codesign --verify --strict "$vulkan_radv_src" \
        || fail 'optional/vulkan/libvulkan_radeon.dylib signature failed'
    has_vulkan_radv=1
fi
if [ -f "$vulkan_loader_src" ] && [ ! -L "$vulkan_loader_src" ]; then
    codesign --verify --strict "$vulkan_loader_src" \
        || fail 'optional/vulkan/libvulkan.1.dylib signature failed'
    has_vulkan_loader=1
fi
if [ -f "$vulkan_bridge_src" ] && [ ! -L "$vulkan_bridge_src" ]; then
    codesign --verify --strict "$vulkan_bridge_src" \
        || fail 'optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib signature failed'
    has_vulkan_bridge=1
fi

has_garnetctl=0
if [ -f "$work/garnetctl" ] && [ ! -L "$work/garnetctl" ]; then
    codesign --verify --strict "$work/garnetctl" \
        || fail 'garnetctl signature failed'
    has_garnetctl=1
fi
has_shader_prewarm=0
if [ -f "$work/garnet-shader-prewarm" ] && [ ! -L "$work/garnet-shader-prewarm" ]; then
    codesign --verify --strict "$work/garnet-shader-prewarm" \
        || fail 'garnet-shader-prewarm signature failed'
    has_shader_prewarm=1
fi
vulkan_agent_garnetctl='/Library/Application Support/Garnet/native/garnetctl'
if [ "$has_garnetctl" -eq 1 ]; then
    vulkan_agent_garnetctl='/Library/Application Support/Garnet/native/garnetctl'
elif [ -x "$R/Library/Application Support/Garnet/native/garnetctl" ] && [ ! -L "$R/Library/Application Support/Garnet/native/garnetctl" ]; then
    vulkan_agent_garnetctl='/Library/Application Support/Garnet/native/garnetctl'
elif [ -x "$R/Applications/Garnet.app/Contents/Resources/garnetctl" ] && [ ! -L "$R/Applications/Garnet.app/Contents/Resources/garnetctl" ]; then
    vulkan_agent_garnetctl='/Applications/Garnet.app/Contents/Resources/garnetctl'
fi

has_opengl_gl=0
has_opengl_test=0
has_opengl_win64=0
opengl_gallium_lib=
opengl_gl_src="$work/optional/gl"
if [ -e "$opengl_gl_src" ] || [ -L "$opengl_gl_src" ]; then
    [ -d "$opengl_gl_src" ] && [ ! -L "$opengl_gl_src" ] \
        || fail "Refusing non-directory or symbolic-link optional/gl payload: $opengl_gl_src"
    gl_links=$(find "$opengl_gl_src" -type l -print)
    [ -z "$gl_links" ] || fail "Refusing symbolic link inside optional/gl payload: $gl_links"
    for gl_lib in libEGL.1.dylib libGLESv2.2.dylib libGLzink.dylib libglfw.3.dylib; do
        [ -f "$opengl_gl_src/$gl_lib" ] && [ ! -L "$opengl_gl_src/$gl_lib" ] \
            || fail "Missing required OpenGL 4.6 payload library: optional/gl/$gl_lib"
        codesign --verify --strict "$opengl_gl_src/$gl_lib" \
            || fail "optional/gl/$gl_lib signature failed"
    done
    gl_gallium_matches=()
    for gl_cand in "$opengl_gl_src"/libgallium-*.dylib; do
        [ -e "$gl_cand" ] || continue
        gl_gallium_matches+=("${gl_cand##*/}")
    done
    [ "${#gl_gallium_matches[@]}" -eq 1 ] \
        || fail "Expected exactly 1 optional/gl/libgallium-*.dylib library, found ${#gl_gallium_matches[@]}"
    opengl_gallium_lib=${gl_gallium_matches[0]}
    [ -f "$opengl_gl_src/$opengl_gallium_lib" ] && [ ! -L "$opengl_gl_src/$opengl_gallium_lib" ] \
        || fail "Invalid OpenGL 4.6 payload library: optional/gl/$opengl_gallium_lib"
    codesign --verify --strict "$opengl_gl_src/$opengl_gallium_lib" \
        || fail "optional/gl/$opengl_gallium_lib signature failed"
    if [ -e "$opengl_gl_src/garnet-gl-test" ]; then
        [ -f "$opengl_gl_src/garnet-gl-test" ] && [ ! -L "$opengl_gl_src/garnet-gl-test" ] \
            || fail 'Invalid optional/gl/garnet-gl-test payload entry'
        codesign --verify --strict "$opengl_gl_src/garnet-gl-test" \
            || fail 'optional/gl/garnet-gl-test signature failed'
        has_opengl_test=1
    fi
    if [ -e "$opengl_gl_src/win64" ]; then
        [ -d "$opengl_gl_src/win64" ] && [ ! -L "$opengl_gl_src/win64" ] \
            || fail 'Invalid optional/gl/win64 directory'
        for wfile in opengl32.dll libgallium_wgl.dll MANIFEST.sha256; do
            [ -f "$opengl_gl_src/win64/$wfile" ] && [ ! -L "$opengl_gl_src/win64/$wfile" ] \
                || fail "Missing required Win64 WGL Zink payload file: optional/gl/win64/$wfile"
        done
        (cd "$opengl_gl_src/win64" && shasum -a 256 -c MANIFEST.sha256 >/dev/null 2>&1) \
            || fail 'optional/gl/win64/MANIFEST.sha256 verification failed'
        has_opengl_win64=1
    fi
    has_opengl_gl=1
fi

write_opengl_env_agent_plist() {  # dest_path [garnetctl_path]
    local dest=$1
    local ctl=${2:-/Library/Application Support/Garnet/native/garnetctl}
    cat > "$dest" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.garnet.opengl-env</string>
	<key>LimitLoadToSessionType</key>
	<string>Aqua</string>
	<key>ProgramArguments</key>
	<array>
		<string>${ctl}</string>
		<string>opengl</string>
		<string>apply-session-env</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
</dict>
</plist>
PLIST
    plutil -lint "$dest" >/dev/null
}

write_vulkan_env_agent_plist() {  # dest_path [garnetctl_path]
    local dest=$1
    local ctl=${2:-/Library/Application Support/Garnet/native/garnetctl}
    cat > "$dest" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>com.garnet.vulkan-env</string>
	<key>LimitLoadToSessionType</key>
	<string>Aqua</string>
	<key>ProgramArguments</key>
	<array>
		<string>${ctl}</string>
		<string>vulkan</string>
		<string>apply-session-env</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
</dict>
</plist>
PLIST
    plutil -lint "$dest" >/dev/null
}

is_garnet_vulkan_symlink() {  # path
    local p=$1 target
    [ -L "$p" ] || return 1
    target=$(readlink "$p" 2>/dev/null || :)
    case "$target" in
        /Library/Vulkan|/Library/Vulkan/*) return 0;;
        *) return 1;;
    esac
}

esp_space_pairs=("$next" "$config")
if [ "$install_mode" = bootkc ]; then
    esp_space_pairs+=("$bootkc_garnet_src" "$oc/Kexts/$GARNET_BUNDLE")
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        esp_space_pairs+=("$bootkc_hdau_src" "$oc/Kexts/$HDAU_BUNDLE")
    fi
    esp_space_pairs+=("$bootkc_accel_src" "$oc/Kexts/$ACCEL_BUNDLE")
fi
if [ "$has_smc" -eq 1 ]; then
    esp_space_pairs+=("$smc_src" "$oc/Kexts/$SMC_BUNDLE")
fi
if [ "$bootkc_use_anchor" -eq 1 ]; then
    [ -z "$bootkc_stage_amfi_src" ] || esp_space_pairs+=("$bootkc_stage_amfi_src" "$oc/Kexts/AMFIAnchor.kext")
    [ -z "$bootkc_stage_inj_src" ] || esp_space_pairs+=("$bootkc_stage_inj_src" "$oc/Kexts/GarnetAnchorInjector.kext")
fi
check_esp_free_space "$esp" "$GARNET_ESP_SPACE_MARGIN_KIB" -- "${esp_space_pairs[@]}"

if [ "$check" -eq 1 ]; then
    check_gpubundles_sip_for_plan
    printf 'PREFLIGHT PASS profile=%s ESP=%s\n' "$profile" "$esp"
    printf 'ESP_FREE_KIB=%s ESP_NEEDED_KIB=%s\n' "$ESP_FREE_PREFLIGHT_AVAIL_KIB" "$ESP_FREE_PREFLIGHT_NEEDED_KIB"
    printf 'INSTALL_MODE=%s\n' "$install_mode"
    [ "$efi_only" -eq 0 ] || printf 'EFI_ONLY=1\n'
    printf 'MANIFEST=%s\n' "$manifest"
    printf 'GARNET_BUNDLE_ID=%s VERSION=%s EXE_SHA256=%s\n' \
        "$MF_GARNET_BUNDLE_ID" "$MF_GARNET_VERSION" "$MF_GARNET_EXECUTABLE_SHA256"
    printf 'ACCEL_BUNDLE_ID=%s VERSION=%s EXE_SHA256=%s\n' \
        "$MF_ACCEL_BUNDLE_ID" "$MF_ACCEL_VERSION" "$MF_ACCEL_EXECUTABLE_SHA256"
    printf 'BOOT_ARGS=%s\n' "$args"
    if [ "$install_mode" = bootkc ]; then
        printf 'CSR_ACTIVE_CONFIG=0x00000000\n'
        if [ "$bootkc_has_hdau" -eq 1 ]; then
            printf 'BOOTKC_KERNEL_ADD=%s %s %s\n' "$GARNET_BUNDLE" "$HDAU_BUNDLE" "$ACCEL_BUNDLE"
        else
            printf 'BOOTKC_KERNEL_ADD=%s %s\n' "$GARNET_BUNDLE" "$ACCEL_BUNDLE"
        fi
        if [ "$bootkc_external_fw" -eq 1 ]; then
            printf 'FIRMWARE_INSTALL=%s/firmware (%s blob(s) + manifest.sha256)\n' "$GARNET_SUPPORT_ROOT" "$bootkc_fw_count"
        else
            printf 'FIRMWARE_INSTALL=embedded\n'
        fi
        printf 'AUX_REBUILD=skipped-bootkc\n'
        [ "$legacy_aux_advisory" -eq 0 ] || printf 'LEGACY_AUXKC_ADVISORY=remove /Library/Extensions/Garnet*.kext while SIP 0x0003 is active before flipping to 0x00000000\n'
    else
        printf 'CSR_ACTIVE_CONFIG=0x0003\n'
        printf 'KERNEL_REMOVE=%s\n' "$GARNET_BUNDLE"
        if [ "$has_hdau" -eq 1 ]; then
            printf 'AUX_KEEP=%s %s %s\n' "$GARNET_BUNDLE" "$HDAU_BUNDLE" "$ACCEL_BUNDLE"
            printf 'AUX_REBUILD=remove-retired preserve-foreign add-%s add-%s add-%s\n' "$GARNET_BUNDLE" "$HDAU_BUNDLE" "$ACCEL_BUNDLE"
        else
            printf 'AUX_KEEP=%s %s\n' "$GARNET_BUNDLE" "$ACCEL_BUNDLE"
            printf 'AUX_REBUILD=remove-retired preserve-foreign add-%s add-%s\n' "$GARNET_BUNDLE" "$ACCEL_BUNDLE"
        fi
    fi
    [ "$has_vadriver" -eq 0 ] || printf 'VADRIVER_INSTALL=%s\n' "$R/Library/GPUBundles/$VADRIVER_BUNDLE"
    [ "$has_zink_gl_bundle" -eq 0 ] || printf 'ZINK_GL_BUNDLE_INSTALL=%s\n' "$R/Library/GPUBundles/$ZINK_GL_BUNDLE"
    [ "$has_smc" -eq 0 ] || printf 'SMC_INSTALL=%s ENABLED=%s\n' "$oc/Kexts/$SMC_BUNDLE" "$smc_enabled_in_config"
    [ "$has_display_audio" -eq 0 ] || printf 'DISPLAY_AUDIO_INSTALL=%s\n' "$audio_dst"
    [ "$has_opencl" -eq 0 ] || printf 'OPENCL_LIB_INSTALL=%s\nOPENCL_ICD_INSTALL=%s\n' "$opencl_lib_dst" "$opencl_icd_dst"
    [ "$has_clspv" -eq 0 ] || printf 'OPENCL_COMPILER_INSTALL=%s\n' "$clspv_dst"
    [ "$has_afmf" -eq 0 ] || printf 'AFMF_LIB_INSTALL=%s\nAFMF_MANIFEST_INSTALL=%s\n' "$afmf_lib_dst" "$afmf_json_dst"
    [ "$has_vulkan_radv" -eq 0 ] || printf 'VULKAN_RADV_INSTALL=%s\n' "$GARNET_SHARED_RADV_PATH"
    [ "$has_vulkan_icd" -eq 0 ] || printf 'VULKAN_ICD_INSTALL=%s\nVULKAN_AGENT_INSTALL=%s\n' \
        "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" \
        "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist"
    [ "$has_vulkan_loader" -eq 0 ] || printf 'VULKAN_LOADER_INSTALL=%s\n' "$R/Library/Vulkan/lib/libvulkan.1.dylib"
    [ "$has_vulkan_bridge" -eq 0 ] || printf 'VULKAN_BRIDGE_INSTALL=%s\n' "$R/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
    [ "$has_opengl_gl" -eq 0 ] || printf 'OPENGL_GL_INSTALL=%s\nOPENGL_AGENT_INSTALL=%s\n' \
        "$R/Library/Vulkan/gl" \
        "$R/Library/LaunchAgents/com.garnet.opengl-env.plist"
    [ "$has_opengl_win64" -eq 0 ] || printf 'OPENGL_WIN64_INSTALL=%s\n' "$R/Library/Vulkan/gl/win64"
    [ -z "$aux_residual" ] || printf '%s' "$aux_residual" | while IFS= read -r line; do
        [ -z "$line" ] || printf 'AUX_REMOVE=%s\n' "$line"
    done
    if [ "$install_mode" = bootkc ]; then
        for p in "$oc/Kexts/RDNA4Bringup.kext" \
            "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext"; do
            [ ! -e "$p" ] || printf 'LEGACY_REMOVE=%s\n' "$p"
        done
    else
        for p in "$oc/Kexts/RDNA4Bringup.kext" \
            "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext" \
            "$oc/Kexts/$GARNET_BUNDLE" "$oc/Kexts/$HDAU_BUNDLE" "$oc/Kexts/$ACCEL_BUNDLE"; do
            [ ! -e "$p" ] || printf 'LEGACY_REMOVE=%s\n' "$p"
        done
    fi
    while IFS= read -r p; do [ -n "$p" ] && printf 'LEGACY_REMOVE=%s\n' "$p"; done < <(legacy_present)
    printf 'AUTOMATIC_ACTIVATION=iokit-boot\n'
    printf 'CHANGES_TARGET=no\n'
    trap - EXIT
    rm -rf "$stage"
    exit 0
fi

prior_loaded_jobs=()
for d in $LEGACY_DAEMONS; do
    launch_job_loaded "$d" && prior_loaded_jobs+=("$d")
done

mkdir -p "$GARNET_BACKUPS_DIR"
backup=$(mktemp -d "$GARNET_BACKUPS_DIR/install.XXXXXXXX")
cp -p "$config" "$backup/config-before.plist"
[ ! -f "$aux" ] || cp -p "$aux" "$backup/AuxiliaryKernelExtensions.kc"
cp "$manifest" "$backup/build-manifest.txt"

rollback_targets=()
rollback_backups=()
rollback_dirs=()
rollback_mode_paths=()
rollback_mode_values=()
rollback_symlink_paths=()
rollback_symlink_prev=()
record_path() {  # path
    local path=$1 n
    [ ! -L "$path" ] || fail "Refusing symbolic-link managed path: $path"
    n=${#rollback_targets[@]}
    rollback_targets+=("$path")
    if [ -e "$path" ]; then
        mkdir -p "$backup/paths"
        rollback_backups+=("$backup/paths/$n-${path##*/}")
        cp -pR "$path" "$backup/paths/$n-${path##*/}"
    else
        rollback_backups+=("")
    fi
}
install_garnet_vulkan_symlink() {  # link_path target
    local link_path=$1 target=$2 prev=
    if [ -L "$link_path" ]; then
        if ! is_garnet_vulkan_symlink "$link_path"; then
            note "vulkan: preserving existing foreign symlink at $link_path"
            return 0
        fi
        prev=$(readlink "$link_path")
        rollback_symlink_paths+=("$link_path")
        rollback_symlink_prev+=("$prev")
        rm -f "$link_path"
        ln -s "$target" "$link_path"
        return 0
    elif [ -e "$link_path" ]; then
        note "vulkan: preserving existing non-Garnet file at $link_path"
        return 0
    fi
    ensure_dir "$(dirname "$link_path")"
    rollback_symlink_paths+=("$link_path")
    rollback_symlink_prev+=("")
    ln -s "$target" "$link_path"
}
ensure_dir() {  # path
    local path=$1 p
    local -a missing=()
    p=$path
    while [ ! -d "$p" ]; do
        missing+=("$p")
        [ "$p" != / ] || break
        p=$(dirname "$p")
    done
    mkdir -p "$path"
    # Bash 3.2 treats an empty array expansion as unset under nounset.
    if [ "${#missing[@]}" -gt 0 ]; then
        rollback_dirs+=("${missing[@]}")
        for p in "${missing[@]}"; do
            chmod 755 "$p"
        done
    fi
}
repair_private_install_dir() {
    local path=$1 mode
    [ ! -L "$path" ] || fail "Refusing symbolic-link directory: $path"
    mode=$(stat -c '%a' "$path" 2>/dev/null || stat -f '%Lp' "$path")
    if [ "$mode" = 700 ]; then
        rollback_mode_paths+=("$path")
        rollback_mode_values+=("$mode")
        chmod 755 "$path"
    fi
}
install_item() {  # source target
    local source=$1 target=$2
    [ ! -L "$target" ] || fail "Refusing symbolic-link target: $target"
    rm -rf "$target"
    cp -R "$source" "$target"
    chown -R root:wheel "$target"
    chmod -R go-w "$target"
}
install_file_atomic() {  # source target mode
    local source=$1 target=$2 mode=$3 tmp
    [ ! -L "$target" ] || fail "Refusing symbolic-link target: $target"
    [ ! -e "$target" ] || [ -f "$target" ] || fail "Refusing non-regular file target: $target"
    tmp="$target.garnet-next.$$"
    [ ! -e "$tmp" ] && [ ! -L "$tmp" ] || rm -f "$tmp"
    if ! cp "$source" "$tmp" || ! chown root:wheel "$tmp" || ! chmod "$mode" "$tmp"; then
        rm -f "$tmp"
        fail "Failed staging atomic file: $target"
    fi
    if [ -L "$target" ] || { [ -e "$target" ] && [ ! -f "$target" ]; } || ! mv -f "$tmp" "$target"; then
        rm -f "$tmp"
        fail "Failed atomically installing file: $target"
    fi
}

record_path "$oc/Kexts/$GARNET_BUNDLE"
record_path "$oc/Kexts/$HDAU_BUNDLE"
record_path "$oc/Kexts/$ACCEL_BUNDLE"
record_path "$oc/Kexts/$SMC_BUNDLE"
record_path "$oc/Kexts/RDNA4Bringup.kext"
record_path "$oc/Kexts/RDNA4FB.kext"
record_path "$oc/Kexts/Navi48Bringup.kext"
if [ "$install_mode" = bootkc ]; then
    record_path "$GARNET_SUPPORT_ROOT/firmware"
else
    record_path "$R/Library/Extensions/$GARNET_BUNDLE"
    record_path "$R/Library/Extensions/$HDAU_BUNDLE"
    record_path "$R/Library/Extensions/$ACCEL_BUNDLE"
fi
[ -z "$bootkc_stage_amfi_src" ] || record_path "$oc/Kexts/AMFIAnchor.kext"
[ -z "$bootkc_stage_inj_src" ] || record_path "$oc/Kexts/GarnetAnchorInjector.kext"
record_path "$R/Library/GPUBundles/$METAL_BUNDLE"
record_path "$R/Library/GPUBundles/$VADRIVER_BUNDLE"
record_path "$R/Library/GPUBundles/$ZINK_GL_BUNDLE"
if [ "$has_display_audio" -eq 1 ]; then
    record_path "$audio_dst"
fi
if [ "$has_opencl" -eq 1 ]; then
    record_path "$opencl_lib_dst"
    record_path "$opencl_icd_dst"
fi
[ "$has_clspv" -eq 0 ] || record_path "$clspv_dst"
if [ "$has_afmf" -eq 1 ]; then
    record_path "$afmf_lib_dst"
    record_path "$afmf_json_dst"
    if [ "$afmf_skip_usr_local_mirror" -eq 0 ]; then
        record_path "$afmf_usr_local_json_dst"
    fi
fi
for name in native-bundle-check mtlprobe-direct garnettest profile app-denylist.txt MANIFEST.txt; do
    record_path "$support/$name"
done
if [ -f "$work/recover-uninstall.sh" ] && [ ! -L "$work/recover-uninstall.sh" ]; then
    record_path "$support/recover-uninstall.sh"
fi
if [ "$has_recovery_plist" -eq 1 ]; then
    record_path "$R/Library/LaunchDaemons/com.garnet.recovery.plist"
fi
if [ "$has_garnetctl" -eq 1 ]; then
    record_path "$support/garnetctl"
fi
if [ "$has_shader_prewarm" -eq 1 ] || [ -e "$support/garnet-shader-prewarm" ]; then
    record_path "$support/garnet-shader-prewarm"
fi
if [ "$has_shader_prewarm" -eq 0 ] && [ -d "$GARNET_PSO_PREWARM_CACHE_DIR" ] && [ ! -L "$GARNET_PSO_PREWARM_CACHE_DIR" ]; then
    record_path "$GARNET_PSO_PREWARM_CACHE_DIR"
fi
if [ "$has_vulkan_radv" -eq 1 ]; then
    if [ ! -e "$GARNET_VULKAN_BUNDLE_PATH" ] && [ ! -L "$GARNET_VULKAN_BUNDLE_PATH" ]; then
        record_path "$GARNET_VULKAN_BUNDLE_PATH"
    fi
    record_path "$GARNET_SHARED_RADV_PATH"
    record_path "$GARNET_VULKAN_BUNDLE_PATH/Contents/Info.plist"
elif [ -d "$GARNET_VULKAN_BUNDLE_PATH" ] && [ ! -L "$GARNET_VULKAN_BUNDLE_PATH" ]; then
    record_path "$GARNET_VULKAN_BUNDLE_PATH"
fi
if [ "$has_vulkan_icd" -eq 1 ]; then
    record_path "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
    record_path "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist"
elif [ -f "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" ] && [ ! -L "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" ]; then
    record_path "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
fi
if [ "$has_vulkan_loader" -eq 1 ]; then
    record_path "$R/Library/Vulkan/lib/libvulkan.1.dylib"
fi
if [ "$has_vulkan_bridge" -eq 1 ]; then
    record_path "$R/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
fi
if [ "$has_opengl_gl" -eq 1 ] || [ "$has_zink_gl_bundle" -eq 1 ]; then
    record_path "$R/Library/Vulkan/gl"
    record_path "$R/Library/LaunchAgents/com.garnet.opengl-env.plist"
    record_path "$GARNET_SUPPORT_ROOT/opengl-routing.json"
fi
for path in "$GARNET_XLATE_DUMP_DIR" "$GARNET_SPV_CACHE_DIR" \
    "$GARNET_TRANSLATE_LOGS_DIR/translate.stdout" "$GARNET_TRANSLATE_LOGS_DIR/translate.stderr"; do
    record_path "$path"
done

rollback() {
    result=$?
    trap - EXIT
    if [ "$committed" -eq 0 ]; then
        [ "$result" -ne 0 ] || result=1
        set +e
        for ((j=${#rollback_targets[@]}-1; j>=0; j--)); do
            rm -rf "${rollback_targets[j]}"
            [ -z "${rollback_backups[j]}" ] || cp -pR "${rollback_backups[j]}" "${rollback_targets[j]}"
        done
        if [ "${#rollback_symlink_paths[@]}" -gt 0 ]; then
            for ((j=${#rollback_symlink_paths[@]}-1; j>=0; j--)); do
                rm -f "${rollback_symlink_paths[j]}"
                if [ -n "${rollback_symlink_prev[j]}" ]; then
                    ln -s "${rollback_symlink_prev[j]}" "${rollback_symlink_paths[j]}"
                fi
            done
        fi
        if [ "${#rollback_mode_paths[@]}" -gt 0 ]; then
            for ((j=${#rollback_mode_paths[@]}-1; j>=0; j--)); do
                chmod "${rollback_mode_values[j]}" "${rollback_mode_paths[j]}"
            done
        fi
        if [ -f "$backup/legacy-map.tsv" ]; then
            while IFS=$'\t' read -r original saved; do
                [ -n "$original" ] || continue
                rm -rf "$original"
                mkdir -p "${original%/*}"
                mv "$saved" "$original"
            done < "$backup/legacy-map.tsv"
        fi
        cp -p "$backup/config-before.plist" "$config"
        if [ "$install_mode" = auxkc ]; then
            if [ -f "$backup/AuxiliaryKernelExtensions.kc" ]; then
                cp -p "$backup/AuxiliaryKernelExtensions.kc" "$aux"
            else
                rm -f "$aux"
            fi
        fi
        if [ "${#prior_loaded_jobs[@]}" -gt 0 ]; then
            for d in "${prior_loaded_jobs[@]}"; do
                p="$R/Library/LaunchDaemons/$d.plist"
                if [ -f "$p" ] && ! launch_job_loaded "$d"; then
                    launchctl bootstrap system "$p" >/dev/null 2>&1 \
                        || note "rollback: could not reload $d from $p"
                fi
            done
        fi
        # Repeat rmdir passes so sibling subdirs (e.g. Library/Vulkan/{icd.d,lib,garnet-mvk-bridge})
        # are removed before their newly created parent (Library/Vulkan).
        local removed_any=1
        while [ "$removed_any" -eq 1 ]; do
            removed_any=0
            for ((j=0; j<${#rollback_dirs[@]}; j++)); do
                if [ -d "${rollback_dirs[j]}" ] && rmdir "${rollback_dirs[j]}" >/dev/null 2>&1; then
                    removed_any=1
                fi
            done
        done
        printf 'Installation failed (exit %s). ESP, config, boot-args, Aux KC and userspace restored. Backup: %s\n' \
            "$result" "$backup" >&2
    fi
    rm -rf "$stage"
    exit "$result"
}
check_gpubundles_sip_for_plan
committed=0
trap rollback EXIT

if [ "$efi_only" -eq 1 ]; then
    ensure_dir "$oc/Kexts"
    install_item "$bootkc_garnet_src" "$oc/Kexts/$GARNET_BUNDLE"
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        install_item "$bootkc_hdau_src" "$oc/Kexts/$HDAU_BUNDLE"
    fi
    install_item "$bootkc_accel_src" "$oc/Kexts/$ACCEL_BUNDLE"
    if [ "$has_smc" -eq 1 ]; then
        install_item "$smc_src" "$oc/Kexts/$SMC_BUNDLE"
    fi
    if [ "$bootkc_use_anchor" -eq 1 ]; then
        [ -z "$bootkc_stage_amfi_src" ] || install_item "$bootkc_stage_amfi_src" "$oc/Kexts/AMFIAnchor.kext"
        [ -z "$bootkc_stage_inj_src" ] || install_item "$bootkc_stage_inj_src" "$oc/Kexts/GarnetAnchorInjector.kext"
    fi
    cp "$next" "$oc/config-native-next.plist"
    mv "$oc/config-native-next.plist" "$config"
    validate_bootkc_kernel_config "$config" "$bootkc_use_anchor" "$bootkc_has_hdau"
    if command -v xattr >/dev/null 2>&1; then
        for qpath in \
            "$oc/Kexts/$GARNET_BUNDLE" \
            "$oc/Kexts/$HDAU_BUNDLE" \
            "$oc/Kexts/$ACCEL_BUNDLE" \
            "$oc/Kexts/$SMC_BUNDLE" \
            "$oc/Kexts/GarnetAnchorInjector.kext" \
            "$oc/Kexts/AMFIAnchor.kext"
        do
            if [ -n "$qpath" ] && [ -e "$qpath" ] && [ ! -L "$qpath" ]; then
                xattr -dr com.apple.quarantine "$qpath" 2>/dev/null || true
            fi
        done
    fi
    committed=1
    trap cleanup_stage EXIT
    note "bootkc-efi-only: updated verified $GARNET_BUNDLE and $ACCEL_BUNDLE in EFI/OC/Kexts/ (Data volume and /Library/GPUBundles untouched)"
    exit 0
fi

ensure_dir "$support"
ensure_dir "$GARNET_LOGS_DIR"
ensure_dir "$GARNET_TRANSLATE_LOGS_DIR"
ensure_dir "$R/Library/GPUBundles"
ensure_dir "$R/Library/LaunchDaemons"
ensure_dir "$oc/Kexts"
if [ "$install_mode" = bootkc ]; then
    [ "$bootkc_external_fw" -eq 0 ] || ensure_dir "$GARNET_SUPPORT_ROOT/firmware"
else
    ensure_dir "$R/Library/Extensions"
    ensure_dir "$R/Library/KernelCollections"
fi

if [ "$install_mode" = bootkc ]; then
    install_item "$bootkc_garnet_src" "$oc/Kexts/$GARNET_BUNDLE"
    if [ "$bootkc_has_hdau" -eq 1 ]; then
        install_item "$bootkc_hdau_src" "$oc/Kexts/$HDAU_BUNDLE"
    fi
    install_item "$bootkc_accel_src" "$oc/Kexts/$ACCEL_BUNDLE"
    if [ "$bootkc_external_fw" -eq 1 ]; then
        fw_dst="$GARNET_SUPPORT_ROOT/firmware"
        [ ! -L "$fw_dst" ] || fail "Refusing symbolic-link firmware target: $fw_dst"
        rm -rf "$fw_dst"
        mkdir -p "$fw_dst"
        for fw_file in "$bootkc_fw_dir"/*.bin "$bootkc_fw_dir/manifest.sha256"; do
            [ -f "$fw_file" ] || continue
            cp "$fw_file" "$fw_dst/$(basename "$fw_file")"
            chmod 644 "$fw_dst/$(basename "$fw_file")"
        done
        chown -R root:wheel "$fw_dst"
        chmod 755 "$fw_dst"
    fi
else
    install_item "$work/$GARNET_BUNDLE" "$R/Library/Extensions/$GARNET_BUNDLE"
    if [ "$has_hdau" -eq 1 ]; then
        install_item "$work/$HDAU_BUNDLE" "$R/Library/Extensions/$HDAU_BUNDLE"
    fi
    install_item "$accel_src" "$R/Library/Extensions/$ACCEL_BUNDLE"
fi
if [ "$has_smc" -eq 1 ]; then
    install_item "$smc_src" "$oc/Kexts/$SMC_BUNDLE"
fi
if [ "$bootkc_use_anchor" -eq 1 ]; then
    [ -z "$bootkc_stage_amfi_src" ] || install_item "$bootkc_stage_amfi_src" "$oc/Kexts/AMFIAnchor.kext"
    [ -z "$bootkc_stage_inj_src" ] || install_item "$bootkc_stage_inj_src" "$oc/Kexts/GarnetAnchorInjector.kext"
fi
install_gpubundle_inplace_or_replace "$extracted/$METAL_BUNDLE" "$R/Library/GPUBundles/$METAL_BUNDLE" "MacOS/GarnetMetal"
if [ ! -e "$extracted/$METAL_BUNDLE/Contents/Resources/libvulkan_radeon.dylib" ]; then
    rm -f "$R/Library/GPUBundles/$METAL_BUNDLE/Contents/Resources/libvulkan_radeon.dylib" \
          "$R/Library/GPUBundles/$METAL_BUNDLE/Contents/Resources/libgarnet_m2vrt.dylib"
fi
chmod 755 "$R/Library/GPUBundles" 2>/dev/null || :
if [ "$has_vulkan_radv" -eq 1 ]; then
    for vkdir in "$GARNET_VULKAN_BUNDLE_PATH" "$GARNET_VULKAN_BUNDLE_PATH/Contents" \
        "$GARNET_VULKAN_BUNDLE_PATH/Contents/Resources"; do
        [ ! -L "$vkdir" ] || fail "Refusing symbolic-link directory: $vkdir"
        ensure_dir "$vkdir"
        chown root:wheel "$vkdir"
        chmod 755 "$vkdir"
    done
    cat > "$stage/GarnetVulkan-Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key>
	<string>org.garnet.vulkan</string>
	<key>CFBundleName</key>
	<string>GarnetVulkan</string>
	<key>CFBundlePackageType</key>
	<string>BNDL</string>
</dict>
</plist>
PLIST
    install_file_atomic "$stage/GarnetVulkan-Info.plist" "$GARNET_VULKAN_BUNDLE_PATH/Contents/Info.plist" 644
    install_file_atomic "$vulkan_radv_src" "$GARNET_SHARED_RADV_PATH" 755
elif [ -d "$GARNET_VULKAN_BUNDLE_PATH" ] && [ ! -L "$GARNET_VULKAN_BUNDLE_PATH" ]; then
    vk_existing_id=$(bundle_value "$GARNET_VULKAN_BUNDLE_PATH" CFBundleIdentifier 2>/dev/null || :)
    if [ "$vk_existing_id" = "org.garnet.vulkan" ] && [ -z "$(find "$GARNET_VULKAN_BUNDLE_PATH" -type l -print)" ]; then
        rm -rf "$GARNET_VULKAN_BUNDLE_PATH"
        note "cleanup: removed standalone $GARNET_VULKAN_BUNDLE_PATH not present in target payload"
    fi
fi
if [ "$has_vadriver" -eq 1 ]; then
    va_dst="$R/Library/GPUBundles/$VADRIVER_BUNDLE"
    install_gpubundle_inplace_or_replace "$vadriver_src" "$va_dst" "MacOS/$VADRIVER_EXECUTABLE"
    # Enforce root:wheel and non-group/world-writable 0755/0644 modes for kernel MACF allowlist checks.
    if { [ -n "$R" ] && [ -z "${GARNET_CSRUTIL_BIN:-}" ] && [ -z "${GARNET_IOREG_BIN:-}" ]; } || sip_fs_protections_disabled; then
        chmod -R u=rwX,go=rX "$va_dst"
        chmod 755 "$va_dst"
    else
        chmod -R u=rwX,go=rX "$va_dst/Contents"
    fi
    chmod 755 "$va_dst/Contents" "$va_dst/Contents/MacOS" "$va_dst/Contents/MacOS/$VADRIVER_EXECUTABLE"
    [ ! -d "$va_dst/Contents/Resources" ] || chmod 755 "$va_dst/Contents/Resources"
    chmod 644 "$va_dst/Contents/Info.plist"
elif [ -e "$R/Library/GPUBundles/$VADRIVER_BUNDLE" ]; then
    rm -rf "$R/Library/GPUBundles/$VADRIVER_BUNDLE"
fi
if [ "$has_zink_gl_bundle" -eq 1 ]; then
    zink_dst="$R/Library/GPUBundles/$ZINK_GL_BUNDLE"
    install_gpubundle_inplace_or_replace "$zink_bundle_src" "$zink_dst" "MacOS/$ZINK_GL_EXECUTABLE"
    if { [ -n "$R" ] && [ -z "${GARNET_CSRUTIL_BIN:-}" ] && [ -z "${GARNET_IOREG_BIN:-}" ]; } || sip_fs_protections_disabled; then
        chmod -R u=rwX,go=rX "$zink_dst"
        chmod 755 "$zink_dst"
    else
        chmod -R u=rwX,go=rX "$zink_dst/Contents"
    fi
    chmod 755 "$zink_dst/Contents" "$zink_dst/Contents/MacOS" \
        "$zink_dst/Contents/MacOS/$ZINK_GL_EXECUTABLE" "$zink_dst/Contents/Resources"
    chmod 644 "$zink_dst/Contents/Info.plist"
    for zres in libEGL.1.dylib libGLESv2.2.dylib libglfw.3.dylib "$zink_bundle_gallium_lib"; do
        [ -f "$zink_dst/Contents/Resources/$zres" ] || continue
        chmod 755 "$zink_dst/Contents/Resources/$zres"
    done
elif [ -d "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" ] && [ ! -L "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" ]; then
    zink_existing_id=$(bundle_value "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" CFBundleIdentifier 2>/dev/null || :)
    if [ "$zink_existing_id" = "org.garnet.GarnetZinkGLDriver" ] && [ -z "$(find "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" -type l -print)" ]; then
        rm -rf "$R/Library/GPUBundles/$ZINK_GL_BUNDLE"
        note "cleanup: removed $ZINK_GL_BUNDLE not present in target payload"
    fi
fi
if [ "$has_display_audio" -eq 1 ]; then
    ensure_dir "${audio_dst%/*}"
    repair_private_install_dir "$R/Library/Audio"
    repair_private_install_dir "$R/Library/Audio/Plug-Ins"
    repair_private_install_dir "${audio_dst%/*}"
    install_item "$audio_src" "$audio_dst"
    chmod -R u=rwX,go=rX "$audio_dst"
    chmod 755 "$audio_dst/Contents/MacOS/GarnetDisplayAudio"
    chmod 644 "$audio_dst/Contents/Info.plist"
fi
if [ "$has_opencl" -eq 1 ]; then
    ensure_dir "${opencl_lib_dst%/*}"
    ensure_dir "${opencl_icd_dst%/*}"
    repair_private_install_dir "$R/usr/local"
    repair_private_install_dir "${opencl_lib_dst%/*}"
    repair_private_install_dir "$opencl_root_dir"
    repair_private_install_dir "${opencl_icd_dst%/*}"
    install_item "$opencl_src/libgarnetopencl.dylib" "$opencl_lib_dst"
    install_item "$opencl_src/garnet.icd" "$opencl_icd_dst"
    chmod 755 "$opencl_lib_dst"
    chmod 644 "$opencl_icd_dst"
fi
if [ "$has_clspv" -eq 1 ]; then
    ensure_dir "${clspv_dst%/*}"
    # The library refuses a compiler that anyone but root could replace.
    for dir in "$GARNET_SUPPORT_ROOT" "${clspv_dst%/*}"; do
        repair_private_install_dir "$dir"
        chown root:wheel "$dir"
        chmod go-w "$dir"
    done
    install_item "$opencl_src/clspv" "$clspv_dst"
    chmod 755 "$clspv_dst"
fi
if [ "$has_afmf" -eq 1 ]; then
    for afmf_parent in "$R/usr/local" "$R/usr/local/lib" "$R/Library/Vulkan" \
        "$R/Library/Vulkan/implicit_layer.d"; do
        [ ! -L "$afmf_parent" ] || fail "Refusing symbolic-link AFMF install directory: $afmf_parent"
    done
    ensure_dir "${afmf_lib_dst%/*}"
    ensure_dir "${afmf_json_dst%/*}"
    repair_private_install_dir "$R/usr/local"
    repair_private_install_dir "${afmf_lib_dst%/*}"
    repair_private_install_dir "$R/Library/Vulkan"
    repair_private_install_dir "${afmf_json_dst%/*}"
    install_file_atomic "$afmf_src/libgarnet_afmf_layer.dylib" "$afmf_lib_dst" 755
    install_file_atomic "$afmf_src/garnet_afmf_layer.json" "$afmf_json_dst" 644
    if [ "$afmf_skip_usr_local_mirror" -eq 0 ]; then
        for afmf_parent in "$R/usr/local/share" "$R/usr/local/share/vulkan" \
            "$R/usr/local/share/vulkan/implicit_layer.d"; do
            [ ! -L "$afmf_parent" ] || fail "Refusing symbolic-link AFMF install directory: $afmf_parent"
        done
        ensure_dir "${afmf_usr_local_json_dst%/*}"
        repair_private_install_dir "$R/usr/local/share"
        repair_private_install_dir "$R/usr/local/share/vulkan"
        repair_private_install_dir "${afmf_usr_local_json_dst%/*}"
        install_file_atomic "$afmf_src/garnet_afmf_layer.json" "$afmf_usr_local_json_dst" 644
    fi
fi
if [ "$install_mode" = auxkc ]; then
    chmod -R a+rX "$R/Library/Extensions/$GARNET_BUNDLE" "$R/Library/Extensions/$ACCEL_BUNDLE"
    if [ "$has_hdau" -eq 1 ]; then
        chmod -R a+rX "$R/Library/Extensions/$HDAU_BUNDLE"
    fi
fi
for name in native-bundle-check mtlprobe-direct garnettest; do
    install_item "$work/$name" "$support/$name"
done
if [ "$has_garnetctl" -eq 1 ]; then
    install_item "$work/garnetctl" "$support/garnetctl"
    chmod 755 "$support/garnetctl"
fi
if [ "$has_shader_prewarm" -eq 1 ]; then
    install_item "$work/garnet-shader-prewarm" "$support/garnet-shader-prewarm"
    chmod 755 "$support/garnet-shader-prewarm"
elif [ -f "$support/garnet-shader-prewarm" ] && [ ! -L "$support/garnet-shader-prewarm" ]; then
    rm -f "$support/garnet-shader-prewarm"
    note "cleanup: removed $support/garnet-shader-prewarm not present in target payload"
fi
if [ -f "$work/recover-uninstall.sh" ] && [ ! -L "$work/recover-uninstall.sh" ]; then
    install_item "$work/recover-uninstall.sh" "$support/recover-uninstall.sh"
    chmod 755 "$support/recover-uninstall.sh"
fi
if [ "$has_recovery_plist" -eq 1 ]; then
    install_item "$work/com.garnet.recovery.plist" "$R/Library/LaunchDaemons/com.garnet.recovery.plist"
    chmod 644 "$R/Library/LaunchDaemons/com.garnet.recovery.plist"
fi
printf '%s\n' "$profile" > "$stage/profile"
install_item "$stage/profile" "$support/profile"
install_item "$work/MANIFEST.txt" "$support/MANIFEST.txt"
chmod 644 "$support/profile" "$support/MANIFEST.txt"
# Idempotent v0.1.0 -> Garnet app-denylist.txt migration (runs BEFORE remove_legacy moves RDNA4/native).
if [ ! -e "$support/app-denylist.txt" ]; then
    if [ -L "$LEGACY_RDNA4_SUPPORT_DIR/app-denylist.txt" ]; then
        fail "Refusing symbolic-link legacy denylist: $LEGACY_RDNA4_SUPPORT_DIR/app-denylist.txt"
    elif [ -f "$LEGACY_RDNA4_SUPPORT_DIR/app-denylist.txt" ]; then
        cp -p "$LEGACY_RDNA4_SUPPORT_DIR/app-denylist.txt" "$support/app-denylist.txt"
        chown root:wheel "$support/app-denylist.txt"
        chmod 644 "$support/app-denylist.txt"
        note "migrated: $LEGACY_RDNA4_SUPPORT_DIR/app-denylist.txt -> $support/app-denylist.txt"
    elif [ -f "$work/default-app-denylist.txt" ] && [ ! -L "$work/default-app-denylist.txt" ]; then
        install_item "$work/default-app-denylist.txt" "$support/app-denylist.txt"
        chmod 644 "$support/app-denylist.txt"
    fi
fi
chmod -R a+rX "$R/Library/GPUBundles/$METAL_BUNDLE"
chmod 755 "${support%/*}" "$support" "$GARNET_LOGS_DIR" "$GARNET_TRANSLATE_LOGS_DIR" \
    "$support/native-bundle-check" \
    "$support/mtlprobe-direct" "$support/garnettest"

if [ "$install_mode" = bootkc ]; then
    rm -rf "$oc/Kexts/RDNA4Bringup.kext" \
        "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext"
else
    rm -rf "$oc/Kexts/RDNA4Bringup.kext" \
        "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext" \
        "$oc/Kexts/$GARNET_BUNDLE" "$oc/Kexts/$HDAU_BUNDLE" "$oc/Kexts/$ACCEL_BUNDLE"
fi

if [ "$has_vulkan_icd" -eq 1 ]; then
    ensure_dir "$R/Library/Vulkan/icd.d"
    ensure_dir "$R/Library/LaunchAgents"
    chmod 755 "$R/Library/Vulkan" "$R/Library/Vulkan/icd.d" "$R/Library/LaunchAgents"
    install_item "$vulkan_icd_src" "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
    chmod 644 "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
    install_garnet_vulkan_symlink "$R/usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json" \
        /Library/Vulkan/icd.d/radeon_icd.x86_64.json
    chmod 755 "$R/usr/local" "$R/usr/local/share" "$R/usr/local/share/vulkan" "$R/usr/local/share/vulkan/icd.d" 2>/dev/null || :
    write_vulkan_env_agent_plist "$stage/com.garnet.vulkan-env.plist" "$vulkan_agent_garnetctl"
    install_item "$stage/com.garnet.vulkan-env.plist" \
        "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist"
    chmod 644 "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist"
elif [ -f "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" ] && [ ! -L "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" ]; then
    if grep -Fq '/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib' "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" \
        || grep -Fq '/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib' "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"; then
        if [ -f "$GARNET_SHARED_RADV_PATH" ]; then
            sed 's|/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib|/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib|g' \
                "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" > "$stage/radeon_icd.x86_64.json"
            install_file_atomic "$stage/radeon_icd.x86_64.json" "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" 644
            note "vulkan: migrated existing radeon_icd.x86_64.json to standalone GarnetVulkan.bundle RADV"
        elif [ -f "$R/Library/GPUBundles/$METAL_BUNDLE/Contents/Resources/libvulkan_radeon.dylib" ]; then
            sed 's|/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib|/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib|g' \
                "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" > "$stage/radeon_icd.x86_64.json"
            install_file_atomic "$stage/radeon_icd.x86_64.json" "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" 644
            note "vulkan: migrated existing radeon_icd.x86_64.json back to bundled GarnetMetal.bundle RADV"
        else
            rm -f "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
            note "vulkan: removed stale Garnet-managed radeon_icd.x86_64.json with no target RADV library"
        fi
    fi
fi
if [ "$has_vulkan_loader" -eq 1 ]; then
    ensure_dir "$R/Library/Vulkan/lib"
    chmod 755 "$R/Library/Vulkan" "$R/Library/Vulkan/lib"
    install_item "$vulkan_loader_src" "$R/Library/Vulkan/lib/libvulkan.1.dylib"
    chmod 755 "$R/Library/Vulkan/lib/libvulkan.1.dylib"
    install_garnet_vulkan_symlink "$R/usr/local/lib/libvulkan.1.dylib" \
        /Library/Vulkan/lib/libvulkan.1.dylib
    install_garnet_vulkan_symlink "$R/usr/local/lib/libvulkan.dylib" \
        /Library/Vulkan/lib/libvulkan.1.dylib
    chmod 755 "$R/usr/local" "$R/usr/local/lib" 2>/dev/null || :
fi
if [ "$has_vulkan_bridge" -eq 1 ]; then
    ensure_dir "$R/Library/Vulkan/garnet-mvk-bridge"
    chmod 755 "$R/Library/Vulkan" "$R/Library/Vulkan/garnet-mvk-bridge"
    install_item "$vulkan_bridge_src" "$R/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
    chmod 755 "$R/Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib"
fi
if [ "$has_opengl_gl" -eq 1 ] || [ "$has_zink_gl_bundle" -eq 1 ]; then
    ensure_dir "$R/Library/Vulkan"
    ensure_dir "$R/Library/LaunchAgents"
    [ ! -L "$R/Library/Vulkan/gl" ] || fail "Refusing symbolic-link OpenGL runtime directory: $R/Library/Vulkan/gl"
    rm -rf "$R/Library/Vulkan/gl"
    mkdir -p "$R/Library/Vulkan/gl"
    chmod 755 "$R/Library/Vulkan" "$R/Library/Vulkan/gl" "$R/Library/LaunchAgents"
    if [ "$has_opengl_gl" -eq 1 ]; then
        for gl_lib in libEGL.1.dylib "$opengl_gallium_lib" libGLESv2.2.dylib libGLzink.dylib libglfw.3.dylib; do
            install_item "$opengl_gl_src/$gl_lib" "$R/Library/Vulkan/gl/$gl_lib"
            chmod 755 "$R/Library/Vulkan/gl/$gl_lib"
        done
        rm -f "$R/Library/Vulkan/gl/libEGL.dylib" "$R/Library/Vulkan/gl/libGLESv2.dylib" "$R/Library/Vulkan/gl/libglfw.dylib"
        ln -s libEGL.1.dylib "$R/Library/Vulkan/gl/libEGL.dylib"
        ln -s libGLESv2.2.dylib "$R/Library/Vulkan/gl/libGLESv2.dylib"
        ln -s libglfw.3.dylib "$R/Library/Vulkan/gl/libglfw.dylib"
        if [ "$has_opengl_test" -eq 1 ]; then
            install_item "$opengl_gl_src/garnet-gl-test" "$R/Library/Vulkan/gl/garnet-gl-test"
            chmod 755 "$R/Library/Vulkan/gl/garnet-gl-test"
        fi
        if [ "$has_opengl_win64" -eq 1 ]; then
            ensure_dir "$R/Library/Vulkan/gl/win64"
            chmod 755 "$R/Library/Vulkan/gl/win64"
            for wfile in opengl32.dll libgallium_wgl.dll MANIFEST.sha256; do
                install_item "$opengl_gl_src/win64/$wfile" "$R/Library/Vulkan/gl/win64/$wfile"
                chmod 644 "$R/Library/Vulkan/gl/win64/$wfile"
            done
        fi
    else
        # Compatibility symlinks into /Library/GPUBundles/GarnetZinkGLDriver.bundle
        ln -s "/Library/GPUBundles/$ZINK_GL_BUNDLE/Contents/MacOS/$ZINK_GL_EXECUTABLE" \
            "$R/Library/Vulkan/gl/libGLzink.dylib"
        for zres in libEGL.1.dylib libGLESv2.2.dylib libglfw.3.dylib "$zink_bundle_gallium_lib"; do
            ln -s "/Library/GPUBundles/$ZINK_GL_BUNDLE/Contents/Resources/$zres" \
                "$R/Library/Vulkan/gl/$zres"
        done
        ln -s libEGL.1.dylib "$R/Library/Vulkan/gl/libEGL.dylib"
        ln -s libGLESv2.2.dylib "$R/Library/Vulkan/gl/libGLESv2.dylib"
        ln -s libglfw.3.dylib "$R/Library/Vulkan/gl/libglfw.dylib"
    fi
    write_opengl_env_agent_plist "$stage/com.garnet.opengl-env.plist" "$vulkan_agent_garnetctl"
    install_item "$stage/com.garnet.opengl-env.plist" \
        "$R/Library/LaunchAgents/com.garnet.opengl-env.plist"
    chmod 644 "$R/Library/LaunchAgents/com.garnet.opengl-env.plist"
    if [ ! -e "$GARNET_SUPPORT_ROOT/opengl-routing.json" ]; then
        printf '{\n  "allowed": [],\n  "denied": [],\n  "enabled": true,\n  "globalLWJGLEnabled": false,\n  "mode": "whitelist",\n  "version": 2\n}\n' \
            > "$stage/opengl-routing.json"
        install_item "$stage/opengl-routing.json" "$GARNET_SUPPORT_ROOT/opengl-routing.json"
        chmod 644 "$GARNET_SUPPORT_ROOT/opengl-routing.json"
    fi
fi

if [ "$install_mode" = auxkc ]; then
    # The Aux KC is rebuilt only after Garnet and GarnetAccel (and optional GarnetHDAU) exist at their final paths.
    # Retired extensions are excluded; foreign extensions are carried forward.
    [ ! -L "$aux" ] || fail 'Aux KC must not be a symbolic link'
    aux_additions=("/Library/Extensions/$GARNET_BUNDLE")
    if [ "$has_hdau" -eq 1 ]; then
        aux_additions+=("/Library/Extensions/$HDAU_BUNDLE")
    fi
    aux_additions+=("/Library/Extensions/$ACCEL_BUNDLE")
    rebuild_aux "$stage" "$stage/AuxiliaryKernelExtensions.kc" "${aux_additions[@]}"
    validate_aux "$stage/AuxiliaryKernelExtensions.kc" "$stage" "$has_hdau"
    chown root:wheel "$stage/AuxiliaryKernelExtensions.kc"
    chmod 600 "$stage/AuxiliaryKernelExtensions.kc"
    [ ! -L "$aux.rdna4-next" ] || fail 'Aux KC staging path must not be a symbolic link'
    cp "$stage/AuxiliaryKernelExtensions.kc" "$aux.rdna4-next"
    mv "$aux.rdna4-next" "$aux"
    note "aux: rebuilt with $GARNET_BUNDLE and $ACCEL_BUNDLE; retired extensions excluded; foreign extensions preserved"
else
    if [ "$bootkc_external_fw" -eq 1 ]; then
        note "bootkc: staged verified $GARNET_BUNDLE and $ACCEL_BUNDLE in EFI/OC/Kexts/ and $bootkc_fw_count firmware blob(s); Aux KC untouched"
    else
        note "bootkc: staged verified $GARNET_BUNDLE and $ACCEL_BUNDLE in EFI/OC/Kexts/ (embedded firmware); Aux KC untouched"
    fi
fi

cp "$next" "$oc/config-native-next.plist"
mv "$oc/config-native-next.plist" "$config"
if [ "$install_mode" = bootkc ]; then
    validate_bootkc_kernel_config "$config" "$bootkc_use_anchor" "$bootkc_has_hdau"
else
    validate_kernel_config "$config" "$GARNET_BUNDLE"
fi

if [ "$install_mode" = auxkc ]; then
    remove_legacy "$backup"
else
    if [ -e "$R/Library/LaunchDaemons/com.garnet.native-translate.plist" ] || launch_job_loaded com.garnet.native-translate; then
        launchctl bootout system/com.garnet.native-translate >/dev/null 2>&1 || :
        note 'legacy: stopped com.garnet.native-translate'
    fi
    mkdir -p "$backup/legacy"
    for p in "$R/Library/LaunchDaemons/com.garnet.native-translate.plist" "$support/native-translate" \
        "$R"/private/tmp/garnet-translate* "$R"/private/var/tmp/garnet-translate*; do
        [ -e "$p" ] || [ -L "$p" ] || continue
        [ ! -L "$p" ] || continue
        dest="$backup/legacy/nt-${p##*/}"
        mv "$p" "$dest"
        printf '%s\t%s\n' "$p" "$dest" >> "$backup/legacy-map.tsv"
        note "legacy: moved $p -> $dest"
    done
fi

# Strip browser-applied com.apple.quarantine xattrs from installed outputs (never follows symlinks).
if command -v xattr >/dev/null 2>&1; then
    for qpath in \
        "$R/Library/GPUBundles/$METAL_BUNDLE" \
        "$R/Library/Extensions/$GARNET_BUNDLE" \
        "$R/Library/Extensions/$HDAU_BUNDLE" \
        "$R/Library/Extensions/$ACCEL_BUNDLE" \
        "$R/Library/GPUBundles/$VADRIVER_BUNDLE" \
        "$R/Library/GPUBundles/${ZINK_GL_BUNDLE:-GarnetZinkGLDriver.bundle}" \
        "$GARNET_VULKAN_BUNDLE_PATH" \
        "$audio_dst" \
        "$R/Library/Vulkan" \
        "$GARNET_SUPPORT_ROOT" \
        "$R/usr/local/lib/libgarnetopencl.dylib" \
        "$R/usr/local/lib/libgarnet_afmf_layer.dylib" \
        "$opencl_icd_dst" \
        "$oc/Kexts/$GARNET_BUNDLE" \
        "$oc/Kexts/$HDAU_BUNDLE" \
        "$oc/Kexts/$ACCEL_BUNDLE" \
        "$oc/Kexts/$SMC_BUNDLE" \
        "$oc/Kexts/GarnetPCIBarCompat.kext" \
        "$oc/Kexts/GarnetAnchorInjector.kext" \
        "$oc/Kexts/AMFIAnchor.kext"
    do
        if [ -n "$qpath" ] && [ -e "$qpath" ] && [ ! -L "$qpath" ]; then
            xattr -dr com.apple.quarantine "$qpath" 2>/dev/null || true
        fi
    done
    if [ "$afmf_skip_usr_local_mirror" -eq 0 ] \
        && [ -e "$afmf_usr_local_json_dst" ] \
        && [ ! -L "$afmf_usr_local_json_dst" ]; then
        xattr -d com.apple.quarantine "$afmf_usr_local_json_dst" 2>/dev/null || true
    fi
fi

ensure_dir "$GARNET_XLATE_DUMP_DIR"
ensure_dir "$GARNET_SPV_CACHE_DIR"
if [ ! -e "$extracted/$METAL_BUNDLE/Contents/Resources/libvulkan_radeon.dylib" ] && [ -d "$GARNET_SPV_CACHE_DIR" ] && [ ! -L "$GARNET_SPV_CACHE_DIR" ]; then
    find -P "$GARNET_SPV_CACHE_DIR" -mindepth 1 ! -type l -delete 2>/dev/null || :
fi
if [ "$has_shader_prewarm" -eq 1 ] || [ -n "${GARNET_SHADER_PREWARM_BIN:-}" ]; then
    ensure_dir "${GARNET_PSO_PREWARM_CACHE_DIR%/*}"
    ensure_dir "$GARNET_PSO_PREWARM_CACHE_DIR"
    chown root:wheel "${GARNET_PSO_PREWARM_CACHE_DIR%/*}" "$GARNET_PSO_PREWARM_CACHE_DIR"
    chmod 755 "${GARNET_PSO_PREWARM_CACHE_DIR%/*}" "$GARNET_PSO_PREWARM_CACHE_DIR"
elif [ -d "$GARNET_PSO_PREWARM_CACHE_DIR" ] && [ ! -L "$GARNET_PSO_PREWARM_CACHE_DIR" ] && [ -z "$(find "$GARNET_PSO_PREWARM_CACHE_DIR" -type l -print)" ]; then
    rm -rf "$GARNET_PSO_PREWARM_CACHE_DIR"
    rmdir "${GARNET_PSO_PREWARM_CACHE_DIR%/*}" 2>/dev/null || :
fi
chown root:wheel "$GARNET_XLATE_DUMP_DIR"; chmod 1777 "$GARNET_XLATE_DUMP_DIR"
chown -hR nobody:nobody "$GARNET_SPV_CACHE_DIR"; chmod 755 "$GARNET_SPV_CACHE_DIR"
for path in "$GARNET_TRANSLATE_LOGS_DIR/translate.stdout" "$GARNET_TRANSLATE_LOGS_DIR/translate.stderr"; do
    [ ! -L "$path" ] || fail "Refusing symbolic-link translator log: $path"
    touch "$path"; chown nobody:nobody "$path"; chmod 644 "$path"
done
sync
committed=1
trap - EXIT
rm -rf "$stage"
GARNET_WATCHDOG_KEY='6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog'
nvram_watchdog_count() {  # nvram_bin -> prints integer count (0 if absent/invalid)
    local nvram_bin=$1 raw val
    raw=$("$nvram_bin" "$GARNET_WATCHDOG_KEY" 2>/dev/null || :)
    [ -n "$raw" ] || { printf '0\n'; return 0; }
    case "$raw" in
        *$'\t'*) val=${raw#*$'\t'} ;;
        "${GARNET_WATCHDOG_KEY}"*) val=${raw#"$GARNET_WATCHDOG_KEY"} ;;
        *) val=$raw ;;
    esac
    val=$(printf '%s' "$val" | sed 's/%00//g; s/^[[:space:]]*//; s/[[:space:]]*$//')
    case "$val" in
        [0-9]|[0-9][0-9]) printf '%s\n' "$((10#$val))" ;;
        *) printf '0\n' ;;
    esac
}
arm_post_install_watchdog() {
    local nvram_bin=${GARNET_NVRAM_BIN:-} before_count after_count write_ok=0 parked_count
    if [ -n "$R" ] && [ -z "$nvram_bin" ]; then
        note "WARN: skipping one-shot boot watchdog NVRAM arming on test sysroot ($R)"
        return 0
    fi
    if [ -z "$nvram_bin" ]; then
        if [ -x /usr/sbin/nvram ]; then
            nvram_bin=/usr/sbin/nvram
        elif command -v nvram >/dev/null 2>&1; then
            nvram_bin=$(command -v nvram)
        else
            note "WARN: nvram tool unavailable; skipping one-shot boot watchdog arming (${GARNET_WATCHDOG_KEY}=1)"
            return 0
        fi
    fi
    before_count=$(nvram_watchdog_count "$nvram_bin")
    if "$nvram_bin" "${GARNET_WATCHDOG_KEY}=1" >/dev/null 2>&1; then
        write_ok=1
    fi
    after_count=$(nvram_watchdog_count "$nvram_bin")
    if [ "$write_ok" -eq 1 ] && [ "$after_count" -eq 1 ]; then
        note "watchdog: armed one-shot post-install watchdog (${GARNET_WATCHDOG_KEY}=1)"
    elif [ "$after_count" -ge 2 ] || [ "$before_count" -ge 2 ]; then
        parked_count=$after_count
        [ "$parked_count" -ge 2 ] || parked_count=$before_count
        printf 'ERROR: boot watchdog is still PARKED in NVRAM (%s=%s); run sudo garnetctl watchdog reset before rebooting or Garnet will stay paused.\n' \
            "$GARNET_WATCHDOG_KEY" "$parked_count" >&2
        note "ERROR: boot watchdog is still PARKED in NVRAM (${GARNET_WATCHDOG_KEY}=${parked_count}); run sudo garnetctl watchdog reset before rebooting or Garnet will stay paused"
    else
        note "WARN: failed to arm one-shot boot watchdog NVRAM (${GARNET_WATCHDOG_KEY}=1); continuing"
    fi
}
# Failures of the replaced install must not keep the new one parked.
clear_install_watchdog_strikes() {
    local dir="$R/Library/Application Support/Garnet"
    local file="$dir/.watchdog-unproven-strikes"
    if [ ! -L "$dir" ] && [ ! -L "$file" ] && [ -f "$file" ]; then
        rm -f "$file" || note "WARN: could not clear $file; run sudo garnetctl watchdog reset before rebooting"
    fi
}
run_post_install_shader_prewarm() {
    if [ "${GARNET_SKIP_SHADER_PREWARM:-0}" = "1" ]; then
        note "prewarm: skipped (GARNET_SKIP_SHADER_PREWARM=1)"
        return 0
    fi
    local prewarm_bin=${GARNET_SHADER_PREWARM_BIN:-}
    local target_dir=${GARNET_PSO_PREWARM_DIR:-$GARNET_PSO_PREWARM_CACHE_DIR}
    if [ -n "$R" ] && [ -z "$prewarm_bin" ]; then
        note "prewarm: skipped live GPU shader precompilation on test sysroot ($R)"
        return 0
    fi
    if [ -z "$prewarm_bin" ]; then
        if [ -x "$support/garnet-shader-prewarm" ] && [ ! -L "$support/garnet-shader-prewarm" ]; then
            prewarm_bin="$support/garnet-shader-prewarm"
        elif [ -x "$work/garnet-shader-prewarm" ] && [ ! -L "$work/garnet-shader-prewarm" ]; then
            prewarm_bin="$work/garnet-shader-prewarm"
        fi
    fi
    if [ -z "$prewarm_bin" ] || [ ! -x "$prewarm_bin" ] || [ -L "$prewarm_bin" ]; then
        note "prewarm: deferred (garnet-shader-prewarm tool unavailable; run garnetctl prewarm-shaders after reboot)"
        return 0
    fi
    local prewarm_out=""
    if prewarm_out=$( (umask 022 && exec "$prewarm_bin" --cache-dir "$target_dir") 2>&1 ); then
        [ -n "$prewarm_out" ] && note "prewarm: $prewarm_out"
    else
        note "WARN: shader precompilation did not complete (${prewarm_out:-exit non-zero}); continuing (run garnetctl prewarm-shaders after reboot)"
    fi
    if [ -d "$target_dir" ] && [ ! -L "$target_dir" ]; then
        chmod 0755 "$target_dir" 2>/dev/null || true
    fi
    if [ -d "$target_dir/grba-v4" ] && [ ! -L "$target_dir/grba-v4" ]; then
        find -P "$target_dir/grba-v4" \( -type d -o -type f \) -exec chmod a+rX {} + 2>/dev/null || true
    fi
    return 0
}
clear_legacy_downgrade_od_nvram() {
    [ "$has_shader_prewarm" -eq 0 ] && [ "$has_vulkan_radv" -eq 0 ] || return 0
    local nvram_bin=${GARNET_NVRAM_BIN:-}
    if [ -n "$R" ] && [ -z "$nvram_bin" ]; then
        return 0
    fi
    if [ -z "$nvram_bin" ]; then
        if [ -x /usr/sbin/nvram ]; then
            nvram_bin=/usr/sbin/nvram
        elif command -v nvram >/dev/null 2>&1; then
            nvram_bin=$(command -v nvram)
        else
            return 0
        fi
    fi
    "$nvram_bin" -d garnet-od-state >/dev/null 2>&1 || :
}
clear_install_watchdog_strikes
clear_legacy_downgrade_od_nvram
arm_post_install_watchdog
if [ "$has_shader_prewarm" -eq 1 ] || [ -n "${GARNET_SHADER_PREWARM_BIN:-}" ]; then
    run_post_install_shader_prewarm
fi
printf 'INSTALLED profile=%s mode=%s BACKUP=%s\nBOOT_ARGS=%s\n' "$profile" "$install_mode" "$backup" "$args"
if [ "$install_mode" = bootkc ]; then
    [ "$legacy_aux_advisory" -eq 0 ] || printf 'LEGACY_AUXKC_ADVISORY=remove /Library/Extensions/Garnet*.kext while SIP 0x0003 is active before flipping to 0x00000000\n'
    printf 'Reboot to apply Full SIP (0x00000000) BootKC OpenCore configuration.\n'
else
    printf 'Reboot to apply the EFI and Auxiliary KC.\n'
fi
