#!/bin/bash
# Remove this Garnet delivery and retired pre-Garnet artefacts.
#   sudo bash uninstall-native.sh [--check] [--legacy-only] ESP_MOUNT
# --check prints the plan and changes nothing. --legacy-only removes only the
# retired components and keeps the current Garnet install.
# Garnet.kext and GarnetAccel.kext are removed from the Aux KC (/Library/Extensions)
# while every foreign extension is preserved (any residual ESP Garnet.kext is also
# removed). Removed files are moved into a timestamped backup so a failure can
# restore ESP, config, boot-args, Aux KC and userspace state.
set -euo pipefail
umask 077
usage() { printf 'Usage: sudo bash uninstall-native.sh [--check] [--legacy-only] ESP_MOUNT\n'; }
check=0
legacy_only=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --help) usage; exit 0;;
        --check) check=1; shift;;
        --legacy-only) legacy_only=1; shift;;
        --*) usage >&2; exit 2;;
        *) break;;
    esac
done
[ "$#" -eq 1 ] || { usage >&2; exit 2; }
work=$(cd "$(dirname "$0")" && pwd)
. "$work/deploy-common.sh"
[ "$(uname -s)" = Darwin ] || fail 'Run in installed macOS'
[ "$(id -u)" -eq 0 ] || fail 'Run with sudo'
vmm=0
case " $(sysctl -n machdep.cpu.features 2>/dev/null || :) " in *' VMM '*) vmm=1;; esac
[ "$check" -eq 1 ] || [ "$vmm" -eq 0 ] || fail 'Actual uninstall in a VM is disabled; use --check'

esp=$(cd "$1" && pwd -P)
oc="$esp/EFI/OC"
config="$oc/config.plist"
[ -f "$config" ] && [ ! -L "$config" ] || fail 'Expected an OpenCore ESP'
refuse_vaulted_opencore "$oc"
plutil -lint "$config" >/dev/null

has_gpubundles_target=0
if [ "$legacy_only" -eq 0 ]; then
    for gpb in \
        "$R/Library/GPUBundles/$METAL_BUNDLE" \
        "$R/Library/GPUBundles/$VADRIVER_BUNDLE" \
        "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" \
        "$GARNET_VULKAN_BUNDLE_PATH" \
        "$R/Library/GPUBundles/GarnetOpenCL.dylib" \
        "$R/Library/GPUBundles/GarnetMediaExtension.appex"; do
        [ ! -e "$gpb" ] && [ ! -L "$gpb" ] || has_gpubundles_target=1
    done
fi
for gpb in \
    "$R/Library/GPUBundles/Navi48Metal.bundle" \
    "$R/Library/GPUBundles/RDNA4Metal.bundle"; do
    [ ! -e "$gpb" ] && [ ! -L "$gpb" ] || has_gpubundles_target=1
done
if [ "$has_gpubundles_target" -eq 1 ]; then
    require_gpubundles_sip_writable uninstall
fi

if [ "$check" -eq 1 ]; then
    stage=$(mktemp -d "${TMPDIR:-/tmp}/rdna4-uninstall-check.XXXXXXXX")
else
    mkdir -p "$R/private/tmp"
    stage=$(mktemp -d "$R/private/tmp/rdna4-uninstall.XXXXXXXX")
fi
cleanup_stage() { rm -rf "$stage"; }
trap cleanup_stage EXIT

managed_bundle() {  # path, id, executable, label
    [ -e "$1" ] || [ -L "$1" ] || return 0
    verify_bundle_identity "$1" "$2" "$3" "$4"
}
managed_bundle "$oc/Kexts/$GARNET_BUNDLE" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" \
    'residual ESP Garnet'
managed_bundle "$oc/Kexts/$HDAU_BUNDLE" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" \
    'ESP GarnetHDAU'
managed_bundle "$oc/Kexts/$ACCEL_BUNDLE" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" \
    'ESP GarnetAccel'
managed_bundle "$oc/Kexts/$SMC_BUNDLE" "$SMC_BUNDLE_ID" "$SMC_EXECUTABLE" \
    'ESP SMCGarnetGPU'
