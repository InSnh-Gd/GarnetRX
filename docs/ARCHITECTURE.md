# Garnet architecture

Garnet is a standalone x86_64 macOS driver stack for AMD RDNA 4 discrete GPUs: Navi 44 (`gfx1200`, `1002:7590`, 16-channel / 32 MiB MALL) and Navi 48 (`gfx1201`, `1002:7550` and non-kicker `1002:7551`, 32-channel / 64 MiB MALL or 48 MiB MALL on RX 9070 GRE). Active pipe/encoder/AUX indices, display timings, DET budgets, DSC state, MALL geometry, and DPM clock tables are discovered dynamically at runtime from IP discovery, VFCT/AtomBIOS, PMFW, and DML 2.1.

For subsystem locking rules, ABI constraints, and historical failure modes to check before editing shared hot paths, see [INVARIANTS.md](INVARIANTS.md).

## Stack architecture

```mermaid
flowchart TD
    subgraph BootPCI["Boot and PCI"]
        Recover["GarnetRecover.efi (src/garnet-recover-efi)"]
        PCIBar["GarnetPCIBarCompat.kext (src/garnet-pci-compat)"]
    end

    subgraph Kernel["Kernel extensions"]
        GarnetKext["Garnet.kext (src/garnet): GPU, DCN 4.01, VCN 5.0 (HDA audio: GarnetHDAU.kext)"]
        DCN41["dcn41 MMIO core (src/dcn41)"]
        AccelKext["GarnetAccel.kext (src/garnet-accel): IOAccelerator2 and secondary FB"]
        GarnetKext --> DCN41
        GarnetKext <-->|"GarnetMetalOps.h and GarnetDisplayOps.h"| AccelKext
    end

    subgraph ABI["GRNT ABI boundary"]
        NativeABI["IOAccelGarnetNativeClient 'GRNT' ABI 2.2 (GarnetNativeABI.h)"]
        DiagHDA["GarnetUserClientABI.h and GarnetHDAUABI.h"]
    end

    subgraph Userspace["Userspace runtimes"]
        Metal["GarnetMetal.bundle (src/garnet-metal) over RADV Darwin and libgarnet_m2vrt"]
        Media["Media: libgarnetvt.dylib, GarnetVideoDecoder.appex, GarnetVADriver.bundle"]
        Audio["GarnetDisplayAudio.driver (src/garnet-display-audio)"]
        FX["GarnetFX (src/garnet-fx) and GarnetAFMF (src/garnet-afmf)"]
        ComputeGL["GarnetOpenCL (src/garnet-opencl) and GarnetGL Zink (src/garnet-gl)"]
    end

    subgraph Mgmt["Management"]
        AppCLI["Garnet.app and garnetctl (src/garnet-app)"]
    end

    PCIBar --> GarnetKext
    Recover -.->|"UEFI NVRAM recovery"| AppCLI
    GarnetKext --> NativeABI
    GarnetKext --> DiagHDA
    AccelKext --> NativeABI
    NativeABI --> Metal
    NativeABI --> Media
    DiagHDA --> Audio
    Metal --> FX
    Metal --> ComputeGL
    Metal --> Media
    DiagHDA --> AppCLI
    NativeABI --> AppCLI
```

## Module ownership

Each directory under `src/` builds one kernel extension, userspace bundle, library, or tool. File-level indexes for the four largest trees live in [src/garnet/STRUCTURE.md](../src/garnet/STRUCTURE.md), [src/garnet-metal/STRUCTURE.md](../src/garnet-metal/STRUCTURE.md), [src/garnet-vt/STRUCTURE.md](../src/garnet-vt/STRUCTURE.md), and [src/garnet-app/STRUCTURE.md](../src/garnet-app/STRUCTURE.md).

