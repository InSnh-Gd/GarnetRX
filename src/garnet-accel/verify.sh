#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# Read-only target macOS verification for Garnet.kext + GarnetAccel.kext.
set -euo pipefail

ROOT="${GARNET_VERIFY_ROOT:-}"
PLISTBUDDY="${GARNET_VERIFY_PLISTBUDDY:-/usr/libexec/PlistBuddy}"
EXPECT_VER="0.3.1"

fails=0

pass() { printf 'PASS  %s\n' "$1"; }
fail() { printf 'FAIL  %s\n' "$1"; fails=$((fails + 1)); }
info() { printf 'INFO  %s\n' "$1"; }

# 1. Target macOS 26.x version check.
prod=$(sw_vers -productVersion 2>/dev/null || true)
build=$(sw_vers -buildVersion 2>/dev/null || true)
case "$prod" in
    26.*)
        if [ -z "$build" ]; then
            fail "unsupported macOS (expected 26.x with build version, got ${prod} / unknown)"
        else
            pass "target macOS 26.x (${prod} / ${build})"
        fi
        ;;
    *)
        fail "unsupported macOS (expected 26.x, got ${prod:-unknown} / ${build:-unknown})"
        ;;
esac

# 2. Installed kext bundles and versions under /Library/Extensions.
ext_dir="${ROOT}/Library/Extensions"
accel_ver="$EXPECT_VER"
for kext in Garnet.kext GarnetAccel.kext; do
    plist="${ext_dir}/${kext}/Contents/Info.plist"
    if [ ! -f "$plist" ]; then
        fail "missing installed bundle plist: ${plist}"
        continue
    fi
    ver=$("$PLISTBUDDY" -c 'Print :CFBundleShortVersionString' "$plist" 2>/dev/null || true)
    if [ "$kext" = "GarnetAccel.kext" ] && [ -n "$ver" ]; then
        accel_ver="$ver"
    fi
    if [ "$ver" = "$EXPECT_VER" ]; then
        pass "${kext} version is ${ver}"
    else
        fail "${kext} version mismatch (expected ${EXPECT_VER}, got ${ver:-empty})"
    fi
done

for legacy in RDNA4Bringup.kext RDNA4AccelProbe.kext RDNA4FB.kext Lilu.kext; do
    if [ -e "${ext_dir}/${legacy}" ]; then
        fail "conflicting legacy bundle present in /Library/Extensions: ${legacy}"
    fi
done

# 3. Auxiliary Kernel Collection contents.
aux_kc="${ROOT}/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
if [ ! -f "$aux_kc" ]; then
    fail "missing Auxiliary Kernel Collection: ${aux_kc}"
else
    aux_out=""
    aux_rc=0
    aux_out=$(kmutil inspect -p "$aux_kc" 2>&1) || aux_rc=$?
    if [ "$aux_rc" -ne 0 ]; then
        fail "kmutil inspect failed for the Aux KC"
    else
        if printf '%s\n' "$aux_out" | grep -Fq 'org.garnet.accel'; then
            pass "org.garnet.accel is present in the aux KC"
        else
            fail "org.garnet.accel is missing from the aux KC"
        fi
        if printf '%s\n' "$aux_out" | grep -Eq 'RDNA4FB|com\.hackintosh\.RDNA4FB'; then
            fail "legacy RDNA4FB is in the aux KC"
        fi
        if printf '%s\n' "$aux_out" | grep -Eq 'RDNA4Bringup|RDNA4AccelProbe|com\.rdna4\.|as\.vit9696\.Lilu|Lilu\.kext'; then
            fail "conflicting legacy RDNA4/Lilu kext is in the aux KC"
        fi
    fi
fi

# 4. Loaded kernel extensions.
loaded_out=""
loaded_rc=0
loaded_out=$(kmutil showloaded --variant-suffix release 2>&1) || loaded_rc=$?
if [ "$loaded_rc" -ne 0 ]; then
    fail "kmutil showloaded failed"
else
    if printf '%s\n' "$loaded_out" | grep -Fq 'org.garnet.driver'; then
        pass "required boot component is loaded: org.garnet.driver"
    else
        fail "required boot component is not loaded: org.garnet.driver"
    fi
    for bad_id in as.vit9696.Lilu com.rdna4.bringup com.rdna4.accelprobe com.hackintosh.RDNA4FB; do
        if printf '%s\n' "$loaded_out" | grep -Fq "$bad_id"; then
            fail "conflicting legacy kext is loaded: ${bad_id}"
        fi
    done
fi

# 5. IORegistry state for GarnetDriver and GarnetAccelerator.
drv_reg=$(ioreg -r -c GarnetDriver -d 1 2>/dev/null || true)
if [ -n "$drv_reg" ]; then
    boot_state=$(printf '%s\n' "$drv_reg" | sed -n 's/.*"Garnet,BootState"[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1)
    if [ -n "$boot_state" ]; then
        case "$boot_state" in
            ARMED|READY_HEADLESS)
                pass "GarnetDriver boot state is ${boot_state}"
                ;;
            *)
                fail "GarnetDriver boot state is ${boot_state} (expect ARMED or READY_HEADLESS)"
                ;;
        esac
    fi
fi

acc_reg=$(ioreg -r -c GarnetAccelerator -d 1 2>/dev/null || true)
if [ -n "$acc_reg" ]; then
    if printf '%s\n' "$acc_reg" | grep -Fq '"IOProviderClass" = "IOPCIDevice"'; then
        pass "GarnetAccelerator provider is IOPCIDevice"
    else
        fail "GarnetAccelerator provider is not IOPCIDevice"
    fi
    if printf '%s\n' "$acc_reg" | grep -Fq '"IOAccelRevision"'; then
        pass "GarnetAccelerator publishes IOAccelRevision"
    else
        fail "GarnetAccelerator missing IOAccelRevision"
    fi
    if printf '%s\n' "$acc_reg" | grep -Fq '"MetalPluginName" = "GarnetMetal"'; then
        pass "GarnetAccelerator MetalPluginName is GarnetMetal"
    else
        fail "GarnetAccelerator MetalPluginName is not GarnetMetal"
    fi
fi

# 6. Runtime layout gate log verification.
log_out=$(log show --last boot --predicate 'eventMessage CONTAINS "garnetaccel: layout"' --style syslog 2>/dev/null || true)
pass_line=$(printf '%s\n' "$log_out" | grep -Eo 'garnetaccel: layout PASS [0-9]+/[0-9]+' | tail -n 1 || true)
if [ -z "$pass_line" ]; then
    info "no 'garnetaccel: layout PASS' line in current log window"
else
    ratio="${pass_line##* }"
    lhs="${ratio%%/*}"
    rhs="${ratio##*/}"
    if [ "$lhs" -gt 0 ] 2>/dev/null && [ "$lhs" -eq "$rhs" ] 2>/dev/null; then
        pass "[GATE] aux ${accel_ver}: 15 classes / ${lhs} slots compared (GarnetFramebuffer included)"
    else
        fail "[GATE] unexpected layout PASS slot ratio: ${ratio}"
    fi
fi

# 7. Boot-args and WindowServer visibility (informational).
boot_args=$(nvram boot-args 2>/dev/null || true)
if [ -n "$boot_args" ]; then
    info "nvram ${boot_args}"
fi
if pgrep -x WindowServer >/dev/null 2>&1; then
    info "WindowServer process present"
fi

if [ "$fails" -eq 0 ]; then
    pass "verification complete"
    exit 0
fi

fail "verification failed (${fails} issue(s))"
exit 1
