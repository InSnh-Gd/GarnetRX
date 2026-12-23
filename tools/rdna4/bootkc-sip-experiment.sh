#!/bin/bash
# Read-only live certification and pre-flight verification helper for Garnet
# SIP narrowing (0x0003 SSV-sealed AuxKC) and Full SIP (0x00000000) BootKC
# experiments (E0, E1, E4, E5a, E5b, E5c, E6).
#
# Compatible with built-in macOS Bash 3.2 and Linux Bash; requires no Python
# or Homebrew on the target. Never modifies the ESP, never loads kexts, and
# never reboots unless the operator runs the explicit reboot command with
# --allow-reboot --confirm-recovery-ready.
set -euo pipefail
umask 077

usage() {
    cat <<'EOF'
Usage:
  bootkc-sip-experiment.sh preflight (--local | --host <user@host>) [options]
  bootkc-sip-experiment.sh audit --experiment <e0|e1|e4|e5a|e5b|e5c|e6> (--local | --host <user@host>) [options]
  bootkc-sip-experiment.sh rollback-guide
  bootkc-sip-experiment.sh reboot (--local | --host <user@host>) --allow-reboot --confirm-recovery-ready

Target Selection (no default host is hardcoded; fail closed if omitted):
  --local                     Run read-only probes directly on this macOS host
  --host <user@host>          Run read-only probes over SSH (or set GARNET_TEST_HOST)
  --ssh-opt <opt>             Extra option passed to ssh (repeatable)

Options:
  --experiment <id>           Experiment checklist: e0, e1, e4, e5a, e5b, e5c, e6
  --esp-mount <path>          Mounted ESP path for read-only backup/GarnetRecover.efi check
  --backup-file <path>        Off-box or local baseline config.plist backup to verify
  --rescue-usb-confirmed      Record operator confirmation of tested USB OpenCore rescue stick
  --evidence-dir <dir>        Directory to store captured evidence (default: $TMPDIR/garnet-bootkc-exp-*)
  --garnetctl <path>          Path to garnetctl on target (default: auto-detect)
  --allow-reboot              Required alongside --confirm-recovery-ready for the reboot subcommand
  --confirm-recovery-ready    Acknowledge backup + GarnetRecover.efi + USB rescue readiness
  -h, --help                  Show this help
EOF
}

fail() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

CMD=${1:-}
case "$CMD" in
    -h|--help|"")
        usage
        [ -n "$CMD" ] && exit 0
        exit 2
        ;;
    preflight|audit|rollback-guide|reboot)
        shift
        ;;
    *)
        printf 'ERROR: unknown subcommand: %s\n' "$CMD" >&2
        usage >&2
        exit 2
        ;;
esac

if [ "$CMD" = rollback-guide ]; then
    cat <<'EOF'
Garnet SIP / BootKC Non-Destructive Rollback Guide
==================================================
1. OpenCore Picker -> "Garnet: Safe Boot & Recovery" (GarnetRecover.efi):
   - [1] Safe Boot Once: sets NVRAM garnet=0 garnet-aux=0 for one boot (zero ESP writes).
   - [2] Safe Boot & Uninstall Garnet: restores validated config.plist.garnet-pre-garnet
         on the booted ESP (saving config.plist.garnet-before-recover first), then removes
         system-disk files on the next macOS boot.
2. From a booted macOS desktop (after mounting your ESP manually):
   - Baseline restore:
       garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist
   - In-place strip (if no baseline backup exists):
       garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist --strip-only
   - Remove Data-volume bundles and staged firmware:
       sudo garnetctl uninstall
3. Pre-XNU BootKC prelink or SecureBootModel failure:
   - Boot from your verified USB OpenCore rescue stick, mount the internal ESP, and
     copy your off-box baseline config.plist back to EFI/OC/config.plist (removing
     EFI/OC/Kexts/Garnet.kext and EFI/OC/Kexts/GarnetAccel.kext if reverting to AuxKC).
EOF
    exit 0
fi

MODE_LOCAL=0
TARGET_HOST="${GARNET_TEST_HOST:-}"
EXPERIMENT=""
ESP_MOUNT=""
BACKUP_FILE=""
RESCUE_USB_CONFIRMED=0
EVIDENCE_DIR=""
GARNETCTL_BIN=""
ALLOW_REBOOT=0
CONFIRM_RECOVERY=0
SSH_OPTS=()

