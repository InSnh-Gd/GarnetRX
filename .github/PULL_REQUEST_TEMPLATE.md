## Summary

<!-- Describe what changed and why. Reference related issues with `Fixes #...` or `Refs #...`. -->

## Target Branch

- [ ] Target branch is `cutting-edge` (next-gen pure-native `0.4.0-alpha` features/compiler work), `main` (`0.3.0` release stabilization/fixes/docs), OR `stable` (verified `0.2.x` maintenance hotfix only)

## Verification Checklist

### Linux CI (offline host suites & static gates)
- [ ] `python3 tools/ci/check-all.py --ci-fast` passes (version SSOT, public hygiene, `objc_direct`, YAML syntax, tool tests)
- [ ] Affected Linux Clang ASan+UBSan suites pass (`src/garnet/tests`, `src/garnet-accel/tests`, `src/garnet-metal/tests`, `src/garnet-fx/tests`, `src/garnet-afmf`, `src/garnet-pci-compat`, `src/garnet-vt/tests`, `src/garnet-va-gva/tests`, `src/garnet-gl`, `tools/rdna4/tests`)

### macOS CI (cross-build & binary gates)
- [ ] macOS `x86_64` build succeeds (`GarnetCoreTests`, `GarnetMetal` compilation sanity, kext symbol/FP/stack gates as applicable)

### Physical Hardware Sign-off
- [ ] Hardware status explicitly stated below:
  - **Tested SKU(s) & macOS build**: `N/A (offline only — pending hardware sign-off)` / `<GPU SKU + sw_vers build>`
  - **Install mode**: `AuxKC` / `BootKC Full SIP` / `N/A`

### ABI, Version, and Dependency Impact
- [ ] Checked whether `VERSION.json`, `deps/deps.lock`, `GarnetNativeABI.h`, `GarnetMetalOps.h`, `GarnetDisplayOps.h`, `garnet_m2vrt.h`, `garnet_m2vrt_bind.h`, or `sdk/include/` changed
- [ ] If shared ops headers (`GarnetMetalOps.h` / `GarnetDisplayOps.h`) changed, both `src/garnet/src/` and `src/garnet-accel/src/` copies are byte-identical
- [ ] Backward compatibility and rollback impact explained (if ABI or installer behavior changed)

### Public Repository Hygiene
- [ ] Zero private host paths, usernames, LAN IPs, machine/ESP UUIDs, or unreferenced local paths
- [ ] No unrelated edits, generated build outputs, firmware binaries, or non-permissive code copied into the repository
