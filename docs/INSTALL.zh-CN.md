# 安装与恢复指南

[English](INSTALL.md) | 简体中文

> [!IMPORTANT]
> Garnet 仅支持运行 macOS 26.x 的 x86_64 物理机。虚拟机、Apple Silicon、同机多张 RDNA 4 显卡以及 Radeon AI PRO R9600D（`1002:7551 rev 0xC8`）会被预检拦截。配置 OpenCore 前请先挂载 EFI 分区。

> [!NOTE]
> 单张 RDNA 4 独显可以与一张无头 Intel 或 AMD 核显共存。在 BIOS 中把 Primary Display（或 Initial Display Output）设为 PCIe / PEG，让 RDNA 4 接管显示输出。Intel 平台目前仍建议在 OpenCore 开启 `Kernel -> Quirks -> DisableIoMapper = true`（或传 `dart=0`），因为 Garnet 的 `AppleVTD`（Intel VT-d）硬件 IOVA 路径尚未在 Intel 实机验证（且无需兼容 VT-d 外设时，开启 VT-d 会增加地址翻译开销）。AMD 平台下 macOS 没有原生 AMD-Vi（`IVRS`）驱动，无论 `DisableIoMapper` 如何设置，GPU DMA 均运行在物理地址直通模式（`Garnet,IommuStatus = "off-no-iommu"`）。使用 `iMac19,1`、`iMac20,1` 或 `iMac20,2` 机型时需保留 `WhateverGreen.kext` 与 `agdpmod=pikera`（BootKC 下与 `WhateverGreen.kext` 共存尚未实机验证；无驱动的 Ryzen 核显可在 `MacPro7,1` 下直接使用）。如果保留 Intel 核显供 Quick Sync 使用，请加上 `garnet-gva=0`；若希望 Quick Sync 同时接管 VideoToolbox 的 H.264 与 HEVC，再加 `garnet-vt=0`。

> [!WARNING]
> 安装任何 macOS 系统更新（包括小版本更新）前，请先通过 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法启动。

## 安装模式对比

| 模式 | SIP 要求 | 文件位置 | 说明 |
| --- | --- | --- | --- |
| BootKC（推荐） | Full SIP（`0x00000000`）或解锁 SIP（`0x0002`、`0x0003`）下均可运行。写入或删除 `/Library/GPUBundles` 时需临时解锁文件系统保护（`0x0002` 或 `0x0003`）。 | 延迟绑定的 `Garnet.kext` 与 `GarnetAccel.kext` 位于 `EFI/OC/Kexts/`，用户态包位于 `/Library/GPUBundles`，SHA-256 校验固件位于 `/Library/Application Support/Garnet/firmware/`。 | 日常推荐使用，不修改 `/Library/Extensions` 和辅助内核集合。需要 `EFI/OC/Kexts/` 中有 `AMFIAnchor.kext` 与 `Lilu.kext`。 |
| AuxKC（兼容模式） | `0x0003`（SSV 保持密封） | `Garnet.kext` 与 `GarnetAccel.kext` 安装在 `/Library/Extensions` 和辅助内核集合，用户态包位于 `/Library/GPUBundles`。 | 作为兼容回退模式保留（支持 `garnetctl rebuild-aux`）。可选 `AMFIAnchor` 或不依赖 `Lilu.kext` 的 `amfi=0x80`。为兼容旧脚本，`garnetctl` 未传 `--mode` 时仍默认 `auxkc`。 |

## 1. 准备 BIOS 与 Garnet.app