| Module | Language | Role | Primary entrypoints | ABI boundary | Offline Linux vs macOS test gate |
| --- | --- | --- | --- | --- | --- |
| `src/garnet-recover-efi` | C (UEFI) | Pre-OS safe-boot and ESP restore binary (`GarnetRecover.efi`) | `GarnetRecover.c`, `garnet_recover_pure.h` | UEFI NVRAM (`GarnetRecoverEspStatus`, `com.garnet.recovery`) | Linux/macOS: `make -C src/garnet-recover-efi test` |
| `src/garnet-pci-compat` | C++ / C | Early OpenCore kext enabling 8/16/32 GiB Full-BAR allocation | `src/GarnetPCIBarCompat.cpp`, `src/pci_bar_compat_pure.h` | Structural `IOPCIFamily` probe before PCI configuration | Linux/macOS: `make -C src/garnet-pci-compat test` |
| `src/garnet` | C++ / C | Primary GPU, DCN 4.01 display, VCN 5.0, and `'GRNT'` kext (`Garnet.kext`) | `src/GarnetDriverCore.cpp`, `src/GarnetPrimaryFbCore.cpp`, `src/GarnetNativeClient.cpp` | `'GRNT'` ABI 2.2, `GarnetMetalOps.h`, `GarnetDisplayOps.h`, `GarnetUserClientABI.h`, `GarnetHDAUABI.h` | Linux/macOS: `make -C src/garnet/tests all`; Linux kext cross-build with `MacKernelSDK` |
| `src/garnet-hdau` | C++ / C | HDMI/DP audio controller kext (`GarnetHDAU.kext`) on PCI function 1 | `src/GarnetHDAU.cpp`, `src/GarnetHDAUUserClient.cpp` | `GarnetHDAUABI.h`; waits for same-slot `GarnetDriver` | Linux/macOS: `make -C src/garnet-hdau/tests test` |
| `src/garnet-smc` | C++ / C | Optional VirtualSMC plug-in with GPU temperature and fan keys (`SMCGarnetGPU.kext`) | `src/smc_garnet_gpu.cpp`, `src/smc_fan_bridge.cpp` | Lilu and VirtualSMC SDK headers in `vendor/`, `GarnetSmcOpsV2` | Linux/macOS: `make -C src/garnet-smc test` |
| `src/dcn41` | C | DCN 4.01/4.1.0 MMIO allowlist, HUBP, OTG, IRQ, and DMUB primitives | `dcn41_core.c`, `dcn41_hubp.c`, `dcn41_otg.c`, `dcn41_dmub.c`, `dcn41_allow.c` | Compiled into `Garnet.kext` over `dcn41_dev` MMIO callbacks | Linux/macOS: `python3 tools/dcn41/build.py` |
| `src/garnet-accel` | C++ / C | `IOAccelerator2` and secondary `IOFramebuffer` shell (`GarnetAccel.kext`) | `src/GarnetAccel.cpp`, `src/accel_latebind.cpp` | Byte-identical `GarnetMetalOps.h` (`garnet.metal.ops`) and `GarnetDisplayOps.h` (`garnet.disp.ops`) | Linux/macOS: `make -C src/garnet-accel/tests test` |
| `src/garnet-metal` | C / ObjC | Metal 2/3/4 userspace bundle (`GarnetMetal.bundle`) | `core/gm_*.c`, `pm4/gm_pm4_*.c`, `garnet_device.m`, `garnet_backend.m`, `garnet_surface.m` | `MTLIOAccelDevice`, Mesa RADV Darwin (`libvulkan_radeon.dylib`), `libgarnet_m2vrt.dylib` ABI v2 (`GM2VRT_ABI_VERSION == 2`), `'GRNT'` | Linux/macOS: `make -C src/garnet-metal/tests CC=clang all`; macOS live: `src/garnet-metal/tests/run-metal-test.sh` |
| `src/garnet-vt` | C | VideoToolbox decode/encode library (`libgarnetvt.dylib`) | `garnet_vt_decoder.c`, `garnet_vt_encoder.c`, `garnet_vt_engine.c`, `garnet_vt_device.c` | `spi/VTVideoDecoderSPI.h`, `garnet_video_device.h` bridge, RADV Vulkan Video | Linux/macOS: `make -C src/garnet-vt/tests test`; macOS: `make -C src/garnet-vt` |
| `src/garnet-media-ext` | ObjC / C | System-wide AV1/VP9 `MediaExtension` decoder (`GarnetVideoDecoder.appex`) | `GarnetMediaExtDecoder.m`, `garnet_me_pure.h`, `garnet_gva_guard_pure.h` | `MEVideoDecoder` SPI, RADV Vulkan Video, `garnet_vt_*` bitstream parsers | Linux/macOS: `make -C src/garnet-media-ext/tests test`; macOS: `make -C src/garnet-media-ext appex` |
| `src/garnet-va-gva` | C | Legacy AppleGVA H.264/HEVC decode bridge (`GarnetVADriver.bundle`) | `garnet_va_gva_bridge.c`, `garnet_va_gva_vt.c`, `garnet_va_gva_parameters.c` | AppleGVA AVD SPI (`garnet_va_gva_abi.h`), RADV Vulkan Video | Linux/macOS: `make -C src/garnet-va-gva/tests test`; macOS: `make -C src/garnet-va-gva bundle` |
| `src/garnet-display-audio` | C | DP/HDMI CoreAudio HAL plug-in (`GarnetDisplayAudio.driver`) | `GarnetDisplayAudioPlugIn.c`, `garnet_display_audio_core.c` | CoreAudio `AudioServerPlugIn`, `GarnetHDAUUserClient` (`GarnetHDAUABI.h`), DDC/CI | Linux/macOS: `make -C src/garnet-display-audio host-test`; macOS: `make -C src/garnet-display-audio bundle` |
| `src/garnet-fx` | C / C++ / GLSL / HLSL | MetalFX ABI v2 loader, FSR 3.1.6 backend, WMMA MLFG, `.garnetfx` host | `garnet_fx_loader.c`, `garnet_plugin_host.c`, `garnet_fsr3_backend.cpp`, `garnet_mlfg.cpp` | `garnet_fx_provider.h` ABI v2, `sdk/` C v1 contract, Vulkan 1.4 / WMMA | Linux/macOS: `make -C src/garnet-fx/tests test` |
| `src/garnet-afmf` | C / GLSL | Opt-in Vulkan 1.4 optical-flow frame-gen layer (`VK_LAYER_GARNET_afmf`) | `garnet_afmf_layer.c`, `garnet_afmf_policy_pure.h` | Vulkan implicit layer (`garnet_afmf_layer.json.in`), `VK_EXT_present_timing`, `VK_AMD_anti_lag` | Linux/macOS: `make -C src/garnet-afmf test` |
| `src/garnet-gl` | C / ObjC | OpenGL 4.6 / GLES 3.2 Zink policy, denylist, and `libGLzink` shim | `libGLzink.c`, `garnet_gl_denylist.c`, `garnet_kopper_metal_pure.h` | Mesa Zink and EGL/Kopper over RADV (`tools/rdna4/build-zink-gl.sh`) | Linux/macOS: `make -C src/garnet-gl test` |
| `src/garnet-opencl` | C | Standalone OpenCL 3.0 ICD (`libgarnetopencl.dylib`, `garnet.icd`) | `garnet_cl_icd.c`, `garnet_cl_runtime.c`, `garnet_cl_vk.c`, `garnet_cl_compiler.c` | Khronos ICD (`clGetExtensionFunctionAddressForPlatform`), `clspv`, Vulkan 1.4 | Linux/macOS: `make -C src/garnet-opencl/tests test`; macOS: `make -C src/garnet-opencl lib` |
| `src/garnet-tet-cages` | C / MSL | Tetrahedral-cage micro-BLAS ray-tracing helper and MSL compute kernels | `garnet_tet_cages.c`, `garnet_tet_cages.metal` | C archive/dylib and MSL 3.1+ `MTLAccelerationStructure` instance updates | Linux/macOS: `make -C src/garnet-tet-cages test`; macOS live: `src/garnet-metal/tests/run-metal-test.sh` |
| `src/garnet-app` | Swift 5 | Installer, OpenCore assistant, status, watchdog, routing, and trace CLI/UI | `Sources/GarnetApp/GarnetApp.swift`, `Sources/GarnetCLI/main.swift`, `Sources/GarnetCore/*.swift` | IORegistry reads, `GarnetUserClient` / `'GRNT'` trace ABI, ESP `config.plist`, `garnet-delivery-v1` | macOS only: `make -C src/garnet-app test` |

