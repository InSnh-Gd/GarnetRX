#!/usr/bin/env bash

usage() {
    cat <<'EOF'
Usage: radv-app.sh [--icd PATH] [--print-env] [--no-dyld] [--] COMMAND [ARGS...]
       radv-app.sh [--icd PATH] [--no-dyld] --print-env
EOF
}

usage_error() {
    usage >&2
    exit 64
}

explicit_icd=
explicit_set=0
print_env=0
no_dyld=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --)
            shift
            break
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --print-env)
            print_env=1
            shift
            ;;
        --no-dyld)
            no_dyld=1
            shift
            ;;
        --icd)
            [ "$#" -ge 2 ] || usage_error
            explicit_icd=$2
            explicit_set=1
            shift 2
            ;;
        --icd=*)
            explicit_icd=${1#--icd=}
            [ -n "$explicit_icd" ] || usage_error
            explicit_set=1
            shift
            ;;
        -*)
            printf 'radv-app.sh: unknown option: %s\n' "$1" >&2
            usage >&2
            exit 64
            ;;
        *)
            break
            ;;
    esac
done

if [ "$#" -eq 0 ] && [ "$print_env" -eq 0 ]; then
    usage_error
fi

if [ "$explicit_set" -eq 1 ] && [ -n "$explicit_icd" ]; then
    selected=$explicit_icd
    if [ ! -f "$selected" ]; then
        printf 'radv-app.sh: specified ICD file does not exist: %s\n' "$selected" >&2
        exit 1
    fi
elif [ -n "${GARNET_RADV_ICD:-}" ]; then
    selected=$GARNET_RADV_ICD
    if [ ! -f "$selected" ]; then
        printf 'radv-app.sh: GARNET_RADV_ICD does not exist: %s\n' "$selected" >&2
        exit 1
    fi
else
    script_dir=$(cd "$(dirname "$0")" 2>/dev/null && pwd -P) || {
        printf 'radv-app.sh: cannot resolve script directory\n' >&2
        exit 1
    }
    script_root=$(cd "$script_dir/../.." 2>/dev/null && pwd -P) || {
        printf 'radv-app.sh: cannot resolve script root\n' >&2
        exit 1
    }
    candidates="$script_root/icd/rdna4-production.json
/Library/Vulkan/icd.d/radeon_icd.x86_64.json
/Library/Application Support/Garnet/vulkan/radeon_icd.x86_64.json
/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/radeon_icd.x86_64.json
/usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json"
    selected=
    while IFS= read -r candidate; do
        if [ -f "$candidate" ]; then
            selected=$candidate
            break
        fi
    done <<EOF
$candidates
EOF
    if [ -z "$selected" ]; then
        printf 'radv-app.sh: no Garnet RADV ICD manifest found; pass --icd PATH or set GARNET_RADV_ICD\n' >&2
        exit 1
    fi
fi

manifest_dir=$(cd "$(dirname "$selected")" 2>/dev/null && pwd -P) || {
    printf 'radv-app.sh: cannot resolve ICD directory: %s\n' "$selected" >&2
    exit 1
}
manifest="$manifest_dir/$(basename "$selected")"
export VK_ICD_FILENAMES="$manifest"
export VK_DRIVER_FILES="$manifest"

if [ "$no_dyld" -eq 0 ] && [ -f "$manifest_dir/libvulkan_radeon.dylib" ]; then
    old_dyld=${DYLD_LIBRARY_PATH:-}
    case ":$old_dyld:" in
        *":$manifest_dir:"*) ;;
        *)
            if [ -n "$old_dyld" ]; then
                DYLD_LIBRARY_PATH="$manifest_dir:$old_dyld"
            else
                DYLD_LIBRARY_PATH=$manifest_dir
            fi
            export DYLD_LIBRARY_PATH
            ;;
    esac
fi

if [ "$print_env" -eq 1 ]; then
    printf 'VK_ICD_FILENAMES=%s\n' "$VK_ICD_FILENAMES"
    printf 'VK_DRIVER_FILES=%s\n' "$VK_DRIVER_FILES"
    if [ -n "${DYLD_LIBRARY_PATH:-}" ]; then
        printf 'DYLD_LIBRARY_PATH=%s\n' "$DYLD_LIBRARY_PATH"
    fi
fi

if [ "$#" -eq 0 ]; then exit 0; fi
exec "$@"
