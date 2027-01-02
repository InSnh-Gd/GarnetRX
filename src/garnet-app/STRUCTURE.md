# `src/garnet-app` structure

`src/garnet-app` builds `Garnet.app` (SwiftUI GUI) and `garnetctl` (CLI) from a shared Swift 5 `GarnetCore` library using Apple Command Line Tools (`Makefile` and `Package.swift`, targeting `x86_64-apple-macosx14.0`). `Garnet.app` also embeds the release payload and `GarnetVideoDecoder.appex` when packaged via `tools/rdna4/build-release-dmg.sh`.

## Targets and file groups

### Shared logic library (`Sources/GarnetCore/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetPaths.swift`, `SystemEnv.swift` | Canonical system-disk runtime paths, legacy cleanup paths, shell/command runners, and `launchctl` environment helpers |
| `MachOKCParser.swift`, `PCIBarCompatCheck.swift`, `PreflightChecker.swift`, `PayloadSnapshot.swift`, `PayloadVerifier.swift` | Kernel-collection Mach-O/vtable fingerprint parsing, Full-BAR compatibility checks, host preflight, isolated payload snapshotting, and `SHA256SUMS` / `garnet-delivery-v1` manifest validation |
| `OpenCoreValidator.swift`, `SystemDiskInstaller.swift`, `DowngradeAndUpgradeBridge.swift`, `BootKCMigrator.swift`, `BootKCMigrationRunner.swift` | OpenCore `config.plist` inspection and editing (BootKC Full SIP vs AuxKC, `AMFIAnchor`, `GarnetRecover.efi`), backup/restore, 0.3.x↔0.4.0 upgrade/downgrade preparation and external payload verification, guided 3-step reboot-verified Pure BootKC migration, and system-disk install/uninstall |
| `ChannelReleaseManager.swift`, `ChannelConfigAndUpdate.swift` | `VERSION.json` (`m2vrt_abi`, with legacy `xlate_v4` decode compatibility for `0.2.x` manifests) and `SHA256SUMS` verification, SemVer/CE release ordering, channel preference persistence (`stable` vs `cutting-edge`), and HTTPS release feed update checks against `InSnh-Gd/GarnetRX` |
| `FanControl.swift`, `GarnetOdV2Control.swift`, `GarnetControlXPC.swift`, `GarnetURLRoute.swift`, `TuningProfileStore.swift`, `DisplayRotation.swift`, `HdrRefWhiteControl.swift` | GPU fan/OverDrive V1 & V2 ABI encoding, unprivileged `'GRTM'` telemetry reading, `SMAppService` XPC helper client, `garnet://` URL parser, versioned multi-GPU persistence, display rotation, and HDR10 reference white controls |
| `StatusAndDiagnostics.swift`, `DenylistManager.swift`, `HardwareVideoSelfcheck.swift`, `VideoSmokeProbe.swift`, `VideoToolboxLaunch.swift`, `AppLanguagePreference.swift` | Live IORegistry and SMU telemetry reading, `GarnetBootWatchdog` reset/status, diagnostic bundle export, per-app denylist sync, VideoToolbox selfcheck/smoke-probe/launch helpers, and UI language resolution (`system`, `english`, `simplifiedChinese`) |
| `AppColdCacheConfig.swift`, `CacheJanitor.swift` | Per-app performance profiles (`app-profiles.json`: async PSO, GPL, AFMF) and shader/pipeline cache inspection and pruning |
| `VulkanRoutingManager.swift`, `VulkanAppScannerAndBottles.swift`, `OpenGLRoutingManager.swift`, `FXPluginManager.swift` | Vulkan ICD/WSI routing, Wine/CrossOver bottle scanning, Zink OpenGL session toggles, and external `.garnetfx` plugin install/verify |

### Command-line interface (`Sources/GarnetCLI/`)

