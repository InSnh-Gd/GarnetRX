#!/bin/bash
# Isolated host test suite for tools/rdna4/recover-uninstall.sh.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
SCRIPT="$REPO_ROOT/tools/rdna4/recover-uninstall.sh"
BASE_TMP=${TMPDIR:-/tmp}
mkdir -p "$BASE_TMP"
WORK=$(mktemp -d "$BASE_TMP/garnet-recover-sh-test.XXXXXXXX")
trap 'rm -rf "$WORK"' EXIT

ACTION_KEY='6E727447-6172-4E65-9452-65636F766572:GarnetRecoverAction'
WATCHDOG_KEY='6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog'
STATUS_KEY='6E727447-6172-4E65-9452-65636F766572:GarnetRecoverEspStatus'

fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }

cat > "$WORK/mock-nvram" <<'EOF'
#!/usr/bin/env bash
state="$MOCK_NVRAM_STATE"
log="$MOCK_NVRAM_LOG"
printf 'nvram %s\n' "$*" >> "$log"
if [ "${1:-}" = "-d" ]; then
    rm -f "$state/${2:-}"
    exit 0
fi
case "${1:-}" in
    *=*)
        if [ "${MOCK_NVRAM_WRITE_FAIL:-0}" = "1" ]; then
            exit 1
        fi
        if [ "${MOCK_NVRAM_READBACK_STALE:-0}" != "1" ]; then
            key=${1%%=*}
            val=${1#*=}
            printf '%s' "$val" > "$state/$key"
        fi
        exit 0
        ;;
esac
file="$state/${1:-}"
[ -f "$file" ] || exit 1
printf '%s\t%s\n' "$1" "$(cat "$file")"
EOF
chmod 755 "$WORK/mock-nvram"

cat > "$WORK/mock-reboot" <<'EOF'
#!/usr/bin/env bash
printf 'reboot %s\n' "$*" >> "$MOCK_REBOOT_LOG"
EOF
chmod 755 "$WORK/mock-reboot"

cat > "$WORK/mock-sysctl" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "${MOCK_BOOT_ARGS:-}"
EOF
chmod 755 "$WORK/mock-sysctl"
export GARNET_SYSCTL_BIN="$WORK/mock-sysctl"

cat > "$WORK/mock-kmutil" <<'EOF'
#!/usr/bin/env bash
cat "$MOCK_KMUTIL_OUT"
EOF
chmod 755 "$WORK/mock-kmutil"

cat > "$WORK/mock-pgrep" <<'EOF'
#!/usr/bin/env bash
if [ "${MOCK_WINDOWSERVER:-1}" = "1" ]; then
    printf '%s\n' "${MOCK_WS_PIDS:-155}"
    exit 0
fi
exit 1
EOF
chmod 755 "$WORK/mock-pgrep"

cat > "$WORK/mock-ps" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "${MOCK_WS_STATE:-Ss}"
EOF
chmod 755 "$WORK/mock-ps"
export GARNET_PS_BIN="$WORK/mock-ps"

cat > "$WORK/mock-ioreg" <<'EOF'
#!/usr/bin/env bash
case "$*" in
    *IOPCIDevice*)
        if [ -n "${MOCK_IOREG_PCI_OUT:-}" ]; then
            cat "$MOCK_IOREG_PCI_OUT"
            exit 0
        fi
        ;;
    *GarnetAccelerator*)
        if [ -n "${MOCK_IOREG_ACCEL_OUT:-}" ]; then
            cat "$MOCK_IOREG_ACCEL_OUT"
            exit 0
        fi
        ;;
esac
cat "$MOCK_IOREG_OUT"
EOF
chmod 755 "$WORK/mock-ioreg"

cat > "$WORK/ioreg-accel-armed-ok.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
    "Garnet,DisplayActive" = Yes
    "IOAccelDisplayPipeCapabilities" = {"DisplayPipeSupported"=Yes,"TransactionsSupported"=Yes}
  }
  +-o IOAccelGarnetSubmitter  <class IOAccelGarnetSubmitter, id 0x100000201>
EOF

cat > "$WORK/ioreg-accel-headless-ok.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
    "Garnet,DisplayActive" = No
  }
EOF

cat > "$WORK/mock-garnetctl" <<'EOF'
#!/usr/bin/env bash
printf 'garnetctl %s (GARNET_RECOVERY_DAEMON=%s)\n' "$*" "${GARNET_RECOVERY_DAEMON:-unset}" >> "$MOCK_CTL_LOG"
if [ -f "$MOCK_NVRAM_STATE/6E727447-6172-4E65-9452-65636F766572:GarnetRecoverAction" ]; then
    printf 'ERROR: recovery action was not cleared before garnetctl ran!\n' >&2
    exit 99
fi
exit "${MOCK_CTL_EXIT:-0}"
EOF
chmod 755 "$WORK/mock-garnetctl"

seed() {
    local dir=$1
    shift
    mkdir -p "$dir"
    while [ "$#" -ge 2 ]; do
        printf '%s' "$2" > "$dir/$1"
        shift 2
    done
}

assert_absent() {
    [ ! -f "$1" ] || fail "expected NVRAM key to be cleared: $1"
}

# Case 1: Normal boot, no action and no watchdog -> exits 0 with no logs or garnetctl.
STATE1="$WORK/state1"
LOGS1="$WORK/logs1"
: > "$WORK/nvram1.log"
: > "$WORK/ctl1.log"
: > "$WORK/km1.out"
: > "$WORK/ioreg1.out"
seed "$STATE1"
MOCK_NVRAM_STATE="$STATE1" MOCK_NVRAM_LOG="$WORK/nvram1.log" \
MOCK_KMUTIL_OUT="$WORK/km1.out" MOCK_IOREG_OUT="$WORK/ioreg1.out" \
MOCK_CTL_LOG="$WORK/ctl1.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS1" \
    bash "$SCRIPT"
[ ! -e "$LOGS1" ] || fail "Case 1 created logs on normal boot"
[ ! -s "$WORK/ctl1.log" ] || fail "Case 1 unexpectedly ran garnetctl"

# Case 2: Uninstall with ESP status restored -> clears all flags, esp_modified=yes.
STATE2="$WORK/state2"
LOGS2="$WORK/logs2"
seed "$STATE2" "$ACTION_KEY" 'uninstall%00' "$WATCHDOG_KEY" '2' "$STATUS_KEY" 'restored'
: > "$WORK/nvram2.log"
: > "$WORK/ctl2.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km2.out"
: > "$WORK/ioreg2.out"
MOCK_NVRAM_STATE="$STATE2" MOCK_NVRAM_LOG="$WORK/nvram2.log" \
MOCK_KMUTIL_OUT="$WORK/km2.out" MOCK_IOREG_OUT="$WORK/ioreg2.out" MOCK_CTL_LOG="$WORK/ctl2.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS2" GARNET_SYSROOT="$WORK/sysroot2" \
    bash "$SCRIPT"
assert_absent "$STATE2/$ACTION_KEY"
assert_absent "$STATE2/$WATCHDOG_KEY"
assert_absent "$STATE2/$STATUS_KEY"
grep -Fq 'GARNET_RECOVERY_DAEMON=1' "$WORK/ctl2.log" || fail "Case 2 missing GARNET_RECOVERY_DAEMON=1"
grep -Fq -- '--sysroot' "$WORK/ctl2.log" || fail "Case 2 did not pass sysroot"
grep -Fqx 'status=UNINSTALLED' "$LOGS2/recovery-complete.txt" || fail "Case 2 missing status=UNINSTALLED"
grep -Fqx 'esp_modified=yes' "$LOGS2/recovery-complete.txt" || fail "Case 2 missing esp_modified=yes"
grep -Fqx 'auto_reboot=no' "$LOGS2/recovery-complete.txt" || fail "Case 2 missing auto_reboot=no"
grep -Eq '^next_step=.*Reboot' "$LOGS2/recovery-complete.txt" || fail "Case 2 missing ready-to-reboot next_step"

# Case 3: Missing baseline -> esp_modified=no and restore-oc --strip-only guidance.
STATE3="$WORK/state3"
LOGS3="$WORK/logs3"
seed "$STATE3" "$ACTION_KEY" 'uninstall' "$WATCHDOG_KEY" '1' "$STATUS_KEY" 'skipped-no-backup'
: > "$WORK/nvram3.log"
: > "$WORK/ctl3.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km3.out"
: > "$WORK/ioreg3.out"
MOCK_NVRAM_STATE="$STATE3" MOCK_NVRAM_LOG="$WORK/nvram3.log" \
MOCK_KMUTIL_OUT="$WORK/km3.out" MOCK_IOREG_OUT="$WORK/ioreg3.out" MOCK_CTL_LOG="$WORK/ctl3.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS3" GARNET_SYSROOT="$WORK/sysroot3" \
    bash "$SCRIPT"
assert_absent "$STATE3/$ACTION_KEY"
assert_absent "$STATE3/$WATCHDOG_KEY"
assert_absent "$STATE3/$STATUS_KEY"
grep -Fqx 'esp_modified=no' "$LOGS3/recovery-complete.txt" || fail "Case 3 missing esp_modified=no"
grep -Fq 'garnetctl restore-oc --strip-only' "$LOGS3/recovery-complete.txt" || fail "Case 3 missing restore-oc --strip-only guidance"

# Case 4: Attached Garnet driver -> clear NVRAM first, refuse uninstall, write no completion file.
STATE4="$WORK/state4"
LOGS4="$WORK/logs4"
seed "$STATE4" "$ACTION_KEY" 'uninstall' "$WATCHDOG_KEY" '2' "$STATUS_KEY" 'restored'
: > "$WORK/nvram4.log"
: > "$WORK/ctl4.log"
printf 'org.garnet.driver\n' > "$WORK/km4.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n' > "$WORK/ioreg4.out"
rc=0
MOCK_NVRAM_STATE="$STATE4" MOCK_NVRAM_LOG="$WORK/nvram4.log" \
MOCK_KMUTIL_OUT="$WORK/km4.out" MOCK_IOREG_OUT="$WORK/ioreg4.out" MOCK_CTL_LOG="$WORK/ctl4.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS4" \
    bash "$SCRIPT" || rc=$?
[ "$rc" -ne 0 ] || fail "Case 4 should fail when GarnetDriver is attached"
assert_absent "$STATE4/$ACTION_KEY"
assert_absent "$STATE4/$WATCHDOG_KEY"
assert_absent "$STATE4/$STATUS_KEY"
[ ! -s "$WORK/ctl4.log" ] || fail "Case 4 must NOT invoke garnetctl when driver is attached"
[ ! -e "$LOGS4/recovery-complete.txt" ] || fail "Case 4 must NOT write recovery-complete.txt"
grep -Fq 'REFUSED: Garnet kexts are actively attached' "$LOGS4/recovery.log" || fail "Case 4 missing refusal log"

# Case 4b: AuxKC loaded kexts on garnet=0 safe boot, but IORegistry has no attached instance -> uninstall succeeds.
STATE4B="$WORK/state4b"
LOGS4B="$WORK/logs4b"
seed "$STATE4B" "$ACTION_KEY" 'uninstall' "$WATCHDOG_KEY" '2' "$STATUS_KEY" 'restored'
: > "$WORK/nvram4b.log"
: > "$WORK/ctl4b.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km4b.out"
: > "$WORK/ioreg4b.out"
MOCK_NVRAM_STATE="$STATE4B" MOCK_NVRAM_LOG="$WORK/nvram4b.log" \
MOCK_KMUTIL_OUT="$WORK/km4b.out" MOCK_IOREG_OUT="$WORK/ioreg4b.out" MOCK_CTL_LOG="$WORK/ctl4b.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS4B" GARNET_SYSROOT="$WORK/sysroot4b" \
    bash "$SCRIPT"
grep -Fq 'garnetctl uninstall' "$WORK/ctl4b.log" || fail "Case 4b should uninstall when AuxKC kexts are unattached"
grep -Fqx 'esp_modified=yes' "$LOGS4B/recovery-complete.txt" || fail "Case 4b missing esp_modified=yes"

# Case 5: No root-owned garnetctl -> fail with a notice, and never run the user-writable one in Garnet.app.
STATE5="$WORK/state5"
LOGS5="$WORK/logs5"
seed "$STATE5" "$ACTION_KEY" 'uninstall'
: > "$WORK/nvram5.log"
: > "$WORK/ctl5.log"
: > "$WORK/km5.out"
: > "$WORK/ioreg5.out"
MOCK_NVRAM_STATE="$STATE5" MOCK_NVRAM_LOG="$WORK/nvram5.log" \
MOCK_KMUTIL_OUT="$WORK/km5.out" MOCK_IOREG_OUT="$WORK/ioreg5.out" MOCK_CTL_LOG="$WORK/ctl5.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/nonexistent-self" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS5" GARNET_SYSROOT="$WORK/sysroot5" \
    bash "$SCRIPT" && fail "Case 5 reported success without garnetctl"
[ ! -s "$WORK/ctl5.log" ] || fail "Case 5 ran a garnetctl"
grep -Fq 'reason=garnetctl was not found' "$LOGS5/recovery-complete.txt" || fail "Case 5 left no notice"
if grep -Fq '/Applications/Garnet.app' "$SCRIPT"; then fail "Case 5: the daemon must not name the app copy"; fi

# Case 6: Healthy accelerated desktop -> watchdog disarmed after the dwell.
STATE6="$WORK/state6"
LOGS6="$WORK/logs6"
seed "$STATE6" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram6.log"
: > "$WORK/ctl6.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km6.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg6.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg6-pci.out"
MOCK_NVRAM_STATE="$STATE6" MOCK_NVRAM_LOG="$WORK/nvram6.log" \
MOCK_KMUTIL_OUT="$WORK/km6.out" MOCK_IOREG_OUT="$WORK/ioreg6.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg6-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl6.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS6" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE6/$WATCHDOG_KEY"
grep -Fq 'Disarmed' "$LOGS6/recovery.log" || fail "Case 6 missing disarm log"
[ ! -e "$LOGS6/recovery-complete.txt" ] || fail "Case 6 must not write recovery-complete.txt"
[ ! -s "$WORK/ctl6.log" ] || fail "Case 6 must not run garnetctl"

