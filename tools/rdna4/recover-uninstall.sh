#!/bin/bash
# Safe-boot recovery and boot-watchdog handler for com.garnet.recovery.
# macOS Bash 3.2 compatible. Uninstall phase never auto-reboots; armed watchdog
# parks NVRAM to 2 and triggers a one-shot recovery reboot on desktop hang.
set -euo pipefail
umask 022

GARNET_VENDOR_GUID='6E727447-6172-4E65-9452-65636F766572'
ACTION_KEY="${GARNET_VENDOR_GUID}:GarnetRecoverAction"
WATCHDOG_KEY="${GARNET_VENDOR_GUID}:GarnetBootWatchdog"
STATUS_KEY="${GARNET_VENDOR_GUID}:GarnetRecoverEspStatus"
OD_STATE_KEY='garnet-od-state'

NVRAM_BIN=${GARNET_NVRAM_BIN:-/usr/sbin/nvram}
KMUTIL_BIN=${GARNET_KMUTIL_BIN:-/usr/bin/kmutil}
REBOOT_BIN=${GARNET_REBOOT_BIN:-/sbin/shutdown}
SYSCTL_BIN=${GARNET_SYSCTL_BIN:-/usr/sbin/sysctl}
SUPPORT_DIR=${GARNET_SUPPORT_DIR:-/Library/Application Support/Garnet/native}
GARNETTEST_BIN=${GARNET_GARNETTEST_BIN:-$SUPPORT_DIR/garnettest}
CTL_SELF=${GARNET_GARNETCTL_BIN:-$SUPPORT_DIR/garnetctl}
LOGS_DIR=${GARNET_LOGS_DIR:-/Library/Logs/Garnet}
SYSROOT=${GARNET_SYSROOT:-/}
PGREP_BIN=${GARNET_PGREP_BIN:-/usr/bin/pgrep}
PS_BIN=${GARNET_PS_BIN:-/bin/ps}
IOREG_BIN=${GARNET_IOREG_BIN:-/usr/sbin/ioreg}
PLISTBUDDY_BIN=${GARNET_PLISTBUDDY:-${GARNET_PLISTBUDDY_BIN:-/usr/libexec/PlistBuddy}}
LS_BIN=${GARNET_LS_BIN:-/bin/ls}
ESP_CONFIG=${GARNET_ESP_CONFIG:-}
WATCHDOG_WAIT_SEC=${GARNET_WATCHDOG_WAIT_SEC:-60}
WATCHDOG_POLL_SEC=${GARNET_WATCHDOG_POLL_SEC:-2}
WATCHDOG_DWELL_SEC=${GARNET_WATCHDOG_DWELL_SEC:-15}
WATCHDOG_DWELL_GRACE_POLLS=${GARNET_WATCHDOG_DWELL_GRACE_POLLS:-5}
WATCHDOG_WS_U_RETRIES=${GARNET_WATCHDOG_WS_U_RETRIES:-3}
WATCHDOG_AUTO_REBOOT=${GARNET_WATCHDOG_AUTO_REBOOT:-1}
DRIVER_LOG_WAIT_SEC=${GARNET_DRIVER_LOG_WAIT_SEC:-5}

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
if [ -f "$SCRIPT_DIR/deploy-common.sh" ]; then
    _saved_logs_dir="$LOGS_DIR"
    # shellcheck source=tools/rdna4/deploy-common.sh
    . "$SCRIPT_DIR/deploy-common.sh"
    LOGS_DIR="$_saved_logs_dir"
    buddy="$PLISTBUDDY_BIN"
elif [ -f "$SUPPORT_DIR/deploy-common.sh" ]; then
    _saved_logs_dir="$LOGS_DIR"
    # shellcheck source=tools/rdna4/deploy-common.sh
    . "$SUPPORT_DIR/deploy-common.sh"
    LOGS_DIR="$_saved_logs_dir"
    buddy="$PLISTBUDDY_BIN"
fi

LOG_FILE=""
COMPLETE_FILE=""
RESIDUAL_PATHS=""
# What disable_esp_garnet_kexts did: disabled, vaulted, unreachable or failed.
ESP_DISABLE_RESULT=""
MAX_UNINSTALL_ATTEMPTS=2

log_line() {
    printf '%s [com.garnet.recovery] %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$*" >> "$LOG_FILE"
}

nvram_value() {
    local raw
    raw=$("$NVRAM_BIN" "$1" 2>/dev/null || true)
    printf '%s' "$raw" | awk '{
        line=$0
        sub(/^[^[:space:]]+[[:space:]]+/, "", line)
        gsub(/%00/, "", line)
        gsub(/^[[:space:]]+|[[:space:]]+$/, "", line)
        print line
        exit
    }'
}

# launchd creates a missing log directory with mode 0744, which hides every log from the
# diagnostics export of a normal user.
open_logs_dir() {
    [ -d "$LOGS_DIR" ] && [ ! -L "$LOGS_DIR" ] || return 0
    chmod 755 "$LOGS_DIR" 2>/dev/null || true
}

prepare_logs() {
    [ ! -L "$LOGS_DIR" ] || return 1
    mkdir -p "$LOGS_DIR"
    open_logs_dir
    LOG_FILE="$LOGS_DIR/recovery.log"
    COMPLETE_FILE="$LOGS_DIR/recovery-complete.txt"
    [ ! -L "$LOG_FILE" ] && [ ! -L "$COMPLETE_FILE" ] || return 1
}

clear_key() {
    if "$NVRAM_BIN" -d "$1" >> "$LOG_FILE" 2>&1; then
        log_line "Cleared $1"
        return 0
    fi
    log_line "WARN: failed to clear $1 (continuing defensively)"
    return 1
}

driver_attached() {
    # AuxKC loads kext binaries to run probe() even on garnet=0 or watchdog-parked boots;
    # only an attached GarnetDriver or GarnetAccelerator IORegistry instance means live GPU state.
    local loaded ioreg_out
    loaded=$("$KMUTIL_BIN" showloaded --list-only 2>/dev/null || true)
    grep -Eq '(^|[[:space:]])org\.garnet\.(driver|accel)([[:space:]]|$)' <<< "$loaded" || return 1
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 1 2>/dev/null || true)
    if [ -n "$ioreg_out" ]; then
        return 0
    fi
    ioreg_out=$("$IOREG_BIN" -rc GarnetAccelerator -d 1 2>/dev/null || true)
    [ -n "$ioreg_out" ]
}