managed_bundle "$R/Library/Extensions/$GARNET_BUNDLE" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" \
    'Library Garnet'
managed_bundle "$R/Library/Extensions/$HDAU_BUNDLE" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" \
    'Library GarnetHDAU'
managed_bundle "$R/Library/Extensions/$ACCEL_BUNDLE" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" \
    'Library GarnetAccel'
managed_bundle "$R/Library/GPUBundles/$METAL_BUNDLE" "$METAL_BUNDLE_ID" GarnetMetal \
    'Library GarnetMetal'
managed_bundle "$R/Library/GPUBundles/$VADRIVER_BUNDLE" "$VADRIVER_BUNDLE_ID" "$VADRIVER_EXECUTABLE" \
    'Library GarnetVADriver'
managed_bundle "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" "$ZINK_GL_BUNDLE_ID" "$ZINK_GL_EXECUTABLE" \
    'Library GarnetZinkGLDriver'
managed_bundle "$oc/Kexts/RDNA4Bringup.kext" com.rdna4.bringup RDNA4Bringup \
    'legacy ESP RDNA4Bringup'
managed_bundle "$oc/Kexts/RDNA4FB.kext" com.hackintosh.RDNA4FB RDNA4FB \
    'legacy ESP RDNA4FB'
managed_bundle "$oc/Kexts/Navi48Bringup.kext" com.navi48.bringup Navi48Bringup \
    'legacy ESP Navi48Bringup'
verify_legacy_bundles