# Case 7: Parked boot (driver not loaded) -> preserve the watchdog counter.
STATE7="$WORK/state7"
LOGS7="$WORK/logs7"
seed "$STATE7" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram7.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km7.out"
: > "$WORK/ioreg7.out"
MOCK_NVRAM_STATE="$STATE7" MOCK_NVRAM_LOG="$WORK/nvram7.log" \
MOCK_KMUTIL_OUT="$WORK/km7.out" MOCK_IOREG_OUT="$WORK/ioreg7.out" MOCK_CTL_LOG="$WORK/ctl7.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS7" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE7/$WATCHDOG_KEY")" = '2' ] || fail "Case 7 parked boot lost the watchdog counter"
[ ! -e "$LOGS7" ] || fail "Case 7 parked boot should exit before creating logs"

# Case 7b: Parked boot where AuxKC loaded kexts to run probe() but IORegistry has no GarnetDriver -> preserve counter immediately.
STATE7B="$WORK/state7b"
LOGS7B="$WORK/logs7b"
seed "$STATE7B" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram7b.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km7b.out"
: > "$WORK/ioreg7b.out"
MOCK_NVRAM_STATE="$STATE7B" MOCK_NVRAM_LOG="$WORK/nvram7b.log" \
MOCK_KMUTIL_OUT="$WORK/km7b.out" MOCK_IOREG_OUT="$WORK/ioreg7b.out" MOCK_CTL_LOG="$WORK/ctl7b.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS7B" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE7B/$WATCHDOG_KEY")" = '2' ] || fail "Case 7b AuxKC parked boot lost the watchdog counter"
[ ! -e "$LOGS7B" ] || fail "Case 7b AuxKC parked boot should exit before creating logs"

# Case 8: Missing WindowServer -> parks watchdog to 2 and triggers one-shot recovery reboot.
STATE8="$WORK/state8"
LOGS8="$WORK/logs8"
seed "$STATE8" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram8.log"
: > "$WORK/reboot8.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km8.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg8.out"
MOCK_NVRAM_STATE="$STATE8" MOCK_NVRAM_LOG="$WORK/nvram8.log" MOCK_REBOOT_LOG="$WORK/reboot8.log" \
MOCK_KMUTIL_OUT="$WORK/km8.out" MOCK_IOREG_OUT="$WORK/ioreg8.out" MOCK_CTL_LOG="$WORK/ctl8.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS8" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE8/$WATCHDOG_KEY")" = '2' ] || fail "Case 8 missing WindowServer did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot8.log" | tr -d ' ')" = '1' ] || fail "Case 8 missing WindowServer did not trigger one-shot reboot"
grep -Fq 'triggering one-shot safe recovery reboot' "$LOGS8/recovery.log" || fail "Case 8 missing recovery reboot log"

# Case 9: Hung driver -> parks watchdog to 2 and triggers one-shot recovery reboot.
STATE9="$WORK/state9"
LOGS9="$WORK/logs9"
seed "$STATE9" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram9.log"
: > "$WORK/reboot9.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km9.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Hung" = Yes\n' > "$WORK/ioreg9.out"
MOCK_NVRAM_STATE="$STATE9" MOCK_NVRAM_LOG="$WORK/nvram9.log" MOCK_REBOOT_LOG="$WORK/reboot9.log" \
MOCK_KMUTIL_OUT="$WORK/km9.out" MOCK_IOREG_OUT="$WORK/ioreg9.out" MOCK_CTL_LOG="$WORK/ctl9.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS9" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE9/$WATCHDOG_KEY")" = '2' ] || fail "Case 9 hung driver did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot9.log" | tr -d ' ')" = '1' ] || fail "Case 9 hung driver did not trigger one-shot reboot"
grep -Fq 'triggering one-shot safe recovery reboot' "$LOGS9/recovery.log" || fail "Case 9 missing recovery reboot log"

# Case 10: Bypassed watchdog (garnet-watchdog=0) -> preserve the watchdog counter and never reboot.
STATE10="$WORK/state10"
LOGS10="$WORK/logs10"
seed "$STATE10" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram10.log"
: > "$WORK/reboot10.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km10.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "bypassed"\n' > "$WORK/ioreg10.out"
MOCK_NVRAM_STATE="$STATE10" MOCK_NVRAM_LOG="$WORK/nvram10.log" MOCK_REBOOT_LOG="$WORK/reboot10.log" \
MOCK_KMUTIL_OUT="$WORK/km10.out" MOCK_IOREG_OUT="$WORK/ioreg10.out" MOCK_CTL_LOG="$WORK/ctl10.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS10" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE10/$WATCHDOG_KEY")" = '2' ] || fail "Case 10 bypassed boot lost the watchdog counter"
[ ! -s "$WORK/reboot10.log" ] || fail "Case 10 bypassed boot must never reboot"

# Case 11: Denylist sync runs before watchdog phase, clears and pushes proc: entries only, never signals WindowServer.
STATE11="$WORK/state11"
LOGS11="$WORK/logs11"
SUP11="$WORK/sup11"
mkdir -p "$SUP11"
cat > "$SUP11/app-denylist.txt" <<'EOF'
# comment line
  bundle:com.example.IgnoredBundle
  proc:BadAppOne
proc:   BadApp Two
EOF
cat > "$WORK/mock-garnettest" <<'EOF'
#!/usr/bin/env bash
printf 'garnettest %s\n' "$*" >> "$MOCK_GT_LOG"
printf 'garnettest %s\n' "$*" >> "$MOCK_ORDER_LOG"
EOF
chmod 755 "$WORK/mock-garnettest"
cat > "$WORK/mock-nvram-order" <<'EOF'
#!/usr/bin/env bash
printf 'nvram %s\n' "$*" >> "$MOCK_ORDER_LOG"
exec "$MOCK_NVRAM_REAL" "$@"
EOF
chmod 755 "$WORK/mock-nvram-order"
seed "$STATE11" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram11.log"
: > "$WORK/ctl11.log"
: > "$WORK/gt11.log"
: > "$WORK/order11.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km11.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg11.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  | +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg11-pci.out"
MOCK_NVRAM_REAL="$WORK/mock-nvram" MOCK_NVRAM_STATE="$STATE11" MOCK_NVRAM_LOG="$WORK/nvram11.log" \
MOCK_KMUTIL_OUT="$WORK/km11.out" MOCK_IOREG_OUT="$WORK/ioreg11.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg11-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl11.log" \
MOCK_GT_LOG="$WORK/gt11.log" MOCK_ORDER_LOG="$WORK/order11.log" MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram-order" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SUPPORT_DIR="$SUP11" GARNET_GARNETTEST_BIN="$WORK/mock-garnettest" \
GARNET_LOGS_DIR="$LOGS11" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
grep -Fqx 'garnettest accel appdeny clear' "$WORK/gt11.log" || fail "Case 11 did not run appdeny clear"
grep -Fqx 'garnettest accel appdeny add BadAppOne' "$WORK/gt11.log" || fail "Case 11 missing BadAppOne"
grep -Fqx 'garnettest accel appdeny add BadApp Two' "$WORK/gt11.log" || fail "Case 11 missing BadApp Two"
! grep -Fq 'IgnoredBundle' "$WORK/gt11.log" || fail "Case 11 unexpectedly synced bundle: entry to kernel"
[ "$(head -n 1 "$WORK/order11.log")" = 'garnettest accel appdeny clear' ] || fail "Case 11 denylist sync did not run before nvram/watchdog phase"
assert_absent "$STATE11/$WATCHDOG_KEY"
! grep -Eq '(killall|pkill|kill[[:space:]]+-)' "$SCRIPT" || fail "Case 11 recover-uninstall.sh must never signal WindowServer"

# Case 12: Symlinked app-denylist.txt is refused (never read, never falls back to default-app-denylist.txt).
STATE12="$WORK/state12"
LOGS12="$WORK/logs12"
SUP12="$WORK/sup12"
mkdir -p "$SUP12"
printf 'proc:TargetSecret\n' > "$WORK/secret-deny.txt"
ln -s "$WORK/secret-deny.txt" "$SUP12/app-denylist.txt"
printf 'proc:DefaultFallbackApp\n' > "$SUP12/default-app-denylist.txt"
seed "$STATE12"
: > "$WORK/nvram12.log"
: > "$WORK/gt12.log"
: > "$WORK/order12.log"
printf 'org.garnet.driver\n' > "$WORK/km12.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n' > "$WORK/ioreg12.out"
MOCK_NVRAM_STATE="$STATE12" MOCK_NVRAM_LOG="$WORK/nvram12.log" \
MOCK_KMUTIL_OUT="$WORK/km12.out" MOCK_IOREG_OUT="$WORK/ioreg12.out" MOCK_CTL_LOG="$WORK/ctl12.log" \
MOCK_GT_LOG="$WORK/gt12.log" MOCK_ORDER_LOG="$WORK/order12.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SUPPORT_DIR="$SUP12" GARNET_GARNETTEST_BIN="$WORK/mock-garnettest" \
GARNET_LOGS_DIR="$LOGS12" \
    bash "$SCRIPT" 2>"$WORK/err12.log"
grep -Fq 'Refusing symbolic-link denylist' "$WORK/err12.log" || fail "Case 12 missing symlink refusal message"
[ ! -s "$WORK/gt12.log" ] || fail "Case 12 must not invoke garnettest when app-denylist.txt is a symlink"

# Case 13: Absent app-denylist.txt falls back cleanly to default-app-denylist.txt.
STATE13="$WORK/state13"
LOGS13="$WORK/logs13"
SUP13="$WORK/sup13"
mkdir -p "$SUP13"
printf 'proc:FallbackProc\nbundle:com.example.Skip\n' > "$SUP13/default-app-denylist.txt"
seed "$STATE13"
: > "$WORK/nvram13.log"
: > "$WORK/gt13.log"
: > "$WORK/order13.log"
printf 'org.garnet.driver\n' > "$WORK/km13.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n' > "$WORK/ioreg13.out"
MOCK_NVRAM_STATE="$STATE13" MOCK_NVRAM_LOG="$WORK/nvram13.log" \
MOCK_KMUTIL_OUT="$WORK/km13.out" MOCK_IOREG_OUT="$WORK/ioreg13.out" MOCK_CTL_LOG="$WORK/ctl13.log" \
MOCK_GT_LOG="$WORK/gt13.log" MOCK_ORDER_LOG="$WORK/order13.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SUPPORT_DIR="$SUP13" GARNET_GARNETTEST_BIN="$WORK/mock-garnettest" \
GARNET_LOGS_DIR="$LOGS13" \
    bash "$SCRIPT"
grep -Fqx 'garnettest accel appdeny clear' "$WORK/gt13.log" || fail "Case 13 missing clear"
grep -Fqx 'garnettest accel appdeny add FallbackProc' "$WORK/gt13.log" || fail "Case 13 missing fallback entry"
! grep -Fq 'Skip' "$WORK/gt13.log" || fail "Case 13 unexpectedly synced bundle entry"

# Case 14: Garnet,BootState = FAILED parks watchdog to 2 and triggers one-shot recovery reboot.
STATE14="$WORK/state14"
LOGS14="$WORK/logs14"
seed "$STATE14" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram14.log"
: > "$WORK/reboot14.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km14.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "FAILED"\n' > "$WORK/ioreg14.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg14-pci.out"
MOCK_NVRAM_STATE="$STATE14" MOCK_NVRAM_LOG="$WORK/nvram14.log" MOCK_REBOOT_LOG="$WORK/reboot14.log" \
MOCK_KMUTIL_OUT="$WORK/km14.out" MOCK_IOREG_OUT="$WORK/ioreg14.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg14-pci.out" MOCK_CTL_LOG="$WORK/ctl14.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS14" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE14/$WATCHDOG_KEY")" = '2' ] || fail "Case 14 FAILED BootState did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot14.log" | tr -d ' ')" = '1' ] || fail "Case 14 FAILED BootState did not trigger reboot"

# Case 15: GarnetAccelerator not a direct child of IOPCIDevice -> parks watchdog to 2 and triggers reboot.
STATE15="$WORK/state15"
LOGS15="$WORK/logs15"
seed "$STATE15" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram15.log"
: > "$WORK/reboot15.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km15.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg15.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetDriver  <class GarnetDriver, id 0x100000101>\n    +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000102>\n' > "$WORK/ioreg15-pci.out"
MOCK_NVRAM_STATE="$STATE15" MOCK_NVRAM_LOG="$WORK/nvram15.log" MOCK_REBOOT_LOG="$WORK/reboot15.log" \
MOCK_KMUTIL_OUT="$WORK/km15.out" MOCK_IOREG_OUT="$WORK/ioreg15.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg15-pci.out" MOCK_CTL_LOG="$WORK/ctl15.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS15" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE15/$WATCHDOG_KEY")" = '2' ] || fail "Case 15 non-PCI parent accelerator did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot15.log" | tr -d ' ')" = '1' ] || fail "Case 15 non-PCI parent accelerator did not trigger reboot"

# Case 16: READY_HEADLESS with direct IOPCIDevice GarnetAccelerator -> disarms watchdog.
STATE16="$WORK/state16"
LOGS16="$WORK/logs16"
seed "$STATE16" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram16.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km16.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "READY_HEADLESS"\n' > "$WORK/ioreg16.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg16-pci.out"
MOCK_NVRAM_STATE="$STATE16" MOCK_NVRAM_LOG="$WORK/nvram16.log" \
MOCK_KMUTIL_OUT="$WORK/km16.out" MOCK_IOREG_OUT="$WORK/ioreg16.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg16-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-headless-ok.out" MOCK_CTL_LOG="$WORK/ctl16.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS16" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE16/$WATCHDOG_KEY"