windowserver_responsive() {
    local ws_pids ws_pid ws_state found=0 try
    ws_pids=$("$PGREP_BIN" -x WindowServer 2>/dev/null || true)
    [ -n "$ws_pids" ] || return 1
    for ws_pid in $ws_pids; do
        case "$ws_pid" in
            ''|*[!0-9]*) return 1 ;;
        esac
        found=1
        try=0
        while :; do
            ws_state=$("$PS_BIN" -o state= -p "$ws_pid" 2>/dev/null || true)
            ws_state=$(printf '%s' "$ws_state" | tr -d '[:space:]')
            # Reject gone, zombie (Z), or stopped (T) immediately; require sustained
            # uninterruptible sleep (U) across consecutive samples so brief kernel
            # modeset/IOKit calls do not trigger false watchdog reboots.
            case "$ws_state" in
                ''|Z*|T*) return 1 ;;
                U*)
                    try=$((try + 1))
                    if [ "$try" -ge "$WATCHDOG_WS_U_RETRIES" ]; then
                        return 1
                    fi
                    if [ "$WATCHDOG_POLL_SEC" -gt 0 ]; then
                        sleep 1
                    fi
                    ;;
                *) break ;;
            esac
        done
    done
    [ "$found" -eq 1 ]
}

healthy_accelerated_desktop() {
    local loaded ioreg_out pci_out accel_out auto_disarm_cause boot_armed=0
    loaded=$("$KMUTIL_BIN" showloaded --list-only 2>/dev/null || true)
    grep -Eq '(^|[[:space:]])org\.garnet\.driver([[:space:]]|$)' <<< "$loaded" || return 1
    grep -Eq '(^|[[:space:]])org\.garnet\.accel([[:space:]]|$)' <<< "$loaded" || return 1
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    [ -n "$ioreg_out" ] || return 1
    if grep -Eq '(STOP LATCHED|Garnet,TeardownQuarantined|Garnet,Hung"? *= *Yes|"Garnet,Watchdog" *= *"bypassed")' <<< "$ioreg_out"; then
        return 1
    fi
    if grep -Eq '"Garnet,AutoDisarmCause"[[:space:]]*=' <<< "$ioreg_out"; then
        auto_disarm_cause=$(awk '
            /"Garnet,AutoDisarmCause"[[:space:]]*=/ {
                line = $0
                sub(/^.*"Garnet,AutoDisarmCause"[[:space:]]*=[[:space:]]*/, "", line)
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", line)
                if (line ~ /^".*"$/) {
                    sub(/^"/, "", line)
                    sub(/"$/, "", line)
                }
                print line
                exit
            }
        ' <<< "$ioreg_out")
        [ "$auto_disarm_cause" = "none" ] || return 1
    fi
    if grep -Eq '"Garnet,BootState"[[:space:]]*=[[:space:]]*"ARMED"' <<< "$ioreg_out"; then
        boot_armed=1
        windowserver_responsive || return 1
    elif ! grep -Eq '"Garnet,BootState"[[:space:]]*=[[:space:]]*"READY_HEADLESS"' <<< "$ioreg_out"; then
        return 1
    fi
    pci_out=$("$IOREG_BIN" -rc IOPCIDevice -d 2 2>/dev/null || true)
    awk '
        /^\+-o .*<class IOPCIDevice[,>]/ { in_pci = 1; next }
        /^\+-o / { in_pci = 0; next }
        in_pci && /^  (\| )?\+-o .*<class GarnetAccelerator[,>]/ { ok = 1 }
        END { exit !ok }
    ' <<< "$pci_out" || return 1
    accel_out=$("$IOREG_BIN" -rc GarnetAccelerator -d 3 2>/dev/null || true)
    [ -n "$accel_out" ] || return 1
    grep -Eq '"Garnet,Ready"[[:space:]]*=[[:space:]]*1([^0-9]|$)' <<< "$accel_out" || return 1
    if [ "$boot_armed" -eq 1 ]; then
        grep -Eq '"Garnet,DisplayActive"[[:space:]]*=[[:space:]]*(Yes|true|1)([^0-9A-Za-z_]|$)' <<< "$accel_out" || return 1
        grep -Eq '"IOAccelDisplayPipeCapabilities"' <<< "$accel_out" || return 1
        grep -Eq '"DisplayPipeSupported"[[:space:]]*=[[:space:]]*(Yes|true|1)([^0-9A-Za-z_]|$)' <<< "$accel_out" || return 1
        grep -Eq '<class (IOAccelGarnetSubmitter|IOAccelGarnetNativeClient)[,>]' <<< "$accel_out" || return 1
    fi
    return 0
}

run_denylist_sync_phase() {
    driver_attached || return 0
    [ -x "$GARNETTEST_BIN" ] && [ ! -L "$GARNETTEST_BIN" ] || return 0
    local deny_file="" raw_deny deny_line deny_proc
    if [ -L "$SUPPORT_DIR/app-denylist.txt" ]; then
        printf 'Refusing symbolic-link denylist: %s/app-denylist.txt\n' "$SUPPORT_DIR" >&2
        return 1
    elif [ -f "$SUPPORT_DIR/app-denylist.txt" ]; then
        deny_file="$SUPPORT_DIR/app-denylist.txt"
    elif [ -L "$SUPPORT_DIR/default-app-denylist.txt" ]; then
        printf 'Refusing symbolic-link denylist: %s/default-app-denylist.txt\n' "$SUPPORT_DIR" >&2
        return 1
    elif [ -f "$SUPPORT_DIR/default-app-denylist.txt" ]; then
        deny_file="$SUPPORT_DIR/default-app-denylist.txt"
    else
        return 0
    fi
    "$GARNETTEST_BIN" accel appdeny clear >/dev/null 2>&1 || return 0
    while IFS= read -r raw_deny || [ -n "$raw_deny" ]; do
        deny_line=${raw_deny%$'\r'}
        deny_line=${deny_line#"${deny_line%%[!$' \t']*}"}
        deny_line=${deny_line%"${deny_line##*[!$' \t']}"}
        case "$deny_line" in
            ''|\#*) continue;;
            proc:*)
                deny_proc=${deny_line#proc:}
                deny_proc=${deny_proc#"${deny_proc%%[!$' \t']*}"}
                [ -n "$deny_proc" ] || continue
                "$GARNETTEST_BIN" accel appdeny add "$deny_proc" >/dev/null 2>&1 || true
                ;;
            bundle:*) ;;
        esac
    done < "$deny_file"
    return 0
}

full_sip_protects_gpubundles() {
    if [ "$SYSROOT" != "/" ] && [ -z "${GARNET_CSRUTIL_BIN:-}" ]; then
        return 1
    fi
    if declare -F sip_fs_protections_disabled >/dev/null 2>&1; then
        ! sip_fs_protections_disabled
        return $?
    fi
    return 1
}

path_is_unrestricted_subtree() {  # $1 bundle_path
    local bundle=$1 out
    [ -d "$bundle/Contents" ] && [ ! -L "$bundle/Contents" ] || return 1
    out=$("$LS_BIN" -lOd "$bundle" "$bundle/Contents" 2>/dev/null || true)
    [ -n "$out" ] || return 1
    case "$out" in
        *restricted*) return 1 ;;
    esac
    return 0
}

# OpenCore verifies EFI/OC against vault.plist whenever that file exists, so changing anything
# in a vaulted folder would stop the next boot.
oc_is_vaulted() {  # $1 OC directory
    [ -e "$1/vault.plist" ] || [ -L "$1/vault.plist" ]
}

esp_vaulted() {
    local oc=""
    if [ -n "$ESP_CONFIG" ]; then
        oc=$(dirname "$ESP_CONFIG")
        oc_is_vaulted "$oc" && return 0
    fi
    if [ -n "${GARNET_RECOVERY_ESP_MOUNT:-}" ]; then
        oc_is_vaulted "$GARNET_RECOVERY_ESP_MOUNT/EFI/OC" && return 0
    fi
    [ "$SYSROOT" = "/" ] && oc_is_vaulted "/Volumes/EFI/EFI/OC"
}

disable_esp_garnet_kexts() {
    local cfg="$ESP_CONFIG" k next ok=1
    if [ -z "$cfg" ] && [ "$SYSROOT" = "/" ] && [ -f "/Volumes/EFI/EFI/OC/config.plist" ]; then
        cfg="/Volumes/EFI/EFI/OC/config.plist"
    fi
    if [ -z "$cfg" ] || [ ! -f "$cfg" ] || [ -L "$cfg" ]; then
        ESP_DISABLE_RESULT=unreachable
        log_line "WARN: no OpenCore config.plist is mounted; its Garnet entries were not changed"
        return 0
    fi
    if oc_is_vaulted "$(dirname "$cfg")"; then
        ESP_DISABLE_RESULT=vaulted
        log_line "OpenCore is vaulted; leaving $cfg unchanged"
        return 0
    fi
    ESP_DISABLE_RESULT=failed
    if ! declare -F kernel_disable_bundle >/dev/null 2>&1; then
        log_line "WARN: kernel_disable_bundle unavailable; cannot disable Garnet Kernel.Add entries in $cfg"
        return 0
    fi
    buddy="$PLISTBUDDY_BIN"
    # Edit a copy and rename it over, so a valid config.plist exists at every step.
    # GarnetPCIBarCompat.kext stays: without it a Full-BAR host hangs during PCI setup.
    next="$cfg.garnet-next"
    rm -f "$next" 2>/dev/null || true
    if cp "$cfg" "$next" 2>/dev/null; then
        for k in Garnet.kext GarnetAccel.kext GarnetAnchorInjector.kext GarnetHDAU.kext; do
            kernel_disable_bundle "$next" "$k" >> "$LOG_FILE" 2>&1 || ok=0
        done
        if [ "$ok" -eq 1 ] && kernel_add_list "$next" >/dev/null 2>&1 && mv -f "$next" "$cfg"; then
            ESP_DISABLE_RESULT=disabled
            log_line "Disabled Garnet Kernel.Add entries in $cfg"
            return 0
        fi
    fi
    rm -f "$next" 2>/dev/null || true
    log_line "WARN: failed to disable Garnet Kernel.Add entries in $cfg; it is unchanged"
}

handle_full_sip_residual_bundle() {  # $1 bundle_path
    local bundle=$1
    if path_is_unrestricted_subtree "$bundle"; then
        rm -rf "$bundle/Contents/"* "$bundle/Contents/".[!.]* "$bundle/Contents/"..?* 2>/dev/null || true
        log_line "Cleared unrestricted Contents/ subtree under $bundle (left inert directory)"
    else
        log_line "Preserved restricted subtree under $bundle untouched under Full SIP"
    fi
    printf 'RESIDUAL_RESTRICTED_PATH=%s\n' "$bundle"
    log_line "RESIDUAL_RESTRICTED_PATH=$bundle"
    log_line "Guidance: remove $bundle during a SIP Filesystem Protections unlock window (csr-active-config 0x0002/0x0003) or macOS Recovery Terminal."
    if [ -z "$RESIDUAL_PATHS" ]; then
        RESIDUAL_PATHS="$bundle"
    else
        RESIDUAL_PATHS="${RESIDUAL_PATHS}
${bundle}"
    fi
}

cleanup_residual_gpubundle() {  # $1 bundle_name, $2 expected_bid, $3 expected_exec, $4 backup_prefix
    local bname=$1 exp_bid=$2 exp_exec=$3 bak_prefix=$4
    local sys_prefix="" bpath plist_path bid exec_name backups_root bak_dir
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    bpath="${sys_prefix}/Library/GPUBundles/${bname}"
    if [ ! -e "$bpath" ] && [ ! -L "$bpath" ]; then
        return 0
    fi
    if [ -L "$bpath" ] || [ ! -d "$bpath" ]; then
        log_line "ERROR: Refusing symbolic-link or non-directory $bpath during recovery uninstall"
        return 1
    fi
    plist_path="$bpath/Contents/Info.plist"
    if [ -L "$bpath/Contents" ] || [ -L "$plist_path" ] || [ ! -f "$plist_path" ]; then
        log_line "ERROR: Invalid $bname plist at $bpath"
        return 1
    fi
    bid=$("$PLISTBUDDY_BIN" -c 'Print :CFBundleIdentifier' "$plist_path" 2>/dev/null || true)
    if [ "$bid" != "$exp_bid" ]; then
        log_line "ERROR: Refusing foreign bundle at $bpath (CFBundleIdentifier=${bid:-<none>})"
        return 1
    fi
    if [ -n "$exp_exec" ]; then
        exec_name=$("$PLISTBUDDY_BIN" -c 'Print :CFBundleExecutable' "$plist_path" 2>/dev/null || true)
        if [ "$exec_name" != "$exp_exec" ]; then
            log_line "ERROR: Refusing foreign bundle at $bpath (CFBundleIdentifier=${bid:-<none>}, CFBundleExecutable=${exec_name:-<none>})"
            return 1
        fi
    fi

    if full_sip_protects_gpubundles; then
        disable_esp_garnet_kexts
        handle_full_sip_residual_bundle "$bpath"
        return 0
    fi

    backups_root="${sys_prefix}/Library/Application Support/Garnet/backups"
    if [ -L "${sys_prefix}/Library/Application Support/Garnet" ] || [ -L "$backups_root" ]; then
        log_line "ERROR: Refusing symbolic-link backups directory: $backups_root"
        return 1
    fi
    mkdir -p "$backups_root"
    bak_dir=$(mktemp -d "$backups_root/${bak_prefix}.XXXXXXXX") || return 1
    mv "$bpath" "$bak_dir/$bname" || return 1
    log_line "Backed up and removed residual $bpath -> $bak_dir/$bname"
    return 0
}

cleanup_residual_managed_kext() {
    local kext_path=$1 expected_id=$2 expected_exec=$3 label=$4
    local sys_prefix="" plist_path bid exec_name backups_root bak_dir
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    if [ ! -e "$kext_path" ] && [ ! -L "$kext_path" ]; then
        return 0
    fi
    if [ -L "$kext_path" ] || [ ! -d "$kext_path" ]; then
        log_line "ERROR: Refusing symbolic-link or non-directory $kext_path during recovery uninstall"
        return 1
    fi
    plist_path="$kext_path/Contents/Info.plist"
    if [ -L "$kext_path/Contents" ] || [ -L "$plist_path" ] || [ ! -f "$plist_path" ]; then
        log_line "ERROR: Invalid $label plist at $kext_path"
        return 1
    fi
    bid=$("$PLISTBUDDY_BIN" -c 'Print :CFBundleIdentifier' "$plist_path" 2>/dev/null || true)
    exec_name=$("$PLISTBUDDY_BIN" -c 'Print :CFBundleExecutable' "$plist_path" 2>/dev/null || true)
    if [ "$bid" != "$expected_id" ] || [ "$exec_name" != "$expected_exec" ]; then
        log_line "ERROR: Refusing foreign bundle at $kext_path (CFBundleIdentifier=${bid:-<none>}, CFBundleExecutable=${exec_name:-<none>})"
        return 1
    fi
    backups_root="${sys_prefix}/Library/Application Support/Garnet/backups"
    if [ -L "${sys_prefix}/Library/Application Support/Garnet" ] || [ -L "$backups_root" ]; then
        log_line "ERROR: Refusing symbolic-link backups directory: $backups_root"
        return 1
    fi
    mkdir -p "$backups_root"
    bak_dir=$(mktemp -d "$backups_root/recovery-kext.XXXXXXXX") || return 1
    mv "$kext_path" "$bak_dir/$(basename "$kext_path")" || return 1
    log_line "Backed up and removed residual $kext_path -> $bak_dir/$(basename "$kext_path")"
    return 0
}

cleanup_residual_hdau_and_smc() {
    local sys_prefix="" esp_mount="${GARNET_RECOVERY_ESP_MOUNT:-}"
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    cleanup_residual_managed_kext "${sys_prefix}/Library/Extensions/GarnetHDAU.kext" "org.garnet.hdau" "GarnetHDAU" "GarnetHDAU.kext" || return 1
    cleanup_residual_managed_kext "${sys_prefix}/Library/Extensions/SMCGarnetGPU.kext" "org.garnet.smc" "SMCGarnetGPU" "SMCGarnetGPU.kext" || return 1
    if [ -n "$esp_mount" ] && oc_is_vaulted "$esp_mount/EFI/OC"; then
        log_line "OpenCore is vaulted; leaving $esp_mount/EFI/OC/Kexts unchanged"
    elif [ -n "$esp_mount" ] && [ ! -L "$esp_mount" ] && [ -d "$esp_mount/EFI/OC/Kexts" ] && [ ! -L "$esp_mount/EFI/OC/Kexts" ]; then
        cleanup_residual_managed_kext "$esp_mount/EFI/OC/Kexts/GarnetHDAU.kext" "org.garnet.hdau" "GarnetHDAU" "ESP GarnetHDAU.kext" || return 1
        cleanup_residual_managed_kext "$esp_mount/EFI/OC/Kexts/SMCGarnetGPU.kext" "org.garnet.smc" "SMCGarnetGPU" "ESP SMCGarnetGPU.kext" || return 1
    fi
    return 0
}

cleanup_residual_vadriver() {
    cleanup_residual_gpubundle "GarnetVADriver.bundle" "org.garnet.GarnetVADriver" "GarnetVADriver" "recovery-vadriver"
}

cleanup_residual_zink_gl_bundle() {
    cleanup_residual_gpubundle "GarnetZinkGLDriver.bundle" "org.garnet.GarnetZinkGLDriver" "GarnetZinkGLDriver" "recovery-zink-gl"
}

cleanup_residual_metal_bundle() {
    cleanup_residual_gpubundle "GarnetMetal.bundle" "org.garnet.metal" "GarnetMetal" "recovery-metal"
}

cleanup_residual_vulkan_bundle() {
    cleanup_residual_gpubundle "GarnetVulkan.bundle" "org.garnet.vulkan" "" "recovery-vulkan"
}

cleanup_residual_path() {  # $1 path, $2 backup_prefix
    local path=$1 bak_prefix=$2
    local sys_prefix="" backups_root bak_dir
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    if [ ! -e "$path" ] && [ ! -L "$path" ]; then
        return 0
    fi
    if [ -L "$path" ]; then
        log_line "ERROR: Refusing symbolic-link $path during recovery uninstall"
        return 1
    fi
    backups_root="${sys_prefix}/Library/Application Support/Garnet/backups"
    if [ -L "${sys_prefix}/Library/Application Support/Garnet" ] || [ -L "$backups_root" ]; then
        log_line "ERROR: Refusing symbolic-link backups directory: $backups_root"
        return 1
    fi
    mkdir -p "$backups_root"
    bak_dir=$(mktemp -d "$backups_root/${bak_prefix}.XXXXXXXX") || return 1
    mv "$path" "$bak_dir/$(basename "$path")" || return 1
    log_line "Backed up and removed residual $path -> $bak_dir/$(basename "$path")"
    return 0
}

cleanup_residual_prewarm_artifacts() {
    local sys_prefix=""
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    local support_root="${sys_prefix}/Library/Application Support/Garnet"
    local cache_parent="$support_root/cache"
    local native_parent="$support_root/native"
    if [ -L "$support_root" ]; then
        log_line "ERROR: Refusing symbolic-link $support_root during recovery uninstall"
        return 1
    fi
    if [ -e "$cache_parent/pso-prewarm" ] || [ -L "$cache_parent/pso-prewarm" ]; then
        if [ -L "$cache_parent" ]; then
            log_line "ERROR: Refusing symbolic-link $cache_parent during recovery uninstall"
            return 1
        fi
        cleanup_residual_path "$cache_parent/pso-prewarm" "recovery-pso-prewarm" || return 1
    fi
    if [ -e "$native_parent/garnet-shader-prewarm" ] || [ -L "$native_parent/garnet-shader-prewarm" ]; then
        if [ -L "$native_parent" ]; then
            log_line "ERROR: Refusing symbolic-link $native_parent during recovery uninstall"
            return 1
        fi
        cleanup_residual_path "$native_parent/garnet-shader-prewarm" "recovery-shader-prewarm" || return 1
    fi
    return 0
}

uninstall_attempts_file() {
    printf '%s/.recovery-uninstall-attempts' "$(watchdog_strike_dir)"
}

# Prints the number of attempts already made, or "unknown" when the counter cannot be trusted.
read_uninstall_attempts() {
    local dir file value
    dir=$(watchdog_strike_dir)
    file=$(uninstall_attempts_file)
    if [ -L "$dir" ] || [ -L "$file" ]; then
        printf 'unknown'
    elif [ ! -e "$file" ]; then
        printf '0'
    else
        value=$(cat "$file" 2>/dev/null || true)
        case "$value" in
            [0-9]) printf '%s' "$value" ;;
            *) printf 'unknown' ;;
        esac
    fi
}

# Succeeds only when the new count reads back.
write_uninstall_attempts() {  # $1 count
    local dir file
    dir=$(watchdog_strike_dir)
    file=$(uninstall_attempts_file)
    [ ! -L "$dir" ] && [ ! -L "$file" ] || return 1
    mkdir -p "$dir" 2>/dev/null || return 1
    { printf '%s\n' "$1" > "$file"; } 2>/dev/null || return 1
    [ "$(cat "$file" 2>/dev/null || true)" = "$1" ] || return 1
    sync 2>/dev/null || true
}

clear_uninstall_attempts() {
    rm -f "$(uninstall_attempts_file)" 2>/dev/null || true
}

# Leaves OpenCore without Garnet where it can, says what it did, and re-arms the uninstall once.
fail_uninstall() {  # $1 reason, $2 exit status, $3 retry allowed (yes|no), $4 ESP status token
    local reason=$1 rc=$2 retry=$3 esp_status=$4 esp_line esp_modified=no next_step
    disable_esp_garnet_kexts || true
    case "$ESP_DISABLE_RESULT" in
        disabled)
            esp_modified=yes
            esp_line="The Garnet kext entries in OpenCore config.plist are disabled." ;;
        vaulted)
            esp_line="OpenCore is vaulted and was NOT changed." ;;
        failed)
            esp_line="Disabling the Garnet entries FAILED, so OpenCore was NOT changed by this run." ;;
        *)
            esp_line="The EFI partition is not mounted, so OpenCore was NOT changed by this run." ;;
    esac
    if [ "$esp_status" = "restored" ]; then
        esp_modified=yes
        esp_line="OpenCore was restored from its pre-Garnet baseline."
    fi

    if [ "$retry" = "yes" ]; then
        if ! "$NVRAM_BIN" "${ACTION_KEY}=uninstall" >> "$LOG_FILE" 2>&1 \
                || [ "$(nvram_value "$ACTION_KEY")" != "uninstall" ]; then
            log_line "WARN: could not re-arm $ACTION_KEY; no retry"
            retry=no
        fi
    fi
    if [ "$retry" = "yes" ]; then
        next_step="Reboot to retry the uninstall once. $esp_line"
    else
        next_step="$esp_line The uninstall will not be retried. Boot with Garnet disabled (OpenCore Picker: GarnetRecover [1]) and run: sudo garnetctl uninstall. Details are in $LOG_FILE."
        # A later, newly requested uninstall starts counting again, unless the trigger is stuck.
        if [ -z "$(nvram_value "$ACTION_KEY")" ]; then
            clear_uninstall_attempts
        fi
    fi

    {
        printf 'status=UNINSTALL_FAILED\n'
        printf 'completed_at=%s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)"
        printf 'reason=%s\n' "$reason"
        printf 'esp_modified=%s\n' "$esp_modified"
        printf 'retry_scheduled=%s\n' "$retry"
        printf 'auto_reboot=no\n'
        printf 'next_step=%s\n' "$next_step"
    } > "$COMPLETE_FILE" || log_line "ERROR: could not write $COMPLETE_FILE"
    chmod 644 "$COMPLETE_FILE" 2>/dev/null || true
    log_line "Recovery uninstall FAILED: $reason. $next_step"
    exit "$rc"
}

