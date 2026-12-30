# RDNA 4 full PCIe BAR0 aperture and VRAM ownership

This document describes BAR0 preservation in `GarnetPCIBarCompat.kext`, VRAM ownership, and hardware verification checklists across 8, 16, and 32 GiB RDNA 4 cards.

## 1. Pre-PCI BAR0 compatibility (`GarnetPCIBarCompat.kext`)

### Why an early standalone `Root` kext is needed

On macOS 26.x (`25G332` verified baseline), `com.apple.iokit.IOPCIFamily` (`726.100.6`, `LC_UUID 227771C6-ADC2-30C7-8408-263F723CF81C`) clamps every probed PCI BAR in `IOPCIConfigurator::probeBaseAddressRegister` (`hdr+0x3712e`) against `MAX_BAR_SIZE = 1 GiB` (`0x40000000`). A 16 GiB RDNA 4 BAR0 (`0xFFFFFFFC00000000`) truncates via `mov ecx, eax` to low 32 bits = `0`, clearing `clean64` so `safeProbeBaseAddressRegister` frees BAR0 completely while Site 1 decrements `nextBarNum` from `2` to `1` and corrupts BAR1/BAR2 unless preserved at probe time.

`GarnetPCIBarCompat.kext` (`org.garnet.pcibarcompat`) declares `OSBundleRequired = Root`, matches `IOResources` (`IOResourceMatch = IOKit`), and links only `IOPCIFamily` (`1.1`) plus Apple KPIs (`iokit`, `libkern`, `mach`, `unsupported`) with no third-party kernel patcher dependency. Its `kmod_start` initializer executes synchronously in the prelinked boot kernel about 405 ms before `[ PCI configuration begin ]`. Late callbacks run after PCI configuration completes and cannot alter BAR range probing.

### Why runtime hot BAR resize or move is not used

PCI device BAR ranges, upstream PCIe switch windows, and host-bridge PFM64 decode apertures are sized and committed once during `[ PCI configuration begin ]`. Resizing or relocating an active GPU BAR after `IOPCIFamily` enumeration risks MMIO decode conflicts, upstream bridge aperture invalidation, and stale `IOMemoryDescriptor` or DMA mappings. Garnet avoids hot relocation with a three-part handoff:

1. Motherboard BIOS enables `Above 4G Decoding` and `Re-Size BAR Support` to provide a 64-bit host-bridge PFM64 window.
2. OpenCore passes the firmware-sized BAR through with `Booter -> Quirks -> ResizeAppleGpuBars = -1` and (when this firmware-side quirk is needed) `UEFI -> Quirks -> ResizeGpuBars = -1`. These are separate keys in separate OpenCore sections; do not place `ResizeGpuBars` under `Booter`.
3. `GarnetPCIBarCompat.kext` preserves the full 64-bit BAR0 `IOPCIRange` inside `probeBaseAddressRegister` on first enumeration and restores the 17-byte prologue in `_antimain` on unload.

## 2. Build staging and OpenCore integration

### Opt-in payload staging (`tools/rdna4/build-all.sh`)

- With `RDNA4_BUILD_PCIBARCOMPAT=0` (default development builds), `GarnetPCIBarCompat.kext` is neither built nor staged, and delivery manifests omit `PCIBARCOMPAT_*` fields.
- With `RDNA4_BUILD_PCIBARCOMPAT=1` (enabled automatically when `RDNA4_RELEASE=1`), `build-all.sh` builds and signs `src/garnet-pci-compat`, validates it via `build_identity.py pcibarcompat`, stages it at `payload/optional/GarnetPCIBarCompat.kext` (never installed into `/Library/Extensions`), and writes `PCIBARCOMPAT_*` metadata into `MANIFEST.txt`.

### OpenCore `config.plist` requirements

1. Under `Kernel -> Add`, an AuxKC (`/Library/Extensions`) installation only needs an enabled `GarnetPCIBarCompat.kext` entry so it prelinks into `BootKernelExtensions` and runs `kmod_start` before `[ PCI configuration begin ]`. In Full SIP BootKC mode (`EFI/OC/Kexts/`), keep `GarnetPCIBarCompat.kext` ordered before `Garnet.kext` and `GarnetAccel.kext`.
2. Under `Booter -> Quirks`, set `ResizeAppleGpuBars = -1` (preserving the firmware-sized BAR0 instead of clamping to 256 MiB or 1 GiB). If the firmware requires OpenCore's UEFI-side ReBAR quirk, set the separate `UEFI -> Quirks -> ResizeGpuBars = -1`. Keep `IncreasePciBarSize = False` in its actual `Kernel -> Quirks` location.
3. Under `NVRAM -> Add -> 7C436110-AB2A-4BBB-A880-FE41995C9F82 -> boot-args`, remove `npci=0x2000`. `garnet-full-bar` defaults ON in `Garnet.kext`, so no boot-arg is required; pass `garnet-full-bar=0` as a kill-switch to force 256 MiB Small-BAR.