# Case 17: Residual managed GarnetVADriver.bundle left after garnetctl uninstall is backed up & removed.
STATE17="$WORK/state17"
LOGS17="$WORK/logs17"
SYS17="$WORK/sysroot17"
VA17="$SYS17/Library/GPUBundles/GarnetVADriver.bundle"
mkdir -p "$VA17/Contents/MacOS"
cat > "$VA17/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.garnet.GarnetVADriver</string>
<key>CFBundleExecutable</key><string>GarnetVADriver</string>
</dict></plist>
EOF
printf 'vadriver-bin\n' > "$VA17/Contents/MacOS/GarnetVADriver"
chmod 755 "$VA17/Contents/MacOS/GarnetVADriver"
seed "$STATE17" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram17.log"
: > "$WORK/ctl17.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km17.out"
: > "$WORK/ioreg17.out"
MOCK_NVRAM_STATE="$STATE17" MOCK_NVRAM_LOG="$WORK/nvram17.log" \
MOCK_KMUTIL_OUT="$WORK/km17.out" MOCK_IOREG_OUT="$WORK/ioreg17.out" MOCK_CTL_LOG="$WORK/ctl17.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
GARNET_LOGS_DIR="$LOGS17" GARNET_SYSROOT="$SYS17" \
    bash "$SCRIPT"
[ ! -e "$VA17" ] && [ ! -L "$VA17" ] || fail "Case 17 residual GarnetVADriver.bundle was not removed"
VA17_BAK=$(find "$SYS17/Library/Application Support/Garnet/backups" -name 'GarnetVADriver.bundle' -type d 2>/dev/null || true)
[ -n "$VA17_BAK" ] || fail "Case 17 residual GarnetVADriver.bundle was not backed up"
grep -Fqx 'status=UNINSTALLED' "$LOGS17/recovery-complete.txt" || fail "Case 17 missing completion marker"

# Case 18: Symlinked residual GarnetVADriver.bundle is refused fail-closed.
STATE18="$WORK/state18"
LOGS18="$WORK/logs18"
SYS18="$WORK/sysroot18"
mkdir -p "$SYS18/Library/GPUBundles" "$WORK/outside18"
printf 'protected\n' > "$WORK/outside18/keep.txt"
ln -s "$WORK/outside18" "$SYS18/Library/GPUBundles/GarnetVADriver.bundle"
seed "$STATE18" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram18.log"
: > "$WORK/ctl18.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km18.out"
: > "$WORK/ioreg18.out"
rc=0
MOCK_NVRAM_STATE="$STATE18" MOCK_NVRAM_LOG="$WORK/nvram18.log" \
MOCK_KMUTIL_OUT="$WORK/km18.out" MOCK_IOREG_OUT="$WORK/ioreg18.out" MOCK_CTL_LOG="$WORK/ctl18.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
GARNET_LOGS_DIR="$LOGS18" GARNET_SYSROOT="$SYS18" \
    bash "$SCRIPT" || rc=$?
[ "$rc" -ne 0 ] || fail "Case 18 symlinked GarnetVADriver.bundle should fail closed"
[ -f "$WORK/outside18/keep.txt" ] || fail "Case 18 touched symlink target"
[ ! -e "$LOGS18/recovery-complete.txt" ] || fail "Case 18 must not write recovery-complete.txt on failure"

# Case 19: Foreign residual GarnetVADriver.bundle (wrong CFBundleIdentifier) is refused and preserved.
STATE19="$WORK/state19"
LOGS19="$WORK/logs19"
SYS19="$WORK/sysroot19"
VA19="$SYS19/Library/GPUBundles/GarnetVADriver.bundle"
mkdir -p "$VA19/Contents/MacOS"
cat > "$VA19/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>com.example.foreign.va</string>
<key>CFBundleExecutable</key><string>GarnetVADriver</string>
</dict></plist>
EOF
printf 'foreign\n' > "$VA19/Contents/MacOS/GarnetVADriver"
seed "$STATE19" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram19.log"
: > "$WORK/ctl19.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km19.out"
: > "$WORK/ioreg19.out"
rc=0
MOCK_NVRAM_STATE="$STATE19" MOCK_NVRAM_LOG="$WORK/nvram19.log" \
MOCK_KMUTIL_OUT="$WORK/km19.out" MOCK_IOREG_OUT="$WORK/ioreg19.out" MOCK_CTL_LOG="$WORK/ctl19.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
GARNET_LOGS_DIR="$LOGS19" GARNET_SYSROOT="$SYS19" \
    bash "$SCRIPT" || rc=$?
[ "$rc" -ne 0 ] || fail "Case 19 foreign GarnetVADriver.bundle should fail closed"
[ -f "$VA19/Contents/MacOS/GarnetVADriver" ] || fail "Case 19 deleted foreign bundle"

# Case 20: uninstall-native.sh removes Display Audio HAL, OpenCL ICD, MediaExtension, and AFMF layer.
UNINSTALL_SCRIPT="$REPO_ROOT/tools/rdna4/uninstall-native.sh"
STUB_BIN20="$WORK/bin20"
SYS20="$WORK/sysroot20"
ESP20="$WORK/esp20"
mkdir -p "$STUB_BIN20" "$ESP20/EFI/OC" \
    "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver/Contents/MacOS" \
    "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver/Contents/MacOS" \
    "$SYS20/usr/local/lib" \
    "$SYS20/etc/OpenCL/vendors" \
    "$SYS20/Library/GPUBundles/GarnetMediaExtension.appex/Contents/MacOS" \
    "$SYS20/Library/Application Support/Garnet/GarnetMediaExtension.appex/Contents/MacOS" \
    "$SYS20/usr/local/share/vulkan/implicit_layer.d" \
    "$SYS20/Library/Vulkan/implicit_layer.d"