run_uninstall_phase() {
    local esp_status
    prepare_logs || exit 1

    log_line "Triggered by $ACTION_KEY=uninstall"

    # Clear the loop trigger first, then the watchdog, OD rollback state, and the ESP result token.
    clear_key "$ACTION_KEY" || true
    clear_key "$WATCHDOG_KEY" || true
    clear_key "$OD_STATE_KEY" || true
    clear_unproven_disk_strikes || true
    esp_status=$(nvram_value "$STATUS_KEY")
    clear_key "$STATUS_KEY" || true
    log_line "Recovery ESP status: ${esp_status:-<none>}"

    if driver_attached; then
        log_line "REFUSED: Garnet kexts are actively attached; cannot uninstall live kexts."
        log_line "Action: In OpenCore Picker choose GarnetRecover -> [2], then boot macOS directly without rebooting first."
        clear_uninstall_attempts
        exit 1
    fi

    local ctl=""
    if [ -x "$CTL_SELF" ] && [ ! -L "$CTL_SELF" ]; then
        ctl="$CTL_SELF"
    else
        # Not the copy in Garnet.app: the user can write there, and this runs as root unattended.
        log_line "ERROR: Could not locate self-contained garnetctl ($CTL_SELF)"
        fail_uninstall "garnetctl was not found" 1 no "$esp_status"
    fi

    # Count the attempt before running it, so one that panics or is killed also counts.
    local previous attempt=0 counted=no
    previous=$(read_uninstall_attempts)
    if [ "$previous" != "unknown" ]; then
        if [ "$previous" -ge "$MAX_UNINSTALL_ATTEMPTS" ]; then
            fail_uninstall "attempt limit reached (remove $(uninstall_attempts_file) to try again)" 1 no "$esp_status"
        fi
        attempt=$((previous + 1))
        if write_uninstall_attempts "$attempt"; then
            counted=yes
        fi
    fi
    [ "$counted" = "yes" ] || log_line "WARN: cannot count uninstall attempts; a failure will not be retried"

    log_line "Running transactional system-disk uninstall via $ctl"
    local uninstall_rc=0
    if [ "$SYSROOT" != "/" ]; then
        GARNET_RECOVERY_DAEMON=1 "$ctl" uninstall --sysroot "$SYSROOT" --allow-nonroot-sandbox >> "$LOG_FILE" 2>&1 || uninstall_rc=$?
    else
        GARNET_RECOVERY_DAEMON=1 "$ctl" uninstall >> "$LOG_FILE" 2>&1 || uninstall_rc=$?
    fi

    if [ "$uninstall_rc" -ne 0 ] && [ "$uninstall_rc" -ne 3 ]; then
        log_line "ERROR: garnetctl uninstall exited $uninstall_rc"
        local may_retry=no
        if [ "$counted" = "yes" ] && [ "$attempt" -lt "$MAX_UNINSTALL_ATTEMPTS" ]; then
            may_retry=yes
        fi
        fail_uninstall "garnetctl uninstall exited $uninstall_rc" "$uninstall_rc" "$may_retry" "$esp_status"
    fi
    clear_uninstall_attempts

    if ! cleanup_residual_metal_bundle; then
        log_line "ERROR: residual GarnetMetal.bundle cleanup failed"
        exit 1
    fi

    if ! cleanup_residual_vadriver; then
        log_line "ERROR: residual GarnetVADriver.bundle cleanup failed"
        exit 1
    fi
    if ! cleanup_residual_zink_gl_bundle; then
        log_line "ERROR: residual GarnetZinkGLDriver.bundle cleanup failed"
        exit 1
    fi
    if ! cleanup_residual_vulkan_bundle; then
        log_line "ERROR: residual GarnetVulkan.bundle cleanup failed"
        exit 1
    fi
    if ! cleanup_residual_hdau_and_smc; then
        log_line "ERROR: residual GarnetHDAU/SMCGarnetGPU cleanup failed"
        exit 1
    fi
    if ! cleanup_residual_prewarm_artifacts; then
        log_line "ERROR: residual shader prewarm artifact cleanup failed"
        exit 1
    fi

    local now esp_modified next_step final_status final_exit=0
    now=$(date -u +%Y-%m-%dT%H:%M:%SZ)
    if [ "$esp_status" = "restored" ]; then
        esp_modified=yes
        next_step="Reboot to finish: OpenCore was restored and verified on the booted ESP."
    elif [ "$esp_status" = "skipped-vaulted" ] || esp_vaulted; then
        esp_modified=no
        next_step="OpenCore is vaulted, so the EFI partition was not changed. Disable the Garnet Kernel.Add entries in EFI/OC/config.plist yourself, then generate and sign the vault again (or turn the vault off), and reboot."
    else
        esp_modified=no
        next_step="Mount your EFI partition and run: garnetctl restore-oc --strip-only --config /Volumes/EFI/EFI/OC/config.plist, then reboot."
    fi
    if [ "$ESP_DISABLE_RESULT" = "disabled" ]; then
        esp_modified=yes
    fi

    if [ -n "$RESIDUAL_PATHS" ] || [ "$uninstall_rc" -eq 3 ]; then
        final_status="UNINSTALLED_WITH_RESIDUAL"
        final_exit=3
        next_step="${next_step} Residual SF_RESTRICTED GPUBundles remain; remove them in a SIP Filesystem Protections unlock window (csr-active-config 0x0002/0x0003) or macOS Recovery Terminal."
    else
        final_status="UNINSTALLED"
    fi

    {
        printf 'status=%s\n' "$final_status"
        printf 'completed_at=%s\n' "$now"
        printf 'esp_modified=%s\n' "$esp_modified"
        printf 'auto_reboot=no\n'
        printf 'next_step=%s\n' "$next_step"
        if [ -n "$RESIDUAL_PATHS" ]; then
            while IFS= read -r rpath; do
                [ -n "$rpath" ] || continue
                printf 'RESIDUAL_RESTRICTED_PATH=%s\n' "$rpath"
            done <<< "$RESIDUAL_PATHS"
        fi
    } > "$COMPLETE_FILE"
    chmod 644 "$COMPLETE_FILE" 2>/dev/null || true
    log_line "Recovery uninstall complete (exit=$final_exit); staying on safe desktop (no auto-reboot). See $COMPLETE_FILE"
    exit "$final_exit"
}