while [ "$#" -gt 0 ]; do
    case "$1" in
        --local) MODE_LOCAL=1; shift;;
        --host) [ "$#" -ge 2 ] || fail "--host requires <user@host>"; TARGET_HOST=$2; shift 2;;
        --ssh-opt) [ "$#" -ge 2 ] || fail "--ssh-opt requires an argument"; SSH_OPTS+=("$2"); shift 2;;
        --experiment) [ "$#" -ge 2 ] || fail "--experiment requires an id"; EXPERIMENT=$2; shift 2;;
        --esp-mount) [ "$#" -ge 2 ] || fail "--esp-mount requires a path"; ESP_MOUNT=$2; shift 2;;
        --backup-file) [ "$#" -ge 2 ] || fail "--backup-file requires a path"; BACKUP_FILE=$2; shift 2;;
        --rescue-usb-confirmed) RESCUE_USB_CONFIRMED=1; shift;;
        --evidence-dir) [ "$#" -ge 2 ] || fail "--evidence-dir requires a path"; EVIDENCE_DIR=$2; shift 2;;
        --garnetctl) [ "$#" -ge 2 ] || fail "--garnetctl requires a path"; GARNETCTL_BIN=$2; shift 2;;
        --allow-reboot) ALLOW_REBOOT=1; shift;;
        --confirm-recovery-ready) CONFIRM_RECOVERY=1; shift;;
        -h|--help) usage; exit 0;;
        *) fail "unknown argument: $1";;
    esac
done

if [ "$MODE_LOCAL" -eq 0 ] && [ -z "$TARGET_HOST" ]; then
    fail "specify --local, --host <user@host>, or GARNET_TEST_HOST (no default host is hardcoded)"
fi
if [ "$MODE_LOCAL" -eq 1 ] && [ -n "$TARGET_HOST" ] && [ -z "${GARNET_TEST_HOST:-}" ]; then
    fail "use either --local or --host, not both"
fi

if [ "$CMD" = reboot ]; then
    if [ "$ALLOW_REBOOT" -ne 1 ] || [ "$CONFIRM_RECOVERY" -ne 1 ]; then
        fail "reboot refused: pass BOTH --allow-reboot and --confirm-recovery-ready"
    fi
    if [ "$MODE_LOCAL" -eq 1 ]; then
        printf 'Executing operator-confirmed local reboot...\n'
        sudo /sbin/shutdown -r now
    else
        printf 'Executing operator-confirmed reboot on %s...\n' "$TARGET_HOST"
        if [ "${#SSH_OPTS[@]}" -gt 0 ]; then
            ssh -o BatchMode=yes -o ConnectTimeout=10 "${SSH_OPTS[@]}" "$TARGET_HOST" "sudo /sbin/shutdown -r now"
        else
            ssh -o BatchMode=yes -o ConnectTimeout=10 "$TARGET_HOST" "sudo /sbin/shutdown -r now"
        fi
    fi
    exit 0
fi

if [ "$CMD" = audit ]; then
    case "$EXPERIMENT" in
        e0|e1|e4|e5a|e5b|e5c|e6) ;;
        *) fail "--experiment must be one of: e0, e1, e4, e5a, e5b, e5c, e6";;
    esac
fi

STAMP=$(date -u +%Y%m%dT%H%M%SZ)
if [ -z "$EVIDENCE_DIR" ]; then
    EVIDENCE_DIR="${TMPDIR:-/tmp}/garnet-bootkc-exp-${CMD}-${EXPERIMENT:-all}-${STAMP}"
fi
mkdir -p "$EVIDENCE_DIR"

run_target() {
    local script_body=$1
    if [ "$MODE_LOCAL" -eq 1 ]; then
        bash -s <<< "$script_body"
    else
        if [ "${#SSH_OPTS[@]}" -gt 0 ]; then
            ssh -o BatchMode=yes -o ConnectTimeout=10 "${SSH_OPTS[@]}" "$TARGET_HOST" bash -s <<< "$script_body"
        else
            ssh -o BatchMode=yes -o ConnectTimeout=10 "$TARGET_HOST" bash -s <<< "$script_body"
        fi
    fi
}