current_paths() {
    if [ "$legacy_only" -eq 1 ]; then
        printf '%s\n' "$oc/Kexts/RDNA4Bringup.kext" \
            "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext"
        return 0
    fi
    printf '%s\n' \
        "$R/Library/Extensions/$ACCEL_BUNDLE" \
        "$R/Library/Extensions/$HDAU_BUNDLE" \
        "$R/Library/Extensions/$GARNET_BUNDLE" \
        "$R/Library/GPUBundles/$METAL_BUNDLE" \
        "$R/Library/GPUBundles/$VADRIVER_BUNDLE" \
        "$R/Library/GPUBundles/$ZINK_GL_BUNDLE" \
        "$GARNET_VULKAN_BUNDLE_PATH" \
        "$R/Library/GPUBundles/GarnetOpenCL.dylib" \
        "$R/Library/GPUBundles/GarnetMediaExtension.appex" \
        "$R/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver" \
        "$R/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver" \
        "$R/usr/local/lib/libgarnetopencl.dylib" \
        "$R/usr/local/lib/GarnetOpenCL.dylib" \
        "$R/etc/OpenCL/vendors/garnet.icd" \
        "$GARNET_SUPPORT_ROOT/GarnetMediaExtension.appex" \
        "$GARNET_SUPPORT_ROOT/GarnetVideoDecoder.appex" \
        "$GARNET_SUPPORT_ROOT/firmware" \
        "$GARNET_SUPPORT_ROOT/bin" \
        "$GARNET_SUPPORT_ROOT/vulkan" \
        "$support/native-bundle-check" \
        "$support/mtlprobe-direct" "$support/garnettest" "$support/profile" "$support/MANIFEST.txt" \
        "$support/garnetctl" \
        "$support/garnet-shader-prewarm" \
        "$GARNET_PSO_PREWARM_CACHE_DIR" \
        "$R/Library/LaunchDaemons/com.garnet.recovery.plist" \
        "$R/Library/LaunchDaemons/org.garnet.cache-janitor.plist" \
        "$R/Library/LaunchAgents/org.garnet.cache-janitor.plist" \
        "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist" \
        "$R/Library/LaunchAgents/com.garnet.opengl-env.plist" \
        "$GARNET_SUPPORT_ROOT/vulkan-routing.json" \
        "$GARNET_SUPPORT_ROOT/opengl-routing.json" \
        "$R/usr/local/bin/radv-app" \
        "$R/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json" \
        "$R/usr/local/share/vulkan/implicit_layer.d/VkLayer_garnet_afmf.json" \
        "$R/usr/local/lib/libgarnet_afmf_layer.dylib" \
        "$R/usr/local/lib/libVkLayer_garnet_afmf.dylib" \
        "$R/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json" \
        "$R/Library/Vulkan/implicit_layer.d/VkLayer_garnet_afmf.json" \
        "$R/Library/Vulkan/lib/libgarnet_afmf_layer.dylib" \
        "$R/Library/Vulkan/icd.d/radeon_icd.x86_64.json" \
        "$R/Library/Vulkan/lib/libvulkan.1.dylib" \
        "$R/Library/Vulkan/garnet-mvk-bridge" \
        "$R/Library/Vulkan/garnet-cxroot" \
        "$R/Library/Vulkan/gl" \
        "$oc/Kexts/$GARNET_BUNDLE" \
        "$oc/Kexts/$HDAU_BUNDLE" \
        "$oc/Kexts/$ACCEL_BUNDLE" \
        "$oc/Kexts/$SMC_BUNDLE" \
        "$oc/Kexts/RDNA4Bringup.kext" \
        "$oc/Kexts/RDNA4FB.kext" "$oc/Kexts/Navi48Bringup.kext"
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

vulkan_usr_local_links() {
    printf '%s\n' \
        "$R/usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json" \
        "$R/usr/local/lib/libvulkan.1.dylib" \
        "$R/usr/local/lib/libvulkan.dylib"
}

next="$stage/config-next.plist"
cp "$config" "$next"
if [ "$legacy_only" -eq 1 ]; then
    kernel_delete_bundle "$next" RDNA4FB.kext || fail 'Cannot remove RDNA4FB.kext'
    kernel_delete_bundle "$next" Navi48FB.kext || fail 'Cannot remove Navi48FB.kext'
    kernel_disable_bundle "$next" RDNA4Bringup.kext || fail 'Cannot disable RDNA4Bringup.kext'
    kernel_disable_bundle "$next" RDNA4Accel.kext || fail 'Cannot disable RDNA4Accel.kext'
    kernel_disable_bundle "$next" Navi48Bringup.kext || fail 'Cannot disable Navi48Bringup.kext'
    kernel_disable_bundle "$next" Navi48Accel.kext || fail 'Cannot disable Navi48Accel.kext'
else
    kernel_delete_bundle "$next" "$GARNET_BUNDLE" || fail "Cannot remove $GARNET_BUNDLE"
    kernel_delete_bundle "$next" "$HDAU_BUNDLE" || fail "Cannot remove $HDAU_BUNDLE"
    kernel_delete_bundle "$next" "$SMC_BUNDLE" || fail "Cannot remove $SMC_BUNDLE"
    kernel_delete_bundle "$next" RDNA4FB.kext || fail 'Cannot remove RDNA4FB.kext'
    kernel_delete_bundle "$next" Navi48FB.kext || fail 'Cannot remove Navi48FB.kext'
    kernel_disable_bundle "$next" "$ACCEL_BUNDLE" || fail "Cannot disable $ACCEL_BUNDLE"
    kernel_disable_bundle "$next" RDNA4Bringup.kext || fail 'Cannot disable RDNA4Bringup.kext'
    kernel_disable_bundle "$next" RDNA4Accel.kext || fail 'Cannot disable RDNA4Accel.kext'
    kernel_disable_bundle "$next" Navi48Bringup.kext || fail 'Cannot disable Navi48Bringup.kext'
    kernel_disable_bundle "$next" Navi48Accel.kext || fail 'Cannot disable Navi48Accel.kext'
fi
oc_extra_kexts=()
if [ "$legacy_only" -eq 0 ]; then
    oc_add_list=$(kernel_add_list "$next" 2>/dev/null || :)
    for extra_kext in GarnetPCIBarCompat.kext GarnetAnchorInjector.kext AMFIAnchor.kext; do
        while IFS=$'\t' read -r _i _b _e; do
            if [ "${_b##*/}" = "$extra_kext" ]; then
                oc_extra_kexts+=("$extra_kext")
                break
            fi
        done <<< "$oc_add_list"
    done
fi
old_args=$($buddy -c "Print :NVRAM:Add:$guid:boot-args" "$next" 2>/dev/null) || old_args=
if [ "$legacy_only" -eq 1 ]; then
    args=$(migrate_args "$old_args")
else
    args=$(strip_args "$old_args")
fi
[ -z "$old_args" ] || $buddy -c "Set :NVRAM:Add:$guid:boot-args $args" "$next"
plutil -lint "$next" >/dev/null

if [ "$check" -eq 1 ]; then
    printf 'UNINSTALL PLAN legacy_only=%s ESP=%s\nBOOT_ARGS=%s\n' "$legacy_only" "$esp" "$args"
    current_paths | while IFS= read -r p; do [ ! -e "$p" ] || printf 'REMOVE=%s\n' "$p"; done
    for d in com.garnet.native-translate com.garnet.recovery; do
        p="$R/Library/LaunchDaemons/$d.plist"
        [ ! -e "$p" ] || printf 'STOP=%s\n' "$d"
    done
    if [ "$legacy_only" -eq 0 ]; then
        if [ -e "$R/Library/LaunchAgents/com.garnet.vulkan-env.plist" ]; then
            printf 'STOP_AGENT=com.garnet.vulkan-env\n'
        fi
        if [ -e "$R/Library/LaunchAgents/com.garnet.opengl-env.plist" ]; then
            printf 'STOP_AGENT=com.garnet.opengl-env\n'
        fi
        while IFS= read -r vlink; do
            if is_garnet_vulkan_symlink "$vlink"; then
                printf 'REMOVE_VULKAN_SYMLINK=%s\n' "$vlink"
            elif [ -e "$vlink" ] || [ -L "$vlink" ]; then
                printf 'PRESERVE_FOREIGN_VULKAN=%s\n' "$vlink"
            fi
        done < <(vulkan_usr_local_links)
    fi
    [ "$legacy_only" -eq 1 ] || printf 'KERNEL_REMOVE=%s\nKERNEL_DISABLE=%s\n' "$GARNET_BUNDLE" "$ACCEL_BUNDLE"
    if [ "${#oc_extra_kexts[@]}" -gt 0 ]; then
        printf 'OC_REMAINING_KEXTS=%s\n' "${oc_extra_kexts[*]}"
        printf 'WARN: OpenCore config still references %s; run `garnetctl restore-oc --config %s` to restore baseline or strip entries safely.\n' \
            "${oc_extra_kexts[*]}" "$config"
    fi
    printf 'AUX_REBUILD=preserve-foreign remove='
    if [ "$legacy_only" -eq 1 ]; then printf 'retired-RDNA4-and-Navi48\n'; else printf 'managed-Garnet-and-retired\n'; fi
    while IFS= read -r p; do [ -n "$p" ] && printf 'LEGACY_REMOVE=%s\n' "$p"; done < <(legacy_present)
    printf 'CHANGES_TARGET=no\n'
    trap - EXIT
    rm -rf "$stage"
    exit 0
fi

prior_loaded_jobs=()
for d in $LEGACY_DAEMONS com.garnet.recovery; do
    launch_job_loaded "$d" && prior_loaded_jobs+=("$d")
done

mkdir -p "$GARNET_BACKUPS_DIR"
backup=$(mktemp -d "$GARNET_BACKUPS_DIR/uninstall.XXXXXXXX")
cp -p "$config" "$backup/config-before.plist"
[ ! -f "$aux" ] || cp -p "$aux" "$backup/AuxiliaryKernelExtensions.kc"
removed_map="$backup/removed.tsv"
: > "$removed_map"
remove_item() {  # path
    local path=$1 n dest
    [ -e "$path" ] || [ -L "$path" ] || return 0
    [ ! -L "$path" ] || fail "Refusing symbolic-link managed path: $path"
    n=$(wc -l < "$removed_map" | tr -d ' ')
    dest="$backup/items/$n-${path##*/}"
    mkdir -p "${dest%/*}"
    printf '%s\t%s\n' "$path" "$dest" >> "$removed_map"
    mv "$path" "$dest"
    note "removed: $path -> $dest"
}

# Inspect Aux KC and /Library/Extensions first. On Full SIP BootKC installs where no Garnet or
# retired kext is present in the Aux KC or /Library/Extensions, skip Aux KC mutation completely
# so uninstall never invokes kmutil create under Full SIP.
aux_needs_mutation=0
rc=0
if [ -f "$aux" ]; then
    [ ! -L "$aux" ] || fail 'Aux KC must not be a symbolic link'
    saved_aux_ours=$AUX_OURS
    [ "$legacy_only" -eq 0 ] || AUX_OURS='com.rdna4.accelprobe com.hackintosh.RDNA4FB com.rdna4.bringup com.navi48.accelprobe com.navi48.bringup'
    aux_list "$aux" "$stage/aux-inspect.plist" > "$stage/aux-inspect.tsv" \
        || fail "Aux KC inspect failed; nothing else was changed. Backup: $backup"
    while IFS=$'\t' read -r aid _apath; do
        [ -n "$aid" ] || continue
        for o in $AUX_OURS; do
            if [ "$aid" = "$o" ]; then
                aux_needs_mutation=1
                break 2
            fi
        done
    done < "$stage/aux-inspect.tsv"
    if [ "$aux_needs_mutation" -eq 0 ]; then
        if [ "$legacy_only" -eq 0 ]; then
            for kp in "$R/Library/Extensions/$GARNET_BUNDLE" "$R/Library/Extensions/$HDAU_BUNDLE" "$R/Library/Extensions/$ACCEL_BUNDLE"; do
                [ ! -e "$kp" ] && [ ! -L "$kp" ] || aux_needs_mutation=1
            done
        fi
        for kp in \
            "$R/Library/Extensions/RDNA4Accel.kext" \
            "$R/Library/Extensions/RDNA4Bringup.kext" \
            "$R/Library/Extensions/RDNA4FB.kext" \
            "$R/Library/Extensions/Navi48Accel.kext" \
            "$R/Library/Extensions/Navi48Bringup.kext" \
            "$R/Library/Extensions/Navi48FB.kext"; do
            [ ! -e "$kp" ] && [ ! -L "$kp" ] || aux_needs_mutation=1
        done
    fi
    if [ "$aux_needs_mutation" -eq 1 ]; then
        # Rebuild before moving GarnetAccel.kext: kmutil needs the source path. Nothing
        # in the target has changed yet, so a rebuild failure leaves the system intact.
        rebuild_aux "$stage" "$stage/aux.kc" || rc=$?
        AUX_OURS=$saved_aux_ours
        case "$rc" in
            0) ;;
            2) ;;
            *) fail "Aux KC rebuild failed ($rc); nothing else was changed. Backup: $backup";;
        esac
    else
        AUX_OURS=$saved_aux_ours
        note 'aux: no Garnet or retired extensions present; skipped Aux KC mutation'
    fi
