#!/bin/bash
set -euo pipefail
export LC_ALL=C
. "$(dirname "$0")/dep-common.sh"
dep_reject_retired
[ "$#" -eq 3 ] && [ "$1" = verify ] || dep_fail 'usage: radv-guard.sh verify REPO_ROOT LIB'
repo_root=$2
dep_load_lock "$repo_root/deps/deps.lock"
lib=$3
REQUIRED_SYMBOLS=(
    radv_darwin_set_service_class
    radv_darwin_get_argument_limits_v1
    radv_darwin_buffer_copy
    radv_darwin_buffer_fill
    radv_darwin_buffer_wait
)
# Optional exports resolved via dlsym with a graceful runtime fallback to a
# required v1 symbol or path (allowed absent while deps/deps.lock pins an older Mesa).
OPTIONAL_SYMBOLS=(
    radv_darwin_import_vram_bo_v2
    radv_darwin_cmd_begin_dispatch_overflow_v1
    radv_darwin_cmd_end_dispatch_overflow_v1
)
consumer_dirs=()
for dir in \
    "$repo_root/src/garnet-metal" \
    "$repo_root/src/garnet-vt" \
    "$repo_root/src/garnet-opencl" \
    "$repo_root"/src/garnet-cl* \
    "$repo_root/src/garnet-media-ext"; do
    [ -d "$dir" ] && consumer_dirs+=("$dir")
done
if [ "${#consumer_dirs[@]}" -gt 0 ]; then
    while IFS= read -r sym; do
        [ -n "$sym" ] || continue
        case " ${OPTIONAL_SYMBOLS[*]} " in
            *" $sym "*) continue ;;
        esac
        case " ${REQUIRED_SYMBOLS[*]} " in
            *" $sym "*) ;;
            *) REQUIRED_SYMBOLS+=("$sym") ;;
        esac
    done < <(
        {
            find "${consumer_dirs[@]}" -type f \
                \( -name '*.c' -o -name '*.m' -o -name '*.h' \) \
                ! -path '*/tests/*' \
                -exec grep -hoE '"radv_darwin_[A-Za-z0-9_]+"' {} + || [ "$?" -eq 1 ]
        } | tr -d '"' | sort -u
    )
fi
dep_check_exports "$lib" "${REQUIRED_SYMBOLS[@]}"
contents=$(strings "$lib") || dep_fail "cannot inspect strings in $lib"
grep -F 'GarnetDriver' <<< "$contents" >/dev/null || dep_fail "missing GarnetDriver in $lib"
if grep -E 'Navi48Bringup|RDNA4Bringup|import_shadow_bo|ac_darwin_shadow|radv_darwin_scanout_' <<< "$contents" >/dev/null; then
    dep_fail "retired service or symbol name in $lib"
fi
dep_verify_rev "$lib" mesa "$MESA_COMMIT" GARNET_ALLOW_STALE_RADV