PASS_COUNT=0
WARN_COUNT=0
FAIL_COUNT=0
VERDICT_FILE="$EVIDENCE_DIR/verdict.tsv"
printf 'STATUS\tCHECK\tDETAIL\n' > "$VERDICT_FILE"

record_verdict() {
    local status=$1 name=$2 detail=$3
    case "$status" in
        PASS) PASS_COUNT=$((PASS_COUNT + 1));;
        WARN) WARN_COUNT=$((WARN_COUNT + 1));;
        FAIL) FAIL_COUNT=$((FAIL_COUNT + 1));;
    esac
    printf '%s\t%s\t%s\n' "$status" "$name" "$detail" >> "$VERDICT_FILE"
    printf '  [%-4s] %-36s %s\n' "$status" "$name" "$detail"
}

capture_snapshot() {
    local remote_script custom_ctl_q
    custom_ctl_q=$(printf '%q' "$GARNETCTL_BIN")
    remote_script=$(printf 'CUSTOM_GARNETCTL=%s\n' "$custom_ctl_q"; cat <<'REMOTE_EOF'
set -u
echo "===OS==="
sw_vers 2>&1 || true
echo "===ARCH==="
uname -m 2>&1 || true
echo "===CPU_FEATURES==="
sysctl -n machdep.cpu.features 2>&1 || true
echo "===CSRUTIL==="
csrutil status 2>&1 || true
echo "===AUTHROOT==="
csrutil authenticated-root status 2>&1 || true
echo "===OPTIONS==="
ioreg -rd1 -p IODeviceTree -n options 2>&1 || true
echo "===SECUREBOOT==="
nvram 94b73556-2197-4702-82a8-3e1337dafbfb:AppleSecureBootPolicy 2>&1 || true
echo "===SF_FLAGS==="
ls -ldO /Library/Extensions /Library/KernelCollections /Library/GPUBundles "/Library/Application Support" /Library/Vulkan /usr/local/bin 2>&1 || true
echo "===KMUTIL_LOADED==="
kmutil showloaded 2>&1 | grep -Ei 'Lilu|AMFIAnchor|Garnet' || true
echo "===AMFIANCHOR==="
ioreg -r -c AMFIAnchor -l 2>&1 || true
echo "===GARNET_DRIVER==="
ioreg -r -c GarnetDriver -l 2>&1 || true
echo "===GARNET_PRIMARY_FB==="
ioreg -r -c AMDGarnetPrimaryFramebuffer -d 1 2>&1 || true
echo "===GARNET_AGDC==="
ioreg -r -c GarnetAGDC -d 1 2>&1 || true
echo "===GARNET_ACCEL==="
ioreg -r -c GarnetAccelerator -d 1 2>&1 || true
echo "===GARNET_FB==="
ioreg -r -c GarnetFramebuffer -d 1 2>&1 || true
echo "===EXT_FILES==="
for p in /Library/Extensions/Garnet.kext /Library/Extensions/GarnetAccel.kext /Library/KernelCollections/AuxiliaryKernelExtensions.kc /Library/GPUBundles/GarnetMetal.bundle; do
    if [ -L "$p" ]; then
        printf 'SYMLINK:%s\n' "$p"
    elif [ -e "$p" ]; then
        printf 'PRESENT:%s\n' "$p"
    else
        printf 'ABSENT:%s\n' "$p"
    fi
done
echo "===METAL_CODESIGN==="
codesign --verify --deep --strict /Library/GPUBundles/GarnetMetal.bundle 2>&1 && echo "CODESIGN_OK" || echo "CODESIGN_FAIL"
echo "===FIRMWARE_DIR==="
fw="/Library/Application Support/Garnet/firmware"
if [ -L "$fw" ]; then
    echo "FW_SYMLINK"
elif [ -d "$fw" ]; then
    ls -ld "$fw" 2>&1 || true
    stat -f 'UID=%u MODE=%Lp' "$fw" 2>&1 || true
    find "$fw" -type l -print | sed 's/^/FW_CHILD_SYMLINK:/'
    if [ -f "$fw/manifest.sha256" ]; then
        (cd "$fw" && shasum -a 256 -c manifest.sha256 >/dev/null 2>&1) && echo "FW_MANIFEST_OK" || echo "FW_MANIFEST_FAIL"
    else
        echo "FW_MANIFEST_MISSING"
    fi
else
    echo "FW_DIR_ABSENT"
fi
echo "===STUCK_PROCS==="
ps -axo pid,state,comm 2>&1 | awk '$2 ~ /U/ {print}' || true
echo "===GARNETCTL==="
CTL=""
if [ -n "${CUSTOM_GARNETCTL:-}" ]; then
    if [ -x "$CUSTOM_GARNETCTL" ]; then
        CTL="$CUSTOM_GARNETCTL"
    fi
else
    for cand in /Applications/Garnet.app/Contents/Resources/garnetctl "/Library/Application Support/Garnet/native/garnetctl"; do
        if [ -x "$cand" ]; then
            CTL="$cand"
            break
        fi
    done
fi
if [ -n "$CTL" ]; then
    echo "CTL_PATH=$CTL"
    echo "===GARNETCTL_STATUS_JSON==="
    "$CTL" status --json 2>&1 || true
    echo "===GARNETCTL_REBUILD_DRY==="
    "$CTL" rebuild-aux --dry-run 2>&1 && echo "REBUILD_DRY_OK" || echo "REBUILD_DRY_FAIL"
    echo "===GARNETCTL_VERIFY==="
    "$CTL" verify 2>&1 && echo "VERIFY_OK" || echo "VERIFY_FAIL"
else
    echo "CTL_ABSENT"
fi
echo "===END==="
REMOTE_EOF
)
    run_target "$remote_script" > "$EVIDENCE_DIR/snapshot.txt"
}

