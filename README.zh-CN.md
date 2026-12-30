<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/brand/garnetrx-lockup-dark.png">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/brand/garnetrx-lockup-light.png">
    <img alt="GarnetRX" src="docs/assets/brand/garnetrx-lockup-dark.png" width="420">
  </picture>
</p>

# GarnetRX（Garnet）：macOS 26 Tahoe 黑苹果 AMD RDNA 4（RX 9000）显卡驱动

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/GarnetRX)
[![GPU: AMD RDNA 4](https://img.shields.io/badge/GPU-AMD%20RDNA%204-ED1C24)](#支持的显卡)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/GarnetRX?include_prereleases&label=Download)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![Downloads](https://img.shields.io/github/downloads/InSnh-Gd/GarnetRX/total?color=2563EB)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

[English](README.md) | 简体中文

> [!NOTE]
> **当前所在分支为 `cutting-edge`（`0.4.0-alpha`）原生研发线**，基于 [MarklarLabs/NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) 构建原生 `AIR -> NIR -> ACO -> PM4` 编译器与运行时（`GarnetMetal.bundle` 内不再依赖 `metal2vulkan` 或运行时 SPIR-V）。日常测试与发行版请使用 [`main`（`0.3.0`）](https://github.com/InSnh-Gd/GarnetRX/tree/main) 或 [`stable`（`0.2.x`）](https://github.com/InSnh-Gd/GarnetRX/tree/stable)。

Garnet（仓库地址 `InSnh-Gd/GarnetRX`）是面向裸机 x86_64 OpenCore macOS 26 Tahoe 黑苹果的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡驱动栈，覆盖图形、显示、计算、音频与视频加速，支持 Navi 48（`RX 9070 XT`、`RX 9070`、`RX 9070 GRE`）与 Navi 44（`RX 9060 XT`）。

驱动不依赖 `WhateverGreen.kext` 或外部显示插件，可在 Full SIP（`0x00000000`）或解锁 SIP 下通过 BootKC 加载而不修改 `/Library/Extensions`，并保留 AuxKC（`SIP 0x0003`）作为兼容模式。所有 kext、bundle、`Garnet.app`、`garnetctl` 与 `garnet-*` 启动参数均保持原有 `Garnet` 命名不变。

## 分支与发布渠道

| 分支 | 版本线 | 定位 |
| --- | --- | --- |
| `main` | `0.3.1` | 正式发布主线，包含 `libgarnet_m2vrt.dylib` ABI v2、RADV Darwin 稀疏入口点表（`LC_DYLD_CHAINED_FIXUPS`）及 `mpv` / Vulkan 同步修复、`GarnetMetal` 冷启动优化、内置 FSR 3.1.6 MetalFX、GFX12 WMMA（FP16/BF16/INT8/UINT8/FP8）、单 HDMI 4K@120Hz FRL 与主屏 HDMI 回退、HDR10 SDR 参考白调节、ACPI S3 D3cold Inline DCC 与光标恢复、BootKC 迁移器、`'GRNT'` ABI `2.2` 只读 Timeline 页、动态 `RAM/3` GTT 上限、Host-RAM GPUVM 页表影子副本、内核锁序与忙等待加固，以及支持简体中文与英文的 `Garnet.app`。 |
| `stable` | `0.2.x` | `v0.2.x` 稳定性与缺陷修复维护分支。 |
| `cutting-edge` | `alpha`（原生） | 基于独立仓库 [MarklarLabs/NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD) 的原生 `AIR -> NIR -> ACO -> PM4` 编译器与运行时研发分支（`0.4.0-alpha`，在 `GarnetMetal.bundle` 内移除 `metal2vulkan` 与 Vulkan 依赖，RADV 仅保留为独立的 Vulkan 1.4 与 Zink OpenGL 4.6 ICD）。 |

## 功能概览

| 模块 | 核心能力（`v0.3.1`） |
| --- | --- |
| 显示与音频 | 最高 4 屏 DisplayPort（含 DP 2.0/2.1 UHBR）与默认开启的 HDMI 2.1 FRL + DSC 输出，最高支持 4K@160Hz、10 位 SDR 与原生 HDR10、可调 HDR10 SDR 参考白（`80–1000` nit）与锁定 HDR 亮度滑块桥接、多流 DML 2.1 FAMS2 v2.1、5 档 HiDPI、主副屏硬件光标、旋转、FreeSync VRR、DDC/CI 亮度调节，以及独立 `GarnetHDAU.kext` 音频。 |
| 图形与游戏 | 基于 `libgarnet_m2vrt.dylib` ABI v2 的原生 Metal 2、3、4（含硬件光追、GFX12 Inline DCC 显存压缩、零拷贝平铺显存扫描输出，以及可选的原生 GFX12 PM4 直发路径 `GARNET_NATIVE_PM4=1`）；基于 Metal 的 OpenGL 4.1 与已实机验证的 Zink OpenGL 4.6（`GarnetZinkGLDriver.bundle`）；RADV 原生 Vulkan 1.4；OpenCL 3.0 ICD；内置 FSR 3.1.6 MetalFX 超分与帧生成。 |
| AI 与计算 | Apple MLX Metal 3 GFX12 WMMA（RX 9060 XT 实测 FP16 `53.7 TFLOP/s`、BF16 `70.5 TFLOP/s`）、Metal 4 `matmul2d` WMMA（`FP16`/`BF16`/`INT8`/`UINT8`）、已实机验证的 GFX12 原生 FP8 WMMA（`ShaderFloat8CooperativeMatrix`）、MPS、Core ML、每会话 MES 12.1 用户态队列，以及 Full-BAR 显存直接驻留。 |
| 硬件视频 | 基于 VCN 5.0 的统一 Vulkan Video 后端，覆盖 VideoToolbox、MediaExtension 与 AppleGVA 的硬解（H.264、10 位 HEVC/HEIC、AV1、VP9）及硬编（H.264、含 B 帧 HEVC、AV1）。 |
| 电源、传感器与风扇 | 多流 DML 2.1 FAMS2 v2.1 动态调频与节能、默认开启的运行时 GFXOFF 与 ACPI S3 休眠/唤醒、活动监视器 GPU 统计、可选 `SMCGarnetGPU.kext` VirtualSMC 传感器（Stats、iStat Menus）、5 点持久化风扇曲线、Zero-RPM 控制与 GPU 功耗墙（PPT）调节。 |
| 安全、安装与恢复 | Full SIP（`0x00000000`）BootKC 与 `AMFIAnchor`、支持中英双语的 `Garnet.app` 与 `garnetctl`（内置 BootKC 迁移器与双渠道发布管理）、Host-RAM GPUVM 页表影子副本、PCIe 链路断开保护、1 GiB `VMID 0` GART `IODMACommand::kMapped` DMA（物理地址直通已在 AMD AM5 验证，Intel `AppleVTD` 尚未实机验证）、自动脱敏诊断导出、两次失败看门狗（含无持久化 NVRAM 主机的磁盘回退），以及 `GarnetRecover.efi` OpenCore 菜单恢复。 |

### 显示与音频

Garnet 直接驱动 DCN 4.01 显示引擎，支持最多 4 路 DisplayPort 与 HDMI 输出：

* 链路与高刷新率：支持 DisplayPort 1.4/2.0/2.1（HBR3、UHBR）以及默认开启的 HDMI 2.1 FRL + DSC，最高支持 4K@160Hz（已在单 HDMI 4K@120Hz FRL 与 DP+HDMI 双屏实机验证）。主副屏 HDMI FRL 训练或高位深 SDR TMDS 无法稳定握持时，会自动回退到 FRL+DSC 或 8 位 TMDS，同时保持 HDR10 严格 `>= 10 bpc` 失败保护。
* 色彩、HDR10 与参考白：支持带抖动的 10 位 SDR、DisplayPort 原生及 HiDPI 缩放分辨率下的 HDR10（PQ 与 BT.2020），并在 HDMI 显示器上保留原生颜色描述文件。通过 `garnet-hdr-refwhite` 与 `garnetctl display-options` 可调节 HDR10 下桌面 SDR 参考白亮度（经 DCN 4.01 `MPCC_OGAM` PQ LUT 支持 `80–1000` nit，`203` nit 硬件直通），`garnet-hdr-slider` 可在 HDR10 锁定显示器 DDC 时桥接 macOS 亮度滑块。
* 多屏与桌面响应：支持多流 DML 2.1 FAMS2 v2.1 与 `GarnetDisplayPipe` 的 GFX12 `SW_64KB_2D` 零拷贝平铺显存扫描输出，默认启用 Inline DCC 显存压缩（经独立 MMHUB VMID 15 `PTE.DCC` 页表映射与 DML 2.1 MCACHE 分配，覆盖主屏、副屏与 2:1 ODM 双管线）；主屏与副屏均支持硬件光标、90°/180°/270° 旋转，以及 FreeSync 可变刷新率（默认待命，在 macOS 系统设置中开启后生效）。
* 亮度、音频与 HDCP：主副屏均支持在系统设置与控制中心直接进行 DDC/CI 亮度调节；DisplayPort/HDMI 音频由独立的 `GarnetHDAU.kext` 与 `GarnetDisplayAudio.driver` 提供。内核已接入 PSP 14.0.x ASD 与 DCN 4.01 HDCP 1.4/2.3 硬件控制器，但物理显示器实机 HDCP 加密仍为实验性状态且尚未验证。

### 图形、游戏与超分

* 基于 ABI v2 的 Metal 2、3、4：`GarnetMetal.bundle` 通过 Mesa RADV 与 `libgarnet_m2vrt.dylib` ABI v2 在显卡上承载 WindowServer 与 Metal 应用（已彻底移除旧版 `libgarnetxlate.dylib` 路径）。支持硬件光线追踪（多级加速结构、光线查询与动态模糊）、Raster Order Groups、`VK_EXT_depth_clip_enable` 动态深度裁剪/钳制分离、Argument Buffers、Indirect Command Buffers、Metal Heaps、Small-BAR GTT 描述符环、Safari/WebKit 沙盒 WebGL（修复了沙盒 Full-BAR 检测与多进程 GTT 耗尽问题）、Electron/Chromium `IOSurface` 稳定性、`WindowServer` 共享 Timeline 等待线程绕过，以及按应用区分的性能配置与排除列表。
* 原生 GFX12 PM4 快速路径（可选）：开启 `GARNET_NATIVE_PM4=1` 后，计算、拷贝与 3D 渲染可直接下发 GFX12 PM4 命令包，在 RX 9060 XT 上 `garnet_perf_bench` 拷贝带宽提升 `1.89x`（`325.79` vs `172.32 GB/s`）、冷编译提速 `2.4x`（`3.58` vs `8.57 ms`），计算与万次绘制吞吐与 RADV 持平（详见 [docs/decisions/v030-performance-baseline.md](docs/decisions/v030-performance-baseline.md)）。
* Inline DCC 显存压缩：默认开启 RDNA 4（GFX12）硬件无损增量色彩压缩（`PTE.DCC`，无需独立元数据缓冲区），覆盖 GPU 渲染目标、显存纹理及 DCN 4.01 零拷贝显示扫描输出（`SW_64KB_2D`，支持 4-BPP SDR/10 位及 8-BPP FP16 HDR10），降低桌面合成与 3D 渲染的显存带宽占用（`garnet-dcc=0` 全局关闭，`garnet-dcc-scanout=0` 仅关闭显示扫描压缩）。
* OpenGL、Vulkan 与 OpenCL：默认通过 Metal 承载硬件 OpenGL 4.1（`AppleMetalOpenGLRenderer`）；另提供已实机验证的 Zink OpenGL 4.6 / GLES 3.2（`GarnetZinkGLDriver.bundle`，含 Minecraft 启动参数集成）、RADV 原生 Vulkan 1.4（`VK_EXT_metal_surface`，带 Steam 与 CrossOver/Wine WSI 集成）以及独立的 OpenCL 3.0 ICD。
* MetalFX 与帧生成：`MTLFXSpatialScaler`、`MTLFXTemporalScaler`、`MTLFXFrameInterpolator` 与 `MTL4FX` 基于内置 AMD FidelityFX FSR 3.1.6 计算管线实现超分与帧生成；同时支持可选的 AFMF / WMMA 帧生成以及外部 FSR 4 提供商插件接口。

### AI、机器学习与计算

* Apple MLX：FP16 与 BF16 矩阵运算走 RDNA 4 Metal 3 GFX12 WMMA 硬件矩阵单元（RX 9060 XT `20x 4096^3` 实测 FP16 `53.7 TFLOP/s`、BF16 `70.5 TFLOP/s`），架构识别为 `amdgpu_gfx12`。
* Metal 4、FP8 WMMA、MPS 与 Core ML：支持 16x16x16 硬件 WMMA `matmul2d`（`FP16`、`BF16`、`INT8`、`UINT8`）、已实机验证的 GFX12 原生 FP8 WMMA（`ShaderFloat8CooperativeMatrix`，E4M3/E5M2）、`MPSMatrixMultiplication`、`MPSCNNConvolution` 以及 macOS 26 下的 Core ML（`cpuAndGPU` 与 `all`）。
* 调度与显存：每会话 MES 12.1 用户态队列将应用负载与桌面合成隔离，Full-BAR 机器下 Metal 缓冲区可直接驻留显存。

### 硬件视频

VideoToolbox（`libgarnetvt.dylib`）、系统媒体扩展（`GarnetVideoDecoder.appex`）与 AppleGVA（`GarnetVADriver.bundle`）统一走 VCN 5.0 的 Vulkan Video 后端，并直接由 GPU 回写视频帧：

* 硬解：H.264、8/10 位 HEVC（含 HEIC 图像）、8/10/12 位 AV1（含胶片颗粒）以及 8/10 位 VP9。
* 硬编：H.264、HEVC（含 B 帧与 VBR）以及 AV1。

### 电源、传感器与风扇控制

* 频率与监测：动态 DPM 调频配合多流 DML 2.1 FAMS2 v2.1 可在 RX 9060 XT 待机时回落至 26–29 W、0 RPM。GPU 占用率、频率、温度、功耗与风扇指标接入活动监视器（`IOReport` 与 `PerformanceStatistics`）。
* VirtualSMC 插件：可选的 `SMCGarnetGPU.kext` 向 Stats、iStat Menus 等工具输出 GPU 温度、功耗、核心电压与风扇读数。检测到 `SMCSuperIO` 或其他风扇插件时，会自动让出风扇键位避免冲突。
* 风扇曲线与功耗墙：可通过 `Garnet.app` 与 `garnetctl` 配置持久化 5 点风扇曲线、Zero-RPM 停转温度与迟滞，以及 GPU 功耗上限（PPT）偏移。
* 运行时 GFXOFF 与 ACPI S3 休眠：空闲 GPU 门控节能（`garnet-gfxoff=0` 可关闭）与 ACPI S3 深度休眠/唤醒（含 SDMA7 显存批量换出恢复与 D3cold 唤醒后显示重建，`garnet-s3=0` 可关闭）均已默认开启，可在 `Garnet.app` 中按需开关。
* 可选节能项：运行时电源管理（`garnet-runpm=1`）默认关闭，可按需通过启动参数或 `Garnet.app` 开启。

### 安全、安装与恢复

* Full SIP BootKC：`Garnet.kext`、`GarnetAccel.kext`、`GarnetHDAU.kext`、`GarnetPCIBarCompat.kext`、`AMFIAnchor.kext` 与 `GarnetAnchorInjector.kext` 直接从 `EFI/OC/Kexts/` 加载，可在 Full SIP（`0x00000000`）、已封存系统卷与 AMFI 开启下运行；AuxKC（`SIP 0x0003`）保留作为兼容模式。`Garnet.app` 与 `garnetctl` 内置 BootKC 迁移器与双渠道（`stable` / `cutting-edge`）发布管理。
* 内核稳健性、DMA 与 Full-BAR：`GarnetPCIBarCompat.kext` 用于 macOS 26 下的 8/16/32 GB Full-BAR 空间兼容。内核内置用于恢复的 Host-RAM GPUVM 页表影子副本、PCIe 链路断开保护，并修复了 AMD 与高 TOLUD 主板上的 EFI `<4 GiB` `ramtop` 内存识别。GPU DMA 通过 `IODMACommand::kMapped` 与扩展至 1 GiB 的 `VMID 0` GART 运行（`32 x 16 MiB` 并发分页槽、延迟 TLB 失效、256 项持久 DMA 缓存、挂起隔离与 S3 休眠清理）。macOS 的 `AppleVTD` 仅驱动 Intel VT-d（`DMAR`），没有原生 AMD-Vi（`IVRS`）驱动，因此 AMD 平台运行在无 IOMMU 开销的物理地址直通模式（`Garnet,IommuStatus = "off-no-iommu"`，已在 AMD AM5 实机验证 0 次 CPU 中转回退与 0 次 VM 故障）；开启 `DisableIoMapper = false` 的 Intel 平台通过同一路径与依赖 VT-d 的外设兼容（Intel VT-d 实机尚未验证，详见 [docs/rdna4/applevtd-iommu.md](docs/rdna4/applevtd-iommu.md)）。
* 管理与保护：`Garnet.app` 与 `garnetctl` 提供 OpenCore 配置、安装、校验、自动脱敏诊断打包（自动抹去用户名、主机名、硬件标识与局域网 IP，包含 `IOAccelResource2` prepare 失败记录、BO 分配池状态与 `Garnet,LastVmFault*` IORegistry 遥测）及单应用配置。两次失败看门狗在启动失败后自动停泊驱动，`GarnetRecover.efi` 支持在 OpenCore 启动菜单直接进入安全启动、卸载或使用选项 `[4]` 切回 Small-BAR。

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 核心 | 状态（`v0.3.1`） |
| --- | --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已实机验证（`0.3.1` Full SIP `0x00000000` + AMFI 开启 + SSV 封存纯 BootKC，含 `0.3.0 -> 0.3.1` DMG 原位升级、单 HDMI 4K@120Hz FRL 与音频、双屏 DP 5K@160Hz + HDMI 4K@120Hz、ACPI S3 D3cold 唤醒及 `mpv` Vulkan SDR/HDR10/杜比视界） |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已支持（`0.3.0+` 修复 VBIOS 保留显存余量） |
| Radeon RX 9070 XT（16 GB，rev `0xC0`） | `1002:7550` | Navi 48（`gfx1201`） | 已支持 |
| Radeon RX 9070（16 GB，rev `0xC3`） | `1002:7550` | Navi 48（`gfx1201`） | 已支持 |
| Radeon RX 9070 GRE（12 GB，rev `0xC2`） | `1002:7550` | Navi 48（`gfx1201`） | 已支持（`0.3.0+` 修复 Issue #22） |
| Radeon RX 9060（8 GB，rev `0xC7`） | `1002:7590` | Navi 44（`gfx1200`） | 实验性（未实机测试） |
| Radeon AI PRO R9700 / R9700S（32 GB，rev `0xC0`/`0xC1`） | `1002:7551` | Navi 48（`gfx1201`） | 实验性（未实机测试） |
| Radeon AI PRO R9600D kicker（rev `0xC8`） | `1002:7551` | Navi 48 kicker | 不支持 |

发行版 DMG 同时包含 Navi 44 与 Navi 48 微码，启动时按硬件自动选择。实验性 Navi 48 型号需在 `Garnet.app` 中勾选实验性 Navi 48 支持，或在 `garnetctl install` 中传入 `--experimental-navi48`。

## 实机测量数据（RX 9060 XT 16 GB）

以下数据在单张 Radeon RX 9060 XT 16 GB、macOS 26.x、Full-BAR 与 AMFI 开启环境下测得（`v0.3.1`、`v0.3.0` 与 `v0.2.7` 验证序列；完整 GPU 与主机 CPU 开销基线见 [docs/decisions/v030-performance-baseline.md](docs/decisions/v030-performance-baseline.md) 与 [CHANGES.md](CHANGES.md)）。其他 RDNA 4 型号会随计算单元规模、显存带宽与频率目标变化。

| 测试项 | 实测结果 |
| --- | --- |
| Apple MLX Metal 3 GFX12 WMMA（`20x 4096^3`） | BF16 `70.47 TFLOP/s`（`39.01 ms`），FP16 `53.66 TFLOP/s`（`51.22 ms`） |
| Metal 4 WMMA 矩阵乘（`test-metal4-gemm`，`2048^3`） | FP16 `57.03 TFLOP/s`，BF16 `57.52 TFLOP/s`，UINT8 `110.09 TOPS`；原生 FP8 WMMA（`E4M3`/`E5M2`）`128^3` 误差 `max_abs_err = 0` |
| MPS 与 Core ML（`20x 2048^3` / 3x3 卷积） | MPS FP16 矩阵乘 `9.75 TFLOP/s`、FP32 矩阵乘 `7.01 TFLOP/s`、FP32 卷积 `11.05 TFLOP/s`；Core ML `cpuAndGPU`/`all` 通过 |
| MetalFX FSR 3.1.6（`test-metalfx-pathtracer`） | 4/4 通过：`fsr3-upscale 0.332 ms`，`fsr3-framegen 0.676 ms`（等效 `2,957.7 fps`） |
| Metal 稳态调度与显存带宽（`v0.3.0`） | `compute_100x4MiB` `564.77 GB/s`，`blit_50x4MiB` `383.56 GB/s`，`10,000` 次绘制 `9.45 ms`；可选 `GARNET_NATIVE_PM4=1` 使 `garnet_perf_bench` 拷贝提升 `1.89x`（`325.79` vs `172.32 GB/s`）、冷编译快 `2.4x`（`3.58` vs `8.57 ms`） |
| RADV 与 `GarnetMetal` 冷启动（`v0.3.0`） | `dlopen(libvulkan_radeon.dylib)` `201.18 -> 2.84 ms`（`70.9x`），`MTLCopyAllDevices()` `226.73 -> 25.80 ms`（`8.79x`），冷 `newCommandQueue` `109.91 -> 7.53 ms`（`14.60x`），冷启动总探针 `336.98 -> 34.30 ms`（`9.82x`），系统设置 ExtensionKit 首次加载 `-41.7%` 至 `-59.4%` |
| 4K@160Hz HDR10 桌面（`3008x1692@160Hz`，15 秒） | `159.9 FPS`（`p50 = 6.25 ms`，`p99 = 6.77 ms`），Full SIP 下双屏 DP 4K@160Hz HDR10 + HDMI 4K@120Hz 零拷贝输出 |
| VCN 5.0 4K10 HEVC 硬解 | 单路 `383.7 fps`，2 路各 `212–214 fps`，8 路并发各 `58–60 fps` |
| VCN 5.0 1080p 硬编 | H.264 `70.1 fps`，HEVC `312.4 fps` |
| 待机功耗（FAMS2 v2.1 + MES 用户态队列） | `26–29 W`、`0 RPM`（`31 MHz`、`2%` 占用） |

## 已知限制（`v0.3.1`）

* `RX 9060`（`rev 0xC7`）与 `Radeon AI PRO R9700 / R9700S`（`1002:7551`）仍为实验性；`R9600D`（`rev 0xC8`）已被拦截。
* 硬件 IOMMU（`AppleVTD`）：macOS 仅驱动 Intel VT-d（`DMAR`），没有原生 AMD-Vi（`IVRS`）驱动。AMD 平台（含 AM5）下 GPU DMA 运行在 1 GiB `VMID 0` GART 的物理地址直通模式（`Garnet,IommuStatus = "off-no-iommu"`，已在 AMD AM5 实机验证）；Intel VT-d（`DisableIoMapper = false`）硬件 IOVA 兼容路径尚未在 Intel 实机验证。
* 被动 DP++ 转接、HDMI TMDS YCbCr 4:2:0 输出与物理显示器实机 HDCP 1.4/2.3 加密尚未验证。
* 运行时电源管理（`garnet-runpm=1`）目前默认关闭；运行时 GFXOFF（`garnet-gfxoff=0` 可关闭）与 ACPI S3 深度休眠（`garnet-s3=0` 可关闭）默认开启。
* 如果主板开启了未被 macOS 接管的集成显卡，进入系统休眠前可能触发 macOS 约 90 秒的等待超时；建议在 BIOS 中关闭闲置核显，或为其加载对应驱动。
* 不支持虚拟机、同机多张 RDNA 4 显卡以及 Apple Silicon GPU 特性族。

## 安装

> [!WARNING]
> 安装任何 macOS 系统更新前，请先使用 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法启动。Full-BAR 用户在系统更新前建议先切回 Small-BAR；若更新后 Full-BAR 无法启动，可在 OpenCore 菜单使用 `GarnetRecover.efi` 选项 `[4]` 切回 Small-BAR。

BootKC（推荐）直接从 `EFI/OC/Kexts/` 加载，Full SIP（`0x00000000`）或解锁 SIP 均可运行，不修改 `/Library/Extensions`；AuxKC（`SIP 0x0003`）安装到 `/Library/Extensions`，作为兼容模式保留。从 `0.3.0` 或 `0.2.x` 升级的 BootKC 用户，必须在重启前同步更新 OpenCore EFI 中的 kext，确保与 `0.3.1` 用户态版本匹配。

### 1. 准备 BIOS 与 `Garnet.app`

在主板 BIOS 中开启 Above 4G Decoding 与 Re-Size BAR Support，关闭 CSM；同时开启核显时将 Primary Display 设为 PCIe / PEG。从 [GitHub Releases](https://github.com/InSnh-Gd/GarnetRX/releases) 下载 `Garnet-0.3.1-RDNA4-macOS26.dmg`，把 `Garnet.app` 拖入 `/Applications` 并清除隔离属性（`Garnet.app` 会自动跟随系统语言切换简体中文或英文，也可在侧边栏底部或 `显示 > 语言` 中随时切换）：

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

### 2. 配置 OpenCore

挂载 EFI 分区，打开 `Garnet.app` -> `OpenCore 与 EFI`，选择 BootKC（推荐）或 AuxKC，点击 `配置 OpenCore…`。对应命令行：

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

### 3. 安装、重启并验证

在 Full SIP（`0x00000000`）机器上，先在 `Garnet.app` 中临时解锁文件系统保护（`0x0002`，或执行 `garnetctl sip unlock-fs`）并重启，使安装器能够写入 `/Library/GPUBundles`。随后在 `Garnet.app` -> `安装与更新` 中安装（或执行命令行），按提示更新 OpenCore EFI 并重启验证：

```sh
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc
# 重启后验证：
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

如需保持 Full SIP，完成后在 `Garnet.app` 中锁回 `0x00000000` 即可。完整安装说明、核显共存、故障排障、OpenCore 恢复、完整卸载及全部 `garnetctl` 子命令见 [docs/INSTALL.zh-CN.md](docs/INSTALL.zh-CN.md)。

<details>
<summary>常用启动参数速查</summary>

| 启动参数 | 作用 |
| --- | --- |
| `garnet=0` | 完全禁用 Garnet，以基础 EFI-GOP 模式启动（macOS 系统更新前使用）。 |
| `garnet-hdmi-frl=0` | 关闭 HDMI 2.1 FRL，强制退回传统 HDMI TMDS 模式。 |
| `garnet-multi-display=0` | 关闭自动副屏 DisplayPort/HDMI 点亮（仅保留主屏）。 |
| `garnet-hdr10=0`、`garnet-vrr=0`、`garnet-hwcursor=0` | 分别关闭 HDR10、FreeSync VRR 或硬件光标，用于问题排查。 |
| `garnet-hdr-refwhite=<80..1000>`、`garnet-hdr-slider=<0\|1\|2>` | 调整 HDR10 下桌面 SDR 参考白亮度（单位 nit，`0`/未设置 = `203` nit 硬件直通；也支持 `garnetctl display-options set --hdr-refwhite <nits\|auto> --live` 热生效），或控制 HDR10 下 macOS 亮度滑块桥接模式（`0` 关闭、`1`/默认 仅在显示器锁定 DDC 亮度时自动桥接、`2` 在 HDR10 下始终桥接并保持 SDR 物理背光隔离）。 |
| `garnet-dcc=0`、`garnet-dcc-scanout=0` | 全局关闭默认开启的 GFX12 Inline DCC 显存压缩，或仅关闭显示扫描输出侧 DCC 压缩。 |
| `garnet-gva=0`、`garnet-vt=0` | 关闭 AppleGVA 或 VideoToolbox 硬件视频（保留 Intel 核显使用 Quick Sync 时常用）。 |
| `garnet-gfxoff=0` | 关闭默认开启的运行时 GFXOFF 空闲节能。 |
| `garnet-s3=0` | 关闭默认开启的 ACPI S3 深度休眠，恢复系统休眠阻止。 |
| `garnet-runpm=1` | 开启可选的运行时电源管理（实验性）。 |
| `garnet-watchdog=0` | 本次启动跳过两次失败看门狗停泊限制。 |

完整启动参数与 `GARNET_*` 环境变量列表见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

</details>

## 架构

```text
  Metal / OpenGL / Vulkan / OpenCL / 视频 / 音频应用
          │                  │                  │
          ▼                  ▼                  ▼
     GarnetMetal        Mesa RADV ICD     显示音频 HAL
  （Metal/GL/FX/VT）   （Vulkan/Zink/CL）       │
          │                  │                  │
          ▼                  ▼                  ▼
    GarnetAccel  ◄─────── 用户态/内核 ABI   GarnetHDAU
          │                                     │
          ▼                                     ▼
       Garnet  （GPU、DCN 4.01 显示、VCN 5.0、SMU） ──► SMCGarnetGPU（可选）
          ▲
          │  Full-BAR 64 位 PCI 空间辅助（按需）
  GarnetPCIBarCompat
```

完整模块归属、`'GRNT'` ABI `2.2`、`garnet-*` 启动参数与 `GARNET_*` 环境变量列表见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

## 常见问题（FAQ）

### RX 9070 XT、RX 9070、RX 9070 GRE 或 RX 9060 XT 能不能装 macOS 26 Tahoe 黑苹果？

可以。Garnet 面向裸机 x86_64 OpenCore 平台上的 Navi 44（`RX 9060 XT` 16 GB / 8 GB）与 Navi 48（`RX 9070 XT`、`RX 9070`、`RX 9070 GRE`）显卡。`RX 9060`（`rev 0xC7`）与 `Radeon AI PRO R9700 / R9700S`（`1002:7551`）仍为实验性支持且尚未实机测试；`R9600D`（`rev 0xC8`）、虚拟机、同机多张 RDNA 4 显卡以及 Apple Silicon 机型不支持。

### Garnet 与 WhateverGreen 有什么区别？必须关闭 SIP 吗？

`WhateverGreen.kext` 用于修补 macOS 自带的 AMD 驱动，而苹果原生系统不包含 RDNA 4 驱动。Garnet 是完整的独立内核与用户态驱动栈，直接提供 DCN 4.01 显示、Metal 2/3/4、Vulkan 1.4 与 VCN 5.0 硬件视频加速。使用 BootKC 模式配合 `AMFIAnchor` 时，无需关闭 SIP，可在 Full SIP（`0x00000000`）、封存系统卷与 AMFI 开启状态下运行；AuxKC（`SIP 0x0003`）保留作兼容回退。

### Metal 4、Apple MLX、Vulkan 与 VCN 5 硬件编解码是否可用？

均已支持。`GarnetMetal.bundle` 提供 Metal 2/3/4（含硬件光线追踪、Inline DCC 显存压缩与覆盖 FP16、BF16、INT8、UINT8 及 FP8 的 WMMA 矩阵加速）、Apple MLX 的 FP16/BF16 矩阵运算以及基于 Metal 的 OpenGL 4.1（另附已实机验证的 Zink OpenGL 4.6 与 OpenCL 3.0）。Mesa RADV 提供原生 Vulkan 1.4；VCN 5.0 覆盖 VideoToolbox、MediaExtension 和 AppleGVA 的硬解（H.264、10 位 HEVC/HEIC、AV1、VP9）与硬编（H.264、HEVC、AV1）。

### 为什么 GitHub 仓库改名 `GarnetRX`，驱动文件和应用还叫 `Garnet`？

仅调整 GitHub 仓库名称以便搜索 Radeon RX 系列驱动。保留 `Garnet.kext`、`GarnetAccel.kext`、`GarnetMetal.bundle`、`Garnet.app`、`garnetctl`、`garnet-*` 启动参数及 OpenCore `config.plist` 条目不变，避免影响已安装用户和升级脚本。

## 开发与文档

* [从源码构建](BUILDING.md)
* [贡献指南](CONTRIBUTING.md)
* [工程决策记录](docs/decisions/README.md) 与 [不变量台账](docs/INVARIANTS.md)
* [更新日志](CHANGELOG.md)、[实测记录](CHANGES.md) 与 [完整文档索引](docs/README.md)

## 相关项目与致谢

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT；Garnet 分支位于 [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa)）
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later；Garnet 分支位于 [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan)）
* [NativeMetal-AMD](https://github.com/MarklarLabs/NativeMetal-AMD)（`cutting-edge` 分支的原生 `AIR -> NIR -> ACO` 编译器研发路线）

完整署名见 [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md)。

## 许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（锁定在 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnet_m2vrt.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标芯片打包 AMD GPU 微码并附带 `LICENSE.amdgpu`，源码仓库不包含二进制固件。

AMD、Apple、Khronos 与 Mesa 均未赞助或背书 Garnet。
