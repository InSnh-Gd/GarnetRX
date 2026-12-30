<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/garnetrx-lockup-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/garnetrx-lockup-light.png">
    <img alt="GarnetRX" src="docs/assets/brand/garnetrx-lockup-dark.png" width="420">
  </picture>
</p>

# GarnetRX (Garnet): AMD RDNA 4 (RX 9000) Driver for macOS 26 Tahoe

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/GarnetRX)
[![GPU: AMD RDNA 4](https://img.shields.io/badge/GPU-AMD%20RDNA%204-ED1C24)](#supported-gpus)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/GarnetRX?include_prereleases&label=Download)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![Downloads](https://img.shields.io/github/downloads/InSnh-Gd/GarnetRX/total?color=2563EB)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

English | [简体中文](README.zh-CN.md)

> [!NOTE]
> **You are viewing the `cutting-edge` (`0.4.0-alpha`) development branch**, which builds the native `AIR -> NIR -> ACO -> PM4` Metal compiler and runtime via [MarklarLabs/NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) without `metal2vulkan` or runtime SPIR-V inside `GarnetMetal.bundle`. For daily testing and release builds, use [`main` (`0.3.0`)](https://github.com/InSnh-Gd/GarnetRX/tree/main) or [`stable` (`0.2.x`)](https://github.com/InSnh-Gd/GarnetRX/tree/stable).

Garnet (hosted at `InSnh-Gd/GarnetRX`) is an open-source macOS 26 Tahoe Hackintosh graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on bare-metal x86_64 OpenCore PCs. It supports Navi 48 (`RX 9070 XT`, `RX 9070`, `RX 9070 GRE`) and Navi 44 (`RX 9060 XT`) cards without `WhateverGreen.kext` or external display plug-ins.

Garnet loads through BootKC under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`, and keeps AuxKC (`SIP 0x0003`) as a fallback. All kexts, bundles, `Garnet.app`, `garnetctl`, and `garnet-*` boot arguments keep their `Garnet` names.

## Branches and release channels

| Branch | Track | Role |
| --- | --- | --- |
| `main` | `0.3.1` | Stable release branch with `libgarnet_m2vrt.dylib` ABI v2, sparse Darwin RADV entrypoint tables (`LC_DYLD_CHAINED_FIXUPS`) and the `mpv` / Vulkan sync fix, `GarnetMetal` cold-start optimizations, FSR 3.1.6 MetalFX, GFX12 WMMA (FP16/BF16/INT8/UINT8/FP8), single-HDMI 4K@120Hz FRL and primary HDMI fallback, HDR10 reference white, ACPI S3 D3cold Inline DCC/cursor wake, BootKC migrator, `'GRNT'` ABI `2.2` read-only timeline page, dynamic `RAM/3` GTT cap, Host-RAM GPUVM PT shadow, kernel locking/busy-drain hardening, and Simplified Chinese (`简体中文`) + English `Garnet.app`. |
| `stable` | `0.2.x` | Stability and bugfix maintenance branch for `v0.2.x` releases. |
| `cutting-edge` | `alpha` (Direct native) | Direct native `AIR -> NIR -> ACO -> PM4` compiler and runtime track (`0.4.0-alpha`) backed by [MarklarLabs/NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) (removes `metal2vulkan` and Vulkan from inside `GarnetMetal.bundle`, keeping RADV as a standalone Vulkan 1.4 and Zink OpenGL 4.6 ICD). |

## Features at a glance

| Area | Capabilities (`v0.3.1`) |
| --- | --- |
| Display and audio | Up to 4 displays over DisplayPort (including DP 2.0/2.1 UHBR) and HDMI (default-on HDMI 2.1 FRL with DSC), up to 4K@160Hz, 10-bit SDR and native HDR10 with configurable SDR reference white (`80` to `1000` nits) and locked-HDR brightness slider bridging, multi-stream DML 2.1 FAMS2 v2.1, 5-tile HiDPI, primary and secondary hardware cursors, rotation, FreeSync VRR, DDC/CI brightness, and standalone `GarnetHDAU.kext` audio. |
| Graphics and gaming | Native Metal 2, 3, and 4 on `libgarnet_m2vrt.dylib` ABI v2 with hardware ray tracing, GFX12 Inline DCC VRAM compression, zero-copy tiled VRAM scanout, and opt-in direct GFX12 PM4 compute/blit/draw (`GARNET_NATIVE_PM4=1`); hardware OpenGL 4.1 on Metal plus live-verified Zink OpenGL 4.6 (`GarnetZinkGLDriver.bundle`); native Vulkan 1.4 via RADV; OpenCL 3.0 ICD; built-in FSR 3.1.6 MetalFX upscaling and frame generation. |
| AI and compute | Apple MLX Metal 3 GFX12 WMMA (`53.7 TFLOP/s` FP16 and `70.5 TFLOP/s` BF16 on RX 9060 XT), Metal 4 `matmul2d` WMMA (`FP16`/`BF16`/`INT8`/`UINT8`), live-verified GFX12 native FP8 WMMA (`ShaderFloat8CooperativeMatrix`), MPS, Core ML, per-session MES 12.1 user-mode queues, and Full-BAR VRAM residency. |
| Hardware video | Unified Vulkan Video backend on VCN 5.0 for decode (H.264, 10-bit HEVC/HEIC, AV1, VP9) and encode (H.264, HEVC with B-frames, AV1) across VideoToolbox, MediaExtension, and AppleGVA. |
| Power, sensors, and fans | Multi-stream DML 2.1 FAMS2 v2.1 dynamic clocks, default-on runtime GFXOFF and ACPI S3 sleep/wake, Activity Monitor GPU stats, optional `SMCGarnetGPU.kext` VirtualSMC telemetry (Stats, iStat Menus), 5-point custom fan curve, Zero-RPM control, and GPU power limit offset. |
| Security, install, and recovery | Full SIP (`0x00000000`) BootKC with `AMFIAnchor`, English and Simplified Chinese `Garnet.app` with BootKC migrator and dual-channel release manager (`garnetctl` CLI parity), Host-RAM GPUVM page-table shadow, PCIe link-loss guard, 1 GiB `VMID 0` GART `IODMACommand::kMapped` DMA (physical passthrough verified on AMD AM5; Intel `AppleVTD` untested), privacy-scrubbed diagnostics, 2-failure boot watchdog (with disk-backed fallback on NVRAM-less hosts), and `GarnetRecover.efi` OpenCore Picker recovery. |

### Display and audio

Garnet programs the DCN 4.01 display engine directly for up to four displays across DisplayPort and HDMI:

* Link protocols and high refresh: DisplayPort 1.4/2.0/2.1 (HBR3 and UHBR) and default-on HDMI 2.1 FRL with DSC up to 4K@160Hz (verified on single-HDMI 4K@120Hz FRL and dual-display DP+HDMI). If primary or secondary HDMI FRL training or high-bpc SDR TMDS cannot hold full speed, Garnet falls back to FRL+DSC or 8-bpc TMDS automatically while keeping HDR10 strictly fail-closed at `>= 10 bpc`.
* Color, HDR10, and reference white: 10-bit SDR with dithering, native DisplayPort HDR10 (PQ and BT.2020) across native and scaled HiDPI resolutions, and native color profile preservation on HDMI monitors. `garnet-hdr-refwhite` and `garnetctl display-options` tune HDR10 SDR desktop white luminance (`80` to `1000` nits via the DCN 4.01 `MPCC_OGAM` PQ LUT, exact bypass at `203` nits), and `garnet-hdr-slider` bridges the macOS brightness slider when HDR10 locks monitor DDC.
* Multi-display and desktop responsiveness: multi-stream DML 2.1 FAMS2 v2.1, zero-copy GFX12 `SW_64KB_2D` tiled VRAM scanout with Inline DCC compression through `GarnetDisplayPipe` (using dedicated MMHUB VMID 15 `PTE.DCC` mappings and DML 2.1 MCACHE allocation across primary, secondary, and 2:1 ODM pipes), hardware cursors on primary and secondary displays, 90/180/270-degree display rotation, and FreeSync VRR (kept in standby until enabled in macOS System Settings).
* Brightness, audio, and HDCP: native DDC/CI brightness control from System Settings and Control Center on primary and secondary monitors, plus DisplayPort and HDMI audio through standalone `GarnetHDAU.kext` and `GarnetDisplayAudio.driver`. PSP 14.0.x ASD and DCN 4.01 HDCP 1.4/2.3 hardware controller wiring is present in the kernel, though live physical monitor HDCP encryption remains experimental and unverified.

### Graphics, gaming, and upscaling

* Metal 2, 3, and 4 on ABI v2: `GarnetMetal.bundle` runs WindowServer and Metal applications over Mesa RADV and `libgarnet_m2vrt.dylib` ABI v2 (the legacy `libgarnetxlate.dylib` path has been removed). Supported features include hardware ray tracing (multi-level acceleration structures, ray queries, motion blur), Raster Order Groups, `VK_EXT_depth_clip_enable` dynamic depth clip/clamp separation, argument buffers, indirect command buffers, Metal heaps, Small-BAR GTT descriptor rings, Safari/WebKit sandboxed WebGL (with fixed Full-BAR detection and multi-process GTT budgeting), Electron/Chromium `IOSurface` stability, a `WindowServer` shared-timeline-waiter bypass, and per-app performance profiles and denylists.
* Direct GFX12 PM4 fast path (opt-in): `GARNET_NATIVE_PM4=1` routes compute, blit, and 3D render work directly to GFX12 PM4 packets, accelerating `garnet_perf_bench` blit throughput by `1.89x` (`325.79` vs `172.32 GB/s`) and cold pipeline compile by `2.4x` (`3.58` vs `8.57 ms`) while matching RADV compute and 10,000-draw throughput on RX 9060 XT (see [docs/decisions/v030-performance-baseline.md](docs/decisions/v030-performance-baseline.md)).
* Inline DCC VRAM compression: RDNA 4 (GFX12) lossless delta color compression (`PTE.DCC`, with no separate metadata surface) is on by default for GPU render targets, VRAM textures, and DCN 4.01 zero-copy display scanout (`SW_64KB_2D`, 4-BPP SDR/10-bit and 8-BPP FP16 HDR10), lowering VRAM bandwidth load in desktop compositing and 3D workloads (`garnet-dcc=0` disables GPU DCC; `garnet-dcc-scanout=0` disables scanout DCC only).
* OpenGL, Vulkan, and OpenCL: macOS OpenGL 4.1 runs on Metal (`AppleMetalOpenGLRenderer`) by default. Live-verified Zink OpenGL 4.6 / GLES 3.2 (`GarnetZinkGLDriver.bundle`, with Minecraft launcher helpers), direct Vulkan 1.4 through RADV (`VK_EXT_metal_surface`, plus Steam and CrossOver/Wine WSI integration), and a standalone OpenCL 3.0 ICD are included.
* MetalFX and frame generation: `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX` run on built-in AMD FidelityFX FSR 3.1.6 compute passes for upscaling and frame generation. Optional AFMF/WMMA frame generation and an external FSR 4 provider plugin interface are also supported.

### AI, machine learning, and compute

* Apple MLX: FP16 and BF16 matrix operations run on RDNA 4 Metal 3 GFX12 WMMA units (`53.7 TFLOP/s` FP16 and `70.5 TFLOP/s` BF16 in `20x 4096^3` RX 9060 XT tests), and MLX reports the GPU architecture as `amdgpu_gfx12`.
* Metal 4, FP8 WMMA, MPS, and Core ML: hardware 16x16x16 WMMA `matmul2d` (`FP16`, `BF16`, `INT8`, `UINT8`), live-verified GFX12 native FP8 WMMA (`ShaderFloat8CooperativeMatrix`, E4M3 and E5M2), `MPSMatrixMultiplication`, `MPSCNNConvolution`, and Core ML (`cpuAndGPU` and `all`) run on macOS 26.
* Scheduling and memory: per-session MES 12.1 user-mode queues isolate application work from desktop compositing, and Full-BAR hosts place Metal buffers directly in VRAM.

### Hardware video

VideoToolbox (`libgarnetvt.dylib`), system MediaExtension (`GarnetVideoDecoder.appex`), and AppleGVA (`GarnetVADriver.bundle`) share one Vulkan Video backend on VCN 5.0 with direct GPU frame writeback:

* Decode: H.264, 8/10-bit HEVC (including HEIC images), 8/10/12-bit AV1 (with film grain), and 8/10-bit VP9.
* Encode: H.264, HEVC (with B-frames and VBR), and AV1.

### Power, sensors, and fan control

* Clocks and telemetry: dynamic DPM scaling with multi-stream DML 2.1 FAMS2 v2.1 settles idle power to 26-29 W at 0 RPM on RX 9060 XT. GPU utilization, clocks, temperature, power, and fan metrics feed Activity Monitor (`IOReport` and `PerformanceStatistics`).
* VirtualSMC plugin: optional `SMCGarnetGPU.kext` publishes GPU temperature, power, core voltage, and fan keys to VirtualSMC monitoring apps such as Stats and iStat Menus. When `SMCSuperIO` or another fan plugin is loaded, `SMCGarnetGPU.kext` yields fan keys automatically to avoid conflicts.
* Fan curve and power limit: `Garnet.app` and `garnetctl` configure a persistent 5-point fan curve, Zero-RPM stop temperature and hysteresis, and a GPU power limit (PPT) offset.
* Runtime GFXOFF and ACPI S3: idle GPU power gating (`garnet-gfxoff=0` disables) and ACPI S3 sleep/wake with batched SDMA7 VRAM eviction/restore and post-D3cold display recovery (`garnet-s3=0` disables) are on by default and can be toggled in `Garnet.app`.
* Opt-in power features: runtime PM (`garnet-runpm=1`) stays off by default and can be enabled via boot arguments or `Garnet.app`.

### Security, installation, and recovery

* Full SIP BootKC: `Garnet.kext`, `GarnetAccel.kext`, `GarnetHDAU.kext`, `GarnetPCIBarCompat.kext`, `AMFIAnchor.kext`, and `GarnetAnchorInjector.kext` load from `EFI/OC/Kexts/` under Full SIP (`0x00000000`), a sealed System Volume, and AMFI enabled. AuxKC (`SIP 0x0003`) stays available as a fallback, and `Garnet.app` / `garnetctl` include a built-in BootKC migrator and dual-channel (`stable` / `cutting-edge`) release manager.
* Kernel resilience, DMA, and Full-BAR: `GarnetPCIBarCompat.kext` preserves 8/16/32 GB Full-BAR apertures on macOS 26. The kernel maintains a Host-RAM GPUVM page-table shadow for recovery, a PCIe link-loss guard, and trusted EFI `<4 GiB` `ramtop` detection on AMD and high-TOLUD hosts. GPU DMA routes through `IODMACommand::kMapped` and a 1 GiB `VMID 0` GART (`32 x 16 MiB` paging slots, lazy TLB invalidation, 256-entry persistent DMA cache, hang quarantine, and S3 teardown). Because macOS `AppleVTD` drives Intel VT-d (`DMAR`) and has no native AMD-Vi (`IVRS`) driver, AMD hosts run physical passthrough with no IOMMU overhead (`Garnet,IommuStatus = "off-no-iommu"`, verified on AMD AM5 with 0 bounce fallbacks and 0 VM faults). Intel hosts with `DisableIoMapper = false` share the same path for hardware IOVA compatibility alongside VT-d peripherals (untested on bare-metal Intel VT-d; see [docs/rdna4/applevtd-iommu.md](docs/rdna4/applevtd-iommu.md)).
* Management and safety: `Garnet.app` and `garnetctl` handle OpenCore configuration, installation, verification, privacy-scrubbed diagnostics export (removing usernames, hostnames, hardware IDs, and private IPs; including `IOAccelResource2` prepare failures, BO allocation pool state, and `Garnet,LastVmFault*` IORegistry telemetry), and per-app controls. A 2-failure boot watchdog pauses the driver after failed boots, and `GarnetRecover.efi` provides Safe Boot, uninstall, and option `[4]` Small-BAR fallback directly from the OpenCore Picker.

## Supported GPUs

| Graphics card | PCI ID | Silicon | Status (`v0.3.1`) |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified (`0.3.1` Pure BootKC under Full SIP `0x00000000` + AMFI Enabled + SSV Sealed, incl. `0.3.0 -> 0.3.1` DMG in-place upgrade, single-HDMI 4K@120Hz FRL + audio, dual-display DP 5K@160Hz + HDMI 4K@120Hz, ACPI S3 D3cold wake, and `mpv` Vulkan SDR/HDR10/DV) |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Supported (`0.3.0+` VBIOS-reserved VRAM slack fix) |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported (`0.3.0+` fixes Issue #22) |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 (`gfx1200`) | Experimental (untested) |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 (`gfx1201`) | Experimental (untested) |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked |

Release DMGs bundle both Navi 44 and Navi 48 firmware and select the matching set at boot. Experimental Navi 48 SKUs require enabling experimental Navi 48 support in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Bench measurements (RX 9060 XT 16 GB)

Measured on a single Radeon RX 9060 XT 16 GB running macOS 26.x with Full-BAR enabled and AMFI on (`v0.3.1`, `v0.3.0`, and `v0.2.7` validation series; full GPU and host CPU overhead baseline in [docs/decisions/v030-performance-baseline.md](docs/decisions/v030-performance-baseline.md) and [CHANGES.md](CHANGES.md)). Other RDNA 4 cards scale with compute unit count, memory bandwidth, and clock targets.

| Workload | Result |
| --- | --- |
| Apple MLX Metal 3 GFX12 WMMA (`20x 4096^3`) | BF16 `70.47 TFLOP/s` (`39.01 ms`), FP16 `53.66 TFLOP/s` (`51.22 ms`) |
| Metal 4 WMMA GEMM (`test-metal4-gemm`, `2048^3`) | FP16 `57.03 TFLOP/s`, BF16 `57.52 TFLOP/s`, UINT8 `110.09 TOPS`; native FP8 WMMA (`E4M3`/`E5M2`) `max_abs_err = 0` at `128^3` |
| MPS and Core ML (`20x 2048^3` / 3x3 CNN) | MPS FP16 matmul `9.75 TFLOP/s`, FP32 matmul `7.01 TFLOP/s`, FP32 CNN `11.05 TFLOP/s`; Core ML `cpuAndGPU`/`all` pass |
| MetalFX FSR 3.1.6 (`test-metalfx-pathtracer`) | 4/4 pass: `fsr3-upscale 0.332 ms`, `fsr3-framegen 0.676 ms` (`2,957.7` effective fps) |
| Metal steady-state dispatch and bandwidth (`v0.3.0`) | `compute_100x4MiB` `564.77 GB/s`, `blit_50x4MiB` `383.56 GB/s`, `10,000` draws `9.45 ms`; opt-in `GARNET_NATIVE_PM4=1` boosts `garnet_perf_bench` blit `1.89x` (`325.79` vs `172.32 GB/s`) and cold compile `2.4x` (`3.58` vs `8.57 ms`) |
| RADV & `GarnetMetal` cold-start (`v0.3.0`) | `dlopen(libvulkan_radeon.dylib)` `201.18 -> 2.84 ms` (`70.9x`), `MTLCopyAllDevices()` `226.73 -> 25.80 ms` (`8.79x`), cold `newCommandQueue` `109.91 -> 7.53 ms` (`14.60x`), total cold probe `336.98 -> 34.30 ms` (`9.82x`), System Settings ExtensionKit first-pass `-41.7%` to `-59.4%` |
| 4K@160Hz HDR10 desktop (`3008x1692@160Hz`, 15 s) | `159.9 FPS` (`p50 = 6.25 ms`, `p99 = 6.77 ms`), dual-display DP 4K@160Hz HDR10 + HDMI 4K@120Hz under Full SIP |
| VCN 5.0 4K10 HEVC hardware decode | 1 stream `383.7 fps`, 2 streams `212-214 fps` each, 8 concurrent streams `58-60 fps` each |
| VCN 5.0 1080p hardware encode | H.264 `70.1 fps`, HEVC `312.4 fps` |
| Idle power (FAMS2 v2.1 + MES UMQ) | `26-29 W`, `0 RPM` (`31 MHz`, `2%` busy) |

## Known limits (`v0.3.1`)

* `RX 9060` (`rev 0xC7`) and `Radeon AI PRO R9700 / R9700S` (`1002:7551`) remain experimental; `R9600D` (`rev 0xC8`) is blocked.
* Hardware IOMMU (`AppleVTD`): macOS drives Intel VT-d (`DMAR`) and lacks a native AMD-Vi (`IVRS`) driver. On AMD hosts (including AM5), GPU DMA runs in physical passthrough mode (`Garnet,IommuStatus = "off-no-iommu"`) over the 1 GiB `VMID 0` GART (verified on AMD AM5). Garnet's hardware IOVA path for Intel VT-d (`DisableIoMapper = false`) is untested on bare-metal Intel hardware.
* Passive DP++ adapters, HDMI TMDS YCbCr 4:2:0 output, and live physical monitor HDCP 1.4/2.3 encryption remain unverified.
* Runtime PM (`garnet-runpm=1`) stays opt-in (default off); runtime GFXOFF (`garnet-gfxoff=0` disables) and ACPI S3 sleep/wake (`garnet-s3=0` disables) are on by default.
* Hosts with an unclaimed integrated GPU enabled in BIOS can hit a ~90 s macOS sleep delay before entering S3; disable the unused iGPU in BIOS or load an iGPU driver for instant sleep entry.
* Virtual machines, multi-RDNA 4 setups, and Apple Silicon GPU families are unsupported.

## Install

> [!WARNING]
> Disable Garnet with `garnet=0` or uninstall it before installing any macOS Software Update. System updates rebuild the kernel collection and can prevent booting until a matching Garnet release is ready. If you use Full-BAR, switch back to Small-BAR first or use `GarnetRecover.efi` option `[4]` if an update breaks Full-BAR booting.

BootKC (recommended) loads from `EFI/OC/Kexts/` and runs under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`; AuxKC (`SIP 0x0003`) installs into `/Library/Extensions` as a compatibility fallback. BootKC users upgrading from `0.3.0` or `0.2.x` must update OpenCore EFI before rebooting so EFI kexts match the installed `0.3.1` userspace stack.

### 1. Prepare BIOS and `Garnet.app`

Enable Above 4G Decoding and Re-Size BAR Support in BIOS, disable CSM, and set Primary Display to PCIe / PEG if an iGPU is enabled. Download `Garnet-0.3.1-RDNA4-macOS26.dmg` from [GitHub Releases](https://github.com/InSnh-Gd/GarnetRX/releases), drag `Garnet.app` to `/Applications`, and clear quarantine (`Garnet.app` automatically follows the system language between English and Simplified Chinese, with a live switcher in the sidebar footer and `View > Language`):

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

### 2. Configure OpenCore

Mount your EFI partition, open `Garnet.app` -> `OpenCore & EFI`, pick BootKC (recommended) or AuxKC, and click `Configure OpenCore…`. CLI equivalent:

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

### 3. Install, reboot, and verify

On a Full SIP (`0x00000000`) host, unlock filesystem protection (`0x0002`) from `Garnet.app` (or `garnetctl sip unlock-fs`) and reboot first so `/Library/GPUBundles` can be written. Then install from `Garnet.app` -> `Install & Updates` (or via CLI), update OpenCore EFI if prompted, reboot, and verify:

```sh
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc
# After reboot:
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

Re-lock Full SIP (`0x00000000`) from `Garnet.app` afterward if you want Full SIP active. Full install instructions, iGPU coexistence notes, troubleshooting, OpenCore recovery, uninstall steps, and all `garnetctl` subcommands live in [docs/INSTALL.md](docs/INSTALL.md).

<details>
<summary>Common boot arguments (quick reference)</summary>

| Boot argument | Effect |
| --- | --- |
| `garnet=0` | Disable Garnet completely and boot in basic EFI-GOP mode (safe before macOS updates). |
| `garnet-hdmi-frl=0` | Disable HDMI 2.1 FRL and force legacy HDMI TMDS mode. |
| `garnet-multi-display=0` | Disable automatic secondary DisplayPort/HDMI bring-up (primary display only). |
| `garnet-hdr10=0`, `garnet-vrr=0`, `garnet-hwcursor=0` | Individually disable HDR10, FreeSync VRR, or hardware cursors for triage. |
| `garnet-hdr-refwhite=<80..1000>`, `garnet-hdr-slider=<0\|1\|2>` | Adjust HDR10 SDR desktop white luminance in nits (`0`/unset = `203` nits hardware bypass; also tunable live via `garnetctl display-options set --hdr-refwhite <nits\|auto> --live`), or control HDR10 macOS brightness slider bridging (`0` = off, `1`/unset = auto on locked-DDC monitors, `2` = force in HDR10 while keeping SDR DDC isolated). |
| `garnet-dcc=0`, `garnet-dcc-scanout=0` | Disable default-ON GFX12 Inline DCC VRAM compression globally or for display scanout only. |
| `garnet-gva=0`, `garnet-vt=0` | Disable AppleGVA or VideoToolbox hardware video (useful when keeping an Intel iGPU for Quick Sync). |
| `garnet-gfxoff=0` | Disable default-ON runtime GFXOFF idle GPU power gating. |
| `garnet-s3=0` | Disable default-ON ACPI S3 deep sleep and restore the system sleep veto. |
| `garnet-runpm=1` | Enable opt-in runtime PM (experimental). |
| `garnet-watchdog=0` | Bypass the 2-failure boot watchdog on the current boot. |

Full boot-arg and `GARNET_*` environment variable tables are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

</details>

## Architecture

```text
  Metal / OpenGL / Vulkan / OpenCL / Video / Audio apps
          │                  │                  │
          ▼                  ▼                  ▼
     GarnetMetal        Mesa RADV ICD     Display Audio HAL
  (Metal, GL, FX, VT)  (Vulkan, Zink, CL)       │
          │                  │                  │
          ▼                  ▼                  ▼
    GarnetAccel  ◄─────── User-kernel ABI   GarnetHDAU
          │                                     │
          ▼                                     ▼
       Garnet  (GPU, DCN 4.01 display, VCN 5.0, SMU) ──► SMCGarnetGPU (optional)
          ▲
          │  Full-BAR 64-bit PCI aperture helper (optional)
  GarnetPCIBarCompat
```

Full module ownership, `'GRNT'` ABI `2.2`, `garnet-*` boot arguments, and `GARNET_*` environment variables are documented in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## FAQ

### Which AMD Radeon RX 9000 (RDNA 4) GPUs work on macOS 26 Tahoe Hackintosh?

Garnet targets bare-metal x86_64 OpenCore machines with Navi 44 (`RX 9060 XT` 16 GB and 8 GB) and Navi 48 (`RX 9070 XT`, `RX 9070`, `RX 9070 GRE`) GPUs. `RX 9060` (`rev 0xC7`) and `Radeon AI PRO R9700 / R9700S` (`1002:7551`) remain experimental and untested on hardware; `R9600D` (`rev 0xC8`), virtual machines, multi-RDNA 4 setups, and Apple Silicon Macs are unsupported.

### How is Garnet different from WhateverGreen, and does it require disabling SIP?

`WhateverGreen.kext` patches Apple's built-in AMD graphics drivers, which do not include RDNA 4 support. Garnet is a standalone kernel and userspace driver stack with native DCN 4.01 display output, Metal 2/3/4, Vulkan 1.4, and VCN 5.0 video. In BootKC mode with `AMFIAnchor`, it runs under Full SIP (`0x00000000`) and a sealed System Volume with AMFI enabled. AuxKC (`SIP 0x0003`) stays available as a fallback.

### Are Metal 4, Apple MLX, Vulkan, and VCN 5 hardware video accelerated?

Yes. `GarnetMetal.bundle` runs Metal 2, 3, and 4 (including hardware ray tracing, Inline DCC VRAM compression, and WMMA matrix operations across FP16, BF16, INT8, UINT8, and FP8), Apple MLX FP16/BF16 matrix acceleration, and OpenGL 4.1 on Metal (plus live-verified Zink OpenGL 4.6 and OpenCL 3.0). Mesa RADV provides native Vulkan 1.4, and VCN 5.0 drives hardware decode (H.264, 10-bit HEVC/HEIC, AV1, VP9) and encode (H.264, HEVC, AV1) across VideoToolbox, MediaExtension, and AppleGVA.

### Why is the repository named `GarnetRX` when kexts and `Garnet.app` are still named `Garnet`?

Only the GitHub repository slug changed so the driver is easier to find in Radeon RX searches. Keeping `Garnet.kext`, `GarnetAccel.kext`, `GarnetMetal.bundle`, `Garnet.app`, `garnetctl`, `garnet-*` boot-args, and OpenCore `config.plist` entries unchanged avoids breaking existing installations and upgrade scripts.

## Development

* [Building from source](BUILDING.md)
* [Contributing](CONTRIBUTING.md)
* [Engineering decisions](docs/decisions/README.md) and [Invariants](docs/INVARIANTS.md)
* [Changelog](CHANGELOG.md), [Bench log](CHANGES.md), and [Documentation index](docs/README.md)

## Related projects

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless)
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x)
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT; Garnet fork at [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa))
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later; Garnet fork at [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan))
* [NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) (Direct native `AIR -> NIR -> ACO` compiler track for `cutting-edge`)

Full attributions live in [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md).

## License

Garnet is licensed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnet_m2vrt.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source is stored in this repository. Copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle AMD GPU microcode under `LICENSE.amdgpu`; no binary firmware is stored in this repository.

AMD, Apple, Khronos, and Mesa do not sponsor or endorse Garnet.
