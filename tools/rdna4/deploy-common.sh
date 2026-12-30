# Shared by install-native.sh and uninstall-native.sh (sourced; bash 3.2 compatible).
# Every absolute path goes through $R so tests/install-native-test.sh can run both scripts against a scratch tree
# with stub commands. On a real machine RDNA4_DEPLOY_ROOT is unset and $R is empty.
R=${RDNA4_DEPLOY_ROOT:-}
buddy=${RDNA4_PLISTBUDDY:-/usr/libexec/PlistBuddy}
guid=7C436110-AB2A-4BBB-A880-FE41995C9F82
GARNET_SUPPORT_ROOT="$R/Library/Application Support/Garnet"
support="$GARNET_SUPPORT_ROOT/native"
GARNET_PSO_PREWARM_CACHE_DIR="$GARNET_SUPPORT_ROOT/cache/pso-prewarm"
# Sandboxed video processes (WebKit.GPU) may read /Library/GPUBundles but not /Library/Application Support.
GARNET_VULKAN_BUNDLE_PATH="$R/Library/GPUBundles/GarnetVulkan.bundle"
GARNET_SHARED_RADV_PATH="$GARNET_VULKAN_BUNDLE_PATH/Contents/Resources/libvulkan_radeon.dylib"
GARNET_BACKUPS_DIR="$GARNET_SUPPORT_ROOT/backups"
GARNET_LOGS_DIR="$R/Library/Logs/Garnet"
GARNET_TRANSLATE_LOGS_DIR="$R/Library/Logs/GarnetTranslate"
GARNET_XLATE_DUMP_DIR="$R/private/tmp/garnet-xlate"
GARNET_SPV_CACHE_DIR="$R/private/var/tmp/garnet-spv"
LEGACY_RDNA4_SUPPORT_DIR="$R/Library/Application Support/RDNA4/native"
LEGACY_RDNA4_XLATE_DUMP_DIR="$R/private/tmp/rdna4m"
aux="$R/Library/KernelCollections/AuxiliaryKernelExtensions.kc"

# The standalone Garnet components this delivery owns:
# - Garnet.kext (org.garnet.driver) lives in /Library/Extensions (Aux KC),
#   because AMDGarnetPrimaryFramebuffer inherits IOFramebuffer (IOGraphicsFamily),
#   which lives in SystemKernelExtensions.kc (not BootKernelExtensions.kc).
# - GarnetAccel.kext (org.garnet.accel) lives in /Library/Extensions (Aux KC)
# - GarnetMetal.bundle (org.garnet.metal) lives in /Library/GPUBundles
# Retired pre-Garnet components (RDNA4Bringup, RDNA4Accel, RDNA4FB,
# RDNA4Metal, Navi48*) are backup-and-remove only; never rewrite another vendor's kext
# (including WhateverGreen or a user-installed Lilu).
GARNET_BUNDLE=Garnet.kext
GARNET_BUNDLE_ID=org.garnet.driver
GARNET_EXECUTABLE=Garnet
HDAU_BUNDLE=GarnetHDAU.kext
HDAU_BUNDLE_ID=org.garnet.hdau
HDAU_EXECUTABLE=GarnetHDAU
ACCEL_BUNDLE=GarnetAccel.kext
ACCEL_BUNDLE_ID=org.garnet.accel
ACCEL_EXECUTABLE=GarnetAccel
SMC_BUNDLE=SMCGarnetGPU.kext
SMC_BUNDLE_ID=org.garnet.smc
SMC_EXECUTABLE=SMCGarnetGPU
METAL_BUNDLE=GarnetMetal.bundle
METAL_BUNDLE_ID=org.garnet.metal
VADRIVER_BUNDLE=GarnetVADriver.bundle
VADRIVER_BUNDLE_ID=org.garnet.GarnetVADriver
VADRIVER_EXECUTABLE=GarnetVADriver
ZINK_GL_BUNDLE=GarnetZinkGLDriver.bundle
ZINK_GL_BUNDLE_ID=org.garnet.GarnetZinkGLDriver
ZINK_GL_EXECUTABLE=GarnetZinkGLDriver
DELIVERY_MANIFEST_FORMAT=garnet-delivery-v1

fail() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
note() { printf '%s\n' "$*"; }
# OpenCore verifies EFI/OC against vault.plist whenever that file exists, whatever
# Misc -> Security -> Vault says, so changing any file there would stop the next boot.
refuse_vaulted_opencore() {  # $1 EFI/OC directory
    [ ! -e "$1/vault.plist" ] && [ ! -L "$1/vault.plist" ] \
        || fail "OpenCore is vaulted ($1/vault.plist exists); nothing was changed. Turn the vault off and remove vault.plist and vault.sig, then sign it again afterwards"
}
# A GarnetMetal built without RDNA4_RELEASE=1 keeps lock-order checks that abort()
# the host process, WindowServer included. Their message identifies such a build.
require_release_metal_bundle() {  # $1 bundle
    local bin="$1/Contents/MacOS/GarnetMetal" rc=0
    [ -f "$bin" ] || fail "Missing GarnetMetal executable: $bin"
    LC_ALL=C grep -q -F 'GARNET LOCK ORDER VIOLATION' "$bin" || rc=$?
    case "$rc" in
        1) return 0;;
        0) ;;
        *) fail "Cannot read GarnetMetal executable: $bin";;
    esac
    [ "${GARNET_ALLOW_DEV_BUNDLE:-0}" = 1 ] \
        || fail 'GarnetMetal.bundle is a development build (no RDNA4_RELEASE=1); rebuild it, or set GARNET_ALLOW_DEV_BUNDLE=1 to install it anyway'
    note 'WARNING: installing a development build of GarnetMetal.bundle (GARNET_ALLOW_DEV_BUNDLE=1)'
}
launch_job_loaded() { launchctl print "system/$1" >/dev/null 2>&1; }

# FAT32 cluster rounding + backup headroom floor (4096 KiB = 4 MiB).
GARNET_ESP_SPACE_MARGIN_KIB=4096

# Disk usage of a file or directory in KiB (0 if absent). Bash 3.2 + GNU/BSD portable.
path_kib() {  # $1 path -> stdout integer KiB
    local p=$1 out
    if [ -z "$p" ] || { [ ! -e "$p" ] && [ ! -L "$p" ]; }; then
        printf '0\n'
        return 0
    fi
    out=$(du -sk "$p" 2>/dev/null | awk '{print $1; exit}') || out=
    case "$out" in
        ''|*[!0-9]*) fail "Unable to measure disk usage for $p" ;;
    esac
    printf '%s\n' "$out"
}

