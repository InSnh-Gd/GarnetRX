#!/usr/bin/env bash
# Build test-followup-sampling.m and run one stage of its A/B matrix, one log per run.
#
#   bash run-followup-sampling.sh baseline OUT_DIR                  installed driver, no patch needed
#   bash run-followup-sampling.sh dispatch OUT_DIR                  out-of-range dispatch (run apart)
#   bash run-followup-sampling.sh patched  OUT_DIR GARNETMETAL_BIN  candidate GarnetMetal binary
#
# User space only: no kext, no install, no boot argument, no root. Every probe is a bounded
# command buffer, but "dispatch" deliberately exceeds a Vulkan limit on an unpatched driver, so
# save open work before running that stage.
set -euo pipefail

usage() { sed -n '4,6s/^#   //p' "$0"; }
[ "$#" -ge 2 ] || { usage >&2; exit 2; }
stage=$1
mkdir -p -- "$2"
out=$(cd -- "$2" && pwd)
bundle=${3:-}
here=$(cd -- "$(dirname -- "$0")" && pwd)

case "$stage" in
    baseline|dispatch) ;;
    patched)
        [ -f "$bundle" ] || { printf 'patched needs the candidate GarnetMetal binary\n' >&2; exit 2; } ;;
    *) usage >&2; exit 2 ;;
esac

bash "$here/run-metal-test.sh" --iokit --build-only test-followup-sampling "$out/bin"
probe="$out/bin/test-followup-sampling"

# run LABEL SUBCOMMAND [NAME=VALUE...]
run() {
    local label=$1 sub=$2 rc=0
    shift 2
    printf '== %s\n' "$label"
    env "$@" ${bundle:+GARNET_METAL_BUNDLE="$bundle"} "$probe" "$sub" > "$out/$label.log" 2>&1 || rc=$?
    printf 'exit=%s env=%s\n' "$rc" "$*" >> "$out/$label.log"
    cat "$out/$label.log"
}

faults() { ioreg -l -w0 2>/dev/null | grep -E '"Garnet,IRQ(Faults|CPErrors)"' | sort -u || true; }

{ sw_vers; uname -v; sysctl -n machdep.cpu.brand_string; faults; } > "$out/$stage-host.txt"
case "$stage" in
    baseline)
        run finish finish
        run cpubar-default cpubar
        run cpubar-no-residency cpubar GARNET_MLX_VRAM_RESIDENCY=0
        run cpubar-gtt cpubar GARNET_SHARED_VRAM=0
        run tlb tlb
        run blit-radv blit GARNET_NATIVE_PM4=0
        run blit-pm4 blit GARNET_NATIVE_PM4=1
        ;;
    dispatch)
        run dispatch-radv dispatch GARNET_NATIVE_PM4=0
        run indirect indirect
        run dispatch-pm4 dispatch GARNET_NATIVE_PM4=1
        ;;
    patched)
        run patched-dispatch-off dispatch GARNET_DISPATCH_SPLIT=0 GARNET_INDIRECT_FOLD=0
        run patched-dispatch dispatch
        run patched-dispatch-pm4 dispatch GARNET_NATIVE_PM4=1
        run patched-stress stress
        run patched-indirect-off indirect GARNET_INDIRECT_FOLD=0
        run patched-indirect indirect
        ;;
esac
faults > "$out/$stage-faults-after.txt"
printf 'Logs are in %s\n' "$out"