### Independent disable and recovery

- **One-keypress pre-OS Small-BAR recovery (`GarnetRecover.efi` option `[4]`)**: If a macOS 26.x update shifts `IOPCIFamily` so `GarnetPCIBarCompat.kext` fails closed (`status != installed`) and Full-BAR (`ResizeAppleGpuBars = -1`) hangs at `[ PCI configuration begin ]`, launch `GarnetRecover.efi` from the OpenCore Picker and press **`[4]`** (`Switch to Small-BAR Safe Fallback`). It saves `\EFI\OC\config.plist` to `\EFI\OC\config.plist.garnet-before-recover`, patches only `Booter -> Quirks -> ResizeAppleGpuBars` to `0` (256 MiB Small-BAR) while preserving all other OpenCore settings (including `UEFI -> Quirks -> ResizeGpuBars` for Windows/Linux dual-boot) and NVRAM variables, verifies the file byte-for-byte, and prompts you to reboot so OpenCore applies Small-BAR on the next boot.
- **Why Small-BAR clamping is done in UEFI (`GarnetRecover.efi` / OpenCore), not inside `GarnetPCIBarCompat.kext`**:
  - `GarnetPCIBarCompat::kmod_start` executes before `IOPCIFamily` initializes PCIe ECAM (`ACPI MCFG`) or instantiates `IOPCIDevice`, while the PCIe Resizable BAR Extended Capability (`CapID 0x0015`) resides in extended config space (`offset >= 0x100`), unreachable via legacy `CF8h/CFCh` I/O ports.
  - Shrinking BAR0 in-kernel while EFI GOP (`PE_state.video`) is actively scanning out without reprogramming upstream PCIe switch/root-port PFM64 windows risks decode conflicts or display hangs.
  - `GarnetPCIBarCompat::start()` runs on `IOResources` *after* `[ PCI configuration begin ]`, too late to prevent an unpatched `IOPCIFamily` BAR0 truncation hang. Leaving `GarnetPCIBarCompat.kext` strictly fail-closed and recovering via `GarnetRecover.efi [4]` keeps PCI BAR sizing cleanly inside UEFI firmware before `ExitBootServices`.
- Pass `garnet-rebar-compat=0` in `boot-args` to disable the hook; `GarnetPCIBarCompat` exits in `kmod_start` with zero writes (`GarnetPCIBarCompat,Status = disabled-by-boot-arg`).
- Set `Enabled = False` on the `Kernel -> Add` entry for `GarnetPCIBarCompat.kext` in OpenCore to drop the kext entirely.
- Manually set `Booter -> Quirks -> ResizeAppleGpuBars = 0` (leaving `UEFI -> Quirks -> ResizeGpuBars` untouched for dual-boot, or pass `garnet-full-bar=0`) to recover in standard 256 MiB Small-BAR mode. Any BAR at or below 1 GiB falls through to unmodified Apple `probeBaseAddressRegister`.

## 3. Fail-closed validation and invariants

### Firmware setting scope

