# tools/rdna4

Native payload build, verification, installation, and recovery scripts for x86_64 macOS 26.x (`25G332` verified baseline). Every script name, flag, and path below matches the active tree in `tools/rdna4/`.

## Deployment modes

Full SIP (`0x00000000`) BootKC mode (`--mode bootkc`) is the primary recommended installation path. In BootKC mode, `install-native.sh` installs late-binding `Garnet.kext` (embedding dual-chip Navi 48 + Navi 44 firmware by default) and `GarnetAccel.kext` from `optional/bootkc/` into `EFI/OC/Kexts/`, leaves `/Library/Extensions/` untouched with zero AuxKC writes, and places `GarnetMetal.bundle` and `GarnetVADriver.bundle` in `/Library/GPUBundles/`. When built with the explicit development switch `GARNET_BOOTKC_EXTERNAL_FW=1`, `install-native.sh` additionally stages SHA-256 verified blobs from `firmware/` into `/Library/Application Support/Garnet/firmware/`.

AuxKC mode (`--mode auxkc`, the script's legacy CLI default when `--mode` is omitted, `SIP 0x0003` with SSV sealed) installs embedded-firmware `Garnet.kext` and `GarnetAccel.kext` into `/Library/Extensions/` and adds both to the Auxiliary Kernel Collection without a `Lilu.kext` dependency while preserving foreign AuxKC extensions.

## Scripts

### Core payload and dependency builders

- `fetch-deps.sh OUT_DIR`: fetches the `MESA_COMMIT` and `M2V_COMMIT` pins from [`deps/deps.lock`](../../deps/deps.lock) into `OUT_DIR/mesa` and `OUT_DIR/metal2vulkan`, outside the Garnet checkout. Existing checkouts must match the pins and be clean. `GARNET_MESA_FETCH_URL` and `GARNET_M2V_FETCH_URL` can point to local mirrors.
- `dep-common.sh`: shared shell helper sourced by `fetch-deps.sh`, `build-radv.sh`, `build-m2vrt.sh`, `radv-guard.sh`, and `m2vrt-guard.sh`. Loads `deps/deps.lock`, validates checkout paths outside the repo, and rejects retired `RDNA4_*` dependency variables.
- `opt-metrics.sh`: shared Bash 3.2/zsh helper sourced by userspace build scripts (`build-radv.sh`, `build-m2vrt.sh`, `build-native-tools.sh`, and `src/garnet-metal/build.sh`) to apply `x86-64-v3` and ThinLTO defaults or `GARNET_OPT_BASELINE=1` overrides.
- `build-radv.sh [MESA_SRC] OUT_DIR` and `build-m2vrt.sh [M2V_SRC] OUT_DIR`: build the x86_64 `libvulkan_radeon.dylib` and `libgarnet_m2vrt.dylib` dylibs from `GARNET_MESA_SRC` and `GARNET_M2V_SRC` (or the given paths), writing a `.garnet-rev` sidecar for each. `GARNET_ALLOW_UNPINNED_DEPS=1` permits a different revision or dirty checkout for local testing and records the actual revision and dirty bit.
- `train-pgo-m2vrt.sh [--profdata-only] [--dry-run] [M2V_SRC] OUT_DIR [CORPUS_DIR]`: offline zero-GPU PGO training driver for `libgarnet_m2vrt.dylib` using rustc's sysroot `llvm-profdata`; generated `.profraw` and `.profdata` stay under `OUT_DIR`.
- `train-pgo-native-metal.sh [--dry-run] OUT_DIR`: trains the Clang profile of the native `GarnetMetal.bundle` on a Mac with an RDNA 4 GPU, without installing anything. `build-all.sh` runs it when `RDNA4_RELEASE=1`. To train once and build several times from the same sources, set `GARNET_METAL_PGO_DIR=OUT_DIR`; a profile of other sources or another clang is refused. `GARNET_ALLOW_NO_PGO=1` builds a release without it.
- `pgo-common.sh`: shared PGO flags, profile identity check and weighted merge, sourced by the script above, `build-nir-aco.sh`, `build-native-metal.sh` and `build-all.sh`.
- `radv-guard.sh` and `m2vrt-guard.sh`: verify dylib exports (requiring pure `gm2vrt_*` ABI v2 symbols and rejecting any retired `garnetx_*` exports) and `.garnet-rev` sidecars against `deps/deps.lock`. `GARNET_ALLOW_STALE_RADV=1` and `GARNET_ALLOW_STALE_M2VRT=1` / `GARNET_ALLOW_STALE_XLATE=1` skip freshness checks only; unpinned or dirty builds still require the matching opt-in.
- `check-dep-abi.py`: compares the native `'GRNT'` ABI and translator declarations against both fork checkouts.
- `check-objc-direct.py`: offline static guard verifying that `GM_OBJC_DIRECT` / `objc_direct` methods never appear inside `@protocol` declarations or match `@selector(...)` / `sel_registerName` / `NSSelectorFromString` lookups.
- `check-objc-selectors.py`: offline static completeness check verifying that unguarded Garnet-internal Objective-C selectors declared or called in `src/garnet-metal/` have matching `@implementation` definitions.
- `build_identity.py`: enforces standalone `Garnet`/`GarnetAccel` bundle identities (rejecting any `Lilu` dependency or retired pre-Garnet token), deterministic local source snapshots, release payload verification, and the `garnet-delivery-v1` manifest contract. Uses only Python's standard library and local Git.
- `build-all.sh OUT_DIR`: builds one matched, signed standalone Garnet payload (`OUT_DIR/payload`, outside the repo). Requires `MKSDK`, `GARNET_LAYOUT_OUT`, and `GARNET_KC_WORK` (holding target `kc/` and carved `kexts/`), plus `GARNET_RADV_LIB` or `GARNET_MESA_SRC`, `GARNET_XLATE_LIB` or `GARNET_M2V_SRC`, and `RDNA4_VK_INC` (default `-I$GARNET_MESA_SRC/include`). `CHIPS` defaults to `navi44` and accepts `navi44`, `navi48`, or unified `'navi48 navi44'` (`RDNA4_RELEASE=1` maps those to `TARGET_SILICON` `navi44`, `navi48`, or `rdna4` and implies `RDNA4_BUILD_PCIBARCOMPAT=1`). Set `GARNET_BUILD_BOOTKC=1` with `GARNET_SIGN_CA_DIR` to build Full SIP BootKC late-bind kexts (`GARNET_BOOTKC_LATEBIND=1`, `GARNET_EMBED_FW=1`, dual-chip `CHIPS="navi48 navi44"`) under `optional/bootkc/`. Set `GARNET_BOOTKC_EXTERNAL_FW=1` (default `0`, dev switch) to revert BootKC to `GARNET_EMBED_FW=0` and stage SHA-256 verified blobs under `firmware/`. Default-ON payload component switches are `GARNET_BUILD_MEDIA_EXT=1` (stages sibling `OUT_DIR/GarnetVideoDecoder.appex` whenever `RDNA4_RELEASE=1` or `src/garnet-media-ext/Makefile` and Vulkan headers are present), `GARNET_BUILD_DISPLAY_AUDIO=1`, `GARNET_BUILD_AFMF=1`, and `GARNET_BUILD_GARNETCTL=1` (set any to `=0` to skip). Optional inputs include `GARNET_VT_LIB` (auto-built under `RDNA4_RELEASE=1` or `GARNET_BUILD_VT=1` unless `GARNET_BUILD_VT=0`), `GARNET_FFX_SDK` + `GARNET_FSR3_SHADERS` (built-in FSR 3.1.6 recorded as `BUILD_METAL_FSR3=builtin-hlsl`), `RDNA4_RECOVER_EFI`, `GARNET_SIGN_CA_DIR`, and `GARNET_AMFIANCHOR_KEXT`. A non-empty source `spvcache` with paired `.spv`/`.meta.json` files is mandatory, and the extracted bundle must contain the same counts. Writes `MANIFEST.txt`, `LOCAL-SOURCE-MANIFEST.txt`, and `SHA256SUMS`, and never installs or loads anything.
- `build-native-tools.sh OUT_DIR`: builds the signed x86_64 userspace tools (`native-bundle-check`, `mtlprobe-direct`, `garnettest`, `coreml-check`) without writing into the repo. Set `GARNET_SIGN_CA_DIR` to CA-sign the built tools with `sign-with-anchor.sh`.
- `build-release-dmg.sh <release_payload_dir> <out_dir> [version] [media_ext_appex]`: packages `Garnet.app` (embedding `GarnetVideoDecoder.appex` under `Contents/PlugIns/` when present), `garnetctl`, and the verified release payload into a compressed macOS `.dmg` and companion `.zip`. Supports `GARNET_DMG_FORMAT` (`ULMO`, `ULFO`, `UDZO`) and CA signing via `SIGN=1 GARNET_SIGN_CA_DIR=...`.
- `build-vulkan-loader.sh [VULKAN_LOADER_SRC] OUT_DIR`: builds thin x86_64 Khronos `libvulkan.1.dylib` from the `deps/deps.lock` pin and generates the Mach-O re-export bridge `libMoltenVK.dylib` (`--bridge-only LIBVULKAN_DYLIB OUT_DIR` rebuilds only the bridge).
- `build-clspv.sh [CLSPV_SRC] OUT_DIR`: builds the thin x86_64 `clspv` OpenCL C compiler from the `deps/deps.lock` pins with `third-party/clspv/undo-instcombine-byte-offset.patch` applied. The `.garnet-rev` file names the patch, so `build-all.sh` refuses a prebuilt `GARNET_CLSPV_BIN` made without it (`GARNET_ALLOW_STALE_CLSPV=1` overrides). `build-all.sh` builds it when `RDNA4_RELEASE=1` or `GARNET_BUILD_CLSPV=1`.
- `build-zink-gl.sh`: builds thin x86_64 macOS OpenGL 4.6 / GLES 3.2 Zink runtime libraries and `garnet-gl-test` against Mesa and pinned GLFW (`optional/gl/`).
- `build-wine-wgl-zink.sh`: MinGW-w64 x86_64 cross-build and PE32+ verification script for Windows Mesa WGL Zink (`opengl32.dll` and `libgallium_wgl.dll`, staged under `optional/gl/win64/` for Wine and CrossOver bottles).
- `curate-ws-spvcache.sh`: maintainer curation helper for pairing `.spv` payloads with tracked `.meta.json` sidecars under `src/garnet-metal/spvcache/`.

### Installation, signing, and recovery

- `deploy-common.sh`: Bash 3.2 library sourced by `install-native.sh` and `uninstall-native.sh` (never run directly). Defines standalone Garnet bundle identities (`GARNET_BUNDLE=Garnet.kext` / `org.garnet.driver`, `ACCEL_BUNDLE=GarnetAccel.kext` / `org.garnet.accel`, `METAL_BUNDLE=GarnetMetal.bundle` / `org.garnet.metal`), `DELIVERY_MANIFEST_FORMAT=garnet-delivery-v1`, `RDNA4_ARGS_BASE` (empty because production Garnet features — including `garnet-vrr`, `garnet-pat-wc`, `garnet-pcie-atomic`, `garnet-jpeg`, `garnet-mst`, `garnet-dmcub-fw`, `garnet-multi-display`, and `garnet-mes-umq` — default ON in the kexts with `=0` kill-switches, while `garnet-subvp` and `garnet-gfxoff` remain opt-in), `RDNA4_ARGS_NATIVE` (`amfi=0x80` for ad-hoc payloads; omitted under `AMFIAnchor`), `RDNA4_ARGS_VM` (`garnet-stage=0`), `LEGACY_DAEMONS`, `AUX_OURS`, and `rebuild_aux`.
- `install-native.sh [--check] [--mode auxkc|bootkc] [--vm-load-only] [--reset-boot-args] ESP_MOUNT`: installs a matched `build-all.sh` payload. `--check` prints `PREFLIGHT PASS`, `BOOT_ARGS`, `LEGACY_BOOT_ARGS_DROPPED`, and `LEGACY_REMOVE` lines without modifying the host. With `--mode bootkc` (recommended), late-bind kexts from `optional/bootkc/` install into `EFI/OC/Kexts/`, externalized firmware from `firmware/` installs into `/Library/Application Support/Garnet/firmware/`, `csr-active-config` is set to `AAAAAA==` (`0x00000000`), and no AuxKC is touched. With `--mode auxkc`, `Garnet.kext` and `GarnetAccel.kext` install into `/Library/Extensions/` and join the AuxKC (`csr-active-config` `AwAAAA==` = `0x0003`) while any retired ESP `Garnet.kext` is removed and foreign AuxKC extensions stay intact. In both modes, the installer deploys `/Library/GPUBundles/GarnetMetal.bundle`, `garnettest`, optional `GarnetVADriver.bundle`, `GarnetDisplayAudio.driver`, and `optional/gl/`, refuses to overwrite mismatched same-name bundles, backs up and retires legacy `RDNA4*`/`Navi48*` and `com.garnet.native-translate` daemon artifacts, and keeps `boot-args` and `csr-active-config` in `NVRAM.Delete`. `--vm-load-only` is preflight-only in a VM and refuses bare metal. A `GarnetMetal.bundle` built without `RDNA4_RELEASE=1` is refused unless `GARNET_ALLOW_DEV_BUNDLE=1` is set; release payload verification and the app installer apply the same rule.
- `uninstall-native.sh [--check] [--legacy-only] ESP_MOUNT`: backs up and removes the Garnet install into `/Library/Application Support/Garnet/backups/uninstall.*`, cleaning `/Library/Extensions/Garnet*.kext` and ESP `Garnet*.kext` entries while preserving foreign extensions. `--legacy-only` removes retired `Navi48*`/`RDNA4*` artifacts and migrates legacy boot-args to `garnet-*` without removing Garnet.
- `make-signing-ca.sh CA_DIR [CN_PREFIX]`: creates an out-of-repo local code-signing CA (`GARNET_SIGN_CA_DIR`) for `AMFIAnchor` signing.
- `make_anchor_injector.py`: builds and validates codeless Schema-1 `GarnetAnchorInjector.kext` (`org.garnet.code-signing`) containing only the public CA SPKI and 20-byte SKID (rejecting any private key material).
- `sign-with-anchor.sh [--entitlements PLIST] CA_DIR TARGET_PATH`: signs Mach-O binaries, `.bundle`, or `.appex` trees with the local CA via `rcodesign`.
- `recover-uninstall.sh` and `com.garnet.recovery.plist`: boot recovery LaunchDaemon triggered by `GarnetRecover.efi` option `[2] Safe Boot & Uninstall Garnet` via UEFI NVRAM. Clears recovery keys first, consumes `GarnetRecoverEspStatus` to log `esp_modified=yes|no`, uninstalls Garnet, writes `/Library/Logs/Garnet/recovery-complete.txt`, and leaves the desktop in safe mode without auto-rebooting. On normal boots it syncs `proc:` entries from `app-denylist.txt` (or `default-app-denylist.txt`) into the kernel via `garnettest` and disarms `GarnetBootWatchdog` only after `org.garnet.driver`, direct-PCI `org.garnet.accel` (`Garnet,BootState` in `ARMED` or `READY_HEADLESS`), and `WindowServer` remain healthy for 15 seconds. `Garnet.kext` arms `GarnetBootWatchdog` before touching GPU hardware; two incomplete boots auto-park the third boot until cleared with `garnetctl watchdog reset` or bypassed via `garnet-watchdog=0`.

### Diagnostics, runtime wrappers, and benchmarks

- `radv-app.sh [--icd PATH] [--print-env] [--no-dyld] [--] COMMAND [ARGS...]`: launches an application with Garnet's Vulkan ICD environment variables (`VK_DRIVER_FILES`, `VK_ICD_FILENAMES`, and loader path).
- `collect-installed.sh`: read-only Bash 3.2 collector capturing installed kext, bundle, IORegistry, and log state (works before Aqua login).
- `collect-app-diagnostics.sh [OUT_DIR]`: macOS-only collector archiving the last 60 minutes of unified logs (`Discord`, `Spotlight`, `Weather`, `coreaudiod`, `ReportCrash`, `GarnetMetal`, and kernel `Garnet:` messages), recent crash reports, and installed payload metadata into a `.tar.gz` archive on the Desktop or in `OUT_DIR`.
- `bootkc-sip-experiment.sh`: read-only preflight and live verification helper for SIP `0x0003` AuxKC and Full SIP `0x00000000` BootKC setups (Bash 3.2 compatible; never modifies the ESP or loads kexts).
- `bench-perf.sh` and `bench-compute.sh`: serialized remote-target orchestrators for multi-refresh display/SMU power baselines and RDNA 4 compute benchmarks, running in isolated target scratch directories and restoring display refresh and compute profile state on exit.
- `garnetctl verify [--vm-load-only]` (installed with `Garnet.app`): runs `native-bundle-check`, verifies IORegistry boot state (`Garnet,BootState`, direct-PCI `GarnetAccelerator`, `GarnetAGDC`, `Garnet,DisplayActive`), and executes `mtlprobe-direct selfcheck` (`compute`, `quad`, `sysdraw`, `windowserver-lut`) in one process.

## Payload layout (`build-all.sh` output)

Standard payload contents under `OUT_DIR/payload/`:

`Garnet.kext`, `GarnetAccel.kext`, `GarnetMetal.bundle.tar`, `native-bundle-check`, `mtlprobe-direct`, `garnettest`, `install-native.sh`, `uninstall-native.sh`, `deploy-common.sh`, `collect-installed.sh`, `recover-uninstall.sh`, `com.garnet.recovery.plist`, optional `optional/GarnetRecover.efi`, `optional/GarnetAnchorInjector.kext`, `optional/GarnetDisplayAudio.driver`, `optional/GarnetVADriver.bundle`, `optional/bootkc/`, `optional/gl/`, `optional/opencl/`, `optional/afmf/`, and `firmware/` (BootKC externalized firmware plus `manifest.sha256`), plus sibling `OUT_DIR/GarnetVideoDecoder.appex` (embedded into `Garnet.app/Contents/PlugIns/` by `build-release-dmg.sh`), `LOCAL-SOURCE-MANIFEST.txt`, `MANIFEST.txt`, and `SHA256SUMS`.

`GarnetMetal.bundle` carries `libvulkan_radeon.dylib`, `libgarnet_m2vrt.dylib`, and (when supplied via `GARNET_VT_LIB` or built automatically) `Contents/MacOS/libgarnetvt.dylib`. The default dev build (`RDNA4_RELEASE=0`) omits the Vulkan loader, `vulkaninfo`, and ICD JSON manifest.

### Release payload layout (`RDNA4_RELEASE=1 build-all.sh OUT_DIR`)

Release mode adds provenance and layout-variant selection assets while covering 100% of payload files in `SHA256SUMS` (enforced by `build_identity.py verify-release-payload`):

- `Garnet.kext` (embedded firmware for `CHIPS=navi44`, `CHIPS=navi48`, or unified `CHIPS="navi48 navi44"`) plus `LICENSE.amdgpu`.
- `GarnetMetal.bundle.tar` (bundles `Contents/MacOS/libgarnetvt.dylib` automatically when Vulkan headers are available unless `GARNET_BUILD_VT=0` is set, plus optional built-in FSR 3.1.6 when `GARNET_FFX_SDK` and `GARNET_FSR3_SHADERS` are set).
- `variants/index.json` (`garnet-accel-variants-v2`, `metalAbi: 4` minimum floor, 15-class `IOAcceleratorFamily2` fingerprints), top-level `layout-fingerprint.json`, and `variants/<shortId>/{GarnetAccel.kext,layout-fingerprint.json}`.
- `optional/bootkc/{Garnet.kext,GarnetAccel.kext}` when `GARNET_BUILD_BOOTKC=1` is set (Full SIP `0x00000000` BootKC late-bind kexts with embedded dual-chip firmware; plus `firmware/{*.bin,manifest.sha256}` only when `GARNET_BOOTKC_EXTERNAL_FW=1`).
- `optional/GarnetPCIBarCompat.kext` (installed into OpenCore `EFI/OC/Kexts/` for Full-BAR `8 / 16 / 32 GiB` VRAM apertures).
- `optional/GarnetDisplayAudio.driver` (DP/HDMI CoreAudio HAL plug-in).
- `optional/GarnetVADriver.bundle` (legacy AppleGVA H.264/HEVC bridge, default ON unless `garnet-gva=0`).
- `optional/gl/` (optional Zink OpenGL-on-Vulkan runtime libraries, `garnet-gl-test`, and optional `win64/` Wine WGL DLLs).
- `optional/opencl/` (OpenCL 3.0 ICD and its `clspv` compiler, installed as `/Library/Application Support/Garnet/bin/clspv`) and `optional/afmf/` (Vulkan AFMF layer).
- `optional/vulkan/radeon_icd.x86_64.json` and `optional/vulkan/radv-app.sh` (optional, default OFF).
- Sibling `OUT_DIR/GarnetVideoDecoder.appex` (system-wide AV1/VP9 MediaExtension embedded into `Garnet.app`).
- `default-app-denylist.txt` (template initialized to `/Library/Application Support/Garnet/native/app-denylist.txt`).
- `MANIFEST.txt` fields `RELEASE_MODE=1`, `TARGET_SILICON` (`navi44`, `navi48`, or `rdna4`), `TARGET_PCI_IDS` (`1002:7590`, `1002:7550,1002:7551`, or `1002:7590,1002:7550,1002:7551`), `DEFAULT_LAYOUT_ID=<sha256>`, and `AMD_FIRMWARE_LICENSE=LICENSE.amdgpu`.

## CoreML validation

`build-native-tools.sh` also produces `coreml-check`. It compiles
`tools/rdna4/models/coreml-conv.mlmodel` at runtime and runs the same two-layer
convolution under `.cpuOnly`, `.cpuAndGPU`, and `.all`, comparing every round
with the CPU result (max absolute difference `5e-3`, matching top-1):

```sh
coreml-check tools/rdna4/models/coreml-conv.mlmodel --rounds 20
```

Run it once in the default configuration and once with `GARNET_METAL4=1` in the
environment. The first line reports the Metal device name and whether Metal 4
was requested; the command fails on a shape, non-finite value, or numeric
mismatch, and on a top-1 mismatch when the CPU result has a decisive margin.
`COREML_CHECK_CHANNELS` overrides the input channel count for diagnostic models.
`tools/rdna4/models/make-conv-model.py` regenerates the fixture and prints its
SHA-256; it needs `coremltools` and is not part of the build.

## Build identity and recovery tests

Offline tests under `tools/rdna4/tests/` (including `build-identity-test.py`, `anchor-injector-test.py`, `check-dep-abi-test.py`, `check-objc-direct-test.py`, `check-objc-selectors-test.py`, `fetch-deps-test.sh`, `install-native-test.sh`, `recover-uninstall-test.sh`, `collect-installed-test.sh`, `radv-app-test.sh`, `radv-guard-test.sh`, `m2vrt-guard-test.sh`, `build-opt-flags-test.sh`, `bench-compute-test.sh`, and `wine-wgl-zink-test.sh`) use local Git, plist, CA, and object fixtures to verify bundle identity rules, `Lilu`-dependency and legacy-token rejection, `GarnetAnchorInjector.kext` generation, recovery uninstall behavior, ESP status reporting, watchdog disarm/preserve behavior, and the `garnet-delivery-v1` manifest contract without building or loading a kext.

## Safety

- Installers require root, a supported x86_64 macOS 15.x or 26.x build, and a verified payload (`shasum -a 256 -c SHA256SUMS`). They modify the ESP `config.plist` only after copying `config-before.plist` into the backup directory and roll back EFI, AuxKC, and file changes on failure.
- Never run actual installation inside a VM; use `--check` or `--vm-load-only` (`--vm-load-only` refuses bare metal). Reboot after installation because the installer never loads a kext live.