driver_watchdog_bypassed() {
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,Watchdog"[[:space:]]*=[[:space:]]*"bypassed"' <<< "$ioreg_out"
}

driver_watchdog_standby() {
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,Watchdog"[[:space:]]*=[[:space:]]*"standby"' <<< "$ioreg_out"
}

driver_watchdog_armed() {
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,Watchdog"[[:space:]]*=[[:space:]]*"armed"' <<< "$ioreg_out"
}

driver_watchdog_parked() {
    [ "$(driver_property 'Garnet,Watchdog')" = "parked" ]
}

driver_watchdog_unproven() {
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,WatchdogPersistence"[[:space:]]*=[[:space:]]*"unproven"' <<< "$ioreg_out"
}

watchdog_strike_dir() {
    local sys_prefix=""
    if [ "$SYSROOT" != "/" ]; then
        sys_prefix="${SYSROOT%/}"
    fi
    printf '%s' "${GARNET_WATCHDOG_STRIKE_DIR:-${sys_prefix}/Library/Application Support/Garnet}"
}

watchdog_strike_file() {
    printf '%s' "${GARNET_WATCHDOG_STRIKE_FILE:-$(watchdog_strike_dir)/.watchdog-unproven-strikes}"
}

watchdog_strike_paths_safe() {
    local dir file
    dir=$(watchdog_strike_dir)
    file=$(watchdog_strike_file)
    if [ -L "$dir" ] || { [ -e "$dir" ] && [ ! -d "$dir" ]; }; then
        log_line "WARN: refusing symbolic-link or non-directory strike dir: $dir"
        return 1
    fi
    if [ -L "$file" ] || { [ -e "$file" ] && [ ! -f "$file" ]; }; then
        log_line "WARN: refusing symbolic-link or non-regular strike file: $file"
        return 1
    fi
    return 0
}