# Available free space on an ESP mount/directory in KiB via POSIX df -kP.
# Test hook: GARNET_ESP_FREE_KIB_OVERRIDE overrides the df query with a non-negative integer KiB.
esp_available_kib() {  # $1 esp_path -> stdout integer KiB
    local esp=$1 avail
    if [ -n "${GARNET_ESP_FREE_KIB_OVERRIDE:-}" ]; then
        avail=$GARNET_ESP_FREE_KIB_OVERRIDE
        case "$avail" in
            ''|*[!0-9]*) fail "Invalid GARNET_ESP_FREE_KIB_OVERRIDE: $avail" ;;
        esac
        printf '%s\n' "$avail"
        return 0
    fi
    avail=$(df -kP "$esp" 2>/dev/null | awk 'NR==2 {print $4; exit}') || avail=
    case "$avail" in
        ''|*[!0-9]*) fail "Unable to determine free space on ESP ($esp)" ;;
    esac
    printf '%s\n' "$avail"
}

# Preflight ESP free space before mutating EFI/OC/{Kexts,Tools,config.plist}.
# Usage: check_esp_free_space ESP_PATH [MARGIN_KIB] -- SRC1 DEST1 [SRC2 DEST2 ...]
# Net required KiB = max(MARGIN_KIB, sum(du -sk SRC) - sum(du -sk existing DEST) + MARGIN_KIB).
# Fails closed with zero ESP mutations when available KiB < needed KiB.
check_esp_free_space() {
    local esp=$1 margin=$GARNET_ESP_SPACE_MARGIN_KIB
    shift
    if [ $# -gt 0 ] && [ "$1" != "--" ]; then
        margin=$1
        shift
    fi
    case "$margin" in
        ''|*[!0-9]*) fail "Invalid ESP space margin: $margin" ;;
    esac
    [ $# -gt 0 ] && [ "$1" = "--" ] && shift
    [ $(( $# % 2 )) -eq 0 ] || fail "check_esp_free_space requires SRC DEST pairs"

    local staged_kib=0 replaced_kib=0 src dst k
    while [ $# -ge 2 ]; do
        src=$1
        dst=$2
        shift 2
        if [ -n "$src" ]; then
            k=$(path_kib "$src")
            staged_kib=$((staged_kib + k))
        fi
        if [ -n "$dst" ] && [ -e "$dst" ] && [ ! -L "$dst" ]; then
            k=$(path_kib "$dst")
            replaced_kib=$((replaced_kib + k))
        fi
    done

    local net_delta=$((staged_kib - replaced_kib))
    local needed_kib=$((net_delta + margin))
    if [ "$needed_kib" -lt "$margin" ]; then
        needed_kib=$margin
    fi

    local avail_kib
    avail_kib=$(esp_available_kib "$esp")
    if [ "$avail_kib" -lt "$needed_kib" ]; then
        fail "Insufficient free space on ESP ($esp): ${avail_kib} KiB available, need at least ${needed_kib} KiB (staged ${staged_kib} KiB - replaced ${replaced_kib} KiB + ${margin} KiB margin). Free space on the EFI partition before retrying."
    fi
    ESP_FREE_PREFLIGHT_AVAIL_KIB=$avail_kib
    ESP_FREE_PREFLIGHT_NEEDED_KIB=$needed_kib
    ESP_FREE_PREFLIGHT_STAGED_KIB=$staged_kib
    ESP_FREE_PREFLIGHT_REPLACED_KIB=$replaced_kib
    return 0
}

# True when SIP Filesystem Protections (CSR_ALLOW_UNRESTRICTED_FS, bit 0x2) are disabled,
# allowing writes/removals under /Library/GPUBundles (SF_RESTRICTED).
sip_fs_protections_disabled() {
    local csrutil_bin=${GARNET_CSRUTIL_BIN:-} ioreg_bin=${GARNET_IOREG_BIN:-}
    local csr_out ioreg_out raw_hex b0 val
    if [ -z "$csrutil_bin" ]; then
        if [ -x /usr/bin/csrutil ]; then
            csrutil_bin=/usr/bin/csrutil
        else
            csrutil_bin=$(command -v csrutil 2>/dev/null || :)
        fi
    fi
    if [ -z "$ioreg_bin" ]; then
        if [ -x /usr/sbin/ioreg ]; then
            ioreg_bin=/usr/sbin/ioreg
        else
            ioreg_bin=$(command -v ioreg 2>/dev/null || :)
        fi
    fi
    if [ -n "$csrutil_bin" ]; then
        csr_out=$("$csrutil_bin" status 2>/dev/null || :)
        case "$csr_out" in
            *"System Integrity Protection status: disabled."*|\
            *"Filesystem Protections: disabled"*)
                return 0
                ;;
        esac
    fi
    if [ -n "$ioreg_bin" ]; then
        ioreg_out=$("$ioreg_bin" -rd1 -p IODeviceTree -n options 2>/dev/null || :)
        raw_hex=$(printf '%s\n' "$ioreg_out" | awk '
            /"csr-active-config"/ {
                if (match($0, /<[0-9A-Fa-f ]+>/)) {
                    s = substr($0, RSTART + 1, RLENGTH - 2)
                    gsub(/[[:space:]]+/, "", s)
                    print s
                    exit
                }
            }
        ')
        if [ "${#raw_hex}" -eq 8 ]; then
            # IODeviceTree csr-active-config is little-endian; bit 0x2 is in byte 0.
            b0=${raw_hex%??????}
            case "$b0" in
                [0-9A-Fa-f][0-9A-Fa-f])
                    val=$((16#$b0))
                    if [ $((val & 2)) -ne 0 ]; then
                        return 0
                    fi
                    ;;
            esac
        fi
    fi
    return 1
}

require_gpubundles_sip_writable() {  # $1 operation label
    local op=${1:-modify}
    # Preserve test-sysroot runs unless explicit SIP test stubs are supplied.
    if [ -n "$R" ] && [ -z "${GARNET_CSRUTIL_BIN:-}" ] && [ -z "${GARNET_IOREG_BIN:-}" ]; then
        return 0
    fi
    if ! sip_fs_protections_disabled; then
        fail "Full SIP protects /Library/GPUBundles (SF_RESTRICTED) and blocks $op of GarnetMetal.bundle / GarnetVADriver.bundle. Temporarily disable Filesystem Protections (csr-active-config 0x0002 or 0x0003, or macOS Recovery) before installing, upgrading, or uninstalling, then re-lock SIP to 0x00000000 for daily BootKC use."
    fi
}

# Boot-args the native profile sets: production Garnet features default ON in the kext;
# legacy ad-hoc signing still adds amfi=0x80 (omitted in AMFIAnchor mode).
RDNA4_ARGS_BASE=''
RDNA4_ARGS_NATIVE='amfi=0x80'
RDNA4_ARGS_VM='garnet-stage=0'

# Drop every token this project owns, in current or retired spellings, plus the ones the installer adds (amfi, -radvesa).
strip_args() {  # $1 boot-args -> stdout
    local kept= flag
    for flag in $1; do
        case "$flag" in garnet|garnet=*|garnet-*|rdna4bringup*|rdna4-*|navi48bringup*|navi48-*|amfi=*|-radvesa) ;; *) kept="$kept $flag";; esac
    done
    printf '%s\n' "${kept# }"
}
# Drop retired spellings and profile/installer-managed tokens while preserving user opt-in garnet-* flags
# (e.g. garnet-pat-wc=1, garnet-s3=1, garnet-multi-display=1, garnet-vrr=1, garnet-audio=1, garnet-gfxoff=1, garnet-mes-umq=1).
strip_install_args() {  # $1 boot-args -> stdout
    local kept= flag
    for flag in $1; do
        case "$flag" in
            garnet|garnet=*|garnet-stage=*|garnet-apps-all*|rdna4bringup*|rdna4-*|navi48bringup*|navi48-*|amfi=*|-radvesa) ;;
            *) kept="$kept $flag";;
        esac
    done
    printf '%s\n' "${kept# }"
}
profile_args() {  # $1 old boot-args, $2 profile, [$3 reset_boot_args=0|1], [$4 omit_amfi=0|1] -> stdout
    local base extra out= tok reset=${3:-0} omit_amfi=${4:-0}
    if [ "$reset" -eq 1 ]; then
        base=$(strip_args "$1")
    else
        base=$(strip_install_args "$1")
    fi
    case "$2" in
        native)
            if [ "$omit_amfi" -eq 1 ]; then
                extra="$RDNA4_ARGS_BASE"
            else
                extra="$RDNA4_ARGS_BASE $RDNA4_ARGS_NATIVE"
            fi;;
        vm-load-only) extra="$RDNA4_ARGS_BASE $RDNA4_ARGS_VM";;
        *) return 1;;
    esac
    for tok in $base $extra; do out="$out $tok"; done
    printf '%s\n' "${out# }"
}
legacy_args() {  # $1 boot-args -> pre-Garnet tokens still present (GarnetBootArgs.h honours rdna4-* with a log line)
    local out= flag
    for flag in $1; do case "$flag" in rdna4bringup*|rdna4-*|navi48bringup*|navi48-*) out="$out $flag";; esac; done
    printf '%s\n' "${out# }"
}