section() {
    local tag=$1
    awk -v s="===$tag===" '
        $0 == s { on=1; next }
        on && /^===.*===$/ { exit }
        on { print }
    ' "$EVIDENCE_DIR/snapshot.txt"
}

parse_csr_hex_le() {
    # Extracts <XXYYZZWW> from ioreg options and converts little-endian bytes to 0xWWZZYYXX.
    local raw
    raw=$(section OPTIONS | awk '/"csr-active-config"/ { if (match($0, /<[0-9a-fA-F ]+>/)) { s=substr($0, RSTART+1, RLENGTH-2); gsub(/ /, "", s); print tolower(s); exit } }')
    if [ "${#raw}" -ne 8 ]; then
        printf ''
        return 0
    fi
    local b0 b1 b2 b3
    b0=${raw:0:2}
    b1=${raw:2:2}
    b2=${raw:4:2}
    b3=${raw:6:2}
    printf '0x%s%s%s%s' "$b3" "$b2" "$b1" "$b0"
}

parse_boot_args() {
    section OPTIONS | awk '/"boot-args"/ { line=$0; sub(/^[^=]*=[ \t]*"/, "", line); sub(/"[ \t]*$/, "", line); print line; exit }'
}

check_common_host_health() {
    local os_ver arch cpu_feat stuck
    os_ver=$(section OS | awk -F':[ \t]+' '/ProductVersion/ {print $2; exit}' | tr -d '\r')
    arch=$(section ARCH | tr -d '\r\n')
    cpu_feat=$(section CPU_FEATURES)
    stuck=$(section STUCK_PROCS)

    case "$os_ver" in
        26|26.*) record_verdict PASS "macOS Version" "macOS $os_ver ($arch)";;
        *) record_verdict FAIL "macOS Version" "expected macOS 26.x, got '${os_ver:-unknown}'";;
    esac
    if [ "$arch" = x86_64 ]; then
        record_verdict PASS "Architecture" "x86_64"
    else
        record_verdict FAIL "Architecture" "expected x86_64, got '${arch:-unknown}'"
    fi
    case " $cpu_feat " in
        *' VMM '*) record_verdict FAIL "Bare Metal" "VMM hypervisor bit present";;
        *) record_verdict PASS "Bare Metal" "physical x86_64 host (no VMM bit)";;
    esac
    if [ -z "$stuck" ]; then
        record_verdict PASS "Process Health" "zero uninterruptible (U-state) processes"
    else
        record_verdict WARN "Process Health" "U-state processes present (inspect snapshot.txt)"
    fi
}