fi

committed=0
rollback() {
    result=$?
    trap - EXIT
    if [ "$committed" -eq 0 ]; then
        [ "$result" -ne 0 ] || result=1
        set +e
        if [ -f "$removed_map" ]; then
            while IFS=$'\t' read -r original saved; do
                [ -n "$original" ] || continue
                mkdir -p "${original%/*}"
                mv "$saved" "$original"
            done < "$removed_map"
        fi
        if [ -f "$backup/vulkan-symlinks.tsv" ]; then
            while IFS=$'\t' read -r link_path link_target; do
                [ -n "$link_path" ] || continue
                mkdir -p "${link_path%/*}"
                rm -f "$link_path"
                ln -s "$link_target" "$link_path"
            done < "$backup/vulkan-symlinks.tsv"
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
        if [ -f "$backup/AuxiliaryKernelExtensions.kc" ]; then
            cp -p "$backup/AuxiliaryKernelExtensions.kc" "$aux"
        else
            rm -f "$aux"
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
        printf 'Uninstall failed (exit %s). ESP, config, boot-args, Aux KC and userspace restored. Backup: %s\n' \
            "$result" "$backup" >&2
    fi
    rm -rf "$stage"
    exit "$result"
}
trap rollback EXIT

if [ -f "$aux" ] && [ "$aux_needs_mutation" -eq 1 ]; then
    if [ "$rc" -eq 0 ]; then
        [ ! -L "$aux.rdna4-next" ] || fail 'Aux KC staging path must not be a symbolic link'
        cp "$stage/aux.kc" "$aux.rdna4-next"
        chown root:wheel "$aux.rdna4-next"; chmod 600 "$aux.rdna4-next"
        mv "$aux.rdna4-next" "$aux"
        note 'aux: rebuilt, foreign extensions preserved'
    else
        rm -f "$aux"
        note 'aux: no extension left, removed (backup kept)'
    fi