driver_property() {  # $1 key: first value on the GarnetDriver node, unquoted
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    awk -v key="\"$1\"" '
        done == 0 && index($0, key) {
            sub(/^[^=]*=[[:space:]]*/, "")
            gsub(/^"|"?[[:space:]]*$/, "")
            print
            done = 1
        }
    ' <<< "$ioreg_out"
}

# " <boot id> <build signature>" as published by the driver, so the kernel can tell a strike of
# the current boot from earlier ones and ignore failures of another build. Empty if unavailable.
watchdog_strike_tag() {
    local id sig
    id=$(driver_property 'Garnet,WatchdogBootId')
    sig=$(driver_property 'Garnet,WatchdogBuildSig')
    case "$id" in
        *[!0-9a-f]*) return 0 ;;
        ????????) ;;
        *) return 0 ;;
    esac
    case "$sig" in
        ''|*[!0-9A-Za-z./_-]*) printf ' %s' "$id" ;;
        *) printf ' %s %s' "$id" "$sig" ;;
    esac
}

write_strike_record() {  # $1 full file content
    local dir file tmp
    watchdog_strike_paths_safe || return 1
    dir=$(watchdog_strike_dir)
    file=$(watchdog_strike_file)
    mkdir -p "$dir" || return 1
    chmod 755 "$dir" 2>/dev/null || true
    [ ! -L "$dir" ] && [ -d "$dir" ] || return 1
    tmp=$(mktemp "$dir/.watchdog-unproven-strikes.XXXXXXXX") || return 1
    if ! printf '%s\n' "$1" > "$tmp"; then
        rm -f "$tmp" 2>/dev/null || true
        return 1
    fi
    chmod 644 "$tmp" 2>/dev/null || true
    if [ -L "$file" ]; then
        rm -f "$tmp" 2>/dev/null || true
        return 1
    fi
    if ! mv -f "$tmp" "$file"; then
        rm -f "$tmp" 2>/dev/null || true
        return 1
    fi
    sync 2>/dev/null || true
    log_line "Persisted emulated-NVRAM watchdog strike count=${1%% *} at $file"
    return 0
}