## Hardware targets and deployment modes

Silicon differences stay confined to `src/garnet/src/amd/amdgpu_asic.*`, firmware selection (`CHIPS=navi44` / `CHIPS=navi48`), `dcn41_dml21_soc.cpp`, and Mesa `gfx1200`/`gfx1201` entries:

| Target | PCI IDs | Core IPs | MALL and channels | Shared display and media IPs |
| --- | --- | --- | --- | --- |
| Navi 44 (`gfx1200`) | `1002:7590` (RX 9060 XT 8/16 GB, RX 9060) | GC `12.0.0`, PSP `14.0.2`, SDMA `7.0.0`, SMU `14.0.2` | 32 MiB MALL, 16 channels | DCN `4.0.1` (`dcn_4_0_1_dmcub.bin`), VCN `5.0.0` (`vcn_5_0_0.bin`), HDA `1002:ab40` |
| Navi 48 (`gfx1201`) | `1002:7550` (RX 9070 XT / 9070 / 9070 GRE), non-kicker `1002:7551` (AI PRO R9700; rev `0xC8` blocked fail-closed) | GC `12.0.1`, PSP `14.0.3`, SDMA `7.0.1`, SMU `14.0.3` | 64 MiB MALL (48 MiB on GRE), 32 channels | DCN `4.0.1` (`dcn_4_0_1_dmcub.bin`), VCN `5.0.0` (`vcn_5_0_0.bin`), HDA `1002:ab40` |

Two kernel deployment modes ship from `tools/rdna4/build-all.sh`:

