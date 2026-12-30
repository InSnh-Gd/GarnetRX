#!/bin/bash
# Offline flag and fail-closed contract tests for v0.3.0 optimization scripts.
set -euo pipefail
source_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$source_dir/../../.." && pwd -P)
if [ -z "${TMPDIR:-}" ]; then
    TMPDIR="$repo/temp/scratch"
    mkdir -p "$TMPDIR"
    export TMPDIR
fi
work=$(mktemp -d "${TMPDIR%/}/garnet-build-opt-test.XXXXXXXX")
trap 'rm -rf "$work"' EXIT

# Fake rustc sysroot with and without llvm-profdata
sysroot_ok="$work/sysroot-ok"
mkdir -p "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin"
printf '#!/bin/sh\nexit 0\n' > "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata"
chmod 755 "$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata"
sysroot_empty="$work/sysroot-empty"
mkdir -p "$sysroot_empty"

out_dir="$work/out"
pgo_dir="$work/pgo"
mkdir -p "$out_dir" "$pgo_dir"

# 1. build-m2vrt.sh default optimized flags (ThinLTO preserves multi-CGU parallelism)
out=$(GARNET_DRY_RUN=1 GARNET_HOST_RAM_GIB=32 bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_OPT_BASELINE=0' <<< "$out"
grep -Fq 'GARNET_LTO_MODE=thin' <<< "$out"
grep -Fq 'CARGO_TARGET_X86_64_APPLE_DARWIN_RUSTFLAGS=-C target-cpu=x86-64-v3 -C link-arg=-Wl,-dead_strip' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_CODEGEN_UNITS=default' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_PANIC=unwind' <<< "$out"

# 2. build-m2vrt.sh GARNET_OPT_BASELINE=1 disables x86-64-v3, LTO, and PGO
out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_LTO_MODE=fat GARNET_PGO=use \
    bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_OPT_BASELINE=1' <<< "$out"
grep -Fq 'GARNET_LTO_MODE=off' <<< "$out"
grep -Fq 'GARNET_PGO=off' <<< "$out"
! grep -Fq 'target-cpu=x86-64-v3' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_PANIC=unwind' <<< "$out"

# 3. build-m2vrt.sh auto-caps GARNET_LTO_MODE=fat to thin when host RAM < 24 GiB
out=$(GARNET_DRY_RUN=1 GARNET_LTO_MODE=fat GARNET_HOST_RAM_GIB=16 \
    bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir" 2>&1)
grep -Fq 'GARNET_LTO_MODE=thin' <<< "$out"
grep -Fq 'capping GARNET_LTO_MODE=fat to thin' <<< "$out"

# 4. build-m2vrt.sh keeps fat LTO + CGU=1 when host RAM >= 24 GiB
out=$(GARNET_DRY_RUN=1 GARNET_LTO_MODE=fat GARNET_HOST_RAM_GIB=32 \
    bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir")
grep -Fq 'GARNET_LTO_MODE=fat' <<< "$out"
grep -Fq 'CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1' <<< "$out"

# 5. build-m2vrt.sh GARNET_PGO=use fails closed when m2vrt.profdata is missing
if GARNET_DRY_RUN=1 GARNET_PGO=use GARNET_PGO_DIR="$pgo_dir" \
   GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
   bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_PGO=use with missing m2vrt.profdata unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'm2vrt.profdata' "$work/err"

# 6. build-m2vrt.sh GARNET_PGO=generate fails closed when rustc llvm-tools is absent
if GARNET_DRY_RUN=1 GARNET_PGO=generate GARNET_PGO_DIR="$pgo_dir" \
   GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_empty" \
   bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_PGO=generate without rustc llvm-profdata unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'rustup component add llvm-tools' "$work/err"

# 7. build-m2vrt.sh GARNET_PGO=use passes when profdata + rustc llvm-profdata exist
printf 'profdata-stub\n' > "$pgo_dir/m2vrt.profdata"
out=$(GARNET_DRY_RUN=1 GARNET_PGO=use GARNET_PGO_DIR="$pgo_dir" \
    GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
    bash "$repo/tools/rdna4/build-m2vrt.sh" "$work/m2v" "$out_dir")
grep -Fq "profile-use=$pgo_dir/m2vrt.profdata" <<< "$out"
grep -Fq "LLVM_PROFDATA=$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata" <<< "$out"

# 8. train-pgo-m2vrt.sh dry-run uses sysroot llvm-profdata and fails closed if absent
out=$(GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_ok" \
    bash "$repo/tools/rdna4/train-pgo-m2vrt.sh" --dry-run "$work/m2v" "$out_dir")
grep -Fq "LLVM_PROFDATA=$sysroot_ok/lib/rustlib/x86_64-apple-darwin/bin/llvm-profdata" <<< "$out"
if GARNET_RUSTC_SYSROOT_OVERRIDE="$sysroot_empty" \
   bash "$repo/tools/rdna4/train-pgo-m2vrt.sh" --dry-run "$work/m2v" "$out_dir" >"$work/err" 2>&1; then
    echo "FAIL: train-pgo-m2vrt.sh without rustc llvm-profdata unexpectedly succeeded" >&2
    exit 1
fi

# 9. GarnetMetal build.sh gates -march=x86-64-v3 strictly to x86_64, keeps -O3 core-only, -O2 ObjC, -gline-tables-only for dSYM, dead_strip OFF
out=$(GARNET_DRY_RUN=1 BUILD_ARM64_SANITY=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'ARCH=x86_64 BASELINE=0 CORE_OPT=-O3 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=-march=x86-64-v3 LTO_COMPILE=-flto=thin' <<< "$out"
grep -Fq 'DEAD_STRIP=off' <<< "$out"
grep -Fq 'ARCH=arm64 BASELINE=0 CORE_OPT=-O3 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=none LTO_COMPILE=-flto=thin' <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'ARCH=x86_64 BASELINE=1 CORE_OPT=-O2 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=none LTO_COMPILE=none LTO_LINK=none DEAD_STRIP=off' <<< "$out"

# 10. build-radv.sh sets -march=x86-64-v3 (omitted in baseline), NEVER enables -Db_lto=true
out=$(GARNET_DRY_RUN=1 bash "$repo/tools/rdna4/build-radv.sh" "$work/mesa" "$out_dir/radv")
grep -Fq "MESON_LTO=disabled" <<< "$out"
grep -Fq -- "-Dc_args=['-march=x86-64-v3']" <<< "$out"
grep -Fq -- "-Dcpp_args=['-march=x86-64-v3']" <<< "$out"
! grep -Fq 'b_lto' <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 bash "$repo/tools/rdna4/build-radv.sh" "$work/mesa" "$out_dir/radv")
grep -Fq 'MESON_OPT_ARGS=none' <<< "$out"

# 11. build-native-tools.sh honors GARNET_OPT_BASELINE=0 vs 1
out=$(GARNET_DRY_RUN=1 bash "$repo/tools/rdna4/build-native-tools.sh" "$out_dir/tools")
grep -Fq -- '-march=x86-64-v3 -flto=thin -Wl,-cache_path_lto,' <<< "$out"
out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 bash "$repo/tools/rdna4/build-native-tools.sh" "$out_dir/tools")
grep -Fq 'LTO_MODE=off' <<< "$out"
! grep -Fq 'x86-64-v3' <<< "$out"

# 12. GarnetMetal build.sh fails closed if only one of GARNET_FFX_SDK / GARNET_FSR3_SHADERS is set
if GARNET_DRY_RUN=1 GARNET_FFX_SDK="$work/ffx" GARNET_METAL_OUT="$out_dir/metal" \
   bash "$repo/src/garnet-metal/build.sh" >"$work/err" 2>&1; then
    echo "FAIL: GarnetMetal build.sh with only GARNET_FFX_SDK unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'GARNET_FSR3_SHADERS' "$work/err"

# 13. GarnetMetal build.sh enables -fno-math-errno -fno-trapping-math unless GARNET_OPT_BASELINE=1
out=$(GARNET_DRY_RUN=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'MATH_FLAGS=-fno-math-errno -fno-trapping-math' <<< "$out"
grep -Fq 'PGO_MODE=off' <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'MATH_FLAGS=none' <<< "$out"
grep -Fq 'PGO_MODE=off' <<< "$out"

# 14. GarnetMetal build.sh GARNET_METAL_PGO=generate gates PGO strictly to x86_64 and fails closed without dir
metal_pgo_dir="$work/metal-pgo"
mkdir -p "$metal_pgo_dir"
if GARNET_DRY_RUN=1 GARNET_METAL_PGO=generate GARNET_METAL_OUT="$out_dir/metal" \
   bash "$repo/src/garnet-metal/build.sh" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_METAL_PGO=generate without GARNET_METAL_PGO_DIR unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'GARNET_METAL_PGO_DIR' "$work/err"

out=$(GARNET_DRY_RUN=1 BUILD_ARM64_SANITY=1 GARNET_METAL_PGO=generate \
    GARNET_METAL_PGO_DIR="$metal_pgo_dir" GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq "ARCH=x86_64" <<< "$out"
grep -Fq "PGO_MODE=generate PGO_COMPILE=-fprofile-instr-generate=$metal_pgo_dir/profraw/metal-%p-%m.profraw PGO_LINK=-fprofile-instr-generate" <<< "$out"
grep -Fq "ARCH=arm64 BASELINE=0 CORE_OPT=-O3 OBJC_OPT=-O2 DEBUG_INFO=-gline-tables-only MARCH=none LTO_COMPILE=-flto=thin" <<< "$out"
grep -E '^ARCH=arm64 .*PGO_MODE=off PGO_COMPILE=none PGO_LINK=none' <<< "$out" >/dev/null

# 15. GarnetMetal build.sh GARNET_METAL_PGO=use fails closed on missing profdata, passes when present, disabled in baseline
if GARNET_DRY_RUN=1 GARNET_METAL_PGO=use GARNET_METAL_PGO_DIR="$metal_pgo_dir" \
   GARNET_METAL_OUT="$out_dir/metal" \
   bash "$repo/src/garnet-metal/build.sh" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_METAL_PGO=use with missing garnet-metal.profdata unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'garnet-metal.profdata' "$work/err"

printf 'metal-profdata-stub\n' > "$metal_pgo_dir/garnet-metal.profdata"
out=$(GARNET_DRY_RUN=1 GARNET_METAL_PGO=use GARNET_METAL_PGO_DIR="$metal_pgo_dir" \
    GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq "PGO_MODE=use PGO_COMPILE=-fprofile-instr-use=$metal_pgo_dir/garnet-metal.profdata -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date PGO_LINK=none" <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_METAL_PGO=use GARNET_METAL_PGO_DIR="$metal_pgo_dir" \
    GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'PGO_MODE=off PGO_COMPILE=none PGO_LINK=none' <<< "$out"

# 16. GarnetMetal build.sh GARNET_METAL_ORDER_FILE fails closed on missing file, passes when valid, disabled in baseline
if GARNET_DRY_RUN=1 GARNET_METAL_ORDER_FILE="$work/missing.order" \
   GARNET_METAL_OUT="$out_dir/metal" \
   bash "$repo/src/garnet-metal/build.sh" >"$work/err" 2>&1; then
    echo "FAIL: missing GARNET_METAL_ORDER_FILE unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'GARNET_METAL_ORDER_FILE' "$work/err"

order_file="$work/metal.order"
printf '_rdna4_hot_entry\n' > "$order_file"
out=$(GARNET_DRY_RUN=1 GARNET_METAL_ORDER_FILE="$order_file" GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq "ORDER_FILE=$order_file" <<< "$out"

out=$(GARNET_DRY_RUN=1 GARNET_OPT_BASELINE=1 GARNET_METAL_ORDER_FILE="$order_file" \
    GARNET_METAL_OUT="$out_dir/metal" \
    bash "$repo/src/garnet-metal/build.sh")
grep -Fq 'ORDER_FILE=none' <<< "$out"

# 17. train-pgo-metal.sh dry-run validates Apple llvm-profdata override and workload options
fake_profdata="$work/apple-llvm-profdata"
printf '#!/bin/sh\nexit 0\n' > "$fake_profdata"
chmod 755 "$fake_profdata"
out=$(GARNET_APPLE_LLVM_PROFDATA_OVERRIDE="$fake_profdata" \
    bash "$repo/tools/rdna4/train-pgo-metal.sh" --dry-run --profdata-only --workload-bin /bin/true "$out_dir/metal-train")
grep -Fq "LLVM_PROFDATA=$fake_profdata" <<< "$out"
grep -Fq "PROFDATA_OUT=$out_dir/metal-train/pgo/garnet-metal.profdata" <<< "$out"
grep -Fq 'PROFDATA_ONLY=1' <<< "$out"
grep -Fq 'WORKLOAD_COUNT=1' <<< "$out"

if GARNET_APPLE_LLVM_PROFDATA_OVERRIDE="$work/no-such-profdata" \
   bash "$repo/tools/rdna4/train-pgo-metal.sh" --dry-run "$out_dir/metal-train" >"$work/err" 2>&1; then
    echo "FAIL: train-pgo-metal.sh with missing llvm-profdata override unexpectedly succeeded" >&2
    exit 1
fi
grep -Fq 'not executable' "$work/err"

# 18. build-all.sh --label-self-check verifies PGO/LTO passthrough resolvers
bash "$repo/tools/rdna4/build-all.sh" --label-self-check >"$work/build-all-check.out"
grep -Fq 'build-all opt/pgo passthrough self-check passed' "$work/build-all-check.out"

# 19. opt-metrics.sh garnet_opt_run_timed parses BSD time -l stderr without -o, and build-m2vrt.sh execs env (not a shell fn)
mock_bsd_time="$work/mock-bsd-time"
cat > "$mock_bsd_time" <<'EOF'
#!/bin/sh
if [ "$1" != "-l" ]; then
    echo "mock-bsd-time: expected -l" >&2
    exit 2
fi
shift
case "$1" in
    -o*)
        echo "mock-bsd-time: BSD time does not accept -o" >&2
        exit 2
        ;;
esac
"$@"
rc=$?
printf '       104857600  maximum resident set size\n' >&2
exit "$rc"
EOF
chmod 755 "$mock_bsd_time"
rss_out=$(
    . "$repo/tools/rdna4/opt-metrics.sh"
    GARNET_OPT_TIME_BIN="$mock_bsd_time" garnet_opt_run_timed test-rss env true 2>/dev/null
    printf 'RSS_MIB=%s\n' "$GARNET_OPT_LAST_PEAK_RSS_MIB"
)
grep -Fq 'RSS_MIB=100' <<< "$rss_out"
! grep -Fq 'garnet_opt_run_timed "$M2VRT_LIB_NAME" run_cargo_build' "$repo/tools/rdna4/build-m2vrt.sh"
grep -Fq 'garnet_opt_run_timed "$M2VRT_LIB_NAME" env' "$repo/tools/rdna4/build-m2vrt.sh"

# 20. GarnetMetal build.sh under zsh with nonexistent GARNET_METAL_PGO_DIR must not clobber $PATH via dep_output
if command -v zsh >/dev/null 2>&1; then
    zsh_new_pgo="$work/nonexistent-zsh-pgo/nested"
    out=$(GARNET_DRY_RUN=1 GARNET_METAL_PGO=generate GARNET_METAL_PGO_DIR="$zsh_new_pgo" \
        GARNET_METAL_OUT="$out_dir/metal" zsh "$repo/src/garnet-metal/build.sh")
    grep -Fq "PGO_MODE=generate PGO_COMPILE=-fprofile-instr-generate=$zsh_new_pgo/profraw/metal-%p-%m.profraw PGO_LINK=-fprofile-instr-generate" <<< "$out"
fi

# 21. Native bundle PGO: flags per mode, never in debug or baseline builds, and use needs a profile
native_dry() { env "$@" GARNET_NATIVEMETAL_SRC=/nonexistent bash "$repo/tools/rdna4/build-native-metal.sh" --dry-run --out-dir "$out_dir/native" --mode "${native_mode:-release}"; }
out=$(native_dry GARNET_METAL_PGO=generate)
grep -Fq 'PGO_MODE=generate' <<< "$out"
grep -Fq -- '-fprofile-generate' <<< "$out"
out=$(native_dry GARNET_METAL_PGO=generate GARNET_OPT_BASELINE=1)
grep -Fq 'PGO_MODE=off' <<< "$out"
out=$(native_mode=debug native_dry GARNET_METAL_PGO=generate)
grep -Fq 'PGO_MODE=off' <<< "$out"
native_pgo="$work/native-pgo"
mkdir -p "$native_pgo"
if native_dry GARNET_METAL_PGO=use GARNET_METAL_PGO_DIR="$native_pgo" >"$work/err" 2>&1; then
    echo "FAIL: GARNET_METAL_PGO=use without native-metal.profdata unexpectedly succeeded" >&2
    exit 1
fi
printf 'stub\n' > "$native_pgo/native-metal.profdata"
out=$(native_dry GARNET_METAL_PGO=use GARNET_METAL_PGO_DIR="$native_pgo")
grep -Fq -- "-fprofile-use=$native_pgo/native-metal.profdata" <<< "$out"

# 22. A trained profile is refused once the compiler, runtime or Mesa sources change
(
    . "$repo/tools/rdna4/pgo-common.sh"
    src="$work/pgo-src"
    mkdir -p "$src/bin" "$src/repo/src/garnet-metal/native" "$src/repo/src/garnet-metal/core" "$src/nm/air/compiler" "$src/nm/amd/compiler" "$src/mesa"
    printf '#!/bin/sh\necho "clang version ${FAKE_CLANG:-1}"\n' > "$src/bin/clang++"
    chmod 755 "$src/bin/clang++"
    PATH="$src/bin:$PATH"
    printf 'int a;\n' | tee "$src/repo/src/garnet-metal/native/a.mm" "$src/nm/amd/compiler/b.cpp" > "$src/mesa/c.c"
    git -C "$src/mesa" init -q
    git -C "$src/mesa" add c.c
    git -C "$src/mesa" -c user.name=t -c user.email=t@example.invalid commit -qm c
    check() { garnet_pgo_verify_identity "$native_pgo" "$src/repo" "$src/mesa" "$src/nm" 2>/dev/null; }
    refused() { if check; then echo "FAIL: stale profile accepted after changing $1" >&2; exit 1; fi; }
    refused "nothing (no identity file)"
    garnet_pgo_identity "$src/repo" "$src/mesa" "$src/nm" > "$native_pgo/native-metal.identity"
    check || { echo "FAIL: matching profile refused" >&2; exit 1; }
    FAKE_CLANG=2 refused "clang"
    for f in repo/src/garnet-metal/native/a.mm nm/amd/compiler/b.cpp mesa/c.c; do
        cp "$src/$f" "$src/saved"
        printf 'int b;\n' >> "$src/$f"
        refused "$f"
        cp "$src/saved" "$src/$f"
    done
    check || { echo "FAIL: profile refused after restoring the sources" >&2; exit 1; }

    # The profile with few counts is weighted up to the total of the other.
    printf '#!/bin/sh\n[ "$1" = show ] && { [ "$3" = big ] && echo "Total count: 1000" || echo "Total count: 10"; exit 0; }\necho "$@"\n' > "$src/bin/profdata"
    chmod 755 "$src/bin/profdata"
    [ "$(garnet_pgo_merge_balanced profdata big small out)" = 'merge -o out -weighted-input=1,big -weighted-input=100,small' ]
)

printf 'BUILD_OPT_FLAGS_TEST PASS (22 cases)\n'