write_unproven_disk_strikes_value() {
    write_strike_record "$1$(watchdog_strike_tag)"
}

STRIKES_COUNTED=0
STRIKES_BEFORE=""

increment_unproven_disk_strikes() {
    local file tag cur id sig now_id now_sig
    watchdog_strike_paths_safe || return 1
    file=$(watchdog_strike_file)
    STRIKES_BEFORE=""
    if [ -f "$file" ]; then
        STRIKES_BEFORE=$(head -c 64 "$file" 2>/dev/null || true)
    fi
    tag=$(watchdog_strike_tag)
    read -r cur id sig <<< "$STRIKES_BEFORE" || true
    read -r now_id now_sig <<< "$tag" || true
    case "$cur" in
        [0-9]|[0-9][0-9]) cur=$((10#$cur)) ;;
        *) cur=0 ;;
    esac
    # Failures of another driver, macOS or boot-arg set say nothing about this one.
    if [ -n "$sig" ] && [ -n "$now_sig" ] && [ "$sig" != "$now_sig" ]; then
        cur=0
    elif [ -n "$id" ] && [ "$id" = "$now_id" ]; then
        return 0
    fi
    [ "$cur" -ge 99 ] || cur=$((cur + 1))
    write_strike_record "$cur$tag" || return 1
    STRIKES_COUNTED=1
}