- Full SIP BootKC mode (`--mode bootkc`, `csr-active-config = 0x00000000`, AMFI enabled with `AMFIAnchor` + `GarnetAnchorInjector.kext`): OpenCore injects late-binding `Garnet.kext` (`GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=1`), `GarnetHDAU.kext`, and `GarnetAccel.kext` (`GARNET_BOOTKC_LATEBIND=1`) from `EFI/OC/Kexts/`, and `/Library/Extensions/` stays untouched. Firmware is embedded in the kext; loading it from `/Library/Application Support/Garnet/firmware/` is a development option (`GARNET_BOOTKC_EXTERNAL_FW=1`).
- AuxKC mode (`--mode auxkc`, `csr-active-config = 0x0003`, SSV sealed): embedded-firmware `Garnet.kext` and `GarnetAccel.kext` install into `/Library/Extensions/` and link into the Auxiliary Kernel Collection with no `Lilu.kext` dependency.

## Cross-layer contracts

### `'GRNT'` IOConnectCallMethod dispatch (`src/garnet/src/GarnetNativeABI.h`)

Userspace opens `IOAccelGarnetNativeClient` via `IOServiceOpen(..., GARNETN_UC_TYPE /* 'GRNT' */, &conn)` and dispatches ABI 2.2 selectors `0` to `58` inside `IOAccelGarnetNativeClient::externalMethod` (`src/garnet/src/GarnetNativeClient.cpp`):

| Selector range | Symbols | Purpose |
| --- | --- | --- |
| `0` to `8` | `RDNA4N_SEL_HELLO`, `QUERYINFO`, `READREGS`, `BOCREATE`, `BOFREE`, `GEMVA`, `CTX`, `SUBMIT`, `WAITSEQ` | Session handshake, VRAM/GTT/pressure info, GEM BOs, per-VMID page tables, GFX/Compute/VCN/SDMA command submission |
| `9` to `14`, `22` to `26` | Reserved (retired sideband scanout selectors) | Retired after unifying all display scanout onto `GarnetDisplayPipe` zero-copy VRAM flips |
| `15` to `18` | `RDNA4N_SEL_DAL_STEP`, `MODE_TRIAL`, `MODE_HOLD`, `MODE_RELEASE` | DALSMC clock step and display mode trial/hold/release |
| `21` | `RDNA4N_SEL_BO_IMPORT_HOST` | Host memory import into GPU VA space (`256 MiB` per-BO cap; dynamic `RAM/3` global GTT cap with `256 MiB` writable `host_import` reserve) |
| `27` to `29`, `32` | `RDNA4N_SEL_BUFFER_COPY`, `BUFFER_FILL`, `QUERY_VIDEO`, `QUERY_TIMESTAMP` | Bounded copy/fill (`<= 1 MiB`), VCN 5.0 codec/DPG capability query, and GPU clock query |
| `30`, `31`, `39` | `RDNA4N_SEL_BOCREATE_APP`, `BO_IMPORT_HOST_APP`, `BUFFER_COPY_APP` | WebKit GPU sandbox selector aliases remapped in `GarnetNativeClient.cpp` to `3`, `21`, `27` |
| `40` to `45` | `RDNA4N_SEL_SDMA_*`, `IOSURF_SHADOW_BIND`, `IOSURF_SHADOW_SEED` | Async SDMA 7.0 transfer rings and cross-process IOSurface shared VRAM shadows |
| `46` to `54` | `RDNA4N_SEL_TIMELINE_*`, `SUBMIT_TIMELINE` | 64-bit timeline syncobj lifecycle, async Mach notify (`51`), import/export, and deferred dependency submit |
| `55` to `56` | `RDNA4N_SEL_UMQ_CREATE`, `UMQ_DESTROY` | MES 12.1 user-mode queue lifecycle bound to an exclusive BAR2 doorbell page |
| `57` to `58` | `RDNA4N_SEL_TRACE_CTRL`, `TRACE_READ` | Admin-gated dual-clock GPU timeline trace ring (64 B `rdna4n_trace_record`, 100 MHz GPU TSC; consumed by `garnetctl trace` and `tools/rdna4/native/garnet-framepath.cpp`) |

`clientMemoryForType` exposes BO handles (`1..16383`) plus four reserved handles: `RDNA4N_MEM_SEQNO_RO_PAGE` (`0x80000001`, per-session 4 KiB read-only seqno page), `RDNA4N_MEM_BAR2_DOORBELL_DENY` (`0x80000002`, BAR2 Page 0, always refused), `RDNA4N_MEM_UMQ_DOORBELL_PAGE` (`0x80000003`, exclusive BAR2 page >= 1 for MES UMQ), and `RDNA4N_MEM_TIMELINE_RO_PAGE` (`0x80000004`, per-session 4 KiB read-only shared timeline counter page eliminating hot-path `selector 48` ioctls). Root-only diagnostic and control selectors `0` to `27` (`kGarnetUcGetInfo` through `kGarnetUcFanGet/Set`, `kGarnetUcOdGet/Set`, and live HDR10 reference-white / slider controls) live in `src/garnet/src/GarnetUserClientABI.h` (`GarnetUserClient.cpp`), and HDA PCM/codec IPC lives in `src/garnet/src/dcn/GarnetHDAUABI.h`.