`UEFI -> Quirks -> ResizeGpuBars = 13` is an experimental comparison setting for firmware testing only (OpenCore's encoding maps `13` to 8 GiB) and is not part of Garnet's supported Full-BAR recipe. No bare-metal result in this repository validates that setting. The macOS-facing key is `Booter -> Quirks -> ResizeAppleGpuBars`; Garnet uses `-1` (preserve the firmware-sized aperture) and `0` (256 MiB Small-BAR fallback). Do not put `13` in `ResizeAppleGpuBars`, and do not place `ResizeGpuBars` under `Booter`. Garnet keeps Small-BAR GTT/staging operation and fails closed when a Full-BAR descriptor cannot be safely established.

Every precondition failure leaves `IOPCIFamily` unpatched (zero writes) or tail-calls unmodified Apple `probeBaseAddressRegister` (`passthrough`):

| Gate | Condition checked | Failure behavior |
| :--- | :--- | :--- |
| Boot-arg override | `garnet-rebar-compat=0` | `disabled-by-boot-arg`, zero writes |
| Late-load or wrong OpenCore order | `IOPCIDevice` or `IOPCIConfigurator` instance count `> 0` | `refused-late-load` (`LateLoadRefused = true`), zero writes |
| `IOPCIFamily` identity | Backward page scan (`<= 16` pages from `IOPCIBridge::initialize`), `mach_header_64`, `__TEXT,__text`, non-zero `LC_UUID`; `exact-uuid` fast path for `25G332` (`227771C6-ADC2-30C7-8408-263F723CF81C`) or `structural` verifier for compatible `26.x` builds | `header-not-found` / `bad-macho` / `uuid-mismatch` / `struct-layout-mismatch`, zero writes |
| Unique signatures, struct displacements, and calls | Unique (`count == 1`) 28 B prologue (`+0x0`), 14 B Site 1 (`+0x2b2`), 17 B Site 2 (`+0x3b7`), intra-function struct-displacement bytes (`0x2E`/`0x32`/`0x40`/`0x48`/`0x54`/`0x60`/`0x90`), plus 5 `e8 rel32` call sites (`exact-uuid`: pinned `25G332` targets; `structural`: 5 distinct in-`__text` helpers with `push rbp` prologue outside probe) | `pattern-*` / `struct-layout-mismatch` / `helper-call-mismatch`, zero writes |
| Device allowlist | Vendor `0x1002`, device ID in `{0x7590 (16 GiB), 0x7550 (16 GiB), 0x7551 (32 GiB)}`, Type-0 endpoint (`lastBarNum >= 5`) | `passthrough` to Apple handler |
| Bridge PFM64 capacity | `kIOPCIConfiguratorPFM64` (`0x2000`) set and root host-bridge PFM64 free/window capacity `>= size64` (lock-free bounded walk `<= 64` nodes) | `RefusedBridgeCount++`, `passthrough` to Apple handler |
| BAR0 geometry and BAR0-only step | 64-bit prefetchable (`(maskLo & 0xF) == 0xC`), power-of-two `size64 = -mask64`, `1 GiB < size64 <= deviceLimit`; advances `barNum` from `0 -> 2` | Invalid mask falls back to `passthrough`; BAR2..5 and Expansion ROM (`0x30`, display class `0x030000`) remain capped at `1 GiB` |

The detour executes under `mp_rendezvous_no_intrs` with interrupts disabled, taking no locks, heap allocations, or `IOLog` calls. Read-only `IORegistry` diagnostics are published later in `GarnetPCIBarCompat::start`: `GarnetPCIBarCompat,Status`, `MatchMode`, `IOPCIFamilyUUID`, `HookInstalled`, `TargetUUIDVerified`, `InterceptCount`, `PreservedBar0Bytes`, `DeviceID`, `PassthroughCount`, `RefusedBridgeCount`, and `LateLoadRefused`.

## 4. VRAM and aperture ownership boundaries

### Single device and VRAM owner

`Garnet.kext` (`org.garnet.driver`) is the sole hardware owner of the RDNA 4 `IOPCIDevice`, PCI BAR0 aperture, GART/VM page tables, GMC/IH/SDMA/GFX/VCN rings, and display engine. All VRAM partition sizing, aperture clamping, and protected reserves are enforced inside `Garnet.kext`.

`GarnetAccel.kext` (`org.garnet.accel`) is a thin accelerator client communicating over `rdna4.display.peer.v1`. It holds no direct BAR mappings, `writeRegister` calls, or raw descriptor ownership over the GPU aperture.

`GarnetPCIBarCompat.kext` (`org.garnet.pcibarcompat`) operates during PCI enumeration (`IOPCIFamily` `IOPCIRange` sizing) and owns no VRAM allocations, MMIO mappings, or runtime GPU state.

### Full-BAR aperture (8 / 16 / 32 GiB), validated VRAM, and reserves

```text
0x0000_0000_0000 ──┬─────────────────────────────────────────────────────────┐
                   │ Boot Console / Early Framebuffer Scanout                │
                   ├─────────────────────────────────────────────────────────┤
                   │ Garnet VRAM Arena (allocatable via rdna4.display.peer)  │
                   │   - GART / VM / Fence / Firmware Low Reserves           │
                   │   - Compute / Metal / RADV Buffer & Surface Pools       │
                   ├─────────────────────────────────────────────────────────┤
     vramLimit ────┤ Protected High-Tail Reserves (amdgpu_gmc.h)             │
                   │   - kVramHiTailReserve       = 512 MiB                  │
                   │   - kAppleArenaCarveReserve  = 256 MiB                  │
                   │   - kVramHiTotalReserve      = 768 MiB                  │
~8112/16304/32688 ─┼─────────────────────────────────────────────────────────┤
                   │ Unbacked High Aperture Tail (clamped / excluded)        │
8 / 16 / 32 GiB  ──┴─────────────────────────────────────────────────────────┘
```

`GarnetPCIBarCompat` preserves the firmware-sized, power-of-two PCIe BAR0 range (`8`, `16`, or `32 GiB`). Validated physical VRAM (`~8112 MiB` on 8 GB cards, `~16304 MiB` on 16 GB cards, and `~32688 MiB` on 32 GB cards) sets the backed ceiling inside BAR0. Addresses above validated VRAM, such as the top 4 GiB of a 16 GiB BAR0 on the 12 GiB RX 9070 GRE, form an unbacked high tail excluded from host and GPU allocation.

Within validated VRAM, `Garnet.kext` reserves early boot console and framebuffer spans, firmware/PSP/SMU/GART regions, and the high-tail reserves (`kVramHiTotalReserve = 768 MiB`: `512 MiB` high tail plus `256 MiB` Apple arena carveout), exposing only the verified allocatable span up to `vramLimit`.

## 5. RX 9060 XT 8 GB physical verification checklist

RX 9060 XT 16 GB (`1002:7590`), RX 9060 XT 8 GB (`1002:7590`), RX 9070 XT (`1002:7550 rev 0xC0`), RX 9070 (`1002:7550 rev 0xC3`), and RX 9070 GRE (`1002:7550 rev 0xC2`) are formally supported without experimental opt-in. Use the checklist below when validating new RX 9060 XT 8 GB board revisions or regression testing 8 GiB Full-BAR builds:

1. Confirm `RCC_CONFIG_MEMSIZE` and `gmc.real_vram_size` (`~8112 to 8192 MiB`), and verify `Garnet,MemoryCaps` publishes `physical >= pool`, `pool = visible + high` (`~7280 to 7360 MiB`), and zero reserve overlap via `garnettest accel vramstat`.
2. Verify firmware ReBAR reports `8 GiB` (ReBAR code `13`) and `GarnetPCIBarCompat` reports `PreservedBar0Bytes = 0x200000000` (`8 GiB`) alongside intact BAR2 doorbell probing in Full-BAR (`--mode full`) boots. Also verify a `--mode small` (`256 MiB` Small-BAR) recovery boot exposes usable `visible` and `high` VRAM without `GarnetPCIBarCompat.kext`.
3. In 8 GiB Full-BAR mode, run `garnettest accel bartest 0` and verify both targets (the `4 GiB - 64 KiB` straddling block and the top block below `vramLimit`) pass bidirectional CPU/GPU checks with intact guards and low-address canary. In Small-BAR mode, verify `garnettest accel bartest 1` passes.
4. Confirm Mesa RADV Darwin accepts `GB_ADDR_CONFIG == 0x08200545` (128-bit / 4-channel Navi 44). If a board revision boots with a different `GB_ADDR_CONFIG`, record the value from `Garnet` and RADV logs and diagnose with `RADV_DARWIN_ALLOW_ADDRCFG=1` before updating Mesa.
5. On first RADV open, confirm GarnetMetal logs `argument limits: full-open identity and all raw limits MATCH the pre-open snapshot` (aligning `nativeMemory->pool`, `~7424 MiB`, with zero `CROSSCHECK_LIMIT_MISMATCH`) so `gpuArgumentTables` and Tier 2 argument samplers stay enabled.

## 6. RX 9070 series (`1002:7550`) and AI PRO R9700 (`1002:7551`) physical verification

`Garnet-<version>-RDNA4-macOS26.dmg` ships Navi 48 firmware alongside Navi 44 firmware. Among Navi 48 boards, RX 9070 XT (`1002:7550`, `rev 0xC0`, 64 CU, 16 GB), RX 9070 (`1002:7550`, `rev 0xC3`, 56 CU, 16 GB), and RX 9070 GRE (`1002:7550`, `rev 0xC2`, 48 CU, 12 GB) are formally supported by the installer without experimental opt-in. Other `1002:7550` revisions, `1002:7550` cards with an unavailable PCI revision ID, and non-kicker Radeon AI PRO R9700 / R9700S (`1002:7551`, `rev 0xC0`/`0xC1`, 32 GiB) remain experimental and pending physical acceptance; those cards still require enabling **Enable experimental Navi 48 support** in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`. Kicker `1002:7551 rev 0xC8` (Radeon AI PRO R9600D) and `1002:7551` with a missing revision ID remain blocked fail-closed.

Run the verification steps below on non-kicker AI PRO R9700 / R9700S and new RX 9070 XT, RX 9070, or RX 9070 GRE board revisions:

1. Boot `GarnetDriver` and `GarnetAccel`. Confirm GC 12.0.1, PSP and SMU 14.0.3, SDMA 7.0.1, and `native-s1b POSITIVE PASS` with no GCVM or IH faults. Compare the harvested CU count and VRAM size with the board's SKU.
2. In Full-BAR mode, check `PreservedBar0Bytes` against the firmware aperture (`16 GiB` or `32 GiB`) and run `garnettest accel bartest 0`. For a 16 GiB BAR0 on RX 9070 GRE, confirm the transfer tests stay inside its 12 GiB of VRAM. Verify Small-BAR recovery with `garnettest accel bartest 1`.
3. Verify the model name in System Information and `vulkaninfo`. Run the Metal probes and argument-buffer fixtures. Drag a window for 30 seconds and check for GPU faults. Record live `GB_ADDR_CONFIG` if RADV reports a mismatch, particularly on the GRE.
4. In `garnettest metrics` and `ioreg`, confirm `SMU,DriverIfVersion` is `0x33`, the metrics layout passes validation, and temperatures, clocks, power, and fan readings are plausible. Check the thermal clamp under load.
5. Check DisplayPort and HDMI, high-refresh DSC, hardware cursor, HPD input switching, and DPMS sleep and wake.
6. With `garnet-gfxoff=1`, verify `VDD_GFX` drops at idle. After wake, check `CP_RB_WPTR_POLL_CNTL`, MES queue progress, and KGQ hang recovery.
7. With `garnet-dmcub-fw=1 garnet-subvp=1 garnet-subvp-stage=4`, check the display MALL budget and verify UCLK switching without display underflows or SMU timeouts. The MALL decoder maps 256-bit Navi 48 boards (32 UMC half-channels) to 64 MiB and 192-bit RX 9070 GRE boards (`rev 0xC2`, 24 UMC half-channels) to 48 MiB.

For rendering corruption or queue hangs, test with `garnet-dcc=0` or `garnet-async-compute=0` to isolate the failure. Use the [Small-BAR recovery steps](#independent-disable-and-recovery) if the large aperture prevents a clean boot.

## 7. UEFI GOP resolution, OpenCore ReBAR relocation, and KPI-safe `-v` verbose boot

When OpenCore enables `ResizeAppleGpuBars` (`0` for full BAR, or `8`/`9`/`10` for explicit sizes), PCIe BAR0 can be relocated after UEFI GOP initializes `PE_state.video.v_baseAddr`. Garnet handles this within public IOKit/KPI boundaries:

- **Relocated boot console recovery**: If `PE_state.video.v_baseAddr` falls outside the relocated `[bar0Phys, bar0Phys + bar0Size)` window, `GarnetDriver::locateBootFramebuffer()` reads `MC_VM_FB_LOCATION_BASE` and scans all active DCN 4.01 `HUBPREQ*_DCSURF_PRIMARY_SURFACE_ADDRESS` instances (`HUBP0..HUBP3`) to recover the live console offset inside BAR0.
- **KPI-safe `-v` verbose console boundary**: Garnet never patches XNU's `setPlatformConsole` or accesses private kernel symbols via Lilu. Early `-v` text rendering relies entirely on the UEFI GOP framebuffer configured by firmware and OpenCore before `Garnet.kext` attaches.
- **Recommended OpenCore UEFI GOP settings for `-v` boot**:
  - Set `UEFI -> Output -> ProvideConsoleGop = true` and `UEFI -> Output -> TextRenderer = BuiltinGraphics` (or `SystemGraphics` on boards with native high-res GOP).
  - Set `UEFI -> Output -> Resolution = Max` (or an explicit `1920x1080` / `2560x1440` fallback if a super-ultrawide or high-refresh DSC panel ships a low-resolution GOP mode table) so verbose boot logs stay readable without overflowing small pre-ReBAR apertures.
  - Keep `UEFI -> Output -> IgnoreTextInGraphics = false` when using `-v` diagnostics.
