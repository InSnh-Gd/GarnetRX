dep_fail() { printf '%s: %s\n' "${0##*/}" "$*" >&2; exit 1; }

dep_reject_retired() {
    local suffix name
    for suffix in MESA_SRC M2V_SRC M2V_DIR RADV_LIB XLATE_LIB ALLOW_STALE_XLATE; do
        name=RDNA4_$suffix
        if declare -p "$name" >/dev/null 2>&1; then
            [ "$suffix" != M2V_DIR ] || suffix=M2V_SRC
            dep_fail "$name is retired; use GARNET_$suffix"
        fi
    done
}

dep_load_lock() {
    local LC_ALL=C lock=$1 line key value seen=' ' req_count=0 vk_count=0 glfw_count=0 nm_count=0 clspv_count=0
    [ -f "$lock" ] || dep_fail "missing lockfile: $lock"
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in *=*) ;; *) dep_fail "expected KEY=VALUE in $lock" ;; esac
        key=${line%%=*}; value=${line#*=}
        case "$key" in
            SCHEMA)
                [ "$value" = garnet-deps-lock-v1 ] || dep_fail 'invalid lockfile schema'
                req_count=$((req_count + 1)) ;;
            MESA_REPO|M2V_REPO)
                case "$key:$value" in
                    MESA_REPO:https://github.com/InSnh-Gd/mesa.git|M2V_REPO:https://github.com/InSnh-Gd/metal2vulkan.git) ;;
                    *) dep_fail "invalid lockfile URL: $key" ;;
                esac
                req_count=$((req_count + 1)) ;;
            MESA_BRANCH|M2V_BRANCH)
                git check-ref-format "refs/heads/$value" || dep_fail "invalid lockfile branch: $key"
                req_count=$((req_count + 1)) ;;
            MESA_UPSTREAM_BASE|MESA_COMMIT|M2V_UPSTREAM_BASE|M2V_COMMIT)
                [[ "$value" =~ ^[0-9a-f]{40}$ ]] || dep_fail "invalid lockfile SHA: $key"
                req_count=$((req_count + 1)) ;;
            VULKAN_LOADER_REPO)
                [ "$value" = https://github.com/KhronosGroup/Vulkan-Loader.git ] || dep_fail "invalid lockfile URL: $key"
                vk_count=$((vk_count + 1)) ;;
            VULKAN_LOADER_TAG)
                git check-ref-format "refs/tags/$value" || dep_fail "invalid lockfile tag: $key"
                vk_count=$((vk_count + 1)) ;;
            VULKAN_LOADER_COMMIT)
                [[ "$value" =~ ^[0-9a-f]{40}$ ]] || dep_fail "invalid lockfile SHA: $key"
                vk_count=$((vk_count + 1)) ;;
            GLFW_REPO)
                [ "$value" = https://github.com/glfw/glfw.git ] || dep_fail "invalid lockfile URL: $key"
                glfw_count=$((glfw_count + 1)) ;;
            GLFW_TAG)
                git check-ref-format "refs/tags/$value" || dep_fail "invalid lockfile tag: $key"
                glfw_count=$((glfw_count + 1)) ;;
            GLFW_COMMIT)
                [[ "$value" =~ ^[0-9a-f]{40}$ ]] || dep_fail "invalid lockfile SHA: $key"
                glfw_count=$((glfw_count + 1)) ;;
            NATIVEMETAL_AMD_REPO)
                [ "$value" = https://github.com/MarklarLabs/NativeMetal-AMD.git ] || dep_fail "invalid lockfile URL: $key"
                nm_count=$((nm_count + 1)) ;;
            NATIVEMETAL_AMD_COMMIT)
                [[ "$value" =~ ^[0-9a-f]{40}$ ]] || dep_fail "invalid lockfile SHA: $key"
                nm_count=$((nm_count + 1)) ;;
            CLSPV_REPO|CLSPV_LLVM_REPO|CLSPV_SPIRV_HEADERS_REPO)
                case "$key:$value" in
                    CLSPV_REPO:https://github.com/google/clspv.git) ;;
                    CLSPV_LLVM_REPO:https://github.com/llvm/llvm-project.git) ;;
                    CLSPV_SPIRV_HEADERS_REPO:https://github.com/KhronosGroup/SPIRV-Headers.git) ;;
                    *) dep_fail "invalid lockfile URL: $key" ;;
                esac
                clspv_count=$((clspv_count + 1)) ;;
            CLSPV_COMMIT|CLSPV_LLVM_COMMIT|CLSPV_SPIRV_HEADERS_COMMIT)
                [[ "$value" =~ ^[0-9a-f]{40}$ ]] || dep_fail "invalid lockfile SHA: $key"
                clspv_count=$((clspv_count + 1)) ;;
            *) dep_fail "unknown lockfile key: $key" ;;
        esac
        case "$seen" in *" $key "*) dep_fail "duplicate lockfile key: $key" ;; esac
        seen="$seen$key "
        printf -v "$key" '%s' "$value"
    done < "$lock"
    [ "$req_count" -eq 9 ] || dep_fail "missing lockfile keys: $lock"
    [ "$vk_count" -eq 0 ] || [ "$vk_count" -eq 3 ] || dep_fail "incomplete Vulkan-Loader lockfile keys: $lock"
    [ "$glfw_count" -eq 0 ] || [ "$glfw_count" -eq 3 ] || dep_fail "incomplete GLFW lockfile keys: $lock"
    [ "$nm_count" -eq 0 ] || [ "$nm_count" -eq 2 ] || dep_fail "incomplete NativeMetal-AMD lockfile keys: $lock"
    [ "$clspv_count" -eq 0 ] || [ "$clspv_count" -eq 6 ] || dep_fail "incomplete clspv lockfile keys: $lock"
}