cat > "$STUB_BIN20/uname" <<'EOF'
#!/usr/bin/env bash
printf 'Darwin\n'
EOF
cat > "$STUB_BIN20/id" <<'EOF'
#!/usr/bin/env bash
printf '0\n'
EOF
cat > "$STUB_BIN20/sysctl" <<'EOF'
#!/usr/bin/env bash
printf '\n'
EOF
cat > "$STUB_BIN20/plutil" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
cat > "$STUB_BIN20/launchctl" <<'EOF'
#!/usr/bin/env bash
exit 1
EOF
cat > "$STUB_BIN20/chown" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
chmod 755 "$STUB_BIN20"/*
cat > "$ESP20/EFI/OC/config.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Kernel</key><dict><key>Add</key><array/></dict>
<key>NVRAM</key><dict><key>Add</key><dict><key>7C436110-AB2A-4BBB-A880-FE41995C9F82</key><dict><key>boot-args</key><string>-v</string></dict></dict></dict>
</dict></plist>
EOF
printf 'audio-plugin\n' > "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver/Contents/MacOS/GarnetDisplayAudio"
printf 'audio-driver\n' > "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver/Contents/MacOS/GarnetDisplayAudio"
printf 'opencl-dylib\n' > "$SYS20/usr/local/lib/GarnetOpenCL.dylib"
printf 'opencl-icd\n' > "$SYS20/etc/OpenCL/vendors/garnet.icd"
mkdir -p "$SYS20/Library/Application Support/Garnet/bin"
printf 'clspv\n' > "$SYS20/Library/Application Support/Garnet/bin/clspv"
printf 'media-appex\n' > "$SYS20/Library/GPUBundles/GarnetMediaExtension.appex/Contents/MacOS/GarnetMediaExtension"
printf 'media-appex2\n' > "$SYS20/Library/Application Support/Garnet/GarnetMediaExtension.appex/Contents/MacOS/GarnetMediaExtension"
printf '{"layer":"afmf"}\n' > "$SYS20/usr/local/share/vulkan/implicit_layer.d/VkLayer_garnet_afmf.json"
printf '{"layer":"afmf"}\n' > "$SYS20/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json"
printf 'afmf-dylib\n' > "$SYS20/usr/local/lib/libgarnet_afmf_layer.dylib"
printf 'afmf-dylib\n' > "$SYS20/usr/local/lib/libVkLayer_garnet_afmf.dylib"

PATH="$STUB_BIN20:$PATH" RDNA4_DEPLOY_ROOT="$SYS20" \
RDNA4_PLISTBUDDY="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
    bash "$UNINSTALL_SCRIPT" "$ESP20" >/dev/null
for cleaned in \
    "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudioPlugIn.driver" \
    "$SYS20/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver" \
    "$SYS20/usr/local/lib/GarnetOpenCL.dylib" \
    "$SYS20/etc/OpenCL/vendors/garnet.icd" \
    "$SYS20/Library/Application Support/Garnet/bin" \
    "$SYS20/Library/GPUBundles/GarnetMediaExtension.appex" \
    "$SYS20/Library/Application Support/Garnet/GarnetMediaExtension.appex" \
    "$SYS20/usr/local/share/vulkan/implicit_layer.d/VkLayer_garnet_afmf.json" \
    "$SYS20/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json" \
    "$SYS20/usr/local/lib/libgarnet_afmf_layer.dylib" \
    "$SYS20/usr/local/lib/libVkLayer_garnet_afmf.dylib"; do
    [ ! -e "$cleaned" ] && [ ! -L "$cleaned" ] || fail "Case 20 left residual artifact after uninstall: $cleaned"
done

# Case 21: uninstall-native.sh refuses symlinked OpenCL/AFMF cleanup paths fail-closed.
mkdir -p "$WORK/outside21"
printf 'keep\n' > "$WORK/outside21/keep.txt"
ln -s "$WORK/outside21/keep.txt" "$SYS20/usr/local/lib/GarnetOpenCL.dylib"
rc=0
PATH="$STUB_BIN20:$PATH" RDNA4_DEPLOY_ROOT="$SYS20" \
RDNA4_PLISTBUDDY="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
    bash "$UNINSTALL_SCRIPT" "$ESP20" >/dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ] || fail "Case 21 symlinked GarnetOpenCL.dylib must fail closed"
[ -f "$WORK/outside21/keep.txt" ] || fail "Case 21 modified symlink target"
rm -f "$SYS20/usr/local/lib/GarnetOpenCL.dylib"
ln -s "$WORK/outside21/keep.txt" "$SYS20/usr/local/lib/libgarnet_afmf_layer.dylib"
rc=0
PATH="$STUB_BIN20:$PATH" RDNA4_DEPLOY_ROOT="$SYS20" \
RDNA4_PLISTBUDDY="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
    bash "$UNINSTALL_SCRIPT" "$ESP20" >/dev/null 2>&1 || rc=$?
[ "$rc" -ne 0 ] || fail "Case 21 symlinked libgarnet_afmf_layer.dylib must fail closed"
[ -f "$WORK/outside21/keep.txt" ] || fail "Case 21 modified AFMF symlink target"
rm -f "$SYS20/usr/local/lib/libgarnet_afmf_layer.dylib"

# Case 22: GARNET_WATCHDOG_AUTO_REBOOT=0 preserves counter=1 without rebooting.
STATE22="$WORK/state22"
LOGS22="$WORK/logs22"
seed "$STATE22" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram22.log"
: > "$WORK/reboot22.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km22.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg22.out"
MOCK_NVRAM_STATE="$STATE22" MOCK_NVRAM_LOG="$WORK/nvram22.log" MOCK_REBOOT_LOG="$WORK/reboot22.log" \
MOCK_KMUTIL_OUT="$WORK/km22.out" MOCK_IOREG_OUT="$WORK/ioreg22.out" MOCK_CTL_LOG="$WORK/ctl22.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS22" GARNET_WATCHDOG_AUTO_REBOOT=0 \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE22/$WATCHDOG_KEY")" = '1' ] || fail "Case 22 auto-reboot=0 changed watchdog counter"
[ ! -s "$WORK/reboot22.log" ] || fail "Case 22 auto-reboot=0 unexpectedly rebooted"
grep -Fq 'Watchdog preserved (auto-reboot disabled)' "$LOGS22/recovery.log" || fail "Case 22 missing preservation log"

# Case 23: NVRAM write failure refuses auto-reboot fail-closed (prevents boot loops).
STATE23="$WORK/state23"
LOGS23="$WORK/logs23"
seed "$STATE23" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram23.log"
: > "$WORK/reboot23.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km23.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg23.out"
MOCK_NVRAM_STATE="$STATE23" MOCK_NVRAM_LOG="$WORK/nvram23.log" MOCK_REBOOT_LOG="$WORK/reboot23.log" \
MOCK_NVRAM_WRITE_FAIL=1 \
MOCK_KMUTIL_OUT="$WORK/km23.out" MOCK_IOREG_OUT="$WORK/ioreg23.out" MOCK_CTL_LOG="$WORK/ctl23.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS23" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ ! -s "$WORK/reboot23.log" ] || fail "Case 23 NVRAM write failure must refuse auto-reboot"
grep -Fq 'refusing auto-reboot' "$LOGS23/recovery.log" || fail "Case 23 missing refusal log"

# Case 24: Stale NVRAM read-back (write returns 0 but value stays 1) refuses auto-reboot fail-closed.
STATE24="$WORK/state24"
LOGS24="$WORK/logs24"
seed "$STATE24" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram24.log"
: > "$WORK/reboot24.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km24.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg24.out"
MOCK_NVRAM_STATE="$STATE24" MOCK_NVRAM_LOG="$WORK/nvram24.log" MOCK_REBOOT_LOG="$WORK/reboot24.log" \
MOCK_NVRAM_READBACK_STALE=1 \
MOCK_KMUTIL_OUT="$WORK/km24.out" MOCK_IOREG_OUT="$WORK/ioreg24.out" MOCK_CTL_LOG="$WORK/ctl24.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS24" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ ! -s "$WORK/reboot24.log" ] || fail "Case 24 stale NVRAM readback must refuse auto-reboot"
grep -Fq 'read back as 1 (<2); refusing auto-reboot' "$LOGS24/recovery.log" || fail "Case 24 missing stale readback refusal log"

# Case 25: boot-args garnet-boot-hang-reboot=0 preserves counter=1 without rebooting.
STATE25="$WORK/state25"
LOGS25="$WORK/logs25"
seed "$STATE25" "$WATCHDOG_KEY" '1' 'boot-args' '-v garnet-boot-hang-reboot=0'
: > "$WORK/nvram25.log"
: > "$WORK/reboot25.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km25.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg25.out"
MOCK_NVRAM_STATE="$STATE25" MOCK_NVRAM_LOG="$WORK/nvram25.log" MOCK_REBOOT_LOG="$WORK/reboot25.log" \
MOCK_KMUTIL_OUT="$WORK/km25.out" MOCK_IOREG_OUT="$WORK/ioreg25.out" MOCK_CTL_LOG="$WORK/ctl25.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS25" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE25/$WATCHDOG_KEY")" = '1' ] || fail "Case 25 boot-arg opt-out changed counter"
[ ! -s "$WORK/reboot25.log" ] || fail "Case 25 boot-arg opt-out unexpectedly rebooted"

# Case 26: Bypassed driver with counter=1 preserves counter=1 and never reboots.
STATE26="$WORK/state26"
LOGS26="$WORK/logs26"
seed "$STATE26" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram26.log"
: > "$WORK/reboot26.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km26.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "bypassed"\n' > "$WORK/ioreg26.out"
MOCK_NVRAM_STATE="$STATE26" MOCK_NVRAM_LOG="$WORK/nvram26.log" MOCK_REBOOT_LOG="$WORK/reboot26.log" \
MOCK_KMUTIL_OUT="$WORK/km26.out" MOCK_IOREG_OUT="$WORK/ioreg26.out" MOCK_CTL_LOG="$WORK/ctl26.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS26" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE26/$WATCHDOG_KEY")" = '1' ] || fail "Case 26 bypassed counter=1 changed counter"
[ ! -s "$WORK/reboot26.log" ] || fail "Case 26 bypassed counter=1 unexpectedly rebooted"

# Case 27: Zero-wear standby healthy boot -> 0 NVRAM writes, 0 deletes, 0 logs, 0 reboots.
STATE27="$WORK/state27"
LOGS27="$WORK/logs27"
seed "$STATE27"
: > "$WORK/nvram27.log"
: > "$WORK/reboot27.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km27.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "standby"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg27.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg27-pci.out"
MOCK_NVRAM_STATE="$STATE27" MOCK_NVRAM_LOG="$WORK/nvram27.log" MOCK_REBOOT_LOG="$WORK/reboot27.log" \
MOCK_KMUTIL_OUT="$WORK/km27.out" MOCK_IOREG_OUT="$WORK/ioreg27.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg27-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl27.log" \
MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS27" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
! grep -Eq '(nvram -d|nvram .*=)' "$WORK/nvram27.log" || fail "Case 27 standby healthy boot must perform 0 NVRAM writes/deletes"
[ ! -e "$LOGS27" ] || fail "Case 27 standby healthy boot should not create logs"
[ ! -s "$WORK/reboot27.log" ] || fail "Case 27 standby healthy boot unexpectedly rebooted"

# Case 28: Zero-wear standby hung desktop -> writes GarnetBootWatchdog=2 once, verifies readback, triggers one-shot reboot.
STATE28="$WORK/state28"
LOGS28="$WORK/logs28"
seed "$STATE28"
: > "$WORK/nvram28.log"
: > "$WORK/reboot28.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km28.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "standby"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg28.out"
MOCK_NVRAM_STATE="$STATE28" MOCK_NVRAM_LOG="$WORK/nvram28.log" MOCK_REBOOT_LOG="$WORK/reboot28.log" \
MOCK_KMUTIL_OUT="$WORK/km28.out" MOCK_IOREG_OUT="$WORK/ioreg28.out" MOCK_CTL_LOG="$WORK/ctl28.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS28" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE28/$WATCHDOG_KEY")" = '2' ] || fail "Case 28 standby hung desktop did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot28.log" | tr -d ' ')" = '1' ] || fail "Case 28 standby hung desktop did not trigger one-shot reboot"
grep -Fq 'triggering one-shot safe recovery reboot' "$LOGS28/recovery.log" || fail "Case 28 missing recovery reboot log"

# Case 29: Headless boot (READY_HEADLESS) without WindowServer -> healthy, disarms watchdog and never reboots.
STATE29="$WORK/state29"
LOGS29="$WORK/logs29"
seed "$STATE29" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram29.log"
: > "$WORK/reboot29.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km29.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "READY_HEADLESS"\n' > "$WORK/ioreg29.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg29-pci.out"
MOCK_NVRAM_STATE="$STATE29" MOCK_NVRAM_LOG="$WORK/nvram29.log" MOCK_REBOOT_LOG="$WORK/reboot29.log" \
MOCK_KMUTIL_OUT="$WORK/km29.out" MOCK_IOREG_OUT="$WORK/ioreg29.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg29-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-headless-ok.out" MOCK_CTL_LOG="$WORK/ctl29.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS29" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE29/$WATCHDOG_KEY"
[ ! -s "$WORK/reboot29.log" ] || fail "Case 29 headless boot without WindowServer unexpectedly rebooted"

# Case 30: Display-only standby boot (garnet-metal=0) -> never reboots and never parks NVRAM.
STATE30="$WORK/state30"
LOGS30="$WORK/logs30"
seed "$STATE30"
: > "$WORK/nvram30.log"
: > "$WORK/reboot30.log"
printf 'org.garnet.driver\n' > "$WORK/km30.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "standby"\n  "Garnet,BootState" = "SKIPPED"\n  "Garnet,BootReason" = "boot-arg"\n' > "$WORK/ioreg30.out"
MOCK_NVRAM_STATE="$STATE30" MOCK_NVRAM_LOG="$WORK/nvram30.log" MOCK_REBOOT_LOG="$WORK/reboot30.log" \
MOCK_KMUTIL_OUT="$WORK/km30.out" MOCK_IOREG_OUT="$WORK/ioreg30.out" MOCK_CTL_LOG="$WORK/ctl30.log" \
MOCK_BOOT_ARGS='-v garnet-metal=0' MOCK_WINDOWSERVER=1 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS30" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE30/$WATCHDOG_KEY"
[ ! -s "$WORK/reboot30.log" ] || fail "Case 30 display-only garnet-metal=0 unexpectedly rebooted"

# Case 31: sysctl kern.bootargs garnet-boot-hang-reboot=0 (not in nvram) -> preserves counter and never reboots.
STATE31="$WORK/state31"
LOGS31="$WORK/logs31"
seed "$STATE31" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram31.log"
: > "$WORK/reboot31.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km31.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n' > "$WORK/ioreg31.out"
MOCK_NVRAM_STATE="$STATE31" MOCK_NVRAM_LOG="$WORK/nvram31.log" MOCK_REBOOT_LOG="$WORK/reboot31.log" \
MOCK_KMUTIL_OUT="$WORK/km31.out" MOCK_IOREG_OUT="$WORK/ioreg31.out" MOCK_CTL_LOG="$WORK/ctl31.log" \
MOCK_BOOT_ARGS='-v garnet-boot-hang-reboot=0' MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS31" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE31/$WATCHDOG_KEY")" = '1' ] || fail "Case 31 sysctl boot-arg opt-out changed counter"
[ ! -s "$WORK/reboot31.log" ] || fail "Case 31 sysctl boot-arg opt-out unexpectedly rebooted"

# Case 32: Wedged WindowServer in uninterruptible sleep (U state) under ARMED -> parks watchdog to 2 and reboots.
STATE32="$WORK/state32"
LOGS32="$WORK/logs32"
seed "$STATE32" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram32.log"
: > "$WORK/reboot32.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km32.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg32.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg32-pci.out"
MOCK_NVRAM_STATE="$STATE32" MOCK_NVRAM_LOG="$WORK/nvram32.log" MOCK_REBOOT_LOG="$WORK/reboot32.log" \
MOCK_KMUTIL_OUT="$WORK/km32.out" MOCK_IOREG_OUT="$WORK/ioreg32.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg32-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl32.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Us' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS32" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE32/$WATCHDOG_KEY")" = '2' ] || fail "Case 32 wedged U-state WindowServer did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot32.log" | tr -d ' ')" = '1' ] || fail "Case 32 wedged U-state WindowServer did not trigger one-shot reboot"

# Case 33: Garnet,Ready = 0 on GarnetAccelerator under ARMED -> parks watchdog to 2 and reboots.
STATE33="$WORK/state33"
LOGS33="$WORK/logs33"
seed "$STATE33" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram33.log"
: > "$WORK/reboot33.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km33.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg33.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg33-pci.out"
cat > "$WORK/ioreg33-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 0
    "Garnet,DisplayActive" = Yes
    "IOAccelDisplayPipeCapabilities" = {"DisplayPipeSupported"=Yes,"TransactionsSupported"=Yes}
  }
  +-o IOAccelGarnetSubmitter  <class IOAccelGarnetSubmitter, id 0x100000201>
EOF
MOCK_NVRAM_STATE="$STATE33" MOCK_NVRAM_LOG="$WORK/nvram33.log" MOCK_REBOOT_LOG="$WORK/reboot33.log" \
MOCK_KMUTIL_OUT="$WORK/km33.out" MOCK_IOREG_OUT="$WORK/ioreg33.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg33-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg33-accel.out" MOCK_CTL_LOG="$WORK/ctl33.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS33" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE33/$WATCHDOG_KEY")" = '2' ] || fail "Case 33 Garnet,Ready=0 did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot33.log" | tr -d ' ')" = '1' ] || fail "Case 33 Garnet,Ready=0 did not trigger one-shot reboot"

# Case 34: Hollowed display pipe under ARMED (missing DisplayActive / IOAccelDisplayPipeCapabilities) -> parks to 2 and reboots.
STATE34="$WORK/state34"
LOGS34="$WORK/logs34"
seed "$STATE34" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram34.log"
: > "$WORK/reboot34.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km34.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg34.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg34-pci.out"
cat > "$WORK/ioreg34-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
  }
  +-o IOAccelGarnetSubmitter  <class IOAccelGarnetSubmitter, id 0x100000201>
EOF
MOCK_NVRAM_STATE="$STATE34" MOCK_NVRAM_LOG="$WORK/nvram34.log" MOCK_REBOOT_LOG="$WORK/reboot34.log" \
MOCK_KMUTIL_OUT="$WORK/km34.out" MOCK_IOREG_OUT="$WORK/ioreg34.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg34-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg34-accel.out" MOCK_CTL_LOG="$WORK/ctl34.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS34" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE34/$WATCHDOG_KEY")" = '2' ] || fail "Case 34 missing display-pipe capabilities did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot34.log" | tr -d ' ')" = '1' ] || fail "Case 34 missing display-pipe capabilities did not trigger one-shot reboot"

# Case 35: ARMED with no Metal/DisplayPipe user-client attached under GarnetAccelerator -> parks to 2 and reboots.
STATE35="$WORK/state35"
LOGS35="$WORK/logs35"
seed "$STATE35" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram35.log"
: > "$WORK/reboot35.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km35.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg35.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg35-pci.out"
cat > "$WORK/ioreg35-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
    "Garnet,DisplayActive" = Yes
    "IOAccelDisplayPipeCapabilities" = {"DisplayPipeSupported"=Yes,"TransactionsSupported"=Yes}
  }
EOF
MOCK_NVRAM_STATE="$STATE35" MOCK_NVRAM_LOG="$WORK/nvram35.log" MOCK_REBOOT_LOG="$WORK/reboot35.log" \
MOCK_KMUTIL_OUT="$WORK/km35.out" MOCK_IOREG_OUT="$WORK/ioreg35.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg35-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg35-accel.out" MOCK_CTL_LOG="$WORK/ctl35.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS35" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE35/$WATCHDOG_KEY")" = '2' ] || fail "Case 35 missing GPU user-client did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot35.log" | tr -d ' ')" = '1' ] || fail "Case 35 missing GPU user-client did not trigger one-shot reboot"

# Case 36: READY_HEADLESS with Garnet,Ready = 0 -> parks to 2 and reboots.
STATE36="$WORK/state36"
LOGS36="$WORK/logs36"
seed "$STATE36" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram36.log"
: > "$WORK/reboot36.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km36.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "READY_HEADLESS"\n' > "$WORK/ioreg36.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg36-pci.out"
cat > "$WORK/ioreg36-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 0
    "Garnet,DisplayActive" = No
  }
EOF
MOCK_NVRAM_STATE="$STATE36" MOCK_NVRAM_LOG="$WORK/nvram36.log" MOCK_REBOOT_LOG="$WORK/reboot36.log" \
MOCK_KMUTIL_OUT="$WORK/km36.out" MOCK_IOREG_OUT="$WORK/ioreg36.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg36-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg36-accel.out" MOCK_CTL_LOG="$WORK/ctl36.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS36" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE36/$WATCHDOG_KEY")" = '2' ] || fail "Case 36 headless Garnet,Ready=0 did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot36.log" | tr -d ' ')" = '1' ] || fail "Case 36 headless Garnet,Ready=0 did not trigger one-shot reboot"

# Case 37: Idle loginwindow WindowServer (Is state) + IOAccelGarnetNativeClient + AutoDisarmCause="none" under ARMED -> healthy, disarms watchdog.
STATE37="$WORK/state37"
LOGS37="$WORK/logs37"
seed "$STATE37" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram37.log"
: > "$WORK/reboot37.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km37.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "none"\n' > "$WORK/ioreg37.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg37-pci.out"
cat > "$WORK/ioreg37-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
    "Garnet,DisplayActive" = Yes
    "IOAccelDisplayPipeCapabilities" = {"TransactionsSupported"=Yes,"DisplayPipeSupported"=Yes}
  }
  +-o IOAccelGarnetNativeClient  <class IOAccelGarnetNativeClient, id 0x100000202>
EOF
awk 'BEGIN { for (row = 0; row < 20000; row++) print "  |   additional registry properties" }' >> "$WORK/ioreg37-accel.out"
MOCK_NVRAM_STATE="$STATE37" MOCK_NVRAM_LOG="$WORK/nvram37.log" MOCK_REBOOT_LOG="$WORK/reboot37.log" \
MOCK_KMUTIL_OUT="$WORK/km37.out" MOCK_IOREG_OUT="$WORK/ioreg37.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg37-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg37-accel.out" MOCK_CTL_LOG="$WORK/ctl37.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Is' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS37" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE37/$WATCHDOG_KEY"
[ ! -s "$WORK/reboot37.log" ] || fail "Case 37 idle loginwindow unexpectedly rebooted"

# Case 38: Metal-dead grey screen with ONLY IOAccelDisplayPipeUserClient2 (no IOAccelGarnetSubmitter/NativeClient) -> parks to 2 and triggers one-shot recovery reboot.
STATE38="$WORK/state38"
LOGS38="$WORK/logs38"
seed "$STATE38" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram38.log"
: > "$WORK/reboot38.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km38.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "none"\n' > "$WORK/ioreg38.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg38-pci.out"
cat > "$WORK/ioreg38-accel.out" <<'EOF'
+-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>
  {
    "Garnet,Ready" = 1
    "Garnet,DisplayActive" = Yes
    "IOAccelDisplayPipeCapabilities" = {"TransactionsSupported"=Yes,"DisplayPipeSupported"=Yes}
  }
  +-o IOAccelDisplayPipeUserClient2  <class IOAccelDisplayPipeUserClient2, id 0x100000202>
EOF
MOCK_NVRAM_STATE="$STATE38" MOCK_NVRAM_LOG="$WORK/nvram38.log" MOCK_REBOOT_LOG="$WORK/reboot38.log" \
MOCK_KMUTIL_OUT="$WORK/km38.out" MOCK_IOREG_OUT="$WORK/ioreg38.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg38-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg38-accel.out" MOCK_CTL_LOG="$WORK/ctl38.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS38" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE38/$WATCHDOG_KEY")" = '2' ] || fail "Case 38 DisplayPipe-only client did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot38.log" | tr -d ' ')" = '1' ] || fail "Case 38 DisplayPipe-only client did not trigger one-shot reboot"

# Case 39: GarnetDriver reports non-"none" Garnet,AutoDisarmCause ("ws-close") -> unhealthy even with IOAccelGarnetSubmitter; parks to 2 and reboots.
STATE39="$WORK/state39"
LOGS39="$WORK/logs39"
seed "$STATE39" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram39.log"
: > "$WORK/reboot39.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km39.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "ws-close"\n' > "$WORK/ioreg39.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg39-pci.out"
MOCK_NVRAM_STATE="$STATE39" MOCK_NVRAM_LOG="$WORK/nvram39.log" MOCK_REBOOT_LOG="$WORK/reboot39.log" \
MOCK_KMUTIL_OUT="$WORK/km39.out" MOCK_IOREG_OUT="$WORK/ioreg39.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg39-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl39.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS39" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE39/$WATCHDOG_KEY")" = '2' ] || fail "Case 39 AutoDisarmCause=ws-close did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot39.log" | tr -d ' ')" = '1' ] || fail "Case 39 AutoDisarmCause=ws-close did not trigger one-shot reboot"

# Case 40: GarnetDriver reports empty Garnet,AutoDisarmCause ("") -> unhealthy, parks to 2 and reboots.
STATE40="$WORK/state40"
LOGS40="$WORK/logs40"
seed "$STATE40" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram40.log"
: > "$WORK/reboot40.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km40.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = ""\n' > "$WORK/ioreg40.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg40-pci.out"
MOCK_NVRAM_STATE="$STATE40" MOCK_NVRAM_LOG="$WORK/nvram40.log" MOCK_REBOOT_LOG="$WORK/reboot40.log" \
MOCK_KMUTIL_OUT="$WORK/km40.out" MOCK_IOREG_OUT="$WORK/ioreg40.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg40-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl40.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS40" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE40/$WATCHDOG_KEY")" = '2' ] || fail "Case 40 empty AutoDisarmCause did not park watchdog to 2"
[ "$(wc -l < "$WORK/reboot40.log" | tr -d ' ')" = '1' ] || fail "Case 40 empty AutoDisarmCause did not trigger one-shot reboot"

# Case 41: Post-install Boot #1 (NVRAM already incremented 1 -> 2, Garnet,Watchdog="armed") with Metal-dead desktop -> STILL triggers one-shot recovery reboot.
STATE41="$WORK/state41"
LOGS41="$WORK/logs41"
seed "$STATE41" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram41.log"
: > "$WORK/reboot41.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km41.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "none"\n' > "$WORK/ioreg41.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg41-pci.out"
MOCK_NVRAM_STATE="$STATE41" MOCK_NVRAM_LOG="$WORK/nvram41.log" MOCK_REBOOT_LOG="$WORK/reboot41.log" \
MOCK_KMUTIL_OUT="$WORK/km41.out" MOCK_IOREG_OUT="$WORK/ioreg41.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg41-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg38-accel.out" MOCK_CTL_LOG="$WORK/ctl41.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS41" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE41/$WATCHDOG_KEY")" = '2' ] || fail "Case 41 armed Boot #1 at counter=2 lost parked counter"
[ "$(wc -l < "$WORK/reboot41.log" | tr -d ' ')" = '1' ] || fail "Case 41 armed Boot #1 at counter=2 did not trigger one-shot recovery reboot"
grep -Fq 'triggering one-shot safe recovery reboot' "$LOGS41/recovery.log" || fail "Case 41 missing recovery reboot log"

# Case 42: Post-install Boot #1 (NVRAM=2, Garnet,Watchdog="armed") reaching healthy desktop -> clears NVRAM back to zero-wear standby (0).
STATE42="$WORK/state42"
LOGS42="$WORK/logs42"
seed "$STATE42" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram42.log"
: > "$WORK/reboot42.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km42.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "none"\n' > "$WORK/ioreg42.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg42-pci.out"
MOCK_NVRAM_STATE="$STATE42" MOCK_NVRAM_LOG="$WORK/nvram42.log" MOCK_REBOOT_LOG="$WORK/reboot42.log" \
MOCK_KMUTIL_OUT="$WORK/km42.out" MOCK_IOREG_OUT="$WORK/ioreg42.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg42-pci.out" MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl42.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS42" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
assert_absent "$STATE42/$WATCHDOG_KEY"
[ ! -s "$WORK/reboot42.log" ] || fail "Case 42 healthy Boot #1 unexpectedly rebooted"
grep -Fq 'Disarmed' "$LOGS42/recovery.log" || fail "Case 42 missing disarm log"

# Case 43: Non-armed boot at counter=2 (Garnet,Watchdog absent or not "armed") -> preserves counter=2 and refuses reboot.
STATE43="$WORK/state43"
LOGS43="$WORK/logs43"
seed "$STATE43" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram43.log"
: > "$WORK/reboot43.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km43.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "parked"\n' > "$WORK/ioreg43.out"
MOCK_NVRAM_STATE="$STATE43" MOCK_NVRAM_LOG="$WORK/nvram43.log" MOCK_REBOOT_LOG="$WORK/reboot43.log" \
MOCK_KMUTIL_OUT="$WORK/km43.out" MOCK_IOREG_OUT="$WORK/ioreg43.out" MOCK_CTL_LOG="$WORK/ctl43.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS43" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE43/$WATCHDOG_KEY")" = '2' ] || fail "Case 43 non-armed counter=2 changed counter"
[ ! -s "$WORK/reboot43.log" ] || fail "Case 43 non-armed counter=2 unexpectedly rebooted"
grep -Fq 'Watchdog preserved (already parked at 2)' "$LOGS43/recovery.log" || fail "Case 43 missing parked preservation log"

# Case 44: recovery uninstall cleans residual GarnetHDAU.kext and SMCGarnetGPU.kext in both /Library/Extensions and EFI/OC/Kexts.
SYS44="$WORK/sys44"
ESP44="$WORK/esp44"
STATE44="$WORK/state44"
LOGS44="$WORK/logs44"
mkdir -p "$SYS44/Library/Extensions/GarnetHDAU.kext/Contents/MacOS" \
         "$SYS44/Library/Extensions/SMCGarnetGPU.kext/Contents/MacOS" \
         "$ESP44/EFI/OC/Kexts/GarnetHDAU.kext/Contents/MacOS" \
         "$ESP44/EFI/OC/Kexts/SMCGarnetGPU.kext/Contents/MacOS"
cat > "$SYS44/Library/Extensions/GarnetHDAU.kext/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.garnet.hdau</string>
<key>CFBundleExecutable</key><string>GarnetHDAU</string>
</dict></plist>
EOF
cp "$SYS44/Library/Extensions/GarnetHDAU.kext/Contents/Info.plist" "$ESP44/EFI/OC/Kexts/GarnetHDAU.kext/Contents/Info.plist"
ESP44_PLIST="$WORK/hdau-info.plist"
cp "$SYS44/Library/Extensions/GarnetHDAU.kext/Contents/Info.plist" "$ESP44_PLIST"
cat > "$SYS44/Library/Extensions/SMCGarnetGPU.kext/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>org.garnet.smc</string>
<key>CFBundleExecutable</key><string>SMCGarnetGPU</string>
</dict></plist>
EOF
cp "$SYS44/Library/Extensions/SMCGarnetGPU.kext/Contents/Info.plist" "$ESP44/EFI/OC/Kexts/SMCGarnetGPU.kext/Contents/Info.plist"
printf 'hdau\n' > "$SYS44/Library/Extensions/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU"
printf 'hdau\n' > "$ESP44/EFI/OC/Kexts/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU"
printf 'smc\n' > "$SYS44/Library/Extensions/SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU"
printf 'smc\n' > "$ESP44/EFI/OC/Kexts/SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU"
seed "$STATE44" "$ACTION_KEY" 'uninstall'
: > "$WORK/nvram44.log"
: > "$WORK/ctl44.log"
: > "$WORK/km44.out"
: > "$WORK/ioreg44.out"
MOCK_NVRAM_STATE="$STATE44" MOCK_NVRAM_LOG="$WORK/nvram44.log" \
MOCK_KMUTIL_OUT="$WORK/km44.out" MOCK_IOREG_OUT="$WORK/ioreg44.out" MOCK_CTL_LOG="$WORK/ctl44.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$REPO_ROOT/tools/rdna4/tests/plistbuddy-stub.py" \
GARNET_SYSROOT="$SYS44" GARNET_RECOVERY_ESP_MOUNT="$ESP44" \
GARNET_LOGS_DIR="$LOGS44" \
    bash "$SCRIPT"
for cleaned44 in \
    "$SYS44/Library/Extensions/GarnetHDAU.kext" \
    "$SYS44/Library/Extensions/SMCGarnetGPU.kext" \
    "$ESP44/EFI/OC/Kexts/GarnetHDAU.kext" \
    "$ESP44/EFI/OC/Kexts/SMCGarnetGPU.kext"; do
    [ ! -e "$cleaned44" ] && [ ! -L "$cleaned44" ] || fail "Case 44 left residual kext after recovery uninstall: $cleaned44"
done

# Case 45: Full-SIP degraded uninstall with restricted /Library/GPUBundles/* -> disables OC Garnet Kernel.Add entries,
# leaves restricted bundle untouched (no mv), prints RESIDUAL_RESTRICTED_PATH=, continues cleanup, and exits 3.
STATE45="$WORK/state45"
LOGS45="$WORK/logs45"
SYS45="$WORK/sysroot45"
mkdir -p "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS" \
         "$SYS45/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS" \
         "$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS" \
         "$WORK/esp45/EFI/OC"
cat > "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.garnet.metal</string>
  <key>CFBundleExecutable</key><string>GarnetMetal</string>
</dict></plist>
PLIST
printf 'metal-bin' > "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal"
cat > "$SYS45/Library/GPUBundles/GarnetVADriver.bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.garnet.GarnetVADriver</string>
  <key>CFBundleExecutable</key><string>GarnetVADriver</string>
</dict></plist>
PLIST
printf 'va-bin' > "$SYS45/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver"
cat > "$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.garnet.GarnetZinkGLDriver</string>
  <key>CFBundleExecutable</key><string>GarnetZinkGLDriver</string>
</dict></plist>
PLIST
printf 'zink-bin' > "$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"
cat > "$WORK/esp45/EFI/OC/config.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Kernel</key><dict><key>Add</key><array>
    <dict><key>BundlePath</key><string>Lilu.kext</string><key>Enabled</key><true/></dict>
    <dict><key>BundlePath</key><string>Garnet.kext</string><key>Enabled</key><true/></dict>
    <dict><key>BundlePath</key><string>GarnetAccel.kext</string><key>Enabled</key><true/></dict>
  </array></dict>
</dict></plist>
PLIST
cat > "$WORK/mock-csrutil-full" <<'SH'
#!/usr/bin/env bash
printf 'System Integrity Protection status: enabled.\n'
SH
cat > "$WORK/mock-ls-restricted" <<'SH'
#!/usr/bin/env bash
printf 'drwxr-xr-x  3 root  wheel  restricted 96 Jan  1 00:00 %s\n' "$2"
SH
cat > "$WORK/mock-plistbuddy" <<'PY'
#!/usr/bin/env python3
import plistlib, sys
cmd = sys.argv[2]
path = sys.argv[3]
with open(path, "rb") as f:
    data = plistlib.load(f)
parts = cmd.split()
action = parts[0]
kp = [p for p in parts[1].split(":") if p]
def get_node(root, keys):
    cur = root
    for k in keys:
        cur = cur[int(k)] if isinstance(cur, list) else cur[k]
    return cur
if action == "Print":
    v = get_node(data, kp)
    if isinstance(v, bool):
        print("true" if v else "false")
    elif isinstance(v, list):
        print("Array {")
        for item in v:
            print("    Dict {")
        print("}")
    else:
        print(v)
elif action == "Set":
    parent = get_node(data, kp[:-1])
    val = parts[2]
    if val == "false":
        val = False
    elif val == "true":
        val = True
    key = int(kp[-1]) if isinstance(parent, list) else kp[-1]
    parent[key] = val
    with open(path, "wb") as f:
        plistlib.dump(data, f)
PY
chmod 755 "$WORK/mock-csrutil-full" "$WORK/mock-ls-restricted" "$WORK/mock-plistbuddy"

seed "$STATE45" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'skipped-no-backup'
: > "$WORK/nvram45.log"
: > "$WORK/ctl45.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km45.out"
: > "$WORK/ioreg45.out"
rc45=0
out45=$(
MOCK_NVRAM_STATE="$STATE45" MOCK_NVRAM_LOG="$WORK/nvram45.log" \
MOCK_KMUTIL_OUT="$WORK/km45.out" MOCK_IOREG_OUT="$WORK/ioreg45.out" MOCK_CTL_LOG="$WORK/ctl45.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_CSRUTIL_BIN="$WORK/mock-csrutil-full" GARNET_LS_BIN="$WORK/mock-ls-restricted" \
GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" GARNET_ESP_CONFIG="$WORK/esp45/EFI/OC/config.plist" \
GARNET_LOGS_DIR="$LOGS45" GARNET_SYSROOT="$SYS45" \
    bash "$SCRIPT"
) || rc45=$?
[ "$rc45" -eq 3 ] || fail "Case 45 expected exit 3 under Full SIP, got $rc45"
printf '%s\n' "$out45" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS45/Library/GPUBundles/GarnetMetal.bundle" \
    || fail "Case 45 missing RESIDUAL_RESTRICTED_PATH for GarnetMetal.bundle"
printf '%s\n' "$out45" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS45/Library/GPUBundles/GarnetVADriver.bundle" \
    || fail "Case 45 missing RESIDUAL_RESTRICTED_PATH for GarnetVADriver.bundle"
printf '%s\n' "$out45" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle" \
    || fail "Case 45 missing RESIDUAL_RESTRICTED_PATH for GarnetZinkGLDriver.bundle"
[ -f "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal" ] \
    || fail "Case 45 must not touch restricted bundle subtree"
[ -f "$SYS45/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver" ] \
    || fail "Case 45 must not touch restricted VA bundle subtree"
[ -f "$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver" ] \
    || fail "Case 45 must not touch restricted Zink GL bundle subtree"
python3 -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); m = {e["BundlePath"]: e["Enabled"] for e in d["Kernel"]["Add"]}; assert m == {"Lilu.kext": True, "Garnet.kext": False, "GarnetAccel.kext": False}, m' \
    "$WORK/esp45/EFI/OC/config.plist" || fail "Case 45 did not disable Garnet Kernel.Add entries on ESP"
grep -Fqx 'status=UNINSTALLED_WITH_RESIDUAL' "$LOGS45/recovery-complete.txt" \
    || fail "Case 45 missing UNINSTALLED_WITH_RESIDUAL status"

# Case 46: Full-SIP degraded uninstall when Contents/ subtree is unrestricted -> clears Contents/ leaving inert dir and exits 3.
STATE46="$WORK/state46"
LOGS46="$WORK/logs46"
SYS46="$WORK/sysroot46"
mkdir -p "$SYS46/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS" \
         "$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS"
cp "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist" "$SYS46/Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist"
printf 'metal-bin' > "$SYS46/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal"
cp "$SYS45/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/Info.plist" "$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/Info.plist"
printf 'zink-bin' > "$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver"
cat > "$WORK/mock-ls-unrestricted" <<'SH'
#!/usr/bin/env bash
printf 'drwxr-xr-x  3 root  wheel  - 96 Jan  1 00:00 %s\n' "$2"
SH
chmod 755 "$WORK/mock-ls-unrestricted"
seed "$STATE46" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram46.log"
: > "$WORK/ctl46.log"
rc46=0
out46=$(
MOCK_NVRAM_STATE="$STATE46" MOCK_NVRAM_LOG="$WORK/nvram46.log" \
MOCK_KMUTIL_OUT="$WORK/km45.out" MOCK_IOREG_OUT="$WORK/ioreg45.out" MOCK_CTL_LOG="$WORK/ctl46.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_CSRUTIL_BIN="$WORK/mock-csrutil-full" GARNET_LS_BIN="$WORK/mock-ls-unrestricted" \
GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
GARNET_LOGS_DIR="$LOGS46" GARNET_SYSROOT="$SYS46" \
    bash "$SCRIPT"
) || rc46=$?
[ "$rc46" -eq 3 ] || fail "Case 46 expected exit 3 for unrestricted-subtree Full SIP cleanup, got $rc46"
[ -d "$SYS46/Library/GPUBundles/GarnetMetal.bundle/Contents" ] || fail "Case 46 removed Contents dir itself"
[ ! -e "$SYS46/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal" ] || fail "Case 46 did not clear unrestricted Contents/ payload"
[ -d "$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents" ] || fail "Case 46 removed Zink GL Contents dir itself"
[ ! -e "$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver" ] || fail "Case 46 did not clear unrestricted Zink GL Contents/ payload"
printf '%s\n' "$out46" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS46/Library/GPUBundles/GarnetMetal.bundle" \
    || fail "Case 46 missing RESIDUAL_RESTRICTED_PATH output"
printf '%s\n' "$out46" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS46/Library/GPUBundles/GarnetZinkGLDriver.bundle" \
    || fail "Case 46 missing RESIDUAL_RESTRICTED_PATH output for GarnetZinkGLDriver.bundle"

# Case 47: Watchdog timeout logs Garnet,BootState/BootReason/AgdcStatus/StageReachedName snapshot before reboot.
STATE47="$WORK/state47"
LOGS47="$WORK/logs47"
seed "$STATE47" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram47.log"
: > "$WORK/ctl47.log"
: > "$WORK/reboot47.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km47.out"
cat > "$WORK/ioreg47.out" <<'EOF'
+-o GarnetDriver  <class GarnetDriver, id 0x100000401>
  {
    "Garnet,Watchdog" = "armed"
    "Garnet,BootState" = "HOLDING_FOR_AGDC"
    "Garnet,BootReason" = "agdc-timeout"
    "Garnet,AgdcStatus" = "waiting"
    "Garnet,StageReachedName" = "ComputeDispatch"
    "Garnet,AutoDisarmCause" = "none"
  }
EOF
MOCK_NVRAM_STATE="$STATE47" MOCK_NVRAM_LOG="$WORK/nvram47.log" MOCK_REBOOT_LOG="$WORK/reboot47.log" \
MOCK_KMUTIL_OUT="$WORK/km47.out" MOCK_IOREG_OUT="$WORK/ioreg47.out" MOCK_CTL_LOG="$WORK/ctl47.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS47" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE47/$WATCHDOG_KEY")" = '2' ] || fail "Case 47 did not park watchdog=2"
[ -s "$WORK/reboot47.log" ] || fail "Case 47 did not trigger recovery reboot"
grep -Fq 'Watchdog snapshot: BootState=HOLDING_FOR_AGDC BootReason=agdc-timeout AgdcStatus=waiting StageReachedName=ComputeDispatch AutoDisarmCause=none' "$LOGS47/recovery.log" \
    || fail "Case 47 missing GarnetDriver watchdog snapshot in recovery.log"

# Case 48: Emulated-NVRAM (persistence=unproven) armed boot persists disk strike 0->1->2,
#          and healthy desktop disarm removes the strike file cleanly.
SYS48="$WORK/sys48"
LOGS48="$WORK/logs48"
STATE48="$WORK/state48"
STRIKE48="$SYS48/Library/Application Support/Garnet/.watchdog-unproven-strikes"
mkdir -p "$SYS48/Library/Application Support/Garnet"
seed "$STATE48" "$WATCHDOG_KEY" '1'
: > "$WORK/nvram48.log"
: > "$WORK/ctl48.log"
: > "$WORK/reboot48.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km48.out"
cat > "$WORK/ioreg48.out" <<'EOF'
+-o GarnetDriver  <class GarnetDriver, id 0x100000406>
  {
    "Garnet,Watchdog" = "armed"
    "Garnet,WatchdogPersistence" = "unproven"
    "Garnet,BootState" = "HOLDING_FOR_AGDC"
    "Garnet,AutoDisarmCause" = "none"
  }
EOF
MOCK_NVRAM_STATE="$STATE48" MOCK_NVRAM_LOG="$WORK/nvram48.log" MOCK_REBOOT_LOG="$WORK/reboot48.log" \
MOCK_KMUTIL_OUT="$WORK/km48.out" MOCK_IOREG_OUT="$WORK/ioreg48.out" MOCK_CTL_LOG="$WORK/ctl48.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SYSROOT="$SYS48" GARNET_LOGS_DIR="$LOGS48" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
GARNET_WATCHDOG_AUTO_REBOOT=0 \
    bash "$SCRIPT"
[ -f "$STRIKE48" ] && [ "$(tr -d '[:space:]' < "$STRIKE48")" = '1' ] \
    || fail "Case 48a expected disk strike=1 after first unproven armed boot"

# Second unproven armed boot increments disk strike 1 -> 2.
seed "$STATE48" "$WATCHDOG_KEY" '1'
MOCK_NVRAM_STATE="$STATE48" MOCK_NVRAM_LOG="$WORK/nvram48.log" MOCK_REBOOT_LOG="$WORK/reboot48.log" \
MOCK_KMUTIL_OUT="$WORK/km48.out" MOCK_IOREG_OUT="$WORK/ioreg48.out" MOCK_CTL_LOG="$WORK/ctl48.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SYSROOT="$SYS48" GARNET_LOGS_DIR="$LOGS48" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
GARNET_WATCHDOG_AUTO_REBOOT=0 \
    bash "$SCRIPT"
[ -f "$STRIKE48" ] && [ "$(tr -d '[:space:]' < "$STRIKE48")" = '2' ] \
    || fail "Case 48b expected disk strike=2 after second unproven armed boot"

# Healthy accelerated desktop clears the disk strike file on disarm.
cat > "$WORK/ioreg48_healthy.out" <<'EOF'
+-o PCI0@0  <class IOPCIDevice, id 0x100000100>
  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000200>
    {
      "Garnet,Ready" = 1
      "Garnet,DisplayActive" = Yes
      "IOAccelDisplayPipeCapabilities" = {"DisplayPipeSupported"=Yes}
    }
    +-o IOAccelGarnetSubmitter  <class IOAccelGarnetSubmitter, id 0x100000201>
+-o GarnetDriver  <class GarnetDriver, id 0x100000408>
  {
    "Garnet,Watchdog" = "armed"
    "Garnet,WatchdogPersistence" = "unproven"
    "Garnet,BootState" = "ARMED"
    "Garnet,AutoDisarmCause" = "none"
  }
EOF
seed "$STATE48" "$WATCHDOG_KEY" '1'
MOCK_NVRAM_STATE="$STATE48" MOCK_NVRAM_LOG="$WORK/nvram48.log" MOCK_REBOOT_LOG="$WORK/reboot48.log" \
MOCK_KMUTIL_OUT="$WORK/km48.out" MOCK_IOREG_OUT="$WORK/ioreg48_healthy.out" MOCK_CTL_LOG="$WORK/ctl48.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE="S" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_PS_BIN="$WORK/mock-ps" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SYSROOT="$SYS48" GARNET_LOGS_DIR="$LOGS48" \
GARNET_WATCHDOG_WAIT_SEC=5 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ ! -e "$STRIKE48" ] || fail "Case 48c expected healthy desktop disarm to remove disk strike file"

# Case 49: Symlink strike path is refused without clobbering symlink target.
SYS49="$WORK/sys49"
LOGS49="$WORK/logs49"
STATE49="$WORK/state49"
TARGET49="$WORK/symlink-target-49"
mkdir -p "$SYS49/Library/Application Support/Garnet"
printf 'keep-me\n' > "$TARGET49"
ln -s "$TARGET49" "$SYS49/Library/Application Support/Garnet/.watchdog-unproven-strikes"
seed "$STATE49" "$WATCHDOG_KEY" '1'
MOCK_NVRAM_STATE="$STATE49" MOCK_NVRAM_LOG="$WORK/nvram48.log" MOCK_REBOOT_LOG="$WORK/reboot48.log" \
MOCK_KMUTIL_OUT="$WORK/km48.out" MOCK_IOREG_OUT="$WORK/ioreg48.out" MOCK_CTL_LOG="$WORK/ctl48.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_SYSROOT="$SYS49" GARNET_LOGS_DIR="$LOGS49" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
GARNET_WATCHDOG_AUTO_REBOOT=0 \
    bash "$SCRIPT"
[ "$(cat "$TARGET49")" = 'keep-me' ] || fail "Case 49 symlink strike target was modified"
grep -Fq 'refusing symbolic-link or non-regular strike file' "$LOGS49/recovery.log" \
    || fail "Case 49 missing symlink refusal log"

# Case 50: a vaulted OpenCore is never changed, and the report says what to do instead.
SYS50="$WORK/sys50"
STATE50="$WORK/state50"
LOGS50="$WORK/logs50"
ESP50="$WORK/esp50"
mkdir -p "$SYS50/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS" \
         "$ESP50/EFI/OC/Kexts/GarnetHDAU.kext/Contents/MacOS"
cp "$SYS45/Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist" \
   "$SYS50/Library/GPUBundles/GarnetMetal.bundle/Contents/Info.plist"
cp "$ESP44_PLIST" "$ESP50/EFI/OC/Kexts/GarnetHDAU.kext/Contents/Info.plist"
sed 's/<false\/>/<true\/>/g' "$WORK/esp45/EFI/OC/config.plist" > "$ESP50/EFI/OC/config.plist"
cp "$ESP50/EFI/OC/config.plist" "$WORK/config50.orig"
printf 'vault\n' > "$ESP50/EFI/OC/vault.plist"
seed "$STATE50" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'skipped-vaulted'
MOCK_NVRAM_STATE="$STATE50" MOCK_NVRAM_LOG="$WORK/nvram50.log" \
MOCK_KMUTIL_OUT="$WORK/km44.out" MOCK_IOREG_OUT="$WORK/ioreg44.out" MOCK_CTL_LOG="$WORK/ctl50.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_IOREG_BIN="$WORK/mock-ioreg" GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
GARNET_CSRUTIL_BIN="$WORK/mock-csrutil-full" GARNET_LS_BIN="$WORK/mock-ls-restricted" \
GARNET_SYSROOT="$SYS50" GARNET_ESP_CONFIG="$ESP50/EFI/OC/config.plist" GARNET_RECOVERY_ESP_MOUNT="$ESP50" \
GARNET_LOGS_DIR="$LOGS50" \
    bash "$SCRIPT" > /dev/null || [ "$?" -eq 3 ] || fail "Case 50 unexpected exit"
cmp -s "$WORK/config50.orig" "$ESP50/EFI/OC/config.plist" || fail "Case 50 changed config.plist on a vaulted ESP"
[ -d "$ESP50/EFI/OC/Kexts/GarnetHDAU.kext" ] || fail "Case 50 removed a kext from a vaulted ESP"
grep -Fq 'OpenCore is vaulted' "$LOGS50/recovery-complete.txt" || fail "Case 50 report does not say the ESP is vaulted"

# Cases 51-54: garnetctl uninstall fails. The ESP is degraded to a config that boots, a report is
# written and the uninstall is retried once, never more, also without a usable attempt counter.
failed_uninstall_run() {  # $1 case dir
    local d=$1 rc=0
    MOCK_NVRAM_STATE="$d/state" MOCK_NVRAM_LOG="$d/nvram.log" MOCK_CTL_EXIT=1 \
    MOCK_KMUTIL_OUT="$WORK/km44.out" MOCK_IOREG_OUT="$WORK/ioreg44.out" MOCK_CTL_LOG="$d/ctl.log" \
    GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
    GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
    GARNET_IOREG_BIN="$WORK/mock-ioreg" GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
    GARNET_SYSROOT="$d/sys" GARNET_ESP_CONFIG="$d/config.plist" GARNET_LOGS_DIR="$d/logs" \
        bash "$SCRIPT" > /dev/null 2>&1 || rc=$?
    printf '%s' "$rc"
}
failed_uninstall_setup() {  # $1 case dir
    mkdir -p "$1/sys/Library/Application Support/Garnet" "$1/state"
    : > "$1/ctl.log"
    cat > "$1/config.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
  <key>Kernel</key><dict><key>Add</key><array>
    <dict><key>BundlePath</key><string>Lilu.kext</string><key>Enabled</key><true/></dict>
    <dict><key>BundlePath</key><string>GarnetPCIBarCompat.kext</string><key>Enabled</key><true/></dict>
    <dict><key>BundlePath</key><string>Garnet.kext</string><key>Enabled</key><true/></dict>
    <dict><key>BundlePath</key><string>GarnetAccel.kext</string><key>Enabled</key><true/></dict>
  </array></dict>
</dict></plist>
PLIST
    seed "$1/state" "$ACTION_KEY" 'uninstall'
}
enabled_map() {
    python3 -c 'import plistlib, sys; d = plistlib.load(open(sys.argv[1], "rb")); print(",".join("%s=%d" % (e["BundlePath"].split(".")[0], e["Enabled"]) for e in d["Kernel"]["Add"]))' "$1"
}

D51="$WORK/case51"
failed_uninstall_setup "$D51"
[ "$(failed_uninstall_run "$D51")" -eq 1 ] || fail "Case 51 must exit with garnetctl's status"
grep -Fqx 'status=UNINSTALL_FAILED' "$D51/logs/recovery-complete.txt" || fail "Case 51 missing failure report"
grep -Fqx 'retry_scheduled=yes' "$D51/logs/recovery-complete.txt" || fail "Case 51 should schedule one retry"
grep -Fqx 'esp_modified=yes' "$D51/logs/recovery-complete.txt" || fail "Case 51 missing esp_modified=yes"
[ "$(cat "$D51/state/$ACTION_KEY" 2>/dev/null)" = uninstall ] || fail "Case 51 did not re-arm the trigger"
# GarnetPCIBarCompat stays: without it a Full-BAR host hangs during PCI setup.
[ "$(enabled_map "$D51/config.plist")" = 'Lilu=1,GarnetPCIBarCompat=1,Garnet=0,GarnetAccel=0' ] \
    || fail "Case 51 wrong ESP entries: $(enabled_map "$D51/config.plist")"
[ "$(failed_uninstall_run "$D51")" -eq 1 ] || fail "Case 52 second attempt"
grep -Fqx 'retry_scheduled=no' "$D51/logs/recovery-complete.txt" || fail "Case 52 must not schedule a third attempt"
assert_absent "$D51/state/$ACTION_KEY"
[ "$(failed_uninstall_run "$D51")" -eq 0 ] || fail "Case 52 third boot"
[ "$(grep -c 'garnetctl uninstall' "$D51/ctl.log")" -eq 2 ] || fail "Case 52 ran garnetctl more than twice"

# Case 53: the attempt counter cannot be written, so there is no retry.
D53="$WORK/case53"
failed_uninstall_setup "$D53"
mkdir "$D53/sys/Library/Application Support/Garnet/.recovery-uninstall-attempts"
failed_uninstall_run "$D53" > /dev/null
grep -Fqx 'retry_scheduled=no' "$D53/logs/recovery-complete.txt" || fail "Case 53 retried without a counter"
assert_absent "$D53/state/$ACTION_KEY"

# Case 54: no ESP to edit; the report must not claim that OpenCore was changed.
D54="$WORK/case54"
failed_uninstall_setup "$D54"
rm "$D54/config.plist"
failed_uninstall_run "$D54" > /dev/null
grep -Fqx 'esp_modified=no' "$D54/logs/recovery-complete.txt" || fail "Case 54 claimed an ESP change"
grep -Fq 'OpenCore was NOT changed' "$D54/logs/recovery-complete.txt" || fail "Case 54 does not say OpenCore is unchanged"

# Case 55: Strike records name the boot and driver build; failures of another build are dropped;
#          a boot the driver parked is neither counted nor rebooted.
SYS55="$WORK/sys55"
LOGS55="$WORK/logs55"
STATE55="$WORK/state55"
STRIKE55="$SYS55/Library/Application Support/Garnet/.watchdog-unproven-strikes"
mkdir -p "$SYS55/Library/Application Support/Garnet"
ioreg55() {  # $1 Garnet,Watchdog  $2 boot id  $3 build signature
    cat > "$WORK/ioreg55.out" <<EOF55
+-o GarnetDriver  <class GarnetDriver, id 0x100000406>
  {
    "Garnet,Watchdog" = "$1"
    "Garnet,WatchdogPersistence" = "unproven"
    "Garnet,WatchdogBootId" = "$2"
    "Garnet,WatchdogBuildSig" = "$3"
    "Garnet,BootState" = "HOLDING"
    "Garnet,AutoDisarmCause" = "none"
  }
EOF55
}
run55() {  # $1 GARNET_WATCHDOG_AUTO_REBOOT  $2 ioreg mock  $3 wait seconds
    MOCK_NVRAM_STATE="$STATE55" MOCK_NVRAM_LOG="$WORK/nvram55.log" MOCK_REBOOT_LOG="$WORK/reboot55.log" \
    MOCK_KMUTIL_OUT="$WORK/km48.out" MOCK_IOREG_OUT="$WORK/ioreg55.out" MOCK_CTL_LOG="$WORK/ctl48.log" \
    MOCK_WINDOWSERVER=0 \
    GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
    GARNET_REBOOT_BIN="$WORK/mock-reboot" \
    GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
    GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$2" \
    GARNET_SYSROOT="$SYS55" GARNET_LOGS_DIR="$LOGS55" \
    GARNET_WATCHDOG_WAIT_SEC="$3" GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    GARNET_WATCHDOG_AUTO_REBOOT="$1" \
        bash "$SCRIPT"
}
: > "$WORK/nvram55.log"
: > "$WORK/reboot55.log"
seed "$STATE55" "$WATCHDOG_KEY" '1'
ioreg55 unavailable 0000aaaa 25A1/207
run55 0 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '1 0000aaaa 25A1/207' ] || fail "Case 55a expected a tagged first strike"
run55 0 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '1 0000aaaa 25A1/207' ] || fail "Case 55b one boot must not count twice"
ioreg55 unavailable 0000bbbb 25A1/207
run55 0 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '2 0000bbbb 25A1/207' ] || fail "Case 55c expected second strike"
ioreg55 unavailable 0000cccc 25A1/208
run55 0 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '1 0000cccc 25A1/208' ] || fail "Case 55d expected the count to restart for a new build"

# Already parked when the daemon starts, with reboot allowed.
printf '2\n' > "$STRIKE55"
ioreg55 parked 0000dddd 25A1/208
run55 1 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '2' ] || fail "Case 55e parked boot changed the strike count"
[ ! -s "$WORK/reboot55.log" ] || fail "Case 55e parked boot was rebooted"

# The driver decides only after the daemon has counted this boot.
cat > "$WORK/late-park-ioreg" <<EOF55
#!/bin/bash
if [ -f "$STRIKE55" ] && grep -q 0000eeee "$STRIKE55"; then
    sed 's/"Garnet,Watchdog" = "unavailable"/"Garnet,Watchdog" = "parked"/' "$WORK/ioreg55.out"
else
    cat "$WORK/ioreg55.out"
fi
EOF55
chmod +x "$WORK/late-park-ioreg"
ioreg55 unavailable 0000eeee 25A1/208
run55 1 "$WORK/late-park-ioreg" 30
[ "$(cat "$STRIKE55")" = '2' ] || fail "Case 55f late park did not take this boot's strike back"
[ ! -s "$WORK/reboot55.log" ] || fail "Case 55f parked boot was rebooted"

# NVRAM that keeps nothing at all still counts on disk.
rm -rf "$STRIKE55" "$STATE55"
mkdir -p "$STATE55"
ioreg55 unavailable 0000ffff 25A1/208
run55 0 "$WORK/mock-ioreg" 0
[ "$(cat "$STRIKE55")" = '1 0000ffff 25A1/208' ] || fail "Case 55g boot without a usable NVRAM counter was not counted"

# Case 56a: Healthy desktop demotes armed GarnetBootWatchdog 2 -> 1 before the dwell sleep.
STATE56A="$WORK/state56a"
LOGS56A="$WORK/logs56a"
seed "$STATE56A" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram56a.log"
: > "$WORK/reboot56a.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km56.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n  "Garnet,AutoDisarmCause" = "none"\n' > "$WORK/ioreg56.out"
printf '+-o GFX0@0  <class IOPCIDevice, id 0x100000100>\n  +-o GarnetAccelerator  <class GarnetAccelerator, id 0x100000101>\n' > "$WORK/ioreg56-pci.out"
mkdir -p "$WORK/dwell-interrupt-bin"
cat > "$WORK/dwell-interrupt-bin/sleep" <<'EOF'
#!/usr/bin/env bash
cat "$MOCK_NVRAM_STATE/$MOCK_WATCHDOG_KEY" > "$MOCK_DWELL_SNAPSHOT"
exit 1
EOF
chmod 755 "$WORK/dwell-interrupt-bin/sleep"
rc56a=0
PATH="$WORK/dwell-interrupt-bin:$PATH" \
MOCK_NVRAM_STATE="$STATE56A" MOCK_NVRAM_LOG="$WORK/nvram56a.log" MOCK_REBOOT_LOG="$WORK/reboot56a.log" \
MOCK_WATCHDOG_KEY="$WATCHDOG_KEY" MOCK_DWELL_SNAPSHOT="$WORK/dwell56a.snapshot" \
MOCK_KMUTIL_OUT="$WORK/km56.out" MOCK_IOREG_OUT="$WORK/ioreg56.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg56-pci.out" \
MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl56a.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS56A" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=9 \
    bash "$SCRIPT" || rc56a=$?
[ "$rc56a" -ne 0 ] || fail "Case 56a simulated dwell interruption should abort script"
[ "$(cat "$WORK/dwell56a.snapshot" 2>/dev/null || true)" = '1' ] \
    || fail "Case 56a did not demote watchdog 2 -> 1 before dwell sleep"
[ "$(cat "$STATE56A/$WATCHDOG_KEY" 2>/dev/null || true)" = '1' ] \
    || fail "Case 56a interrupted dwell did not leave watchdog at 1"
grep -Fq 'Demoted' "$LOGS56A/recovery.log" || fail "Case 56a missing demotion log"
! grep -Fq 'Disarmed' "$LOGS56A/recovery.log" || fail "Case 56a disarmed before dwell completed"
[ ! -s "$WORK/reboot56a.log" ] || fail "Case 56a unexpected reboot"

# Case 56b: Healthy desktop after full dwell still deletes the demoted watchdog key.
STATE56B="$WORK/state56b"
LOGS56B="$WORK/logs56b"
seed "$STATE56B" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram56b.log"
: > "$WORK/reboot56b.log"
MOCK_NVRAM_STATE="$STATE56B" MOCK_NVRAM_LOG="$WORK/nvram56b.log" MOCK_REBOOT_LOG="$WORK/reboot56b.log" \
MOCK_KMUTIL_OUT="$WORK/km56.out" MOCK_IOREG_OUT="$WORK/ioreg56.out" MOCK_IOREG_PCI_OUT="$WORK/ioreg56-pci.out" \
MOCK_IOREG_ACCEL_OUT="$WORK/ioreg-accel-armed-ok.out" MOCK_CTL_LOG="$WORK/ctl56b.log" \
MOCK_WINDOWSERVER=1 MOCK_WS_STATE='Ss' \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS56B" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=1 \
    bash "$SCRIPT"
assert_absent "$STATE56B/$WATCHDOG_KEY"
[ ! -s "$WORK/reboot56b.log" ] || fail "Case 56b unexpectedly rebooted"
grep -Fq 'Demoted' "$LOGS56B/recovery.log" || fail "Case 56b missing demotion log"
grep -Fq 'Disarmed' "$LOGS56B/recovery.log" || fail "Case 56b missing disarm log"
demote56b=$(grep -nF -- "${WATCHDOG_KEY}=1" "$WORK/nvram56b.log" | head -n 1 | cut -d: -f1)
delete56b=$(grep -nF -- "nvram -d ${WATCHDOG_KEY}" "$WORK/nvram56b.log" | head -n 1 | cut -d: -f1)
[ -n "$demote56b" ] && [ -n "$delete56b" ] || fail "Case 56b missing demotion write or delete in nvram log"
[ "$demote56b" -lt "$delete56b" ] || fail "Case 56b demotion did not precede delete"

# Case 57: Unhealthy boot at count=2 while armed still parks and triggers one-shot recovery reboot.
STATE57="$WORK/state57"
LOGS57="$WORK/logs57"
seed "$STATE57" "$WATCHDOG_KEY" '2'
: > "$WORK/nvram57.log"
: > "$WORK/reboot57.log"
printf 'org.garnet.driver\norg.garnet.accel\n' > "$WORK/km57.out"
printf '+-o GarnetDriver  <class GarnetDriver>\n  "Garnet,Watchdog" = "armed"\n  "Garnet,BootState" = "ARMED"\n' > "$WORK/ioreg57.out"
MOCK_NVRAM_STATE="$STATE57" MOCK_NVRAM_LOG="$WORK/nvram57.log" MOCK_REBOOT_LOG="$WORK/reboot57.log" \
MOCK_KMUTIL_OUT="$WORK/km57.out" MOCK_IOREG_OUT="$WORK/ioreg57.out" MOCK_CTL_LOG="$WORK/ctl57.log" \
MOCK_WINDOWSERVER=0 \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS57" \
GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT"
[ "$(cat "$STATE57/$WATCHDOG_KEY")" = '2' ] || fail "Case 57 armed count=2 unhealthy boot did not keep parked count"
[ "$(wc -l < "$WORK/reboot57.log" | tr -d ' ')" = '1' ] || fail "Case 57 armed count=2 unhealthy boot did not trigger one-shot reboot"
grep -Fq 'triggering one-shot safe recovery reboot' "$LOGS57/recovery.log" \
    || fail "Case 57 missing recovery reboot log"
[ ! -e "$LOGS57/recovery-complete.txt" ] || fail "Case 57 must not write recovery-complete.txt"

# Case 58: Parked boot (driver detached, NVRAM >= 2) prints actionable watchdog reset hint.
STATE58="$WORK/state58"
LOGS58="$WORK/logs58"
seed "$STATE58" "$WATCHDOG_KEY" '3'
: > "$WORK/nvram58.log"
: > "$WORK/reboot58.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km58.out"
: > "$WORK/ioreg58.out"
rc58=0
MOCK_NVRAM_STATE="$STATE58" MOCK_NVRAM_LOG="$WORK/nvram58.log" MOCK_REBOOT_LOG="$WORK/reboot58.log" \
MOCK_KMUTIL_OUT="$WORK/km58.out" MOCK_IOREG_OUT="$WORK/ioreg58.out" MOCK_CTL_LOG="$WORK/ctl58.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_REBOOT_BIN="$WORK/mock-reboot" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_LOGS_DIR="$LOGS58" \
GARNET_WATCHDOG_WAIT_SEC=4 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
    bash "$SCRIPT" 2>"$WORK/err58.log" || rc58=$?
[ "$rc58" -eq 0 ] || fail "Case 58 parked boot exited $rc58"
[ "$(cat "$STATE58/$WATCHDOG_KEY")" = '3' ] || fail "Case 58 parked boot changed watchdog counter"
grep -Fq 'GarnetBootWatchdog=3' "$WORK/err58.log" || fail "Case 58 parked hint missing watchdog count"
grep -Fq 'sudo garnetctl watchdog reset' "$WORK/err58.log" || fail "Case 58 parked hint missing reset guidance"
[ ! -e "$LOGS58" ] || fail "Case 58 parked boot should exit before preparing logs"
[ ! -s "$WORK/reboot58.log" ] || fail "Case 58 parked boot unexpectedly rebooted"

# Case 59: Unlocked recovery uninstall removes residual GarnetVulkan.bundle (no CFBundleExecutable),
# cache/pso-prewarm, and native/garnet-shader-prewarm with backups.
STATE59="$WORK/state59"
LOGS59="$WORK/logs59"
SYS59="$WORK/sysroot59"
mkdir -p "$SYS59/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources" \
         "$SYS59/Library/Application Support/Garnet/cache/pso-prewarm/grba-v4/part0" \
         "$SYS59/Library/Application Support/Garnet/native"
cat > "$SYS59/Library/GPUBundles/GarnetVulkan.bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.garnet.vulkan</string>
  <key>CFBundleName</key><string>GarnetVulkan</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
</dict></plist>
PLIST
printf 'radv-bin' > "$SYS59/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib"
printf 'GRBA' > "$SYS59/Library/Application Support/Garnet/cache/pso-prewarm/grba-v4/part0/a.grba"
printf 'prewarm-tool' > "$SYS59/Library/Application Support/Garnet/native/garnet-shader-prewarm"
seed "$STATE59" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram59.log"
: > "$WORK/ctl59.log"
printf 'com.apple.kpi.bsd\n' > "$WORK/km59.out"
: > "$WORK/ioreg59.out"
MOCK_NVRAM_STATE="$STATE59" MOCK_NVRAM_LOG="$WORK/nvram59.log" \
MOCK_KMUTIL_OUT="$WORK/km59.out" MOCK_IOREG_OUT="$WORK/ioreg59.out" MOCK_CTL_LOG="$WORK/ctl59.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
GARNET_LOGS_DIR="$LOGS59" GARNET_SYSROOT="$SYS59" \
    bash "$SCRIPT"
[ ! -e "$SYS59/Library/GPUBundles/GarnetVulkan.bundle" ] || fail "Case 59 did not remove GarnetVulkan.bundle"
[ ! -e "$SYS59/Library/Application Support/Garnet/cache/pso-prewarm" ] || fail "Case 59 did not remove cache/pso-prewarm"
[ ! -e "$SYS59/Library/Application Support/Garnet/native/garnet-shader-prewarm" ] || fail "Case 59 did not remove native/garnet-shader-prewarm"
ls "$SYS59/Library/Application Support/Garnet/backups"/recovery-vulkan.*/GarnetVulkan.bundle >/dev/null 2>&1 \
    || fail "Case 59 missing GarnetVulkan.bundle backup"