### Byte-identical kernel ops headers

`Garnet.kext` and `GarnetAccel.kext` carry byte-identical copies of three headers under `src/garnet/src/` and `src/garnet-accel/src/` (checked with `cmp -s`):

- `GarnetMetalOps.h` (`garnet.metal.ops`, ABI 8, magic `'GRNO'`): exposes `device_open`, `pre_register`, `vhook`, `disp_hook`, `native_open`, `get_telemetry` / `get_telemetry_v2` / `get_telemetry_v3`, `submitter_*` delegation, and `0.3.5` native alignment hooks (`reportGPURestart`, `describeDriverAllocations`, singular `setPurgeable`, `validateTransaction`, `triage`, `reportVRRStampInfo`, `systemWillSleep`, `systemDidWake`, `displayModeWillChange`, `displayModeDidChange`, `submitSwapCopy`).
- `GarnetDisplayOps.h` (`garnet.disp.ops`, ABI 3, magic `'GRND'`, 72 B): exposes dynamic secondary display `snapshot`, `power`, and `trace` hooks for `GarnetDisplayNub`.
- `GarnetBootArgs.h`: force-included in both kexts so every `PE_parse_boot_argn("garnet-...")` read resolves the canonical name first and logs fallback hits on deprecated `rdna4-*` spellings.

### IORegistry telemetry properties

- `GarnetDriver`: `Garnet,Version`, `Garnet,Build`, `Garnet,BootState`, `Garnet,BootReason`, `Garnet,BootKCLateBind`, `Garnet,Watchdog`, `Garnet,WatchdogFailCount`, `Garnet,StageReachedName`, `Garnet,GfxOff`, `Garnet,DalDmub`, `Garnet,PatStatus`, `Garnet,PcieAtomicOps`, `Garnet,IommuActive`, `Garnet,IommuDomainBound`, `Garnet,IommuMapperName`, `Garnet,IommuStatus`, `Garnet,S3State`, `Garnet,RunPmStatus`, `Garnet,MultiDisplayState`, `Garnet,MultiDisplayActiveCount`, `Garnet,MultiDisplaySlotCount`, `Garnet,IRQFaults`, `Garnet,WebKitMmapStatus`.
- `GarnetAccelerator`: `Garnet,Ready`, `Garnet,DisplayActive`, `Garnet,VRAMBytes`, `Garnet,MemoryCaps`, `Garnet,MetalABI`, `Garnet,IOReport`, `IODVDBundleName`, `IOGLBundleName`, and `PerformanceStatistics` (`Device Utilization %`, `Core Clock(MHz)`, `Memory Clock(MHz)`, `Temperature(C)`, `Total Power(W)`, `Fan Speed(RPM)`, `Fan Speed(%)`).
- `AMDGarnetPrimaryFramebuffer` and `GarnetHDAU`: `Garnet,VrrState`, `Garnet,VrrRangeHz`, `Garnet,AudioState`, `Garnet,AudioEld`, `Garnet,SubVP`, `Garnet,HDAState`, `Garnet,HDARunning`, `Garnet,IommuActive`, `Garnet,IommuDomainBound`, `Garnet,IommuMapperName`, `Garnet,IommuStatus`.

### Canonical `garnet-*` boot-args

Production features default ON with explicit `=0` kill-switches; experimental power and display overrides require explicit `=1`.

| Subsystem | Default-ON (`=0` disables) | Opt-in (`=1` or explicit value required) |
| --- | --- | --- |
| Boot, PCI, and safety | `garnet`, `garnet-bootkc` (when built with `GARNET_BOOTKC_LATEBIND=1`), `garnet-watchdog`, `garnet-full-bar`, `garnet-rebar-compat`, `garnet-pat-wc`, `garnet-pcie-atomic`, `garnet-pt-shadow`, `garnet-align2m`, `garnet-busy-drain`, `garnet-recovery-refill`, `garnet-iommu` (`=0` fails closed if `AppleVTD` is active), `garnet-ioreport`, `garnet-webkitgpu`, `garnet-gl` | `garnet-watchdog-eager=1`, `garnet-stage=<N>`, `garnet-boot-timeout=<sec>` |
| Power and clocks | `garnet-gfx-cg`, `garnet-gfxoff`, `garnet-idle-dpm`, `garnet-det0`, `garnet-fams2`, `garnet-dmcub-fw`, `garnet-s3`, `garnet-s3-lossy` | `garnet-idle-clamp=1`, `garnet-uclk-pin=1`, `garnet-subvp=1` + `garnet-subvp-stage=1..4` (`garnet-mall=0` kills), `garnet-runpm=1` |
| Display, media, compute | `garnet-vrr`, `garnet-hdr10`, `garnet-hdr-slider`, `garnet-dcc`, `garnet-dcc-scanout`, `garnet-hdmi-frl`, `garnet-multi-display` (legacy alias `garnet-dual-display`), `garnet-mst`, `garnet-scaler`, `garnet-hwcursor`, `garnet-audio`, `garnet-i2c`, `garnet-ddc`, `garnet-hdcp`, `garnet-mes-umq`, `garnet-vcn`, `garnet-vcn-dpg`, `garnet-vt`, `garnet-jpeg`, `garnet-gva` | `garnet-hdr-refwhite=<80..1000>`, `garnet-hdr-slider=2`, `garnet-odm=1`, `garnet-same-size=1` |

