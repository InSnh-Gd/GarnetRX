#!/bin/bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../../.." && pwd -P)
work=$(mktemp -d "${TMPDIR:-/tmp}/fetch-deps-test.XXXXXX")
trap 'rm -rf "$work"' EXIT
fixture="$work/project"
mkdir -p "$fixture/tools/rdna4" "$fixture/deps"
cp "$repo/tools/rdna4/"{fetch-deps,dep-common}.sh "$fixture/tools/rdna4/"
fetch="$fixture/tools/rdna4/fetch-deps.sh"
lock="$fixture/deps/deps.lock"

for dep in mesa metal2vulkan NativeMetal-AMD vulkan-loader clspv llvm spirv-headers; do
    git init -q "$work/$dep-source"
    printf '%s\n' "$dep" > "$work/$dep-source/input"
    [ "$dep" != clspv ] || printf 'third_party/\n' > "$work/$dep-source/.gitignore"
    git -C "$work/$dep-source" add .
    git -C "$work/$dep-source" -c user.name=fixture -c user.email=fixture@example.invalid commit -qm pinned
    git clone -q --bare "$work/$dep-source" "$work/$dep.git"
done
mesa=$(git -C "$work/mesa-source" rev-parse HEAD)
m2v=$(git -C "$work/metal2vulkan-source" rev-parse HEAD)
nm_amd=$(git -C "$work/NativeMetal-AMD-source" rev-parse HEAD)
vk=$(git -C "$work/vulkan-loader-source" rev-parse HEAD)
clspv=$(git -C "$work/clspv-source" rev-parse HEAD)
llvm=$(git -C "$work/llvm-source" rev-parse HEAD)
headers=$(git -C "$work/spirv-headers-source" rev-parse HEAD)
sed -e "s/^MESA_COMMIT=.*/MESA_COMMIT=$mesa/" \
    -e "s/^M2V_COMMIT=.*/M2V_COMMIT=$m2v/" \
    -e "s/^NATIVEMETAL_AMD_COMMIT=.*/NATIVEMETAL_AMD_COMMIT=$nm_amd/" \
    -e "s/^VULKAN_LOADER_COMMIT=.*/VULKAN_LOADER_COMMIT=$vk/" \
    -e "s/^CLSPV_COMMIT=.*/CLSPV_COMMIT=$clspv/" \
    -e "s/^CLSPV_LLVM_COMMIT=.*/CLSPV_LLVM_COMMIT=$llvm/" \
    -e "s/^CLSPV_SPIRV_HEADERS_COMMIT=.*/CLSPV_SPIRV_HEADERS_COMMIT=$headers/" \
    "$repo/deps/deps.lock" > "$lock"
export GARNET_MESA_FETCH_URL="file://$work/mesa.git"
export GARNET_M2V_FETCH_URL="file://$work/metal2vulkan.git"
export GARNET_NATIVEMETAL_FETCH_URL="file://$work/NativeMetal-AMD.git"
export GARNET_VULKAN_LOADER_FETCH_URL="file://$work/vulkan-loader.git"
export GARNET_CLSPV_FETCH_URL="file://$work/clspv.git"
export GARNET_CLSPV_LLVM_FETCH_URL="file://$work/llvm.git"
export GARNET_CLSPV_SPIRV_HEADERS_FETCH_URL="file://$work/spirv-headers.git"
out="$work/checkout"
reject() {
    local expected=$1
    shift
    if "$@" > "$work/output" 2>&1; then
        printf 'expected failure: %s\n' "$expected" >&2; exit 1
    fi
    grep -F "$expected" "$work/output" >/dev/null || { cat "$work/output" >&2; exit 1; }
}

GARNET_FETCH_CLSPV=0 bash "$fetch" "$out" > "$work/output"
[ ! -e "$out/clspv" ]
! grep -q CLSPV "$work/output"
bash "$fetch" "$out" > "$work/output"
grep -Fx "GARNET_CLSPV_SRC=$out/clspv" "$work/output" >/dev/null
grep -Fx "GARNET_NATIVEMETAL_SRC=$out/NativeMetal-AMD" "$work/output" >/dev/null
[ "$(git -C "$out/NativeMetal-AMD" rev-parse HEAD)" = "$nm_amd" ]
[ "$(git -C "$out/clspv" rev-parse HEAD)" = "$clspv" ]
[ "$(git -C "$out/clspv/third_party/llvm" rev-parse HEAD)" = "$llvm" ]
[ "$(git -C "$out/clspv/third_party/SPIRV-Headers" rev-parse HEAD)" = "$headers" ]
[ "$(git -C "$out/mesa" rev-parse HEAD)" = "$mesa" ]
[ "$(git -C "$out/metal2vulkan" rev-parse HEAD)" = "$m2v" ]
[ "$(git -C "$out/vulkan-loader" rev-parse HEAD)" = "$vk" ]
[ "$(git -C "$out/mesa" rev-parse --is-shallow-repository)" = true ]
[ -z "$(git -C "$out/metal2vulkan" status --porcelain)" ]
bash "$fetch" "$out"

git -C "$out/mesa" -c user.name=fixture -c user.email=fixture@example.invalid commit -qm unpinned --allow-empty
reject 'expected' bash "$fetch" "$out"
git -C "$out/mesa" checkout -q --detach "$mesa"
git -C "$out/mesa" config status.showUntrackedFiles no
printf 'dirty\n' > "$out/mesa/untracked"
reject 'dirty' bash "$fetch" "$out"
GARNET_ALLOW_UNPINNED_DEPS=1 bash "$fetch" "$out" 2> "$work/output"
grep -F 'WARNING' "$work/output" >/dev/null
reject 'use GARNET_M2V_SRC' env RDNA4_M2V_DIR= bash "$fetch" "$out"
reject 'outside' bash "$fetch" "$fixture/source/deps"
[ ! -e "$fixture/source" ]
cp "$lock" "$work/valid.lock"
sed 's/^MESA_BRANCH=.*/MESA_BRANCH/' "$work/valid.lock" > "$lock"
reject 'expected KEY=VALUE' bash "$fetch" "$out"
cp "$work/valid.lock" "$lock"
printf 'MESA_COMMIT=%s\n' "$mesa" >> "$lock"
reject 'duplicate' bash "$fetch" "$out"
sed '/^CLSPV_LLVM_COMMIT=/d' "$work/valid.lock" > "$lock"
reject 'incomplete clspv' bash "$fetch" "$out"
sed 's#^CLSPV_LLVM_REPO=.*#CLSPV_LLVM_REPO=https://example.invalid/llvm.git#' "$work/valid.lock" > "$lock"
reject 'invalid lockfile URL: CLSPV_LLVM_REPO' bash "$fetch" "$out"
printf 'fetch-deps-test: 11 cases passed\n'