ls "$SYS59/Library/Application Support/Garnet/backups"/recovery-pso-prewarm.*/pso-prewarm >/dev/null 2>&1 \
    || fail "Case 59 missing pso-prewarm backup"
ls "$SYS59/Library/Application Support/Garnet/backups"/recovery-shader-prewarm.*/garnet-shader-prewarm >/dev/null 2>&1 \
    || fail "Case 59 missing garnet-shader-prewarm backup"
grep -Fqx 'status=UNINSTALLED' "$LOGS59/recovery-complete.txt" || fail "Case 59 missing UNINSTALLED status"

# Case 60: Full-SIP degraded uninstall reports restricted GarnetVulkan.bundle as residual and exits 3,
# while still removing non-restricted cache/pso-prewarm and native/garnet-shader-prewarm.
STATE60="$WORK/state60"
LOGS60="$WORK/logs60"
SYS60="$WORK/sysroot60"
mkdir -p "$SYS60/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources" \
         "$SYS60/Library/Application Support/Garnet/cache/pso-prewarm" \
         "$SYS60/Library/Application Support/Garnet/native"
cat > "$SYS60/Library/GPUBundles/GarnetVulkan.bundle/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>org.garnet.vulkan</string>
  <key>CFBundleName</key><string>GarnetVulkan</string>
  <key>CFBundlePackageType</key><string>BNDL</string>
