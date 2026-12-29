#!/usr/bin/env bash
# Build test-uma-sampling.m and run one sampling matrix against pure-native GarnetMetal.bundle.
#
#   bash run-uma-sampling.sh baseline  OUT_DIR                  installed driver
#   bash run-uma-sampling.sh candidate OUT_DIR GARNETMETAL_BIN  candidate GarnetMetal binary
#
# User space only: no kext, no install, no boot argument, no root. Peak memory is under 1 GiB.
set -euo pipefail

usage() { sed -n '4,5s/^#   //p' "$0"; }
[ "$#" -ge 2 ] || { usage >&2; exit 2; }
mode=$1
bundle=${3:-}
case "$mode" in
    baseline) ;;
    candidate|patched)
        [ -f "$bundle" ] || { printf '%s needs the candidate GarnetMetal binary\n' "$mode" >&2; exit 2; } ;;
    *) usage >&2; exit 2 ;;
esac
mkdir -p -- "$2"
out=$(cd -- "$2" && pwd)
here=$(cd -- "$(dirname -- "$0")" && pwd)

bash "$here/run-metal-test.sh" --iokit --build-only test-uma-sampling "$out/bin"
probe="$out/bin/test-uma-sampling"
failed=0

# run LABEL SUBCOMMAND [NAME=VALUE...]
run() {
    local label=$1 sub=$2 rc=0
    shift 2
    printf '== %s\n' "$label"
    env "$@" ${bundle:+GARNET_METAL_BUNDLE="$bundle"} "$probe" "$sub" > "$out/$label.log" 2>&1 || rc=$?
    printf 'exit=%s env=%s\n' "$rc" "$*" >> "$out/$label.log"
    cat "$out/$label.log"
    [ "$rc" -eq 0 ] || failed=1
}

faults() { ioreg -l -w0 2>/dev/null | grep -E '"Garnet,IRQ(Faults|CPErrors)"' | sort -u || true; }

{
    sw_vers; uname -v; sysctl -n machdep.cpu.brand_string hw.memsize
    faults
} > "$out/$mode-host.txt"

run_matrix() {
    local prefix=$1
    run "${prefix}device" device
    for sub in cpu gpu readback pingpong; do
        run "${prefix}${sub}-default" "$sub"
        run "${prefix}${sub}-gtt" "$sub" GARNET_SHARED_VRAM=0
    done
    run "${prefix}nocopy" nocopy
    run "${prefix}weights-default" weights
    run "${prefix}weights-no-vram" weights GARNET_NATIVE_RO_MMAP_VRAM=0
    run "${prefix}sync" sync
    run "${prefix}buftex-default" buftex
    run "${prefix}buftex-gtt" buftex GARNET_SHARED_VRAM=0
}

case "$mode" in
    baseline)
        run_matrix ""
        ;;
    candidate|patched)
        run_matrix "candidate-"
        for round in 1 2 3; do
            run "candidate-weights-off-$round" weights GARNET_NATIVE_RO_MMAP_VRAM=0
            run "candidate-weights-on-$round" weights GARNET_NATIVE_RO_MMAP_VRAM=1
        done
        ;;
esac
faults > "$out/$mode-faults-after.txt"
printf 'Logs are in %s\n' "$out"
exit "$failed"
