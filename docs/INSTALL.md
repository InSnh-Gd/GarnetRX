# Installing Garnet

[English](INSTALL.md) | [简体中文](INSTALL.zh-CN.md)

> [!IMPORTANT]
> Garnet runs only on bare-metal x86_64 PCs with macOS 26.x. Virtual machines, Apple Silicon Macs, hosts with more than one RDNA 4 GPU, and Radeon AI PRO R9600D (`1002:7551 rev 0xC8`) are blocked by preflight. Mount your EFI partition before configuring OpenCore.

> [!NOTE]
> One RDNA 4 GPU can coexist with a headless Intel or AMD iGPU. Set BIOS Primary Display (or Initial Display Output) to PCIe / PEG so the RDNA 4 card drives the display. On Intel systems, keep OpenCore `Kernel -> Quirks -> DisableIoMapper = true` (or pass `dart=0`) for now, because Garnet's `AppleVTD` (Intel VT-d) hardware IOVA path has not been verified on bare-metal Intel hardware yet (and VT-d adds address-translation overhead when you do not need it for VT-d-dependent peripherals). On AMD systems, macOS has no native AMD-Vi (`IVRS`) driver, so GPU DMA runs in physical passthrough mode (`Garnet,IommuStatus = "off-no-iommu"`) regardless of `DisableIoMapper`. On `iMac19,1`, `iMac20,1`, or `iMac20,2` SMBIOS, keep `WhateverGreen.kext` and `agdpmod=pikera` (BootKC coexistence with `WhateverGreen.kext` has not been verified on hardware yet; driverless Ryzen iGPUs work under `MacPro7,1`). If you keep an Intel iGPU for Quick Sync, pass `garnet-gva=0`, and add `garnet-vt=0` if you also want Quick Sync to handle VideoToolbox H.264 and HEVC.

> [!WARNING]
> Before installing any macOS Software Update, including minor point updates, disable Garnet with `garnet=0` or uninstall it. macOS updates rebuild the kernel collection and can prevent booting until a matching Garnet release is installed.

## Install modes

| Mode | SIP requirement | Installed locations | Notes |
| --- | --- | --- | --- |
| BootKC (recommended) | Runs under Full SIP (`0x00000000`) as well as unlocked SIP (`0x0002` or `0x0003`). Writing or removing `/Library/GPUBundles` requires filesystem SIP unlocked (`0x0002` or `0x0003`) during install, upgrade, or uninstall. | Late-binding `Garnet.kext` and `GarnetAccel.kext` in `EFI/OC/Kexts/`, bundles in `/Library/GPUBundles`, SHA-256 verified firmware in `/Library/Application Support/Garnet/firmware/`. | Recommended for daily use. Leaves `/Library/Extensions` and the Auxiliary Kernel Collection untouched. Requires `AMFIAnchor.kext` and `Lilu.kext` in `EFI/OC/Kexts/`. |
| AuxKC (compatibility mode) | `0x0003` (SSV stays sealed) | `Garnet.kext`, `GarnetHDAU.kext`, and `GarnetAccel.kext` in `/Library/Extensions` and the Auxiliary Kernel Collection, bundles in `/Library/GPUBundles`. | Kept for fallback (`garnetctl rebuild-aux`). Supports `AMFIAnchor` or `amfi=0x80` without `Lilu.kext`. `garnetctl` without `--mode` keeps `auxkc` as its default for older scripts. |

## 1. Prepare BIOS and Garnet.app