DEP_CLSPV_PATCH=third-party/clspv/undo-instcombine-byte-offset.patch
# The dependency name in clspv.garnet-rev. It names the patch too: a clspv without it miscompiles silently.
dep_clspv_id() {
    local patch_id
    patch_id=$(git hash-object --no-filters "$1/$DEP_CLSPV_PATCH") || dep_fail "cannot read $DEP_CLSPV_PATCH"
    printf 'clspv+%s\n' "${patch_id:0:12}"
}

dep_checkout() {
    local source=$1 pin=$2 top status
    source=$(cd "$source" && pwd -P) || dep_fail "checkout not found: $1"
    top=$(git -C "$source" rev-parse --show-toplevel) && [ "$top" = "$source" ] \
        || dep_fail "not a Git checkout root: $source"
    DEP_COMMIT=$(git -C "$source" rev-parse --verify HEAD) || dep_fail "checkout has no HEAD: $source"
    status=$(git -C "$source" status --porcelain --untracked-files=normal --ignore-submodules=none) \
        || dep_fail "cannot read checkout status: $source"
    DEP_DIRTY=0
    [ -z "$status" ] || DEP_DIRTY=1
    if [ "$DEP_COMMIT" != "$pin" ] || [ "$DEP_DIRTY" = 1 ]; then
        local problem="$source: HEAD=$DEP_COMMIT (expected $pin), dirty=$DEP_DIRTY"
        [ "${GARNET_ALLOW_UNPINNED_DEPS:-0}" = 1 ] || dep_fail "$problem"
        printf '%s: WARNING: %s (GARNET_ALLOW_UNPINNED_DEPS=1)\n' "${0##*/}" "$problem" >&2
    fi
}

dep_output() {
    # Never name a local variable `path`: in zsh, `path` is tied to $PATH and clobbers command lookup.
    local out_path=$1 repo=$2 suffix=
    case "$out_path" in /*) ;; *) out_path="$PWD/$out_path" ;; esac
    while [ ! -d "$out_path" ]; do
        [ ! -e "$out_path" ] && [ ! -L "$out_path" ] || dep_fail "not a directory: $out_path"
        suffix="/$(basename "$out_path")$suffix"
        out_path=$(dirname "$out_path")
    done
    out_path=$(cd "$out_path" && pwd -P) || exit 1
    case "$suffix/" in */../*|*/./*) dep_fail 'output has unresolved . or .. components' ;; esac
    out_path="${out_path%/}$suffix"
    case "$out_path/" in "$repo/"*) dep_fail 'output must be outside the repository' ;; esac
    printf '%s\n' "${out_path:-/}"
}

dep_check_exports() {
    local lib=$1 exports symbol
    shift
    [ -f "$lib" ] || dep_fail "library not found: $lib"
    case $(uname -s) in
        Darwin) exports=$(nm -arch x86_64 -gU "$lib") ;;
        *) exports=$(nm -g --defined-only "$lib") ;;
    esac || dep_fail "cannot inspect exports of $lib"
    for symbol in "$@"; do
        awk -v sym="$symbol" '$NF == sym || $NF == "_" sym { found=1 } END { exit !found }' <<< "$exports" \
            || dep_fail "missing required export $symbol in $lib"
    done
}

dep_read_rev() {
    local LC_ALL=C schema dep commit dirty extra
    [ -f "$1" ] || return 1
    {
        IFS= read -r schema && IFS= read -r dep && IFS= read -r commit && IFS= read -r dirty \
            && extra= && ! IFS= read -r extra && [ -z "$extra" ]
    } < "$1" || return 1
    [ "$schema" = schema=garnet-dep-rev-v1 ] && [ "$dep" = "dep=$2" ] \
        && [[ "$commit" =~ ^commit=[0-9a-f]{40}$ ]] && [[ "$dirty" =~ ^dirty=[01]$ ]] || return 1
    REV_COMMIT=${commit#commit=}
    REV_DIRTY=${dirty#dirty=}
}

dep_verify_rev() {
    local lib=$1 dep=$2 pin=$3 opt=$4
    if dep_read_rev "$lib.garnet-rev" "$dep" && [ "$REV_COMMIT" = "$pin" ] && [ "$REV_DIRTY" = 0 ]; then
        return 0
    fi
    [ "${!opt:-0}" = 1 ] || dep_fail "freshness check failed: $lib.garnet-rev must identify clean $dep at $pin"
    printf '%s: WARNING: bypassing freshness check for %s (%s=1)\n' "${0##*/}" "$lib" "$opt" >&2
}

dep_write_rev() {
    printf 'schema=garnet-dep-rev-v1\ndep=%s\ncommit=%s\ndirty=%s\n' "$2" "$DEP_COMMIT" "$DEP_DIRTY" > "$1.garnet-rev"
}