### Canonical `GARNET_*` runtime environment variables

| Area | Default-ON or auto (kill-switch) | Opt-in override |
| --- | --- | --- |
| Metal device and memory | `GARNET_SHARED_VRAM=auto` (`=0` disables), `GARNET_DYNAMIC_RENDERING` (`=0`), `GARNET_GPL` (`=0`), `GARNET_HIC` (`=0` / `GARNET_NO_HIC=1`), `GARNET_DESC_BUFFER` (`=0`), `GARNET_SHADER_OBJECT` (`=0`), `GARNET_METAL4` (`=0`), `GARNET_MANAGED_DUALCOPY` (`=0`), `GARNET_ASYNC_PREWARM` (`=0`), `GARNET_HAZARD_TRACK` (`=0`), `GARNET_PRETRANSLATE` (`=0`), `GARNET_MLX_WMMA` (`=0`), `GARNET_DISPATCH_SPLIT` (`=0`), `GARNET_INDIRECT_FOLD` (`=0`), `GARNET_ENQUEUE_ORDER` (`=0`) | `GARNET_ALLOW=1`, `GARNET_NATIVE_PM4=1`, `GARNET_NATIVE_PM4_BLIT=0`, `GARNET_NATIVE_PM4_WS=1`, `GARNET_GAME_MODE=1`, `GARNET_UNIFIED_LAYOUT=1`, `GARNET_APP_ASYNC_PSO=1`, `GARNET_MANAGED_ADAPTIVE=1` |
| Display, video, and caches | `GARNET_VT` (`GARNET_NO_VT=1` disables), `GARNET_WS_VRAM_SURF` (`=0`), `GARNET_DCC_SCANOUT` (`=0`) | `GARNET_WSI_PRESENT_MODE`, `GARNET_NO_DISK_CACHE=1`, `GARNET_PCACHE_DIR`, `GARNET_VERBOSE=1` |
| FX, AFMF, OpenGL, OpenCL | `GARNET_METALFX_BACKEND=auto`, `GARNET_AFMF_STRICT=1` (`=0` relaxes guard), `GARNET_CL_STAGED_READ` (`=0`) | `GARNET_AFMF=1` (`=0` hard disable), `GARNET_MLFG_ENABLE=1`, `GARNET_FSR4_PROVIDER_PATH`, `GARNET_MLFG_WEIGHTS_PATH`, `GARNET_GL_ZINK=1`, `GARNET_GL_FALLBACK` |

## Hot-path call maps and symptom routing

| Symptom area | First 4 to 6 files to inspect |
| --- | --- |
| Grey screen, DisplayPipe, HDR10, dual display | `src/garnet/src/GarnetPrimaryFbModeset.cpp`, `src/garnet/src/amd/native_disp.cpp`, `src/garnet/src/amd/native_disp_flow.h`, `src/garnet/src/dcn/dcn_display_pipe.cpp`, `src/garnet/src/dcn/dcn41_hdmi_auto.cpp`, `src/garnet-metal/garnet_surface.m` |
| Idle GPU 100%, high idle power, clocks, SMU, DPM, GFXOFF, UCLK | `src/garnet/src/amd/smu_v14_0_power.cpp`, `src/garnet/src/amd/garnet_power_policy_pure.h`, `src/garnet/src/amd/garnet_telemetry.cpp`, `src/garnet/src/GarnetPrimaryFbFams2Pm.cpp`, `src/garnet/src/amd/amdgpu_init.cpp`, `src/garnet/src/amd/garnet_gfxoff_pure.h` |
| Compute, Metal 3/4, MES UMQ, VM faults, shaders | `src/garnet/src/amd/garnet_session_vm.cpp`, `src/garnet/src/amd/mes_umq.cpp`, `src/garnet/src/amd/utcl2_fault_pure.h`, `src/garnet/src/GarnetDriverIrq.cpp`, `src/garnet-metal/garnet_shaders.m`, `src/garnet-metal/core/gm_hotpath_dispatch.c` |
| Video decode/encode stutter (`GarnetVT`, `MediaExtension`, VCN 5.0) | `src/garnet-vt/garnet_vt_decoder.c`, `src/garnet-vt/garnet_vt_pipeline.c`, `src/garnet-media-ext/GarnetMediaExtDecoder.m`, `src/garnet-va-gva/garnet_va_gva_bridge.c`, `src/garnet/src/amd/garnet_vcn_ring.cpp`, `src/garnet/src/amd/vcn_v5_0_0.cpp` |
| Installer, BootKC late-bind, `AMFIAnchor`, OpenCore, watchdog | `src/garnet/src/syskc_latebind.cpp`, `src/garnet-accel/src/accel_latebind.cpp`, `src/garnet/src/amd/garnet_boot_watchdog_pure.h`, `src/garnet-app/Sources/GarnetCore/OpenCoreValidator.swift`, `src/garnet-app/Sources/GarnetCore/SystemDiskInstaller.swift`, `tools/rdna4/recover-uninstall.sh` |