# The driver kept acceleration off, so this boot proves nothing. Take its strike back.
uncount_parked_boot() {
    [ "$STRIKES_COUNTED" -eq 1 ] || return 0
    STRIKES_COUNTED=0
    if [ -n "$STRIKES_BEFORE" ]; then
        write_strike_record "$STRIKES_BEFORE"
    else
        clear_unproven_disk_strikes
    fi
}

clear_unproven_disk_strikes() {
    local dir file
    dir=$(watchdog_strike_dir)
    file=$(watchdog_strike_file)
    if [ ! -e "$file" ] && [ ! -L "$file" ]; then
        return 0
    fi
    if [ -L "$dir" ] || [ -L "$file" ] || [ ! -f "$file" ]; then
        if [ -n "$LOG_FILE" ]; then
            log_line "WARN: refusing to clear symbolic-link or non-regular strike path: $file"
        fi
        return 1
    fi
    rm -f "$file" || return 1
    sync 2>/dev/null || true
    if [ -n "$LOG_FILE" ]; then
        log_line "Cleared emulated-NVRAM watchdog strike file $file"
    fi
    return 0
}

active_boot_args() {
    local bargs=""
    if [ -x "$SYSCTL_BIN" ]; then
        bargs=$("$SYSCTL_BIN" -n kern.bootargs 2>/dev/null || true)
    fi
    if [ -z "$bargs" ]; then
        bargs=$(nvram_value "boot-args")
    fi
    printf '%s' "$bargs"
}

boot_args_disable_reboot() {
    local bargs
    bargs=$(active_boot_args)
    case " $bargs " in
        *" garnet-boot-hang-reboot=0 "*|*" garnet-watchdog=0 "*) return 0 ;;
    esac
    return 1
}

display_only_requested() {
    local bargs ioreg_out
    bargs=$(active_boot_args)
    case " $bargs " in
        *" garnet-metal=0 "*|*" garnet-aux=0 "*) return 0 ;;
    esac
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,BootReason"[[:space:]]*=[[:space:]]*"boot-arg"' <<< "$ioreg_out"
}

trigger_recovery_reboot() {
    # Prefer clean shutdown (-r now) when using /sbin/shutdown so OpenCore emulated-NVRAM
    # LogoutHook/shutdown flushes persist nvram.plist before reset.
    case "${REBOOT_BIN##*/}" in
        shutdown) "$REBOOT_BIN" -r now >> "$LOG_FILE" 2>&1 || log_line "WARN: $REBOOT_BIN -r now failed" ;;
        *)        "$REBOOT_BIN" >> "$LOG_FILE" 2>&1 || log_line "WARN: $REBOOT_BIN failed" ;;
    esac
}

