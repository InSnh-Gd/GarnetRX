# Building the Garnet driver stack

> [!WARNING]
> `Garnet.kext` writes GPU registers directly (PCIe BARs, PSP, SMU, RLC, SDMA, CP, MES, and the DCN display engine). An incompatible build, GPU, or macOS version can freeze or restart the machine or corrupt display output. Run builds only on a dedicated, recoverable test machine at your own risk; see [LICENSE](LICENSE).

## Prerequisites

Building a full signed payload requires a macOS host with Xcode Command Line Tools (`clang`, `make`, `codesign`, `python3`). Kernel-only cross-builds also work on a Linux host with `clang`, `llvm-nm`, `MacKernelSDK`, and a `cctools-port` `ld64` linker that implements `-kext`.

Point `MKSDK` at a local checkout of `MacKernelSDK` pinned at `05094e5e88cec7caedbfb35e8449ed0db94bf95b` (not vendored here). `Garnet.kext` and `GarnetAccel.kext` have no `Lilu.kext` or external display-plugin dependency.

AMD firmware blobs come from `linux-firmware` (not tracked in git; distributed under AMD's firmware license):

```sh
git clone https://gitlab.com/kernel-firmware/linux-firmware.git
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
```

`fetch-firmware.sh` copies local files into `src/garnet/firmware/`, which Git ignores. Each chip needs ten blobs plus one shared display image, and the build also picks up the shared VCN image when present:

```text
Navi 44 (RX 9060 XT / RX 9060; CHIPS=navi44):
gc_12_0_0_imu.bin  gc_12_0_0_me.bin  gc_12_0_0_mec.bin  gc_12_0_0_pfp.bin
gc_12_0_0_rlc.bin  gc_12_0_0_uni_mes.bin
psp_14_0_2_sos.bin  psp_14_0_2_ta.bin
sdma_7_0_0.bin  smu_14_0_2.bin

Navi 48 (RX 9070 XT / RX 9070 / RX 9070 GRE / non-kicker AI PRO R9700; CHIPS=navi48):
gc_12_0_1_imu.bin  gc_12_0_1_me.bin  gc_12_0_1_mec.bin  gc_12_0_1_pfp.bin
gc_12_0_1_rlc.bin  gc_12_0_1_uni_mes.bin
psp_14_0_3_sos.bin  psp_14_0_3_ta.bin
sdma_7_0_1.bin  smu_14_0_3.bin

Shared (required for either build):
dcn_4_0_1_dmcub.bin

Shared (optional for graphics-only builds):
vcn_5_0_0.bin
```

`make` includes both chips by default (`CHIPS="navi48 navi44"`). Setting `CHIPS=navi44` builds a kext with Navi 44 support only, stubbing out unsupported chips so they are refused at probe time. The Makefile stops with a list if any required blob is missing, and `fetch-firmware.sh` checks SHA-256 digests against the tested revision: a blob that differs is removed and the script fails, unless `GARNET_ALLOW_FIRMWARE_DRIFT=1` is set. Both embedded and externalized firmware manifests carry `dcn_4_0_1_dmcub.bin`; VBIOS remains in control of DMUB by default, and `garnet-dmcub-fw=1` enables the fail-closed VBIOS-to-DAL DMUB firmware handoff.

## Full SIP BootKC builds vs AuxKC builds

Garnet supports two kernel deployment modes:

- Full SIP (`0x00000000`) BootKC mode is the primary recommended mode. Build `Garnet.kext` with `GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=0` and `GarnetAccel.kext` with `GARNET_BOOTKC_LATEBIND=1`:

  ```sh
  make -C src/garnet all CHIPS="navi48 navi44" MKSDK=/path/to/MacKernelSDK \
    GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=0 BUILD=/tmp/garnet-bootkc
  make -C src/garnet-accel all MKSDK=/path/to/MacKernelSDK \
    GARNET_LAYOUT_OUT=/path/to/layout GARNET_KC_WORK=/path/to/kc-work \
    GARNET_BOOTKC_LATEBIND=1 BUILD=/tmp/garnet-accel-bootkc
  ```

  Setting `GARNET_EMBED_FW=0` removes the ~8 to 12 MiB of embedded firmware blobs from `Garnet.kext` and writes `$(BUILD)/firmware/manifest.sha256` so the installer can stage SHA-256 verified blobs under `/Library/Application Support/Garnet/firmware/`. Both kexts load directly from OpenCore `EFI/OC/Kexts/` with zero `/Library/Extensions` entries and late-bind `IOGraphicsFamily`, `IODisplayWrangler`, and `IOAcceleratorFamily2` at boot.

- AuxKC mode (`SIP 0x0003`) embeds firmware into `Garnet.kext` (`GARNET_EMBED_FW=1`, the Makefile default) and builds `GarnetAccel.kext` against the target kernel collection for `/Library/Extensions`:

  ```sh
  make -C src/garnet all CHIPS=navi44 MKSDK=/path/to/MacKernelSDK
  make -C src/garnet-accel all MKSDK=/path/to/MacKernelSDK \
    GARNET_LAYOUT_OUT=/path/to/layout GARNET_KC_WORK=/path/to/kc-work
  ```

On macOS, `src/garnet/build/Garnet.kext` is an `x86_64`, ad-hoc signed kext targeting the macOS 11 minimum ABI. Verify the output with:

```sh
dwarfdump --uuid src/garnet/build/Garnet.kext/Contents/MacOS/Garnet
nm -u -arch x86_64 src/garnet/build/Garnet.kext/Contents/MacOS/Garnet
```

Only kernel, IOKit, and KPI symbols should appear as undefined imports.

## Linux kernel-only cross-build

`Garnet.kext` can also be cross-compiled on Linux with `clang`, `MacKernelSDK`, `llvm-nm`, and a `cctools-port` `ld64` linker supporting `-kext`:

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /usr/lib/firmware
make -C src/garnet all CHIPS=navi44 BUILD=/tmp/garnet-build \
  MKSDK=/absolute/path/to/MacKernelSDK \
  KEXT_LD=/absolute/path/to/x86_64-apple-darwin-ld
```

Linux defaults to `SIGN=0` (unsigned kext for OpenCore injection or offline inspection); macOS defaults to `SIGN=1` and runs `codesign`. Recent `MacKernelSDK` snapshots provide `libkmod`, and `libkmodc++` links automatically when present. Userspace components (`GarnetMetal.bundle`, `Garnet.app`, `libvulkan_radeon.dylib`) require a macOS SDK and are not built by this kernel-only target.

Do not substitute `ld64.lld`: LLVM's `ld64.lld` ignores `-kext` and emits an executable instead of a `KEXTBUNDLE`. Verify the output with `file` or `llvm-objdump --macho --private-header`.

## Companion userspace targets

Beyond `Garnet.kext`, `GarnetAccel.kext`, and `GarnetMetal.bundle` (`src/garnet-metal/build.sh`), the repository builds six standalone companion targets on macOS (most also expose offline host tests on Linux):

| Target | Directory | Build command (macOS) | Notes |
| --- | --- | --- | --- |
| `GarnetDisplayAudio.driver` | `src/garnet-display-audio` | `make -C src/garnet-display-audio bundle` | CoreAudio HAL plug-in for DP/HDMI audio; offline tests via `make -C src/garnet-display-audio host-test`. |
| `GarnetVideoDecoder.appex` | `src/garnet-media-ext` | `make -C src/garnet-media-ext all VK_INCLUDE=... RADV_LIB=...` | System-wide AV1/VP9 MediaExtension decoder embedded in `Garnet.app/Contents/PlugIns/`. |
| `GarnetVADriver.bundle` | `src/garnet-va-gva` | `make -C src/garnet-va-gva all VK_INCLUDE=... RADV_LIB=...` | Legacy AppleGVA H.264/HEVC decode bridge installed into `/Library/GPUBundles/`. |
| `GarnetGL` (Zink) | `src/garnet-gl` / `tools/rdna4` | `bash tools/rdna4/build-zink-gl.sh` | OpenGL 4.6 / GLES 3.2 runtime via Mesa Zink and GLFW; denylist and bridge unit tests via `make -C src/garnet-gl test`. |
| `libgarnetopencl.dylib` | `src/garnet-opencl` | `make -C src/garnet-opencl lib VK_INCLUDE=...` | Standalone OpenCL 3.0 ICD over RADV Vulkan 1.4 (`garnet.icd`). |
| `clspv` | `tools/rdna4` | `bash tools/rdna4/build-clspv.sh` | OpenCL C compiler that `libgarnetopencl.dylib` runs; a full LLVM build from pinned sources plus `third-party/clspv/*.patch`. |
| `libgarnet_afmf_layer.dylib` | `src/garnet-afmf` | `make -C src/garnet-afmf all` | Opt-in Vulkan 1.4 optical-flow frame-generation layer (`garnet_afmf_layer.json`). |

## Generated files and build directories

- `src/garnet/firmware/*.bin` is gitignored. Generated firmware C sources and objects land under `$(BUILD)/firmware/` (`FW_GEN := $(BUILD)/firmware`), keeping `src/` clean.
- Override `BUILD=` for candidate or experiment builds instead of reusing `src/garnet/build`.
- Build outputs (`build/`, `build-*/`, `*.kext/`, `*.o`, `*.log`, `runs/`) are gitignored; do not commit generated artifacts.
- `src/garnet-accel/tests/Makefile` honors `BUILD` and `TMPDIR` (defaulting to `${TMPDIR:-/tmp}/garnet-accel-tests`).

## Runtime shader cache and ABI notes

On `main` (`0.3.x`), the Metal stack (`GarnetMetal.bundle` in `src/garnet-metal/` over Mesa RADV) translates Metal AIR to SPIR-V in-process through `libgarnet_m2vrt.dylib` ABI v2 (`GM2VRT_ABI_VERSION == 2`) without Apple shader-substitution caches (the retired `libgarnetxlate.dylib` path was removed in `0.3.0`). On `cutting-edge` (`0.4.0-alpha`), the direct native track compiles AIR directly through `MarklarLabs/NativeMetal-AMD` (`AIR -> NIR -> ACO -> PM4`) without runtime SPIR-V. Compiled compute test shaders remain in `src/garnet/shaders/`.

## Rebuilding matching components together

All layers share the standalone Garnet identity (`Garnet` / `org.garnet.driver`, `GarnetAccel` / `org.garnet.accel`, `GarnetMetal` / `org.garnet.metal`, `libgarnet_m2vrt.dylib`, `garnettest`, and `garnet-*` boot arguments). Rebuild kernel and userspace components together whenever ABI headers or layouts change. Chip selectors remain `navi44` and `navi48`.

## Full matched payload (`build-all.sh`)

`tools/rdna4/build-all.sh OUT_DIR` builds a single matched, signed standalone Garnet payload for `tools/rdna4/install-native.sh` and `tools/rdna4/build-release-dmg.sh` (see [tools/rdna4/README.md](tools/rdna4/README.md) for full options and safety notes). In release mode (`RDNA4_RELEASE=1`) it stages the companion targets (`GarnetDisplayAudio.driver`, `GarnetVideoDecoder.appex`, `GarnetVADriver.bundle`, Zink OpenGL under `optional/gl/`, OpenCL under `optional/opencl/`, and AFMF under `optional/afmf/`). Pass `GARNET_BUILD_BOOTKC=1` alongside `GARNET_SIGN_CA_DIR` to also build and stage Full SIP BootKC kexts under `optional/bootkc/`, with the firmware embedded.

Required and optional environment variables for `build-all.sh`:

- `MKSDK`: `MacKernelSDK` directory.
- `GARNET_KC_WORK`: directory holding `kc/` (`BootKernelExtensions.kc`, `SystemKernelExtensions.kc`) and carved `kexts/` from the target macOS build.
- `GARNET_LAYOUT_OUT`: output directory generated by `tools/ioaccel-layout/`.
- `GARNET_MESA_SRC` and `GARNET_M2V_SRC`, or prebuilt `GARNET_RADV_LIB` and `GARNET_XLATE_LIB` with their `.garnet-rev` files.
- `GARNET_VT_LIB` (optional): prebuilt thin x86_64 `libgarnetvt.dylib` (`src/garnet-vt/`). When unset under `RDNA4_RELEASE=1` or `GARNET_BUILD_VT=1`, `build-all.sh` builds `libgarnetvt.dylib` from `src/garnet-vt/` if Vulkan headers are available via `GARNET_MESA_SRC` or `RDNA4_VK_INC`; set `GARNET_BUILD_VT=0` to skip it.
- `GARNET_CLSPV_SRC` (required for `RDNA4_RELEASE=1`): clspv checkout from `fetch-deps.sh`, or a prebuilt `GARNET_CLSPV_BIN` with its `.garnet-rev` file. `GARNET_ALLOW_NO_CLSPV=1` builds a release whose OpenCL library cannot compile OpenCL C source.
- `GARNET_FFX_SDK` and `GARNET_FSR3_SHADERS` (optional): pinned FidelityFX SDK `Kits/FidelityFX/` directory and compiled HLSL SPIR-V directory (see [third-party/fidelityfx-fsr3/README.md](third-party/fidelityfx-fsr3/README.md) and [src/garnet-fx/README.md](src/garnet-fx/README.md)) to compile built-in FSR 3.1.6 support into `GarnetMetal.bundle`. The pure-native bundle (`tools/rdna4/build-native-metal.sh`) needs the same SDK through `--fsr3-sdk` or `GARNET_FFX_SDK`, plus the baked `fsr3_gfx12.gmnirb1`; its release builds stop without the SDK unless `GARNET_ALLOW_NO_FSR3=1` is set.
- `RDNA4_RECOVER_EFI` (optional): prebuilt x86_64 PE32+ `GarnetRecover.efi` (built from `src/garnet-recover-efi/` with `clang -target x86_64-unknown-windows` and `lld-link`).
- `GARNET_SIGN_CA_DIR` (created outside the repo via `tools/rdna4/make-signing-ca.sh`) and `GARNET_AMFIANCHOR_KEXT` (optional, required when `GARNET_BUILD_BOOTKC=1`): sign userspace Mach-Os with a local CA and bundle codeless Schema-1 `GarnetAnchorInjector.kext` for `AMFIAnchor` (removing the need for `amfi=0x80`; requires `rcodesign`).

Fetch the Mesa and `metal2vulkan` revisions pinned in [deps/deps.lock](deps/deps.lock) into a directory outside this repository:

```sh
tools/rdna4/fetch-deps.sh "$HOME/garnet-deps"
export GARNET_MESA_SRC="$HOME/garnet-deps/mesa"
export GARNET_M2V_SRC="$HOME/garnet-deps/metal2vulkan"
```

`deps/deps.lock` pins these upstream dependencies:

- `MESA_COMMIT`: Mesa [Darwin fork](https://github.com/InSnh-Gd/mesa) (`garnet-native-metal-amd`, MIT) for `libvulkan_radeon.dylib`, Zink OpenGL, and the NIR/ACO libraries of the pure-native Metal bundle.
- `NATIVEMETAL_AMD_COMMIT`: [NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) (`main`, BSD-2-Clause-Patent), the AIR compiler that `tools/rdna4/build-native-metal.sh` links. `fetch-deps.sh` fetches it into `NativeMetal-AMD` and prints `GARNET_NATIVEMETAL_SRC=...`. Its Mesa calls must exist in `MESA_COMMIT`, so update both pins together.
- `M2V_COMMIT`: [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) (`garnet-v030-runtime`, LGPL-3.0-or-later) for the dynamically loaded `libgarnet_m2vrt.dylib` translator/runtime.
- `VULKAN_LOADER_COMMIT`: Khronos [Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader) (`v1.4.328`) used by `tools/rdna4/build-vulkan-loader.sh` for `/Library/Vulkan/lib/libvulkan.1.dylib`.
- `GLFW_COMMIT`: [GLFW](https://github.com/glfw/glfw) (`3.4`) used by `tools/rdna4/build-zink-gl.sh` for the Zink OpenGL test harness and EGL window integration.
- `CLSPV_COMMIT`, `CLSPV_LLVM_COMMIT`, `CLSPV_SPIRV_HEADERS_COMMIT`: [clspv](https://github.com/google/clspv) (Apache-2.0) and the LLVM and SPIRV-Headers revisions its `deps.json` names, used by `tools/rdna4/build-clspv.sh`. The checkout takes about 3 GB and the build about 2 GB (measured on Linux); `GARNET_FETCH_CLSPV=0` skips the download.

`build-all.sh` records the lockfile digest and dylib revisions in `MANIFEST.txt` (`garnet-delivery-v1`). `LOCAL-SOURCE-MANIFEST.txt` covers tracked and untracked files and declared ignored inputs (`src/garnet/firmware/` and `src/garnet-metal/spvcache/`). The script verifies each kext before and after signing and never installs or loads anything.

## Offline host tests

Run the C/C++ and Python offline suites on Linux or macOS without a GPU:

```sh
make -C src/garnet/tests all
make -C src/garnet-accel/tests test
make -C src/garnet-metal/tests all
make -C src/garnet-display-audio host-test
make -C src/garnet-gl test
make -C src/garnet-media-ext/tests test
make -C src/garnet-recover-efi test
python3 tools/rdna4/tests/build-identity-test.py -v
```

With the fork paths set, run `python3 tools/rdna4/check-dep-abi.py`, `python3 tests/radv/test-webkit-safe-selectors.py`, and `bash tests/radv/test-gfx1200-runtime.sh`.