check_amfianchor_active() {
    local boot_args amfi_out
    boot_args=$(parse_boot_args)
    amfi_out=$(section AMFIANCHOR)
    case " $boot_args " in
        *' amfi=0x80 '*)
            record_verdict FAIL "AMFI Boot-Arg" "amfi=0x80 is still set in boot-args"
            ;;
        *)
            record_verdict PASS "AMFI Boot-Arg" "no amfi=0x80 in boot-args"
            ;;
    esac
    if printf '%s\n' "$amfi_out" | grep -q '"InstallStatus" = 1' \
        && printf '%s\n' "$amfi_out" | grep -q 'org.garnet.code-signing'; then
        record_verdict PASS "AMFIAnchor Trust" "InstallStatus=1 with org.garnet.code-signing loaded"
    else
        record_verdict FAIL "AMFIAnchor Trust" "AMFIAnchor InstallStatus=1 or org.garnet.code-signing missing"
    fi
}

check_firmware_verified() {
    local fw_out drv_out
    fw_out=$(section FIRMWARE_DIR)
    drv_out=$(section GARNET_DRIVER)
    if printf '%s\n' "$fw_out" | grep -q 'FW_MANIFEST_OK' \
        && ! printf '%s\n' "$fw_out" | grep -q 'FW_CHILD_SYMLINK:' \
        && printf '%s\n' "$fw_out" | grep -q 'UID=0 MODE=755'; then
        record_verdict PASS "Externalized Firmware Files" "root:wheel 0755, zero symlinks, manifest.sha256 verified"
    else
        record_verdict FAIL "Externalized Firmware Files" "firmware directory ownership, symlink, or manifest.sha256 check failed"
    fi
    if printf '%s\n' "$drv_out" | grep -q 'external-sha256-verified'; then
        record_verdict PASS "Kernel Firmware Source" "GarnetDriver reports external-sha256-verified"
    else
        record_verdict WARN "Kernel Firmware Source" "ASIC,FirmwareSource = external-sha256-verified not observed in GarnetDriver ioreg"
    fi
}

check_zero_gpu_faults() {
    local drv_out
    drv_out=$(section GARNET_DRIVER)
    if printf '%s\n' "$drv_out" | grep -Eq 'GPU HUNG|STOP LATCHED'; then
        record_verdict FAIL "GPU Health" "GPU HUNG or STOP LATCHED observed"
    elif printf '%s\n' "$drv_out" | grep -q '"IRQFaults" = 0'; then
        record_verdict PASS "GPU Health" "IRQFaults = 0"
    elif [ -n "$drv_out" ]; then
        record_verdict PASS "GPU Health" "GarnetDriver active, no hang/stop markers"
    else
        record_verdict FAIL "GPU Health" "GarnetDriver not present in IORegistry"
    fi
}

printf 'Garnet SIP / BootKC Experiment Tool (%s%s)\n' "$CMD" "${EXPERIMENT:+:$EXPERIMENT}"
printf 'Target: %s | Evidence: %s\n' "$([ "$MODE_LOCAL" -eq 1 ] && printf 'local' || printf '%s' "$TARGET_HOST")" "$EVIDENCE_DIR"

capture_snapshot