| Files | Responsibilities |
| --- | --- |
| `main.swift` | Entrypoint dispatching `preflight`, `validate-oc`, `configure-oc`, `restore-oc`, `migrate-bootkc`, `channel`, `multi-display`, `display-options`, `display-rotate`, `install`, `rebuild-aux`, `uninstall`, `status`, `verify`, `watchdog`, `fan` / `tuning`, `vt-run`, `app-profile`, `launch`, `denylist`, and `export-*` |
| `BootKCMigrateCLI.swift`, `ChannelCLI.swift`, `FanCLI.swift`, `OdV2CLI.swift`, `DisplayRotateCLI.swift`, `HdrRefWhiteCLI.swift` | Subcommand handlers for guided Pure BootKC migration, release channel/update checks, persistent multi-GPU fan/Zero-RPM/PPT and OverDrive V2 control, display rotation, and live HDR10 reference white / brightness slider options |
| `CacheCLI.swift`, `FXCLI.swift`, `OpenGLCLI.swift`, `VulkanCLI.swift` | Subcommand handlers for `cache`, `fx` / `plugin`, `opengl`, and `vulkan` management |
| `TraceCLI.swift` | `garnetctl trace` reader for `'GRNT'` ABI 2.2 dual-clock GPU timeline trace ring (selectors `57` and `58`) |

### SwiftUI desktop app (`Sources/GarnetApp/` and `Resources/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetApp.swift`, `MenuBarHudController.swift`, `AppLocalization.swift`, `AppLocalizationZhHans.swift`, `Resources/Info.plist`, `Resources/AppIcon.icns` | App lifecycle, navigation shell, hideable menu bar HUD and foreground-app SMU profile switcher, `garnet://` URL handling, English and Simplified Chinese copy tables, bundle metadata, and macOS app icon |
| `OverviewView.swift`, `InstallView.swift`, `InstallDowngradeSectionView.swift`, `OpenCoreAssistantView.swift`, `BootKCMigrationSectionView.swift` | Live GPU telemetry and security posture overview, guided payload install/uninstall and external-package / 0.3.x downgrade bridge, release channel and update checks, OpenCore ESP validation/patching, and guided Pure BootKC migration |
| `CoolingPowerView.swift`, `DisplayView.swift`, `AppsMetalView.swift`, `DiagnosticsRecoveryView.swift` | Persistent multi-GPU fan/Zero-RPM/PPT tuning, display rotation and HDR10 reference white / brightness options, per-app Metal/AFMF profiles, and watchdog recovery / diagnostic export |
| `CacheManagementSectionView.swift`, `VulkanRoutingView.swift`, `MetalFXPluginsView.swift`, `FileDropRow.swift` | Shader cache janitor UI, Vulkan/Wine bottle routing, `.garnetfx` plugin manager, and reusable file-drop input row |

## Core logic and test suite pairing (`Tests/GarnetCoreTests/`)

`GarnetCoreTests` runs offline on macOS against temporary filesystem fixtures (no live GPU or ESP writes):

| `GarnetCore` module(s) | Test file (`Tests/GarnetCoreTests/`) |
| --- | --- |
| `PCIBarCompatCheck`, `MachOKCParser`, `PreflightChecker`, `PayloadVerifier`, `OpenCoreValidator`, `SystemDiskInstaller`, `DenylistManager`, `StatusAndDiagnostics` | `main.swift` (BootKC Full SIP, AuxKC SIP `0x0003`, AMFI/watchdog arming, power features, dual display, and command runner suites) |
| `AppColdCacheConfig.swift` | `AppColdCacheTests.swift` |
| `AppLanguagePreference.swift` | `AppLanguagePreferenceTests.swift` |
| `BootKCMigrator.swift`, `BootKCMigrationRunner.swift` | `BootKCMigratorTests.swift` |
| `CacheJanitor.swift` | `CacheJanitorTests.swift` |
| `ChannelReleaseManager.swift`, `ChannelConfigAndUpdate.swift` | `ChannelReleaseManagerTests.swift` |
| `DowngradeAndUpgradeBridge.swift`, `PayloadSnapshot.swift` | `DowngradeAndUpgradeBridgeTests.swift` |
| `DisplayRotation.swift` | `DisplayRotationTests.swift` |
| `FanControl.swift` | `FanControlTests.swift` |
| `TuningProfileStore.swift`, `FanControl.swift`, `SystemDiskInstaller.swift` | `TuningProfileStoreTests.swift` |
| `FXPluginManager.swift` | `FXPluginManagerTests.swift` |
| `HardwareVideoSelfcheck.swift` | `HardwareVideoSelfcheckTests.swift` |
| `OpenGLRoutingManager.swift` | `OpenGLRoutingTests.swift` |
| `VideoToolboxLaunch.swift` | `VideoToolboxLaunchTests.swift` |
| `VulkanRoutingManager.swift`, `VulkanAppScannerAndBottles.swift` | `VulkanRoutingTests.swift` |

## Building and testing (macOS)

```sh
make -C src/garnet-app test
make -C src/garnet-app all
```