</dict></plist>
PLIST
printf 'radv-bin' > "$SYS60/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib"
printf 'prewarm-tool' > "$SYS60/Library/Application Support/Garnet/native/garnet-shader-prewarm"
seed "$STATE60" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'skipped-no-backup'
: > "$WORK/nvram60.log"
: > "$WORK/ctl60.log"
rc60=0
out60=$(
MOCK_NVRAM_STATE="$STATE60" MOCK_NVRAM_LOG="$WORK/nvram60.log" \
MOCK_KMUTIL_OUT="$WORK/km59.out" MOCK_IOREG_OUT="$WORK/ioreg59.out" MOCK_CTL_LOG="$WORK/ctl60.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_CSRUTIL_BIN="$WORK/mock-csrutil-full" GARNET_LS_BIN="$WORK/mock-ls-restricted" \
GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
GARNET_LOGS_DIR="$LOGS60" GARNET_SYSROOT="$SYS60" \
    bash "$SCRIPT"
) || rc60=$?
[ "$rc60" -eq 3 ] || fail "Case 60 expected exit 3 under Full SIP, got $rc60"
printf '%s\n' "$out60" | grep -Fq "RESIDUAL_RESTRICTED_PATH=$SYS60/Library/GPUBundles/GarnetVulkan.bundle" \
    || fail "Case 60 missing RESIDUAL_RESTRICTED_PATH for GarnetVulkan.bundle"