1. In BIOS, enable Above 4G Decoding and Re-Size BAR Support, disable CSM, and set Primary Display to PCIe / PEG if an iGPU is enabled.
2. Download `Garnet-<version>-RDNA4-macOS26.dmg` from [GitHub Releases](https://github.com/InSnh-Gd/GarnetRX/releases) and drag `Garnet.app` into `/Applications`. `Garnet.app` automatically follows the macOS system language between English and Simplified Chinese, with a live switcher in the sidebar footer and `View > Language`.
3. Clear the quarantine attribute (or right-click and choose Open) before launching `Garnet.app`:

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

## 2. Configure OpenCore

1. Mount your EFI partition.
2. In `Garnet.app` -> `OpenCore & EFI`, pick the BAR mode shown on the main screen (`Full-BAR (8/16/32 GiB)` or `256 MiB Small-BAR`), set Install Mode to BootKC (or AuxKC for compatibility mode), and review AMFI Mode. BootKC uses `AMFIAnchor` with `EFI/OC/Kexts/Lilu.kext`. AuxKC selects `AMFIAnchor` when `Lilu.kext` and a CA-signed payload are present, and falls back to `amfi=0x80` otherwise.
3. Click `Configure OpenCore…` and select your mounted `EFI` directory or `EFI/OC/config.plist`. Garnet writes a timestamped backup and a one-time baseline (`config.plist.garnet-pre-garnet`), copies the required kexts and `GarnetRecover.efi`, and validates the plist.

CLI equivalents:

```sh
# BootKC (recommended; works under Full SIP 0x00000000 or unlocked SIP)
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist

# AuxKC (compatibility mode)
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode auxkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

4. If preflight reports `SIP SETUP NEEDED`, reboot once with filesystem protections disabled (`0x0002` or `0x0003`) so the installer can write `/Library/GPUBundles`.

## 3. Install and reboot

macOS restricts `/Library/GPUBundles` (`SF_RESTRICTED`) even for `root` while Full SIP (`0x00000000`) is enabled. On a Full SIP host, click Temporarily Unlock Filesystem Protection (0x0002) in `Garnet.app` (or run `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`) and reboot before installing, upgrading, or uninstalling. After installation completes, click Re-lock Full SIP (0x00000000) in OpenCore (or run `garnetctl sip lock`) and reboot into Full SIP, or leave SIP unlocked if you prefer.

When migrating from a `v0.2.0` AuxKC install to BootKC, uninstall the old `/Library/Extensions/Garnet*.kext` first while `SIP 0x0003` is active (`sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`), install BootKC, then re-lock SIP to `0x00000000` if desired.

1. Open `Garnet.app` -> `Install & Updates`, choose BootKC (or AuxKC), wait for `READY`, and click Install / Upgrade. The RADV Vulkan ICD is checked by default. On unverified Navi 48 SKUs, check Enable experimental Navi 48 support first.

CLI equivalents:

```sh
# BootKC (add --without-vulkan to skip the ICD, --experimental-navi48 for unverified SKUs)
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

# AuxKC (compatibility mode)
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
```

2. Reboot into macOS and check driver health:

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

3. For system-wide AV1 and VP9 hardware decode, open `/Applications/Garnet.app` once, then enable Garnet under System Settings -> General -> Login Items & Extensions -> Media Extensions.

## Troubleshooting, recovery, and uninstall

| Task | Action |
| --- | --- |
| Exclude one app from Metal | Drag the `.app` into `Garnet.app` -> `Apps & Metal`, or run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`. |
| Export diagnostics | Export from `Diagnostics & Recovery`, or run `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`. |
| Rebuild AuxKC | Run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux` (pass `--dry-run` to preview). Rebuilds roll back automatically on failure. |
| Reset the boot watchdog | After two incomplete boots in a row, Garnet parks on the third boot so macOS reaches a safe desktop (staying on a healthy desktop for 15 seconds clears the counter). Where NVRAM does not survive a reboot, the count is kept on disk instead; the third boot then keeps basic display output and only leaves GPU acceleration off. Reinstalling Garnet clears the disk count. To avoid wearing out NVRAM, counting starts only after macOS, the Garnet version, or a `garnet-*` boot argument changes; failures on an unchanged, previously healthy setup are not counted in NVRAM. Reset it in `Diagnostics & Recovery` or run `sudo garnetctl watchdog reset` and reboot. |
| Recover from OpenCore Picker | Choose Garnet: Safe Boot & Recovery (`GarnetRecover.efi`). Option `[1] Safe Boot Once` disables Garnet via NVRAM for one boot without changing EFI files. Option `[2] Safe Boot & Uninstall Garnet` backs up the active config to `config.plist.garnet-before-recover`, restores `config.plist.garnet-pre-garnet`, and uninstalls Garnet on the next boot (logged to `/Library/Logs/Garnet/recovery-complete.txt`). macOS Safe Mode (`-x`) also bypasses Garnet. |
| Uninstall manually | Ensure filesystem SIP is unlocked (`0x0002` or `0x0003`) so `/Library/GPUBundles` can be deleted. Click `Install & Updates` -> Uninstall (or run `sudo garnetctl uninstall`), mount your EFI partition, and click `OpenCore & EFI` -> `Restore OpenCore…` (or run `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`, adding `--strip-only` if no baseline backup exists). `restore-oc` leaves `Lilu.kext` and `AMFIAnchor.kext` intact. |

## `garnetctl` subcommands

| Group | Subcommands |
| --- | --- |
| Preflight and OpenCore | `preflight`, `validate-oc`, `configure-oc`, `restore-oc`, `multi-display`, `display-options`, `sip` |
| Install, health, and recovery | `install`, `rebuild-aux`, `uninstall`, `status`, `verify`, `watchdog` |
| Runtime, APIs, and profiling | `vt-run`, `app-profile`, `launch`, `denylist`, `vulkan`, `opengl`, `cache`, `plugin`, `fx`, `trace` |
| Export and diagnostics | `export-pcibarcompat`, `export-recovery-tool`, `export-anchor-injector`, `export-diag` |

For boot arguments and runtime environment variables, see [docs/ARCHITECTURE.md](ARCHITECTURE.md).