if [ "$CMD" = preflight ]; then
    check_common_host_health
    if [ -n "$BACKUP_FILE" ]; then
        if [ -f "$BACKUP_FILE" ] && [ ! -L "$BACKUP_FILE" ] && [ -s "$BACKUP_FILE" ]; then
            record_verdict PASS "Baseline Backup File" "verified non-empty regular file: $BACKUP_FILE"
        else
            record_verdict FAIL "Baseline Backup File" "missing, empty, or symlink: $BACKUP_FILE"
        fi
    else
        record_verdict WARN "Baseline Backup File" "pass --backup-file <path> to verify off-box config.plist backup"
    fi
    if [ -n "$ESP_MOUNT" ]; then
        local_base="$ESP_MOUNT/EFI/OC/config.plist.garnet-pre-garnet"
        local_rec="$ESP_MOUNT/EFI/OC/Tools/GarnetRecover.efi"
        esp_probe=$(run_target "esp=$(printf '%q' "$ESP_MOUNT")
if [ -f \"\$esp/EFI/OC/config.plist.garnet-pre-garnet\" ] && [ ! -L \"\$esp/EFI/OC/config.plist.garnet-pre-garnet\" ]; then echo BASE_PRESENT; else echo BASE_MISSING; fi
if [ -f \"\$esp/EFI/OC/Tools/GarnetRecover.efi\" ] && [ ! -L \"\$esp/EFI/OC/Tools/GarnetRecover.efi\" ]; then echo REC_PRESENT; else echo REC_MISSING; fi" || true)
        if printf '%s\n' "$esp_probe" | grep -qx 'BASE_PRESENT'; then
            record_verdict PASS "ESP Baseline Backup" "present at $local_base"
        else
            record_verdict WARN "ESP Baseline Backup" "config.plist.garnet-pre-garnet not found under $ESP_MOUNT/EFI/OC/"
        fi
        if printf '%s\n' "$esp_probe" | grep -qx 'REC_PRESENT'; then
            record_verdict PASS "GarnetRecover.efi" "present at $local_rec"
        else
            record_verdict FAIL "GarnetRecover.efi" "missing at $local_rec"
        fi
    else
        record_verdict WARN "ESP Recovery Check" "pass --esp-mount <mounted-esp> if verifying on-ESP backup & GarnetRecover.efi"
    fi
    if [ "$RESCUE_USB_CONFIRMED" -eq 1 ]; then
        record_verdict PASS "USB Rescue Stick" "operator confirmed tested USB OpenCore rescue stick"
    else
        record_verdict WARN "USB Rescue Stick" "pass --rescue-usb-confirmed once a known-good USB OpenCore stick is ready"
    fi
else
    check_common_host_health
    CSR_HEX=$(parse_csr_hex_le)
    CSR_VAL=$(( ${CSR_HEX:-0x0} ))
    AUTHROOT=$(section AUTHROOT)
    CSRUTIL=$(section CSRUTIL)
    LOADED=$(section KMUTIL_LOADED)
    EXTS=$(section EXT_FILES)

    case "$EXPERIMENT" in
        e0)
            record_verdict PASS "E0 CSR Snapshot" "csr-active-config=${CSR_HEX:-unknown}"
            record_verdict PASS "E0 Authenticated Root" "$(printf '%s' "$AUTHROOT" | tr '\n' ' ')"
            if [ -n "$(section SF_FLAGS)" ]; then
                record_verdict PASS "E0 SF_RESTRICTED Audit" "captured ls -ldO flags to snapshot.txt"
            else
                record_verdict FAIL "E0 SF_RESTRICTED Audit" "failed to capture ls -ldO flags"
            fi
            record_verdict PASS "E0 SecureBootPolicy" "$(section SECUREBOOT | tr '\n' ' ')"
            ;;
        e1)
            if [ $(( CSR_VAL & 0x0003 )) -eq 3 ] && [ $(( CSR_VAL & 0x0800 )) -eq 0 ]; then
                record_verdict PASS "E1 CSR Mask 0x0003" "csr-active-config=$CSR_HEX (0x0003 set, 0x0800 clear)"
            else
                record_verdict FAIL "E1 CSR Mask 0x0003" "expected 0x0003 with 0x0800 clear, got ${CSR_HEX:-unknown}"
            fi
            if printf '%s\n' "$AUTHROOT" | grep -qi 'Authenticated Root status: enabled'; then
                record_verdict PASS "E1 Authenticated Root (SSV)" "enabled (sealed)"
            else
                record_verdict FAIL "E1 Authenticated Root (SSV)" "not enabled: $(printf '%s' "$AUTHROOT" | tr '\n' ' ')"
            fi
            check_amfianchor_active
            if printf '%s\n' "$LOADED" | grep -q 'org.garnet.driver' \
                && printf '%s\n' "$LOADED" | grep -q 'org.garnet.accel'; then
                record_verdict PASS "E1 Garnet Kexts Loaded" "org.garnet.driver + org.garnet.accel loaded"
            else
                record_verdict FAIL "E1 Garnet Kexts Loaded" "missing org.garnet.driver or org.garnet.accel in kmutil showloaded"
            fi
            check_zero_gpu_faults
            if section GARNETCTL | grep -q 'REBUILD_DRY_OK'; then
                record_verdict PASS "E1 rebuild-aux Dry-Run" "garnetctl rebuild-aux --dry-run passed"
            else
                record_verdict WARN "E1 rebuild-aux Dry-Run" "garnetctl rebuild-aux --dry-run unavailable or failed (check snapshot.txt)"
            fi
            ;;
        e4)
            if [ -n "$CSR_HEX" ] && [ "$CSR_VAL" -eq 0 ]; then
                record_verdict PASS "E4 Full SIP CSR" "csr-active-config=0x00000000"
            else
                record_verdict FAIL "E4 Full SIP CSR" "expected 0x00000000, got ${CSR_HEX:-unknown}"
            fi
            if printf '%s\n' "$CSRUTIL" | grep -qi 'status: enabled' \
                && printf '%s\n' "$AUTHROOT" | grep -qi 'Authenticated Root status: enabled'; then
                record_verdict PASS "E4 SIP + SSV Enabled" "csrutil enabled and Authenticated Root enabled"
            else
                record_verdict FAIL "E4 SIP + SSV Enabled" "SIP or Authenticated Root not fully enabled"
            fi
            check_amfianchor_active
            if printf '%s\n' "$LOADED" | grep -q 'as.vit9696.Lilu' \
                && printf '%s\n' "$LOADED" | grep -q 'AMFIAnchor'; then
                record_verdict PASS "E4 BootKC Trust Chain" "Lilu + AMFIAnchor loaded under Full SIP"
            else
                record_verdict FAIL "E4 BootKC Trust Chain" "Lilu or AMFIAnchor missing from kmutil showloaded"
            fi
            if section METAL_CODESIGN | grep -q 'CODESIGN_OK'; then
                record_verdict PASS "E4 GarnetMetal Signature" "codesign --verify --deep --strict passed"
            else
                record_verdict FAIL "E4 GarnetMetal Signature" "GarnetMetal.bundle signature verification failed"
            fi
            ;;
        e5a)
            check_firmware_verified
            if printf '%s\n' "$LOADED" | grep -q 'org.garnet.driver' \
                && printf '%s\n' "$LOADED" | grep -q 'org.garnet.accel'; then
                record_verdict PASS "E5a Garnet Stack Loaded" "org.garnet.driver + org.garnet.accel loaded"
            else
                record_verdict FAIL "E5a Garnet Stack Loaded" "driver or accel kext not loaded"
            fi
            check_zero_gpu_faults
            ;;
        e5b)
            check_firmware_verified
            if printf '%s\n' "$LOADED" | grep -q 'org.garnet.driver'; then
                record_verdict PASS "E5b BootKC Garnet.kext" "org.garnet.driver loaded"
            else
                record_verdict FAIL "E5b BootKC Garnet.kext" "org.garnet.driver not loaded"
            fi
            if [ -n "$(section GARNET_PRIMARY_FB)" ] && [ -n "$(section GARNET_AGDC)" ]; then
                record_verdict PASS "E5b Late-Bound PrimaryFB & AGDC" "AMDGarnetPrimaryFramebuffer + GarnetAGDC active"
            else
                record_verdict FAIL "E5b Late-Bound PrimaryFB & AGDC" "PrimaryFB or GarnetAGDC missing in IORegistry"
            fi
            check_zero_gpu_faults
            ;;
        e5c)
            if [ -n "$CSR_HEX" ] && [ "$CSR_VAL" -eq 0 ]; then
                record_verdict PASS "E5c SIP Policy" "Full SIP ON (0x00000000)"
            elif [ $(( CSR_VAL & 0x0003 )) -eq 3 ] && [ $(( CSR_VAL & 0x0800 )) -eq 0 ]; then
                record_verdict WARN "E5c SIP Policy" "0x0003 SSV-sealed bring-up step; flip to 0x00000000 to complete Full SIP certification"
            else
                record_verdict FAIL "E5c SIP Policy" "unexpected csr-active-config=${CSR_HEX:-unknown}"
            fi
            if printf '%s\n' "$EXTS" | grep -q 'ABSENT:/Library/Extensions/Garnet.kext' \
                && printf '%s\n' "$EXTS" | grep -q 'ABSENT:/Library/Extensions/GarnetAccel.kext'; then
                record_verdict PASS "E5c Zero /Library/Extensions Kexts" "no Garnet*.kext in /Library/Extensions/"
            else
                record_verdict FAIL "E5c Zero /Library/Extensions Kexts" "legacy Garnet*.kext still present in /Library/Extensions/"
            fi
            check_amfianchor_active
            check_firmware_verified
            if printf '%s\n' "$LOADED" | grep -q 'org.garnet.driver' \
                && printf '%s\n' "$LOADED" | grep -q 'org.garnet.accel' \
                && [ -n "$(section GARNET_ACCEL)" ] \
                && [ -n "$(section GARNET_FB)" ]; then
                record_verdict PASS "E5c Full BootKC Metal Stack" "Garnet + GarnetAccel + GarnetAccelerator + GarnetFramebuffer active"
            else
                record_verdict FAIL "E5c Full BootKC Metal Stack" "BootKC driver or accelerator services incomplete"
            fi
            check_zero_gpu_faults
            ;;
        e6)
            if [ -n "$CSR_HEX" ] && [ "$CSR_VAL" -eq 0 ] \
                && printf '%s\n' "$CSRUTIL" | grep -qi 'status: enabled' \
                && printf '%s\n' "$AUTHROOT" | grep -qi 'Authenticated Root status: enabled'; then
                record_verdict PASS "E6 Full SIP + SSV Sealed" "csr-active-config=0x00000000, csrutil enabled, SSV enabled"
            else
                record_verdict FAIL "E6 Full SIP + SSV Sealed" "Full SIP or SSV check failed (csr=${CSR_HEX:-unknown})"
            fi
            record_verdict PASS "E6 SecureBootModel Probe" "$(section SECUREBOOT | tr '\n' ' ')"
            if printf '%s\n' "$EXTS" | grep -q 'ABSENT:/Library/Extensions/Garnet.kext' \
                && printf '%s\n' "$EXTS" | grep -q 'ABSENT:/Library/Extensions/GarnetAccel.kext'; then
                record_verdict PASS "E6 Zero AuxKC Garnet Kexts" "no Garnet*.kext in /Library/Extensions/"
            else
                record_verdict FAIL "E6 Zero AuxKC Garnet Kexts" "legacy Garnet*.kext still present in /Library/Extensions/"
            fi
            check_amfianchor_active
            check_firmware_verified
            if printf '%s\n' "$LOADED" | grep -q 'org.garnet.driver' \
                && printf '%s\n' "$LOADED" | grep -q 'org.garnet.accel' \
                && [ -n "$(section GARNET_ACCEL)" ]; then
                record_verdict PASS "E6 BootKC Stack Active" "Garnet + GarnetAccel + GarnetAccelerator active"
            else
                record_verdict FAIL "E6 BootKC Stack Active" "Garnet BootKC stack incomplete"
            fi
            check_zero_gpu_faults
            if section GARNETCTL | grep -q '"sipKextFsState" : "full-sip"' \
                && section GARNETCTL | grep -q '"authenticatedRootState" : "sealed"' \
                && section GARNETCTL | grep -q '"amfiState" : "enabled-via-amfianchor"'; then
                record_verdict PASS "E6 3-Axis Security Posture" "garnetctl status --json confirms full-sip + sealed + enabled-via-amfianchor"
            else
                record_verdict WARN "E6 3-Axis Security Posture" "garnetctl status --json did not confirm all 3 axes (inspect snapshot.txt)"
            fi
            if section GARNETCTL | grep -q 'VERIFY_OK'; then
                record_verdict PASS "E6 garnetctl verify" "PASS"
            else
                record_verdict WARN "E6 garnetctl verify" "garnetctl verify unavailable or failed (inspect snapshot.txt)"
            fi
            ;;
    esac
fi

printf 'SUMMARY: pass=%d warn=%d fail=%d verdict_tsv=%s\n' "$PASS_COUNT" "$WARN_COUNT" "$FAIL_COUNT" "$VERDICT_FILE"
[ "$FAIL_COUNT" -eq 0 ]