### Native recovery, purgeable memory, and framebuffer contracts (`0.3.5`)

- **TDR and restart notification**: `RecoveryBudget` (`garnet_multisession_pure.h`) uses a 3-entry sliding-window timestamp ring (`kMaxAutoRecoveries = 3`, `kRecoveryRefillNs = 10 min`, `garnet-recovery-refill=0` kill-switch) with fail-closed clock-regression handling. Hang detection applies tiered zero-progress thresholds (`kGfxHangNs = 8 s`, `kKcqHangNs = 20 s`) over existing `2 s` `RDNA4N_WAIT_CAP_NS` slices. `n1c_notify_gpu_restart()` fires `kRestartRingGfx` / `kRestartRingKcq` / `kRestartRingLatch` strictly outside ring, VMID, and hang locks. In `GarnetMetal`, `gm_vk_try_recover()` gates `VK_ERROR_DEVICE_LOST` recovery on kernel health, all queues having drained, and a 3-attempt / 5-minute sliding window.
- **UMQ-safe purgeable state, selective S3 discard, and accounting**: singular `ioaccel_res_set_purgeable()` fails closed (`kIOReturnBusy`) while UMQ-mapped, scanout-pinned, prepared, or under unlocked I/O, and reclaims detached `Empty` VRAM strictly outside leaf `gResRegLock` and Ranks 0..4. Quiesced S3 suspend discards non-scanout-pinned `Volatile`/`Empty` shared VRAM BOs without SDMA7 copy-out while preserving all `NonVolatile` live and orphaned `gLiveSharedBos` ranges. `ioaccel_res_describe_allocations()` aggregates per-PID and driver-private VRAM/GTT totals without double-counting aliased `sharedVramBo` handles.
- **Primary framebuffer PM, attributes, and triage**: `AMDGarnetPrimaryFramebuffer` enforces the 5 s WSAA Defer watchdog (`kWsaaDeferMaxHoldNs`) under `fFbLock` with auto-clear on sleep/shutdown/teardown; overrides `maxCapabilityForDomainState`, `initialPowerStateForDomainState`, `powerStateForDomainState`, and `didTerminate`; preserves `IOFramebuffer::setAttribute('powr')` forwarding, `'vrsv'`, `"AAPL,boot-display"`, non-native HDR10 flags, and `depth 0/1` HDR10; validates additive `'dsdp'`/`'vrrs'`/`'fsrt'`/`'txni'`/`'hdcs'`/`'tgst'` attributes (failing closed on non-zero `'dsdp'`/`'hdrm'` scalars); and exposes non-virtual `getTriageData()` / `getVrrStampInfo()`.

### Display, scanout, HDR10, and multi-display

- Call path: `WindowServer` -> `GarnetMetal` (`garnet_textures.m`, `garnet_surface.m`, `core/gm_surface_display.c`) rendering directly into `ioaccel_vram` (`GarnetSharedVramBo`, GFX12 `SW_64KB_2D` tiled VRAM with Inline DCC `PTE.DCC` mapped on MMHUB VMID 15 and DML 2.1 MCACHE allocation) -> `IOAccelDisplayPipe` (`src/garnet/src/amd/native_disp.cpp`, `native_disp_flow.h`) -> `dcn_display_pipe.cpp` and `GarnetPrimaryFbModeset.cpp` -> `src/dcn41/dcn41_hubp.c` and `dcn41_otg.c` (with native `FP16` `'RGhA'` + hardware ST.2084 PQ OETF for HDR10).
- Multi-display and DisplayPipe (up to 4 displays across 4 OTGs): `dcn41_hdmi_auto.cpp`, `GarnetDisplayNub.cpp`, and `GarnetAccelLink.cpp` (`disp_hook`) coordinate persistent secondary slots, multi-display hotplug bring-up, and `GarnetDisplayFramebuffer` handoff.
- Checks: `Garnet,DisplayActive`, `Garnet,MultiDisplayState`, `Garnet,MultiDisplayActiveCount`, `Garnet,MultiDisplaySlotCount`, and `Garnet,DisplayPeerLastRefusal`.