[ -f "$SYS60/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib" ] \
    || fail "Case 60 must not touch restricted GarnetVulkan.bundle subtree"
[ ! -e "$SYS60/Library/Application Support/Garnet/cache/pso-prewarm" ] \
    || fail "Case 60 did not remove non-restricted cache/pso-prewarm"
[ ! -e "$SYS60/Library/Application Support/Garnet/native/garnet-shader-prewarm" ] \
    || fail "Case 60 did not remove non-restricted garnet-shader-prewarm"

# Case 61: Symlinked cache/pso-prewarm is refused fail-closed during recovery uninstall.
STATE61="$WORK/state61"
LOGS61="$WORK/logs61"
SYS61="$WORK/sysroot61"
mkdir -p "$SYS61/Library/Application Support/Garnet/cache" "$WORK/outside61"
ln -s "$WORK/outside61" "$SYS61/Library/Application Support/Garnet/cache/pso-prewarm"
seed "$STATE61" "$ACTION_KEY" 'uninstall' "$STATUS_KEY" 'restored'
: > "$WORK/nvram61.log"
: > "$WORK/ctl61.log"
rc61=0
MOCK_NVRAM_STATE="$STATE61" MOCK_NVRAM_LOG="$WORK/nvram61.log" \
MOCK_KMUTIL_OUT="$WORK/km59.out" MOCK_IOREG_OUT="$WORK/ioreg59.out" MOCK_CTL_LOG="$WORK/ctl61.log" \
GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
GARNET_PLISTBUDDY_BIN="$WORK/mock-plistbuddy" \
GARNET_LOGS_DIR="$LOGS61" GARNET_SYSROOT="$SYS61" \
    bash "$SCRIPT" || rc61=$?