log_watchdog_diagnostics() {
    local ioreg_out snap
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    if [ -z "$ioreg_out" ]; then
        log_line "Watchdog snapshot: GarnetDriver=<absent>"
        return 0
    fi
    snap=$(awk '
        function extract(line, key,    v) {
            v = line
            sub("^.*\"" key "\"[[:space:]]*=[[:space:]]*", "", v)
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", v)
            if (v ~ /^".*"$/) {
                sub(/^"/, "", v)
                sub(/"$/, "", v)
            }
            return v
        }
        /"Garnet,BootState"[[:space:]]*=/        { if (bs == "") bs = extract($0, "Garnet,BootState") }
        /"Garnet,BootReason"[[:space:]]*=/       { if (br == "") br = extract($0, "Garnet,BootReason") }
        /"Garnet,AgdcStatus"[[:space:]]*=/       { if (ag == "") ag = extract($0, "Garnet,AgdcStatus") }
        /"Garnet,StageReachedName"[[:space:]]*=/ { if (st == "") st = extract($0, "Garnet,StageReachedName") }
        /"Garnet,AutoDisarmCause"[[:space:]]*=/  { if (ad == "") ad = extract($0, "Garnet,AutoDisarmCause") }
        END {
            printf "BootState=%s BootReason=%s AgdcStatus=%s StageReachedName=%s AutoDisarmCause=%s",
                (bs != "" ? bs : "<unset>"),
                (br != "" ? br : "<unset>"),
                (ag != "" ? ag : "<unset>"),
                (st != "" ? st : "<unset>"),
                (ad != "" ? ad : "<unset>")
        }
    ' <<< "$ioreg_out")
    log_line "Watchdog snapshot: $snap"
}

driver_hung() {
    local ioreg_out
    ioreg_out=$("$IOREG_BIN" -rc GarnetDriver -d 2 2>/dev/null || true)
    grep -Eq '"Garnet,Hung" *= *Yes' <<< "$ioreg_out"
}

# The driver keeps its log in memory, so a reboot loses the reason for a failed boot.
DRIVER_LOG_SAVED=0
save_driver_log() {
    local reason=$1 out="$LOGS_DIR/driver-failed-boot.log" waited=0
    [ "$DRIVER_LOG_SAVED" -eq 0 ] || return 0
    DRIVER_LOG_SAVED=1
    [ -x "$GARNETTEST_BIN" ] && [ ! -L "$GARNETTEST_BIN" ] || return 0
    rm -f "$out.new" || return 0
    printf 'saved %s: %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$reason" > "$out.new" || return 0
    # Administrators can read it; it can hold kernel addresses.
    chgrp admin "$out.new" 2>/dev/null || true
    chmod 640 "$out.new"
    "$GARNETTEST_BIN" log >> "$out.new" 2>&1 &
    while [ -n "$(jobs -r)" ]; do
        if [ "$waited" -ge "$DRIVER_LOG_WAIT_SEC" ]; then
            log_line "WARN: the driver did not return its log within ${DRIVER_LOG_WAIT_SEC}s"
            break
        fi
        sleep 1
        waited=$((waited + 1))
    done
    mv -f "$out.new" "$out" || return 0
    log_line "Saved the driver log to $out ($reason)"
}

park_and_recover_reboot() {
    local cur_wd=$1
    local reason=$2
    log_watchdog_diagnostics
    save_driver_log "$reason"
    if [ "$WATCHDOG_AUTO_REBOOT" != "1" ]; then
        log_line "Watchdog preserved (auto-reboot disabled): $reason"
        return 0
    fi
    if [ "$cur_wd" -ge 2 ] && ! driver_watchdog_armed; then
        log_line "Watchdog preserved (already parked at $cur_wd): $reason"
        return 0
    fi
    if driver_watchdog_bypassed || boot_args_disable_reboot; then
        log_line "Watchdog preserved (auto-reboot bypassed by boot-args): $reason"
        return 0
    fi
    if [ "$cur_wd" -eq 0 ] && display_only_requested; then
        log_line "Watchdog standby skipped (display-only boot requested): $reason"
        return 0
    fi

    log_line "Watchdog failure ($reason); parking $WATCHDOG_KEY=2 before one-shot recovery reboot"
    if driver_watchdog_unproven; then
        write_unproven_disk_strikes_value 2 || true
    fi
    if ! "$NVRAM_BIN" "${WATCHDOG_KEY}=2" >> "$LOG_FILE" 2>&1; then
        log_line "WARN: failed to write $WATCHDOG_KEY=2; refusing auto-reboot to prevent boot loop"
        return 0
    fi
    local verified
    verified=$(nvram_value "$WATCHDOG_KEY")
    case "$verified" in
        ''|*[!0-9]*)
            log_line "WARN: could not verify parked $WATCHDOG_KEY (${verified:-<empty>}); refusing auto-reboot"
            return 0
            ;;
    esac
    if [ "$verified" -lt 2 ]; then
        log_line "WARN: parked $WATCHDOG_KEY read back as $verified (<2); refusing auto-reboot"
        return 0
    fi

    log_line "Verified $WATCHDOG_KEY=$verified; triggering one-shot safe recovery reboot via $REBOOT_BIN"
    sync 2>/dev/null || true
    trigger_recovery_reboot
    return 0
}

run_watchdog_phase() {
    local watchdog
    watchdog=$(nvram_value "$WATCHDOG_KEY")
    case "$watchdog" in
        ''|*[!0-9]*) watchdog=0 ;;
    esac

    # A parked or manually safe-booted system must stay parked until the user resets it.
    if ! driver_attached; then
        if [ "$watchdog" -ge 2 ]; then
            # Parked boots exit before preparing logs; launchd records stderr in recovery.stderr.
            printf 'Garnet boot watchdog is parked in NVRAM (GarnetBootWatchdog=%s); acceleration stays paused. Run sudo garnetctl watchdog reset and reboot.\n' "$watchdog" >&2
        fi
        exit 0
    fi

    local standby=0
    if [ "$watchdog" -eq 0 ] && ! { driver_watchdog_unproven && ! driver_watchdog_standby; }; then
        if ! driver_watchdog_standby; then
            exit 0
        fi
        standby=1
    else
        prepare_logs || exit 1
        log_line "Boot watchdog armed at $watchdog; waiting for a stable accelerated desktop"
        if driver_watchdog_unproven && ! driver_watchdog_parked && ! driver_watchdog_bypassed && ! boot_args_disable_reboot; then
            increment_unproven_disk_strikes || log_line "WARN: failed to persist emulated-NVRAM strike count"
        fi
    fi

    local started=$SECONDS
    while ! healthy_accelerated_desktop; do
        if driver_watchdog_parked; then
            [ -n "$LOG_FILE" ] || prepare_logs || exit 1
            uncount_parked_boot || log_line "WARN: failed to restore emulated-NVRAM strike count"
            log_line "Watchdog preserved (already parked at $watchdog): the driver kept GPU acceleration off; run sudo garnetctl watchdog reset and reboot"
            exit 0
        fi
        if [ "$DRIVER_LOG_SAVED" -eq 0 ] && driver_hung; then
            [ -n "$LOG_FILE" ] || prepare_logs || exit 1
            save_driver_log "the driver stopped the GPU"
        fi
        if [ $((SECONDS - started)) -ge "$WATCHDOG_WAIT_SEC" ]; then
            if [ "$standby" -eq 1 ]; then
                prepare_logs || exit 1
            fi
            park_and_recover_reboot "$watchdog" "desktop did not become healthy within ${WATCHDOG_WAIT_SEC}s"
            exit 0
        fi
        sleep "$WATCHDOG_POLL_SEC"
    done

    # Demote a parked persisted count before the dwell so a clean reboot during
    # the dwell window leaves 1 (next boot arms normally) instead of 2 (parked).
    local demote_from
    demote_from=$(nvram_value "$WATCHDOG_KEY")
    case "$demote_from" in
        ''|*[!0-9]*) demote_from=0 ;;
    esac
    if [ "$demote_from" -ge 2 ] && driver_watchdog_armed; then
        local demoted
        if "$NVRAM_BIN" "${WATCHDOG_KEY}=1" >> "$LOG_FILE" 2>&1; then
            demoted=$(nvram_value "$WATCHDOG_KEY")
            if [ "$demoted" = "1" ]; then
                log_line "Demoted $WATCHDOG_KEY $demote_from -> 1 before dwell; clean reboot arms normally"
            else
                log_line "WARN: $WATCHDOG_KEY demotion to 1 not verified (read back ${demoted:-<empty>})"
            fi
        else
            log_line "WARN: failed to demote $WATCHDOG_KEY $demote_from -> 1 before dwell"
        fi
    fi

    if [ "$WATCHDOG_DWELL_SEC" -gt 0 ]; then
        sleep "$WATCHDOG_DWELL_SEC"
    fi
    local dwell_ok=0 dwell_try=0
    while [ "$dwell_try" -lt "$WATCHDOG_DWELL_GRACE_POLLS" ]; do
        if healthy_accelerated_desktop; then
            dwell_ok=1
            break
        fi
        dwell_try=$((dwell_try + 1))
        if [ "$dwell_try" -lt "$WATCHDOG_DWELL_GRACE_POLLS" ] && [ "$WATCHDOG_POLL_SEC" -gt 0 ]; then
            sleep "$WATCHDOG_POLL_SEC"
        fi
    done
    if [ "$dwell_ok" -ne 1 ]; then
        if [ "$standby" -eq 1 ]; then
            prepare_logs || exit 1
        fi
        park_and_recover_reboot "$watchdog" "desktop health changed during the ${WATCHDOG_DWELL_SEC}s dwell"
        exit 0
    fi

    # Zero-wear steady state: standby boots never wrote NVRAM, so exit without nvram -d.
    if [ "$standby" -eq 1 ]; then
        clear_unproven_disk_strikes || true
        exit 0
    fi

    if "$NVRAM_BIN" -d "$WATCHDOG_KEY" >> "$LOG_FILE" 2>&1; then
        log_line "Disarmed $WATCHDOG_KEY after a stable accelerated desktop"
    else
        log_line "WARN: stable desktop reached, but failed to disarm $WATCHDOG_KEY"
    fi
    clear_unproven_disk_strikes || true
    exit 0
}

open_logs_dir
run_denylist_sync_phase || true
action=$(nvram_value "$ACTION_KEY")
if [ "$action" = "uninstall" ]; then
    run_uninstall_phase
fi
run_watchdog_phase