fi

strip_garnet_java_tool_options() {  # $1 raw JAVA_TOOL_OPTIONS -> stdout cleaned (empty if nothing left)
    local raw=$1 len=${#1} i=0 ch quote= tok= kept=
    while [ "$i" -le "$len" ]; do
        if [ "$i" -lt "$len" ]; then
            ch=${raw:$i:1}
        else
            ch=' '
        fi
        if [ -n "$quote" ]; then
            tok="$tok$ch"
            [ "$ch" != "$quote" ] || quote=
        else
            case "$ch" in
                '"'|"'")
                    quote=$ch
                    tok="$tok$ch"
                    ;;
                ' '|$'\t'|$'\n'|$'\r')
                    if [ -n "$tok" ]; then
                        case "$tok" in
                            -Dorg.lwjgl.opengl.contextAPI=EGL|\
                            -Dorg.lwjgl.egl.libname=/Library/Vulkan/gl/libEGL.1.dylib|\
                            -Dorg.lwjgl.opengl.libname=/Library/Vulkan/gl/libGLzink.dylib|\
                            -Dorg.lwjgl.glfw.libname=/Library/Vulkan/gl/libglfw.3.dylib|\
                            -Dorg.lwjgl.egl.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/Resources/libEGL.1.dylib|\
                            -Dorg.lwjgl.opengl.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver|\
                            -Dorg.lwjgl.glfw.libname=/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/Resources/libglfw.3.dylib)
                                ;;
                            *)
                                kept="${kept:+$kept }$tok"
                                ;;
                        esac
                        tok=
                    fi
                    ;;
                *)
                    tok="$tok$ch"
                    ;;
            esac
        fi
        i=$((i + 1))
    done
    if [ -n "$tok" ]; then
        kept="${kept:+$kept }$tok"
    fi
    printf '%s' "$kept"
}