# Rename legacy tokens in place (navi48bringup/rdna4bringup -> garnet, navi48-X/rdna4-X -> garnet-X); a token whose
# current spelling is already set is dropped. *-apps-all is retired and dropped.
migrate_args() {  # $1 boot-args -> stdout
    local out= flag name new
    for flag in $1; do
        case "$flag" in
            garnet-apps-all*|navi48-apps-all*|rdna4-apps-all*) continue;;
            navi48bringup*) new="garnet${flag#navi48bringup}";;
            rdna4bringup*) new="garnet${flag#rdna4bringup}";;
            navi48-*) new="garnet-${flag#navi48-}";;
            rdna4-*) new="garnet-${flag#rdna4-}";;
            *) out="$out $flag"; continue;;
        esac
        name=${new%%=*}
        case " $1 " in *" $name="*|*" $name "*) continue;; esac
        out="$out $new"
    done
    printf '%s\n' "${out# }"
}

# Retired pre-Garnet and boot-activation artefacts. Code, plists and kexts are moved into the backup; caches and dump dirs are moved/deleted.
LEGACY_DAEMONS='com.garnet.native com.garnet.native-translate com.navi44.native com.navi44.translate com.navi48.translate com.navi44.desktop-test com.rdna4.translate com.rdna4.native com.rdna4.native-translate'
legacy_moves() {
    local d
    for d in $LEGACY_DAEMONS; do printf '%s\n' "$R/Library/LaunchDaemons/$d.plist"; done
    printf '%s\n' \
        "$support/activate-native.sh" \
        "$support/publish-metal" \
        "$support/native-translate" \
        "$R/Library/Extensions/Navi48Accel.kext" \
        "$R/Library/Extensions/Navi48Bringup.kext" \
        "$R/Library/Extensions/Navi48FB.kext" \
        "$R/Library/GPUBundles/Navi48Metal.bundle" \
        "$R/Library/Extensions/RDNA4Accel.kext" \
        "$R/Library/Extensions/RDNA4Bringup.kext" \
        "$R/Library/Extensions/RDNA4FB.kext" \
        "$R/Library/GPUBundles/RDNA4Metal.bundle" \
        "$R/usr/local/navi48" \
        "$R/usr/local/rdna4" \
        "$R/Library/Application Support/Navi44/native" \
        "$LEGACY_RDNA4_SUPPORT_DIR"
}
legacy_deletes() {
    local p
    for p in "$R"/private/tmp/n48m* "$R"/private/var/tmp/n48m* \
        "$LEGACY_RDNA4_XLATE_DUMP_DIR" \
        "$R"/private/tmp/garnet-translate* "$R"/private/var/tmp/garnet-translate*; do
        [ -e "$p" ] || [ -L "$p" ] && printf '%s\n' "$p"
    done
    return 0
}
legacy_present() {  # stdout: every legacy path that exists now
    local p
    { legacy_moves; legacy_deletes; } | while IFS= read -r p; do [ -e "$p" ] || [ -L "$p" ] && printf '%s\n' "$p"; done
    return 0
}
remove_legacy() {  # $1 backup dir
    local d p n=0 dest
    for d in $LEGACY_DAEMONS; do
        if [ -e "$R/Library/LaunchDaemons/$d.plist" ]; then
            launchctl bootout "system/$d" >/dev/null 2>&1 || :
            note "legacy: stopped $d"
        fi
    done
    mkdir -p "$1/legacy"
    : > "$1/legacy-map.tsv"
    while IFS= read -r p; do
        [ -e "$p" ] || [ -L "$p" ] || continue
        n=$((n+1))
        dest="$1/legacy/$n-${p##*/}"
        mv "$p" "$dest"
        printf '%s\t%s\n' "$p" "$dest" >> "$1/legacy-map.tsv"
        note "legacy: moved $p -> $dest"
    done < <(legacy_moves)
    while IFS= read -r p; do
        [ -n "$p" ] || continue
        [ -e "$p" ] || [ -L "$p" ] || continue
        n=$((n+1))
        dest="$1/legacy-cache/$n-${p##*/}"
        mkdir -p "${dest%/*}"
        mv "$p" "$dest"
        printf '%s\t%s\n' "$p" "$dest" >> "$1/legacy-map.tsv"
        note "legacy: moved cache $p -> $dest"
    done < <(legacy_deletes)
}