### Idle power, SMU clocks, DPM, GFXOFF, and UCLK

- Call path: `GarnetDriverStages.cpp` + `amdgpu_init.cpp` (clock gating via `garnet_power_policy_pure.h`) -> `smu_v14_0_power.cpp` (`IdleDpmGovernor` 4000 ms drop to `SMUPowerState::Low` and opt-in `gfx_off_ctrl`) -> `GarnetPrimaryFbFams2Pm.cpp` (DET0 expansion, DML 2.1, FAMS2 v2.1, UCLK unpin guard).
- Telemetry path: `smu_v14_0_power.cpp` (`smu_read_metrics`) -> `garnet_telemetry.cpp` -> `GarnetMetalOps` ABI 6/7/8 (`get_telemetry_v2`, `get_telemetry_v3`, `describeDriverAllocations`, `triage`) -> `GarnetAccelerator` `PerformanceStatistics`.
- Checks: `Garnet,GfxOff`, `Garnet,DalDmub`, `Garnet,SubVP`, `Core Clock(MHz)`, `Memory Clock(MHz)`, and `Total Power(W)`.

### Compute, Metal 3/4, MES UMQ, VM faults, and shaders

- Call path: Metal app -> `garnet_shaders.m` / `core/gm_shader_cache.c` (`libgarnet_m2vrt.dylib` pure `gm2vrt_*` ABI v2, `GM2VRT_ABI_VERSION == 2`, AIR-to-SPIR-V) -> `garnet_command_buffer.m` + `core/gm_hotpath_dispatch.c` (RADV Vulkan 1.4 or opt-in `pm4/gm_pm4_compute.c`) -> `'GRNT'` `RDNA4N_SEL_SUBMIT` / `SUBMIT_TIMELINE` / `UMQ_CREATE`.
- Kernel execution: `garnet_session_vm.cpp` + `garnet_ring_compute.cpp` / `mes_umq.cpp` -> `gmc_v12_0_vmid.cpp` page tables and `GarnetDriverIrq.cpp` (IH ring drain, CP EOP notify, and `utcl2_fault_pure.h` VM fault decoding).
- Checks: `Garnet,IRQFaults`, `Garnet,IRQCpErrors`, `Garnet,ComputeDispatch`, and `garnetctl trace` (selectors 57 and 58).

### Video decode and encode (`GarnetVT`, `MediaExtension`, `AppleGVA`, VCN 5.0)

- Call path: AVFoundation / Safari / VideoToolbox -> `GarnetMediaExtDecoder.m` (AV1/VP9 `appex`), `garnet_va_gva_bridge.c` (AppleGVA H.264/HEVC via `garnet_vt_engine.c`), or `libgarnetvt.dylib` (`garnet_vt_decoder.c`, `garnet_vt_encoder.c`, `garnet_vt_pipeline.c`) -> `garnet_video_device.m` RADV Vulkan Video queue.
- Kernel execution: `'GRNT'` `RDNA4N_HW_IP_VCN_UNIFIED` -> `garnet_vcn_ring.cpp`, `garnet_vcn_device.cpp`, and `vcn_v5_0_0.cpp` (DPG power gating and `garnet_vcn_pstate_guard_pure.h`); `src/garnet/src/vcn/garnet_jpeg_v5.cpp` holds JPEG 5.0 IB validation and staging helpers only (no live JPEG submit queue or SMU power management yet).
- Checks: `RDNA4N_SEL_QUERY_VIDEO` (`RDNA4N_VIDEO_*`), `kGarnetUcGetVcnStats`, and `garnetctl status` hardware video selfcheck.

### Installer, BootKC late-bind, `AMFIAnchor`, OpenCore, and watchdog

- Call path: `Garnet.app` / `garnetctl` (`PayloadVerifier.swift`, `OpenCoreValidator.swift`, `SystemDiskInstaller.swift`) + `tools/rdna4/install-native.sh` + `tools/rdna4/make_anchor_injector.py` -> OpenCore injects BootKC `Garnet.kext` and `GarnetAccel.kext`.
- Boot lifecycle: `GarnetDriverCore.cpp` arms `GarnetBootWatchdog` (`garnet_boot_watchdog_pure.h`) -> `syskc_latebind.cpp` and `accel_latebind.cpp` resolve `IOGraphicsFamily` and `IOAcceleratorFamily2` from `SystemKernelExtensions.kc` -> `tools/rdna4/recover-uninstall.sh` disarms the watchdog after 15 s of healthy desktop or uninstalls when triggered by `GarnetRecover.efi`.
- Checks: `Garnet,BootKCLateBind`, `Garnet,BootState`, `Garnet,Watchdog`, and `garnetctl verify`.