restore_managed_bottle_opengl32() {
    local user_home bottle_dir sys32_dir bak gl32 wgl
    for user_home in "$R"/Users/*; do
        [ -d "$user_home" ] && [ ! -L "$user_home" ] || continue
        for bottle_dir in \
            "$user_home/Library/Application Support/CrossOver/Bottles"/* \
            "$user_home/Library/Application Support/Sikarugir/Bottles"/* \
            "$user_home/Applications/Sikarugir"/* \
            "$user_home/Applications/Kegworks"/* \
            "$user_home/Library/Containers/com.isaacmarovitz.Whisky/Bottles"/*; do
            [ -d "$bottle_dir" ] && [ ! -L "$bottle_dir" ] || continue
            [ -f "$bottle_dir/.garnet-vulkan-state.json" ] && [ ! -L "$bottle_dir/.garnet-vulkan-state.json" ] || continue
            for sys32_dir in "$bottle_dir/drive_c/windows/system32" "$bottle_dir/Contents/SharedSupport/prefix/drive_c/windows/system32"; do
                [ -d "$sys32_dir" ] && [ ! -L "$sys32_dir" ] || continue
                bak="$sys32_dir/opengl32.dll.garnet-orig"
                gl32="$sys32_dir/opengl32.dll"
                wgl="$sys32_dir/libgallium_wgl.dll"
                if [ -f "$bak" ] && [ ! -L "$bak" ] && [ ! -L "$gl32" ]; then
                    mv "$bak" "$gl32"
                    note "restored bottle opengl32.dll: $gl32"
                elif [ -f "$wgl" ] && [ ! -L "$wgl" ] && [ -f "$gl32" ] && [ ! -L "$gl32" ]; then
                    rm -f "$gl32"
                    note "removed Garnet bottle opengl32.dll: $gl32"
                fi
                if [ -f "$wgl" ] && [ ! -L "$wgl" ]; then
                    rm -f "$wgl"
                    note "removed Garnet bottle libgallium_wgl.dll: $wgl"
                fi
            done
        done
    done
}

remove_user_cache_janitor_plists() {
    local user_home lib_dir agents_dir plist
    for user_home in "$R"/Users/*; do
        [ -d "$user_home" ] && [ ! -L "$user_home" ] || continue
        lib_dir="$user_home/Library"
        agents_dir="$lib_dir/LaunchAgents"
        plist="$agents_dir/org.garnet.cache-janitor.plist"
        [ -d "$lib_dir" ] && [ ! -L "$lib_dir" ] || continue
        [ -d "$agents_dir" ] && [ ! -L "$agents_dir" ] || continue
        if [ -L "$plist" ]; then
            note "skipped symbolic link user LaunchAgent: $plist"
            continue
        fi
        if [ -f "$plist" ]; then
            rm -f "$plist"
            note "removed user LaunchAgent: $plist"
        fi
    done
}

if [ "$legacy_only" -eq 0 ]; then
    for d in com.garnet.native-translate; do
        launch_job_loaded "$d" && launchctl bootout "system/$d" >/dev/null 2>&1 || :
    done
    if [ "${GARNET_RECOVERY_DAEMON:-0}" != 1 ]; then
        launch_job_loaded com.garnet.recovery && launchctl bootout system/com.garnet.recovery >/dev/null 2>&1 || :
    fi
    gui_uid=${SUDO_UID:-}
    if [ -z "$gui_uid" ] || [ "$gui_uid" = 0 ]; then
        if [ -z "$R" ] && [ -e /dev/console ]; then
            gui_uid=$(stat -f '%u' /dev/console 2>/dev/null || :)
        fi
    fi
    if [ -n "$gui_uid" ] && [ "$gui_uid" != 0 ]; then
        launchctl bootout "gui/$gui_uid/com.garnet.vulkan-env" >/dev/null 2>&1 || :
        launchctl bootout "gui/$gui_uid/com.garnet.opengl-env" >/dev/null 2>&1 || :
        launchctl bootout "gui/$gui_uid/org.garnet.cache-janitor" >/dev/null 2>&1 || :
        for vvar in VK_DRIVER_FILES VK_ICD_FILENAMES LIBVULKAN_PATH GARNET_WSI_PRESENT_MODE GARNET_GL_ZINK; do
            launchctl asuser "$gui_uid" /bin/launchctl unsetenv "$vvar" >/dev/null 2>&1 || :
        done
        gui_jto=$(launchctl asuser "$gui_uid" /bin/launchctl getenv JAVA_TOOL_OPTIONS 2>/dev/null || :)
        if [ -n "$gui_jto" ]; then
            cleaned_gui_jto=$(strip_garnet_java_tool_options "$gui_jto")
            if [ -z "$cleaned_gui_jto" ]; then
                launchctl asuser "$gui_uid" /bin/launchctl unsetenv JAVA_TOOL_OPTIONS >/dev/null 2>&1 || :
            elif [ "$cleaned_gui_jto" != "$gui_jto" ]; then
                launchctl asuser "$gui_uid" /bin/launchctl setenv JAVA_TOOL_OPTIONS "$cleaned_gui_jto" >/dev/null 2>&1 || :
            fi
        fi
    fi
    for vvar in VK_DRIVER_FILES VK_ICD_FILENAMES LIBVULKAN_PATH GARNET_WSI_PRESENT_MODE GARNET_GL_ZINK; do
        launchctl unsetenv "$vvar" >/dev/null 2>&1 || :
    done
    cur_jto=$(launchctl getenv JAVA_TOOL_OPTIONS 2>/dev/null || :)
    if [ -n "$cur_jto" ]; then
        cleaned_jto=$(strip_garnet_java_tool_options "$cur_jto")
        if [ -z "$cleaned_jto" ]; then
            launchctl unsetenv JAVA_TOOL_OPTIONS >/dev/null 2>&1 || :
        elif [ "$cleaned_jto" != "$cur_jto" ]; then
            launchctl setenv JAVA_TOOL_OPTIONS "$cleaned_jto" >/dev/null 2>&1 || :
        fi
    fi
fi

while IFS= read -r p; do
    remove_item "$p"
done < <(current_paths)
if [ "$legacy_only" -eq 0 ]; then
    while IFS= read -r vlink; do
        if is_garnet_vulkan_symlink "$vlink"; then
            vtarget=$(readlink "$vlink")
            printf '%s\t%s\n' "$vlink" "$vtarget" >> "$backup/vulkan-symlinks.tsv"
            rm -f "$vlink"
            note "removed Garnet Vulkan symlink: $vlink -> $vtarget"
        elif [ -e "$vlink" ] || [ -L "$vlink" ]; then
            note "preserved non-Garnet Vulkan path: $vlink"
        fi
    done < <(vulkan_usr_local_links)
    for p in "$R"/private/tmp/garnet-* "$R"/private/var/tmp/garnet-* \
        "$LEGACY_RDNA4_XLATE_DUMP_DIR" \
        "$R"/Users/Shared/Garnet/cxroot-*; do
        [ -e "$p" ] || [ -L "$p" ] || continue
        if [ -L "$p" ]; then
            note "skipped symbolic link in temp cleanup: $p"
            continue
        fi
        remove_item "$p"
    done
fi

cp "$next" "$oc/config-uninstall-next.plist"
mv "$oc/config-uninstall-next.plist" "$config"
remove_legacy "$backup"
sync
committed=1
trap - EXIT
clear_uninstall_nvram_keys() {
    local nvram_bin=${GARNET_NVRAM_BIN:-} key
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
    for key in \
        '6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog' \
        '6E727447-6172-4E65-9452-65636F766572:GarnetRecoverAction' \
        '6E727447-6172-4E65-9452-65636F766572:GarnetRecoverEspStatus' \
        'garnet-od-state'; do
        "$nvram_bin" -d "$key" >/dev/null 2>&1 || :
    done
    local strike_dir="$R/Library/Application Support/Garnet"
    local strike_file="$strike_dir/.watchdog-unproven-strikes"
    if [ ! -L "$strike_dir" ] && [ ! -L "$strike_file" ] && [ -f "$strike_file" ]; then
        rm -f "$strike_file" >/dev/null 2>&1 || :
    fi
    note 'watchdog: cleared GarnetBootWatchdog and recovery NVRAM keys (best-effort)'
}
[ "$legacy_only" -eq 1 ] || clear_uninstall_nvram_keys
[ "$legacy_only" -eq 1 ] || restore_managed_bottle_opengl32
[ "$legacy_only" -eq 1 ] || remove_user_cache_janitor_plists
# Other Vulkan software may keep files here: rmdir only takes the directories that are empty.
if [ "$legacy_only" -eq 0 ]; then
    for vdir in implicit_layer.d icd.d lib; do
        rmdir "$R/Library/Vulkan/$vdir" >/dev/null 2>&1 || :
    done
    rmdir "$R/Library/Vulkan" >/dev/null 2>&1 || :
fi
rm -rf "$stage"
if [ "${#oc_extra_kexts[@]}" -gt 0 ]; then
    printf 'WARN: OpenCore config still references %s; run `garnetctl restore-oc --config %s` before rebooting.\n' \
        "${oc_extra_kexts[*]}" "$config" >&2
fi
printf 'UNINSTALLED legacy_only=%s BACKUP=%s\nBOOT_ARGS=%s\nReboot to apply.\n' \
    "$legacy_only" "$backup" "$args"
