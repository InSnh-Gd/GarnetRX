#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
work=$(mktemp -d "${TMPDIR:-/tmp}/release-gates-test.XXXXXX")
trap 'rm -rf "$work"' EXIT

bash "$repo/tools/rdna4/build-all.sh" --label-self-check

GARNET_BUILD_ALL_LIB_ONLY=1
. "$repo/tools/rdna4/build-all.sh"

expect_fail() {
    local expected=$1
    shift
    if ("$@") > "$work/out" 2> "$work/err"; then
        printf 'expected failure (%s), but succeeded\n' "$expected" >&2
        exit 1
    fi
    grep -F "$expected" "$work/err" >/dev/null || {
        printf 'expected %r in stderr, got:\n' "$expected" >&2
        cat "$work/err" >&2
        exit 1
    }
}

# 1. Release-required components (OpenCL and its compiler, Zink GL, Vulkan-Loader)
for pair in \
    "GARNET_BUILD_OPENCL GARNET_ALLOW_NO_OPENCL" \
    "GARNET_BUILD_CLSPV GARNET_ALLOW_NO_CLSPV" \
    "GARNET_BUILD_ZINK_GL GARNET_ALLOW_NO_ZINK" \
    "GARNET_BUILD_VULKAN_LOADER GARNET_ALLOW_NO_VULKAN_LOADER"; do
    var=${pair%% *}
    allow=${pair#* }
    [ "$(resolve_release_component_build "$var" "$allow" 1 "" 0 "")" = 1 ]
    [ "$(resolve_release_component_build "$var" "$allow" 0 "" 0 "")" = 0 ]
    [ "$(resolve_release_component_build "$var" "$allow" 1 0 1 "")" = 0 ]
    [ "$(resolve_release_component_build "$var" "$allow" 1 "" 1 "")" = 0 ]
    [ "$(resolve_release_component_build "$var" "$allow" 1 "" 0 "/prebuilt")" = 0 ]
    expect_fail "$allow=1" resolve_release_component_build "$var" "$allow" 1 0 0 ""
    expect_fail "$allow must be 0 or 1" resolve_release_component_build "$var" "$allow" 1 "" bad ""
    expect_fail "$var must be 0 or 1" resolve_release_component_build "$var" "$allow" 1 bad 0 ""
done

# 2. BootKC under RDNA4_RELEASE=1 with GARNET_SIGN_CA_DIR
[ "$(resolve_release_bootkc 1 /ca "" 0)" = 1 ]
[ "$(resolve_release_bootkc 1 "" "" 0)" = 0 ]
[ "$(resolve_release_bootkc 0 /ca "" 0)" = 0 ]
[ "$(resolve_release_bootkc 1 /ca 0 1)" = 0 ]
[ "$(resolve_release_bootkc 1 /ca "" 1)" = 0 ]
expect_fail "GARNET_ALLOW_NO_BOOTKC=1" resolve_release_bootkc 1 /ca 0 0
expect_fail "GARNET_ALLOW_NO_BOOTKC must be 0 or 1" resolve_release_bootkc 1 /ca "" bad

# 3. PGO=use + profdata under RDNA4_RELEASE=1
pgo_dir="$work/pgo"
mkdir -p "$pgo_dir"
[ "$(resolve_release_pgo_mode 1 0 "" 0)" = use ]
[ "$(resolve_release_pgo_mode 0 0 "" 0)" = off ]
[ "$(resolve_release_pgo_mode 1 0 off 1)" = off ]
[ "$(resolve_release_pgo_mode 1 1 "" 1)" = off ]
expect_fail "GARNET_ALLOW_NO_PGO=1" resolve_release_pgo_mode 1 0 off 0
expect_fail "GARNET_ALLOW_NO_PGO=1" resolve_release_pgo_mode 1 0 generate 0
expect_fail "GARNET_ALLOW_NO_PGO=1" resolve_release_pgo_mode 1 1 "" 0
[ "$(resolve_release_pgo_mode 1 0 "" 0 GARNET_METAL_PGO)" = use ]
expect_fail "requires GARNET_METAL_PGO=use" resolve_release_pgo_mode 1 0 off 0 GARNET_METAL_PGO
expect_fail "m2vrt.profdata" verify_release_pgo_profdata 1 use "$pgo_dir" 0
: > "$pgo_dir/m2vrt.profdata"
expect_fail "m2vrt.profdata" verify_release_pgo_profdata 1 use "$pgo_dir" 0
printf 'profdata\n' > "$pgo_dir/m2vrt.profdata"
verify_release_pgo_profdata 1 use "$pgo_dir" 0
verify_release_pgo_profdata 1 off "" 1

# 4. FSR3 and GarnetRecover.efi under RDNA4_RELEASE=1
verify_release_fsr3_policy 1 /ffx /shaders 0
verify_release_fsr3_policy 1 "" "" 1
verify_release_fsr3_policy 0 "" "" 0
expect_fail "GARNET_ALLOW_NO_FSR3=1" verify_release_fsr3_policy 1 "" "" 0
expect_fail "Set both GARNET_FFX_SDK and GARNET_FSR3_SHADERS" verify_release_fsr3_policy 1 /ffx "" 0
expect_fail "Set both GARNET_FFX_SDK and GARNET_FSR3_SHADERS" verify_release_fsr3_policy 1 "" /shaders 0

verify_release_recover_efi_policy 1 1 0
verify_release_recover_efi_policy 1 0 1
verify_release_recover_efi_policy 0 0 0
expect_fail "GARNET_ALLOW_NO_RECOVER_EFI=1" verify_release_recover_efi_policy 1 0 0
expect_fail "GARNET_ALLOW_NO_RECOVER_EFI must be 0 or 1" verify_release_recover_efi_policy 1 1 bad

# 5. Clean pinned mesa_rev / m2v_rev under RDNA4_RELEASE=1 and pure-native default backend
sha=0123456789abcdef0123456789abcdef01234567
[ "$(resolve_metal_backend "")" = native ]
[ "$(resolve_metal_backend native)" = native ]
[ "$(resolve_metal_backend m2v)" = m2v ]
expect_fail "GARNET_METAL_BACKEND must be native or m2v" resolve_metal_backend invalid
verify_release_dep_revs 1 "$sha" 0 "$sha" 0
verify_release_dep_revs 1 "$sha" 0 unknown 1 native
verify_release_dep_revs 0 unknown 1 unknown 1
expect_fail "mesa_rev" verify_release_dep_revs 1 unknown 0 "$sha" 0
expect_fail "mesa_rev" verify_release_dep_revs 1 "$sha" 1 "$sha" 0
expect_fail "m2v_rev" verify_release_dep_revs 1 "$sha" 0 unknown 0
expect_fail "m2v_rev" verify_release_dep_revs 1 "$sha" 0 "$sha" 1

# 6. spvcache .meta.json ABI and WMMA version gate
cache_dir="$work/spvcache"
mkdir -p "$cache_dir"
verify_spvcache_metadata 1 "$cache_dir" 4 2

cat > "$cache_dir/good.meta.json" <<'JSON'
{"abi_version": 4, "kind": "render"}
JSON
cat > "$cache_dir/good_wmma.meta.json" <<'JSON'
{"abi_version": 4, "kind": "compute", "wmma": {"version": 2, "tier": "A"}}
JSON
verify_spvcache_metadata 1 "$cache_dir" 4 2

cat > "$cache_dir/bad_abi.meta.json" <<'JSON'
{"abi_version": 3, "kind": "render"}
JSON
expect_fail "abi_version=3" verify_spvcache_metadata 1 "$cache_dir" 4 2
verify_spvcache_metadata 0 "$cache_dir" 4 2 2> "$work/warn"
grep -F "WARNING" "$work/warn" >/dev/null
rm -f "$cache_dir/bad_abi.meta.json"

cat > "$cache_dir/bad_wmma.meta.json" <<'JSON'
{"abi_version": 4, "kind": "compute", "wmma": {"version": 1, "tier": "B"}}
JSON
expect_fail "wmma.version=1" verify_spvcache_metadata 1 "$cache_dir" 4 2
rm -f "$cache_dir/bad_wmma.meta.json"

cat > "$cache_dir/bad_json.meta.json" <<'JSON'
{not-json
JSON
expect_fail "invalid JSON" verify_spvcache_metadata 1 "$cache_dir" 4 2
rm -f "$cache_dir/bad_json.meta.json"

# 7. Check coreml-check, garnet-shader-prewarm, and manifest allow flags in build-all.sh
grep -F 'tools=(native-bundle-check mtlprobe-direct garnettest coreml-check garnet-shader-prewarm)' "$repo/tools/rdna4/build-all.sh" >/dev/null
for flag in GARNET_ALLOW_NO_OPENCL GARNET_ALLOW_NO_CLSPV GARNET_ALLOW_NO_ZINK GARNET_ALLOW_NO_BOOTKC GARNET_ALLOW_NO_PGO GARNET_ALLOW_NO_FSR3 GARNET_ALLOW_NO_VULKAN_LOADER GARNET_ALLOW_NO_RECOVER_EFI GARNET_ALLOW_NO_BVH8; do
    grep -F "$flag=" "$repo/tools/rdna4/build-all.sh" >/dev/null
done

# 8. RDNA4_RELEASE=1 refuses a tree with uncommitted changes
tree="$work/tree"
git init -q "$tree"
printf 'one\n' > "$tree/tracked"
git -C "$tree" add tracked
git -C "$tree" -c user.name=t -c user.email=t@example.invalid -c commit.gpgsign=false commit -qm init
verify_release_clean_tree 1 "$tree"
printf 'two\n' > "$tree/tracked"
expect_fail "uncommitted changes" verify_release_clean_tree 1 "$tree"
verify_release_clean_tree 0 "$tree"
git -C "$tree" checkout -q -- tracked
: > "$tree/untracked"
expect_fail "uncommitted changes" verify_release_clean_tree 1 "$tree"
rm "$tree/untracked"
expect_fail "cannot read repository status" verify_release_clean_tree 1 "$work/absent"

# 9. fetch-firmware.sh fails on a pinned digest mismatch (run from a copy so the
# real src/garnet/firmware/ is never written)
fw_repo="$work/fwrepo"
mkdir -p "$fw_repo/tools" "$work/linux-firmware/amdgpu"
cp "$repo/tools/fetch-firmware.sh" "$fw_repo/tools/"
printf 'not the pinned image\n' > "$work/linux-firmware/amdgpu/dcn_4_0_1_dmcub.bin"
printf 'not the pinned image\n' > "$work/linux-firmware/amdgpu/vcn_5_0_0.bin"
fetch_drifted() {
    CHIPS=none GARNET_ALLOW_FIRMWARE_DRIFT=$1 bash "$fw_repo/tools/fetch-firmware.sh" "$work/linux-firmware"
}
expect_fail "digest mismatch" fetch_drifted 0
[ ! -e "$fw_repo/src/garnet/firmware/dcn_4_0_1_dmcub.bin" ]
fetch_drifted 1 > "$work/out"
grep -F "WARN" "$work/out" >/dev/null
[ -s "$fw_repo/src/garnet/firmware/vcn_5_0_0.bin" ]

# 10. Release builds use the UUID derived from the version and commit
derived=$(python3 "$repo/tools/build/sync-version.py" --repo-root "$repo" --print-json \
    | python3 -c 'import json, sys; print(json.load(sys.stdin)["build_uuid"].replace("-", ""))')
[ "$(resolve_build_uuid 1 "" "$repo")" = "$derived" ]
[ "$(resolve_build_uuid 1 "$sha" "$repo")" = "$sha" ]
dev_uuid=$(resolve_build_uuid 0 "" "$repo")
[ "${#dev_uuid}" -eq 32 ]
[ "$dev_uuid" != "$derived" ]
[ "$dev_uuid" != "$(resolve_build_uuid 0 "" "$repo")" ]
expect_fail "derive GARNET_BUILD_UUID" resolve_build_uuid 1 "" "$work/absent"

printf 'release-gates-test: all checks passed\n'