1. 在主板 BIOS 中开启 Above 4G Decoding 与 Re-Size BAR Support，关闭 CSM；开启核显时将 Primary Display 设为 PCIe / PEG。
2. 从 [GitHub Releases](https://github.com/InSnh-Gd/GarnetRX/releases) 下载 `Garnet-<version>-RDNA4-macOS26.dmg`，将 `Garnet.app` 拖入 `/Applications`。
3. 清除系统隔离属性（或右键选择“打开”）再启动 `Garnet.app`：

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

## 2. 配置 OpenCore

1. 挂载 EFI 分区。
2. 在 `Garnet.app` -> OpenCore Assistant 中，按主界面建议选择 BAR 模式（`Full-BAR (8/16/32 GiB)` 或 `256 MiB Small-BAR`），在 Install Mode 中选择 BootKC（或兼容模式 AuxKC），并核对 AMFI Mode。BootKC 使用 `AMFIAnchor` 搭配 `EFI/OC/Kexts/Lilu.kext`；AuxKC 检测到 `Lilu.kext` 和 CA 签名包时自动使用 `AMFIAnchor`，否则回退到 `amfi=0x80`。
3. 点击 Configure OpenCore...，选择挂载的 `EFI` 目录或 `EFI/OC/config.plist`。程序会保存时间戳备份与原始基线 `config.plist.garnet-pre-garnet`，复制所需驱动和 `GarnetRecover.efi`，并校验配置。

对应命令行操作：

```sh
# BootKC（推荐；Full SIP 0x00000000 或解锁 SIP 下均可运行）
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist

# AuxKC（兼容模式）
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode auxkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

4. 如果预检提示 `SIP SETUP NEEDED`，先以关闭文件系统保护的配置（`0x0002` 或 `0x0003`）重启一次，以便安装器写入 `/Library/GPUBundles`。

## 3. 安装并重启

Full SIP（`0x00000000`）启用时，macOS 会通过 `SF_RESTRICTED` 阻止即使 `root` 权限也无法修改 `/Library/GPUBundles`。在 Full SIP 机器上安装、升级或卸载前，请在 `Garnet.app` 中点击 Temporarily Unlock Filesystem Protection (0x0002)（或运行 `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`）并重启。完成后点击 Re-lock Full SIP (0x00000000) in OpenCore（或运行 `garnetctl sip lock`）重启锁回 Full SIP；如果本身不需要开启 Full SIP，也可以直接保持解锁状态使用 BootKC。

从 `v0.2.0` 的 AuxKC 迁移到 BootKC 时，请先在 `SIP 0x0003` 下卸载旧的 `/Library/Extensions/Garnet*.kext`（`sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`），再安装 BootKC，最后按需锁回 `0x00000000`。

1. 打开 `Garnet.app` -> Install / Uninstall，选择 BootKC（或 AuxKC），等待状态变为 `READY` 后点击 Install / Upgrade Driver...。RADV Vulkan ICD 默认勾选；未实机验证的 Navi 48 型号需先勾选 Enable experimental Navi 48 support。

对应命令行操作：

```sh
# BootKC（跳过 Vulkan ICD 可加 --without-vulkan，未验证型号加 --experimental-navi48）
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

# AuxKC（兼容模式）
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
```

2. 重启进入 macOS，检查驱动状态：

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

3. 需要系统级 AV1 与 VP9 硬解时，先打开一次 `/Applications/Garnet.app`，再到 系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展 中勾选 Garnet。

## 排障、恢复与卸载

| 场景 | 操作方式 |
| --- | --- |
| 将单个应用排除出 Metal 加速 | 将 `.app` 拖入 `Garnet.app` -> Status & Denylist，或执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`。 |
| 导出脱敏诊断包 | 在 Status & Denylist 点击导出，或执行 `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`。 |
| 重建 AuxKC | 执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux`（加 `--dry-run` 预览），失败时会自动回滚。 |
| 重置启动看门狗 | 连续两次未能进入桌面时，第三次开机会自动停泊 Garnet 以便安全进入桌面（正常进入桌面 15 秒后计数清零）。如果 NVRAM 不能跨重启保存，计数会改存在磁盘上，此时第三次开机保留基本显示，只停用 GPU 加速。重新安装 Garnet 会清除磁盘计数。为减少 NVRAM 擦写，只有在 macOS、Garnet 版本或 `garnet-*` 启动参数变化之后才开始计数；配置没有变化且之前正常的系统，启动失败不会计入 NVRAM。在 Status & Denylist 重置，或执行 `sudo garnetctl watchdog reset` 后重启。 |
| 从 OpenCore 启动菜单恢复 | 选择 Garnet: Safe Boot & Recovery（`GarnetRecover.efi`）。`[1] Safe Boot Once` 仅通过 NVRAM 临时禁用本次启动，不修改 EFI 文件；`[2] Safe Boot & Uninstall Garnet` 会将当前配置备份为 `config.plist.garnet-before-recover`，还原 `config.plist.garnet-pre-garnet`，并在下次进入桌面时自动卸载（日志位于 `/Library/Logs/Garnet/recovery-complete.txt`）。macOS 安全模式（`-x`）也会自动绕过 Garnet。 |
| 手动卸载 | 确认文件系统 SIP 已解锁（`0x0002` 或 `0x0003`）以便删除 `/Library/GPUBundles`。点击 Install / Uninstall -> Uninstall Garnet...（或执行 `sudo garnetctl uninstall`），挂载 EFI 分区后点击 OpenCore Assistant -> Restore OpenCore...（或执行 `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`，缺少基线备份时加 `--strip-only`）。`restore-oc` 不会删除 `Lilu.kext` 或 `AMFIAnchor.kext`。 |

## `garnetctl` 子命令一览

| 分组 | 子命令 |
| --- | --- |
| 预检与 OpenCore | `preflight`、`validate-oc`、`configure-oc`、`restore-oc`、`multi-display`、`display-options`、`sip` |
| 安装、健康检查与恢复 | `install`、`rebuild-aux`、`uninstall`、`status`、`verify`、`watchdog` |
| 运行时、API 与性能分析 | `vt-run`、`app-profile`、`launch`、`denylist`、`vulkan`、`opengl`、`cache`、`plugin`、`fx`、`trace` |
| 导出与诊断 | `export-pcibarcompat`、`export-recovery-tool`、`export-anchor-injector`、`export-diag` |

启动参数与用户态环境变量列表见 [docs/ARCHITECTURE.md](ARCHITECTURE.md)。