# OpenCore Kernel.Add: 0..n entries. Prints "index<TAB>BundlePath<TAB>Enabled".
kernel_add_list() {  # $1 config
    local i b e
    for ((i=0; ; i++)); do
        if ! b=$($buddy -c "Print :Kernel:Add:$i:BundlePath" "$1" 2>/dev/null); then
            # A valid list ends here. An entry that exists but has no BundlePath
            # is corruption and must not be mistaken for a short list.
            $buddy -c "Print :Kernel:Add:$i" "$1" >/dev/null 2>&1 && return 1
            break
        fi
        if ! e=$($buddy -c "Print :Kernel:Add:$i:Enabled" "$1" 2>/dev/null); then
            $buddy -c "Print :Kernel:Add:$i" "$1" >/dev/null 2>&1 && return 1
            e=false
        fi
        printf '%s\t%s\t%s\n' "$i" "$b" "$e"
    done
}
kernel_indices_bundle() {  # $1 config, $2 exact BundlePath -> one index per line
    local i b e list
    list=$(kernel_add_list "$1") || return 1
    while IFS=$'\t' read -r i b e; do
        [ "$b" != "$2" ] || printf '%s\n' "$i"
    done <<< "$list"
}
kernel_get() {  # $1 config, $2 index, $3 key
    $buddy -c "Print :Kernel:Add:$2:$3" "$1"
}
kernel_unique_index() {  # $1 config, $2 bundle basename -> index; nonzero if absent/duplicate
    local indices count
    indices=$(kernel_indices_bundle "$1" "$2")
    [ -n "$indices" ] || return 1
    count=$(printf '%s\n' "$indices" | wc -l | tr -d ' ')
    [ "$count" -eq 1 ] || return 2
    printf '%s\n' "$indices"
}
kernel_delete_bundle() {  # $1 config, $2 exact BundlePath
    local indices value k
    local -a items
    indices=$(kernel_indices_bundle "$1" "$2")
    [ -n "$indices" ] || return 0
    items=($indices)
    for ((k=${#items[@]}-1; k>=0; k--)); do
        value=$(kernel_get "$1" "${items[k]}" BundlePath) || value=
        note "config: remove managed entry ${items[k]} ($value)"
        $buddy -c "Delete :Kernel:Add:${items[k]}" "$1"
    done
}
kernel_disable_bundle() {  # $1 config, $2 exact BundlePath
    local i b e list
    list=$(kernel_add_list "$1") || return 1
    while IFS=$'\t' read -r i b e; do
        [ "$b" != "$2" ] || $buddy -c "Set :Kernel:Add:$i:Enabled false" "$1"
    done <<< "$list"
}

# A build must provide this machine-readable record next to MANIFEST.txt.
# Accepted lines are KEY=VALUE, KEY: VALUE, or KEY<TAB>VALUE.
manifest_value() {  # $1 file, $2 key
    awk -v want="$2" '
        BEGIN { n = length(want) }
        index($0, want "=") == 1 { print substr($0, n + 2); exit }
        index($0, want ":") == 1 {
            value = substr($0, n + 2)
            sub(/^[ \t]+/, "", value)
            print value
            exit
        }
        index($0, want "\t") == 1 { print substr($0, n + 2); exit }
    ' "$1"
}
manifest_any() {  # $1 file, $2.. aliases
    local file=$1 value key
    shift
    for key in "$@"; do
        value=$(manifest_value "$file" "$key")
        if [ -n "$value" ]; then
            printf '%s\n' "$value"
            return 0
        fi
    done
    return 1
}
manifest_require() {  # $1 file, $2 logical name, $3.. aliases
    local file=$1 name=$2 value
    shift 2
    value=$(manifest_any "$file" "$@") || fail "Build manifest $file is missing $name"
    printf '%s\n' "$value"
}
delivery_manifest() {  # $1 payload dir
    local file
    for file in "$1/DELIVERY-MANIFEST.txt" "$1/BUILD-MANIFEST.txt" "$1/build-manifest.txt" "$1/MANIFEST.txt"; do
        [ -f "$file" ] || continue
        [ "$(manifest_any "$file" FORMAT BUILD_MANIFEST_FORMAT)" = "$DELIVERY_MANIFEST_FORMAT" ] || continue
        printf '%s\n' "$file"
        return 0
    done
    fail "No $DELIVERY_MANIFEST_FORMAT build manifest in $1"
}
sha256_file() { shasum -a 256 "$1" | awk '{print $1}'; }
plist_value() {  # $1 plist, $2 key
    $buddy -c "Print :$2" "$1"
}
bundle_value() {  # $1 kext/bundle, $2 Info.plist key
    plist_value "$1/Contents/Info.plist" "$2"
}
verify_bundle_identity() {  # $1 bundle, $2 id, $3 executable, $4 label
    local bundle=$1 expected_id=$2 expected_executable=$3 label=$4 actual
    [ -d "$bundle" ] && [ ! -L "$bundle" ] || fail "$label is missing or is a symbolic link: $bundle"
    [ -f "$bundle/Contents/Info.plist" ] && [ ! -L "$bundle/Contents/Info.plist" ] \
        || fail "$label has no regular Contents/Info.plist"
    [ -f "$bundle/Contents/MacOS/$expected_executable" ] \
        && [ ! -L "$bundle/Contents/MacOS/$expected_executable" ] \
        || fail "$label executable is missing: $expected_executable"
    actual=$(bundle_value "$bundle" CFBundleIdentifier) || fail "$label has no CFBundleIdentifier"
    [ "$actual" = "$expected_id" ] || fail "$label CFBundleIdentifier is $actual, expected $expected_id"
    actual=$(bundle_value "$bundle" CFBundleExecutable) || fail "$label has no CFBundleExecutable"
    [ "$actual" = "$expected_executable" ] || fail "$label CFBundleExecutable is $actual, expected $expected_executable"
}
verify_kext_kmod_abi() {  # $1 kext bundle, $2 executable, $3 label
    local bin="$1/Contents/MacOS/$2" label=$3 nm_bin=${GARNET_NM:-} bad
    if [ -z "$nm_bin" ]; then
        nm_bin=$(command -v nm 2>/dev/null || :)
    fi
    [ -n "$nm_bin" ] || return 0
    # Avoid macOS /usr/bin/nm xcrun CLT prompt on end-user hosts without developer tools.
    if [ "$nm_bin" = /usr/bin/nm ] && ! xcode-select -p >/dev/null 2>&1; then
        return 0
    fi
    bad=$("$nm_bin" -p "$bin" 2>/dev/null | awk '
        NF == 2 && $1 == "U" {
            if ($2 == "___chkstk_darwin" || $2 == "___cxa_pure_virtual" || $2 == "___udivti3" || $2 == "___divti3") {
                print "forbidden-import:" $2
            }
            next
        }
        NF >= 3 {
            sym[$3] = $2
        }
        END {
            if (sym["_kmod_info"] !~ /^[DdBbSs]$/) print "bad-kmod-info:" (sym["_kmod_info"] ? sym["_kmod_info"] : "missing")
            if (sym["__start"] !~ /^[Tt]$/) print "bad-start:" (sym["__start"] ? sym["__start"] : "missing")
            if (sym["__stop"] !~ /^[Tt]$/) print "bad-stop:" (sym["__stop"] ? sym["__stop"] : "missing")
            if ("__realmain" in sym && sym["__realmain"] !~ /^[DdBbSs]$/) print "bad-realmain:" sym["__realmain"]
            if ("__antimain" in sym && sym["__antimain"] !~ /^[DdBbSs]$/) print "bad-antimain:" sym["__antimain"]
        }
    ') || fail "$label kmod ABI inspection failed: $bin"
    [ -z "$bad" ] || fail "$label failed kmod ABI gate ($bad)"
}
verify_vadriver_layout() {  # $1 bundle, $2 label
    local bundle=$1 label=$2 links dup
    verify_bundle_identity "$bundle" "$VADRIVER_BUNDLE_ID" "$VADRIVER_EXECUTABLE" "$label"
    links=$(find "$bundle" -type l -print)
    [ -z "$links" ] || fail "$label must not contain symbolic links: $links"
    dup=$(find "$bundle" \( -name 'libvulkan_radeon.dylib' -o -name 'libgarnet_m2vrt.dylib' -o -name 'libgarnetxlate.dylib' \) -print)
    [ -z "$dup" ] || fail "$label must load shared /Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib instead of bundling duplicate dylib: $dup"
}
verify_zink_gl_bundle_layout() {  # $1 bundle, $2 label
    local bundle=$1 label=$2 links dup res_lib cand
    local gallium_matches=()
    verify_bundle_identity "$bundle" "$ZINK_GL_BUNDLE_ID" "$ZINK_GL_EXECUTABLE" "$label"
    links=$(find "$bundle" -type l -print)
    [ -z "$links" ] || fail "$label must not contain symbolic links: $links"
    dup=$(find "$bundle" \( -name 'libvulkan_radeon.dylib' -o -name 'libgarnet_m2vrt.dylib' -o -name 'libgarnetxlate.dylib' \) -print)
    [ -z "$dup" ] || fail "$label must load shared /Library/Vulkan/lib instead of bundling duplicate dylib: $dup"
    [ -d "$bundle/Contents/Resources" ] && [ ! -L "$bundle/Contents/Resources" ] \
        || fail "$label missing Contents/Resources directory"
    for res_lib in libEGL.1.dylib libGLESv2.2.dylib libglfw.3.dylib; do
        [ -f "$bundle/Contents/Resources/$res_lib" ] && [ ! -L "$bundle/Contents/Resources/$res_lib" ] \
            || fail "$label missing regular Contents/Resources/$res_lib"
    done
    for cand in "$bundle/Contents/Resources"/libgallium-*.dylib; do
        [ -e "$cand" ] || continue
        gallium_matches+=("${cand##*/}")
    done
    [ "${#gallium_matches[@]}" -eq 1 ] \
        || fail "$label expected exactly 1 Contents/Resources/libgallium-*.dylib, found ${#gallium_matches[@]}"
    [ -f "$bundle/Contents/Resources/${gallium_matches[0]}" ] \
        && [ ! -L "$bundle/Contents/Resources/${gallium_matches[0]}" ] \
        || fail "$label invalid Contents/Resources/${gallium_matches[0]}"
}
verify_legacy_bundles() {
    local path
    path="$R/Library/Extensions/Navi48Accel.kext"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.navi48.accelprobe Navi48Accel 'legacy Navi48Accel'
    path="$R/Library/Extensions/Navi48Bringup.kext"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.navi48.bringup Navi48Bringup 'legacy Navi48Bringup'
    path="$R/Library/GPUBundles/Navi48Metal.bundle"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.navi48.metal Navi48Metal 'legacy Navi48Metal'
    path="$R/Library/Extensions/RDNA4Accel.kext"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.rdna4.accelprobe RDNA4Accel 'legacy RDNA4Accel'
    path="$R/Library/Extensions/RDNA4Bringup.kext"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.rdna4.bringup RDNA4Bringup 'legacy RDNA4Bringup'
    path="$R/Library/Extensions/RDNA4FB.kext"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.hackintosh.RDNA4FB RDNA4FB 'legacy RDNA4FB'
    path="$R/Library/GPUBundles/RDNA4Metal.bundle"
    [ ! -e "$path" ] && [ ! -L "$path" ] || \
        verify_bundle_identity "$path" com.rdna4.metal RDNA4Metal 'legacy RDNA4Metal'
}
resolve_payload_accel_relpath() {  # $1 payload -> stdout relative path to GarnetAccel.kext
    local payload=$1 idx="$1/variants/index.json" def_id short_id rel=
    if [ -d "$payload/$ACCEL_BUNDLE" ] || [ -L "$payload/$ACCEL_BUNDLE" ]; then
        printf '%s\n' "$ACCEL_BUNDLE"
        return 0
    fi
    if [ -f "$idx" ] && [ ! -L "$idx" ]; then
        def_id=$(awk '
            { src = src $0 }
            END {
                if (match(src, /"defaultVariant"[[:space:]]*:[[:space:]]*"[0-9a-fA-F]+"/)) {
                    s = substr(src, RSTART, RLENGTH)
                    sub(/^.*:[[:space:]]*"/, "", s)
                    sub(/"$/, "", s)
                    print s
                }
            }
        ' "$idx")
        if [ -n "$def_id" ] && [ "${#def_id}" -ge 16 ]; then
            short_id=${def_id:0:16}
            rel="variants/$short_id/$ACCEL_BUNDLE"
        fi
        if [ -z "$rel" ] || { [ ! -d "$payload/$rel" ] && [ ! -L "$payload/$rel" ]; }; then
            rel=$(awk '
                { src = src $0 }
                END {
                    if (match(src, /"accelBundleRelPath"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
                        s = substr(src, RSTART, RLENGTH)
                        sub(/^.*:[[:space:]]*"/, "", s)
                        sub(/"$/, "", s)
                        print s
                    }
                }
            ' "$idx")
        fi
        case "$rel" in
            ''|/*|*../*|*/..*) return 1 ;;
        esac
        if [ -d "$payload/$rel" ] || [ -L "$payload/$rel" ]; then
            printf '%s\n' "$rel"
            return 0
        fi
    fi
    return 1
}
verify_delivery_manifest() {  # $1 payload, $2 manifest -> sets MF_* globals
    local payload=$1 manifest=$2 actual accel_rel accel_bundle_path
    [ "$(manifest_any "$manifest" FORMAT BUILD_MANIFEST_FORMAT)" = "$DELIVERY_MANIFEST_FORMAT" ] \
        || fail "Unsupported build manifest format: $manifest"
    MF_GARNET_BUNDLE_ID=$(manifest_require "$manifest" GARNET_BUNDLE_ID GARNET_BUNDLE_ID)
    MF_GARNET_VERSION=$(manifest_require "$manifest" GARNET_VERSION GARNET_VERSION)
    MF_GARNET_EXECUTABLE_SHA256=$(manifest_require "$manifest" GARNET_EXECUTABLE_SHA256 GARNET_EXECUTABLE_SHA256)
    MF_GARNET_INFO_SHA256=$(manifest_require "$manifest" GARNET_INFO_SHA256 GARNET_INFO_SHA256)
    MF_GARNET_STANDALONE=$(manifest_require "$manifest" GARNET_STANDALONE GARNET_STANDALONE)
    MF_ACCEL_BUNDLE_ID=$(manifest_require "$manifest" ACCEL_BUNDLE_ID ACCEL_BUNDLE_ID)
    MF_ACCEL_VERSION=$(manifest_require "$manifest" ACCEL_VERSION ACCEL_VERSION)
    MF_ACCEL_EXECUTABLE_SHA256=$(manifest_require "$manifest" ACCEL_EXECUTABLE_SHA256 ACCEL_EXECUTABLE_SHA256)
    MF_ACCEL_INFO_SHA256=$(manifest_require "$manifest" ACCEL_INFO_SHA256 ACCEL_INFO_SHA256)
    MF_ACCEL_STANDALONE=$(manifest_require "$manifest" ACCEL_STANDALONE ACCEL_STANDALONE)

    [ "$MF_GARNET_BUNDLE_ID" = "$GARNET_BUNDLE_ID" ] \
        || fail "Manifest Garnet bundle id is $MF_GARNET_BUNDLE_ID, expected $GARNET_BUNDLE_ID"
    [ "$MF_ACCEL_BUNDLE_ID" = "$ACCEL_BUNDLE_ID" ] \
        || fail "Manifest Accel bundle id is $MF_ACCEL_BUNDLE_ID, expected $ACCEL_BUNDLE_ID"
    [ "$MF_GARNET_STANDALONE" = true ] && [ "$MF_ACCEL_STANDALONE" = true ] \
        || fail 'Manifest does not record standalone Garnet kexts'

    verify_bundle_identity "$payload/$GARNET_BUNDLE" "$MF_GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" \
        "payload $GARNET_BUNDLE"
    actual=$(bundle_value "$payload/$GARNET_BUNDLE" CFBundleVersion) \
        || fail "payload $GARNET_BUNDLE has no CFBundleVersion"
    [ "$actual" = "$MF_GARNET_VERSION" ] \
        || fail "Payload Garnet version is $actual, manifest says $MF_GARNET_VERSION"
    actual=$(sha256_file "$payload/$GARNET_BUNDLE/Contents/MacOS/$GARNET_EXECUTABLE")
    [ "$actual" = "$MF_GARNET_EXECUTABLE_SHA256" ] \
        || fail "Payload Garnet executable hash differs from build manifest"
    actual=$(sha256_file "$payload/$GARNET_BUNDLE/Contents/Info.plist")
    [ "$actual" = "$MF_GARNET_INFO_SHA256" ] \
        || fail "Payload Garnet Info.plist hash differs from build manifest"
    if actual=$(bundle_value "$payload/$GARNET_BUNDLE" OSBundleLibraries:as.vit9696.Lilu 2>/dev/null) && [ -n "$actual" ]; then
        fail "Payload $GARNET_BUNDLE must not declare a Lilu dependency"
    fi
    verify_kext_kmod_abi "$payload/$GARNET_BUNDLE" "$GARNET_EXECUTABLE" "payload $GARNET_BUNDLE"

    accel_rel=$(resolve_payload_accel_relpath "$payload") \
        || fail "Missing payload: $ACCEL_BUNDLE"
    accel_bundle_path="$payload/$accel_rel"
    verify_bundle_identity "$accel_bundle_path" "$MF_ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" \
        "payload $accel_rel"
    actual=$(bundle_value "$accel_bundle_path" CFBundleVersion) \
        || fail "payload $accel_rel has no CFBundleVersion"
    [ "$actual" = "$MF_ACCEL_VERSION" ] \
        || fail "Payload Accel version is $actual, manifest says $MF_ACCEL_VERSION"
    actual=$(sha256_file "$accel_bundle_path/Contents/MacOS/$ACCEL_EXECUTABLE")
    [ "$actual" = "$MF_ACCEL_EXECUTABLE_SHA256" ] \
        || fail "Payload Accel executable hash differs from build manifest"
    actual=$(sha256_file "$accel_bundle_path/Contents/Info.plist")
    [ "$actual" = "$MF_ACCEL_INFO_SHA256" ] \
        || fail "Payload Accel Info.plist hash differs from build manifest"
    if actual=$(bundle_value "$accel_bundle_path" OSBundleLibraries:as.vit9696.Lilu 2>/dev/null) && [ -n "$actual" ]; then
        fail "Payload $accel_rel must not declare a Lilu dependency"
    fi
    verify_kext_kmod_abi "$accel_bundle_path" "$ACCEL_EXECUTABLE" "payload $accel_rel"

    if [ -e "$payload/$HDAU_BUNDLE" ] || [ -L "$payload/$HDAU_BUNDLE" ]; then
        verify_bundle_identity "$payload/$HDAU_BUNDLE" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" \
            "payload $HDAU_BUNDLE"
        if actual=$(bundle_value "$payload/$HDAU_BUNDLE" OSBundleLibraries:as.vit9696.Lilu 2>/dev/null) && [ -n "$actual" ]; then
            fail "Payload $HDAU_BUNDLE must not declare a Lilu dependency"
        fi
        local garnet_ver hdau_ver
        garnet_ver=$(bundle_value "$payload/$GARNET_BUNDLE" CFBundleVersion) \
            || fail "payload $GARNET_BUNDLE has no CFBundleVersion"
        hdau_ver=$(bundle_value "$payload/$HDAU_BUNDLE" CFBundleVersion) \
            || fail "payload $HDAU_BUNDLE has no CFBundleVersion"
        [ "$hdau_ver" = "$garnet_ver" ] \
            || fail "Payload $GARNET_BUNDLE ($garnet_ver) and $HDAU_BUNDLE ($hdau_ver) CFBundleVersion mismatch"
        verify_kext_kmod_abi "$payload/$HDAU_BUNDLE" "$HDAU_EXECUTABLE" "payload $HDAU_BUNDLE"
    fi

    if [ -e "$payload/optional/$SMC_BUNDLE" ] || [ -L "$payload/optional/$SMC_BUNDLE" ]; then
        verify_bundle_identity "$payload/optional/$SMC_BUNDLE" "$SMC_BUNDLE_ID" "$SMC_EXECUTABLE" \
            "payload optional/$SMC_BUNDLE"
        verify_vsmc_plugin_libs "$payload/optional/$SMC_BUNDLE" "payload optional/$SMC_BUNDLE"
        verify_kext_kmod_abi "$payload/optional/$SMC_BUNDLE" "$SMC_EXECUTABLE" "payload optional/$SMC_BUNDLE"
    fi
}
# Whitelist OSBundleLibraries for VirtualSMC plugin kexts:
# ONLY as.vit9696.Lilu, as.vit9696.VirtualSMC, and com.apple.kpi.* are allowed;
# org.garnet.* and any unexpected library are rejected fail-closed.
verify_vsmc_plugin_libs() {  # $1 bundle, $2 label
    local bundle=$1 label=$2 raw libs has_lilu=0 has_vsmc=0 lib
    raw=$($buddy -c 'Print :OSBundleLibraries' "$bundle/Contents/Info.plist" 2>/dev/null) \
        || fail "$label is missing OSBundleLibraries"
    libs=$(printf '%s\n' "$raw" | awk '
        /^[[:space:]]*Dict[[:space:]]*\{/ { next }
        /^[[:space:]]*\}[[:space:]]*$/ { next }
        /=/ {
            line = $0
            sub(/^[[:space:]]+/, "", line)
            sub(/[[:space:]]*=.*$/, "", line)
            if (length(line) > 0) print line
        }
    ')
    [ -n "$libs" ] || fail "$label has empty OSBundleLibraries"
    while IFS= read -r lib; do
        [ -n "$lib" ] || continue
        case "$lib" in
            as.vit9696.Lilu) has_lilu=1 ;;
            as.vit9696.VirtualSMC) has_vsmc=1 ;;
            com.apple.kpi.*) ;;
            org.garnet.*)
                fail "Refusing VirtualSMC plugin $label declaring forbidden Garnet dependency: $lib" ;;
            *)
                fail "Refusing VirtualSMC plugin $label declaring non-whitelisted library: $lib" ;;
        esac
    done <<< "$libs"
    [ "$has_lilu" -eq 1 ] || fail "VirtualSMC plugin $label must declare as.vit9696.Lilu"
    [ "$has_vsmc" -eq 1 ] || fail "VirtualSMC plugin $label must declare as.vit9696.VirtualSMC"
}
validate_kernel_config() {  # $1 next config, $2 garnet bundle basename
    local config=$1 garnet=$2 i b e list
    list=$(kernel_add_list "$config") || fail 'Cannot read the prepared OpenCore Kernel.Add list'
    while IFS=$'\t' read -r i b e; do
        case "$b" in
            RDNA4Bringup.kext|RDNA4FB.kext|Navi48FB.kext|Navi48Bringup.kext|RDNA4Accel.kext|Navi48Accel.kext)
                [ "$e" != true ] || fail "Retired kext remains enabled in Kernel.Add: $b";;
            "$garnet")
                [ "$e" != true ] || fail "$garnet must stay in the Aux KC, not Kernel.Add";;
            "$HDAU_BUNDLE")
                [ "$e" != true ] || fail "$HDAU_BUNDLE must stay in the Aux KC, not Kernel.Add";;
            "$ACCEL_BUNDLE")
                [ "$e" != true ] || fail "$ACCEL_BUNDLE must stay in the Aux KC, not Kernel.Add";;
        esac
    done <<< "$list"
}
# Aux KC bundle ids/paths via kmutil inspect. Prints "id<TAB>path".
aux_list() {  # $1 kc, $2 scratch plist
    local i id path
    [ -f "$1" ] || return 0
    kmutil inspect -A "$1" --show-prelink-info --no-header > "$2" \
        || return 1
    for ((i=0; ; i++)); do
        if ! id=$($buddy -c "Print :_PrelinkInfoDictionary:$i:CFBundleIdentifier" "$2" 2>/dev/null); then
            $buddy -c "Print :_PrelinkInfoDictionary:$i" "$2" >/dev/null 2>&1 && return 1
            break
        fi
        path=$($buddy -c "Print :_PrelinkInfoDictionary:$i:_PrelinkBundlePath" "$2" 2>/dev/null) \
            || return 1
        printf '%s\t%s\n' "$id" "$path"
    done
}
# Rebuild the Aux KC: keep every foreign extension, drop ours and retired ones, add $3.. (kext paths).
# $1 stage dir, $2 output kc. Returns 2 when nothing would remain (caller removes the Aux KC).
AUX_OURS="$ACCEL_BUNDLE_ID $GARNET_BUNDLE_ID $HDAU_BUNDLE_ID com.rdna4.accelprobe com.hackintosh.RDNA4FB com.rdna4.bringup com.navi48.accelprobe com.navi48.bringup"
rebuild_aux() {
    local stage=$1 out=$2 id path keep o list expected rc=0; shift 2
    local paths=()
    list="$stage/aux-current.tsv"
    expected="$stage/aux-expected.tsv"
    : > "$expected"
    aux_list "$aux" "$stage/aux-current.plist" > "$list" \
        || fail 'Aux KC inspect failed; no existing extension was discarded'
    while IFS=$'\t' read -r id path; do
        [ -n "$id" ] || continue
        keep=1; for o in $AUX_OURS; do [ "$id" != "$o" ] || keep=0; done
        [ "$keep" -eq 1 ] || continue
        [ -d "$path" ] && [ ! -L "$path" ] || fail "Cannot preserve Aux KC extension: $id ($path)"
        printf '%s\t%s\n' "$id" "$path" >> "$expected"
        paths+=(-p "$path")
    done < "$list"
    for p in "$@"; do
        path="$R$p"
        case "$p" in
            "/Library/Extensions/$GARNET_BUNDLE")
                verify_bundle_identity "$path" "$GARNET_BUNDLE_ID" "$GARNET_EXECUTABLE" "Aux KC addition $p"
                printf '%s\t%s\n' "$GARNET_BUNDLE_ID" "$path" >> "$expected"
                ;;
            "/Library/Extensions/$HDAU_BUNDLE")
                verify_bundle_identity "$path" "$HDAU_BUNDLE_ID" "$HDAU_EXECUTABLE" "Aux KC addition $p"
                printf '%s\t%s\n' "$HDAU_BUNDLE_ID" "$path" >> "$expected"
                ;;
            "/Library/Extensions/$ACCEL_BUNDLE")
                verify_bundle_identity "$path" "$ACCEL_BUNDLE_ID" "$ACCEL_EXECUTABLE" "Aux KC addition $p"
                printf '%s\t%s\n' "$ACCEL_BUNDLE_ID" "$path" >> "$expected"
                ;;
            *)
                fail "Unexpected Aux KC addition: $p"
                ;;
        esac
        paths+=(-p "$path")
    done
    [ -s "$expected" ] || return 2
    kmutil create -n aux -x -z --force --allow-missing-kdk \
        -B /System/Library/KernelCollections/BootKernelExtensions.kc \
        -S /System/Library/KernelCollections/SystemKernelExtensions.kc \
        -A "$out" "${paths[@]}" || rc=$?
    [ "$rc" -eq 0 ] || return "$rc"
    aux_list "$out" "$stage/aux-rebuilt.plist" > "$stage/aux-rebuilt.tsv" \
        || fail 'Aux KC inspect failed after rebuild'
    sort "$expected" > "$stage/aux-expected.sorted"
    sort "$stage/aux-rebuilt.tsv" > "$stage/aux-rebuilt.sorted"
    cmp -s "$stage/aux-expected.sorted" "$stage/aux-rebuilt.sorted" \
        || fail 'Aux KC rebuild did not preserve the requested extension set'
}
aux_has_id() {  # $1 kc, $2 id
    local stage id path
    [ -f "$1" ] || return 1
    stage=$(mktemp -d "${TMPDIR:-/tmp}/garnet-aux-check.XXXXXXXX")
    aux_list "$1" "$stage/aux.plist" > "$stage/list" || {
        rm -rf "$stage"
        return 2
    }
    while IFS=$'\t' read -r id path; do
        if [ "$id" = "$2" ]; then
            rm -rf "$stage"
            return 0
        fi
    done < "$stage/list"
    rm -rf "$stage"
    return 1
}
validate_aux() {  # $1 aux KC, $2 scratch dir, [$3 require_hdau=0|1]; require Garnet + GarnetAccel (+ HDAU if requested)
    local kc=$1 stage=$2 require_hdau=${3:-0} id path garnet=0 hdau=0 accel=0
    aux_list "$kc" "$stage/aux-check.plist" > "$stage/aux-check.tsv" \
        || fail 'Aux KC inspect failed after rebuild'
    while IFS=$'\t' read -r id path; do
        case "$id" in
            "$GARNET_BUNDLE_ID")
                [ "$path" = "$R/Library/Extensions/$GARNET_BUNDLE" ] \
                    || fail "Aux KC contains $GARNET_BUNDLE from an unexpected path: $path"
                garnet=1;;
            "$HDAU_BUNDLE_ID")
                [ "$path" = "$R/Library/Extensions/$HDAU_BUNDLE" ] \
                    || fail "Aux KC contains $HDAU_BUNDLE from an unexpected path: $path"
                hdau=1;;
            "$ACCEL_BUNDLE_ID")
                [ "$path" = "$R/Library/Extensions/$ACCEL_BUNDLE" ] \
                    || fail "Aux KC contains $ACCEL_BUNDLE from an unexpected path: $path"
                accel=1;;
            com.hackintosh.RDNA4FB|com.rdna4.accelprobe|com.rdna4.bringup|com.navi48.accelprobe|com.navi48.bringup)
                fail "Aux KC still carries retired extension: $id";;
        esac
    done < "$stage/aux-check.tsv"
    [ "$garnet" -eq 1 ] || fail "Aux KC did not adopt $GARNET_BUNDLE"
    [ "$accel" -eq 1 ] || fail "Aux KC did not adopt $ACCEL_BUNDLE"
    if [ "$require_hdau" -eq 1 ]; then
        [ "$hdau" -eq 1 ] || fail "Aux KC did not adopt $HDAU_BUNDLE"
    fi
}