[ "$rc61" -ne 0 ] || fail "Case 61 should fail on symlinked cache/pso-prewarm"
[ -d "$WORK/outside61" ] || fail "Case 61 touched symlink target"
grep -Fq 'Refusing symbolic-link' "$LOGS61/recovery.log" || fail "Case 61 missing symlink refusal log"

# Case 62: The driver stopped the GPU -> its log is saved before the recovery reboot.
# Case 63: A driver that does not return its log does not stop the reboot.
cat > "$WORK/mock-garnettest-log" <<'EOF'
#!/usr/bin/env bash
[ "$*" = log ] || exit 2
echo 'hang: gfx-poll-expired'
[ -z "${MOCK_LOG_STUCK:-}" ] || exec sleep 30
EOF
chmod 755 "$WORK/mock-garnettest-log"
for case_id in 62 63; do
    stuck=''
    [ "$case_id" = 62 ] || stuck=1
    seed "$WORK/state$case_id" "$WATCHDOG_KEY" '1'
    : > "$WORK/nvram$case_id.log"
    : > "$WORK/reboot$case_id.log"
    mkdir -m 744 "$WORK/logs$case_id" # as launchd creates it
    began=$SECONDS
    MOCK_LOG_STUCK="$stuck" \
    MOCK_NVRAM_STATE="$WORK/state$case_id" MOCK_NVRAM_LOG="$WORK/nvram$case_id.log" \
    MOCK_REBOOT_LOG="$WORK/reboot$case_id.log" \
    MOCK_KMUTIL_OUT="$WORK/km9.out" MOCK_IOREG_OUT="$WORK/ioreg9.out" MOCK_CTL_LOG="$WORK/ctl$case_id.log" \
    MOCK_WINDOWSERVER=1 \
    GARNET_NVRAM_BIN="$WORK/mock-nvram" GARNET_KMUTIL_BIN="$WORK/mock-kmutil" \
    GARNET_REBOOT_BIN="$WORK/mock-reboot" GARNET_GARNETTEST_BIN="$WORK/mock-garnettest-log" \
    GARNET_GARNETCTL_BIN="$WORK/mock-garnetctl" \
    GARNET_PGREP_BIN="$WORK/mock-pgrep" GARNET_IOREG_BIN="$WORK/mock-ioreg" \
    GARNET_LOGS_DIR="$WORK/logs$case_id" GARNET_DRIVER_LOG_WAIT_SEC=1 \
    GARNET_WATCHDOG_WAIT_SEC=0 GARNET_WATCHDOG_POLL_SEC=0 GARNET_WATCHDOG_DWELL_SEC=0 \
        bash "$SCRIPT"
    grep -Fq 'saved' "$WORK/logs$case_id/driver-failed-boot.log" || fail "Case $case_id has no driver log header"
    grep -Fq 'the driver stopped the GPU' "$WORK/logs$case_id/driver-failed-boot.log" || fail "Case $case_id has no reason"
    grep -Fq 'gfx-poll-expired' "$WORK/logs$case_id/driver-failed-boot.log" || fail "Case $case_id lost the driver log"
    [ "$(wc -l < "$WORK/reboot$case_id.log" | tr -d ' ')" = '1' ] || fail "Case $case_id did not reboot once"
    [ $((SECONDS - began)) -lt 15 ] || fail "Case $case_id waited for the stuck driver"
    [ -n "$(find "$WORK/logs$case_id" -maxdepth 0 -perm 755)" ] || fail "Case $case_id left the logs hidden from normal users"
done
grep -Fq 'did not return its log' "$WORK/logs63/recovery.log" || fail "Case 63 missing the warning"

printf 'PASS recover-uninstall-test (63/63 cases)\n'
