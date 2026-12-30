# Architecture Decisions by Functional Domain

Engineering decisions for the Garnet RDNA 4 driver stack are organized by **functional domain** rather than release numbers or chronological IDs so contributors and agents can locate the rationale, rejected alternatives, and retirement criteria for any subsystem in one place.

## Domain Index

| Domain Document | Scope | Key Active Decisions |
| --- | --- | --- |
| [compute-and-compiler.md](compute-and-compiler.md) | Compute shaders, Mesa RADV/ACO heuristics, Managed VRAM, UMQ submission, hardware ray tracing | Keep VGPR-resident VMEM loops on Wave64; default Full-BAR Eager Managed VRAM; keep MES 12.1 UMQ over `IOAccelCommandQueue`; retain HW BVH8 + RT-MLAS for Metal RT |
| [kernel-and-gpuvm.md](kernel-and-gpuvm.md) | Kernel GPUVM page tables, MMIO PCIe link-loss protection, GFX12 Inline DCC zeroing | Keep verified `bo_zero_gfx_pt_unlocked` / `bo_zero_sdma7_dcc_unlocked` defaults and defer `SDMA_OP_CONST_FILL(COMPRESS=1)` to opt-in live A/B; default-ON bounded Host-RAM `PtMem` shadow (`garnet-pt-shadow=0`); confirmation-gated atomic PCIe `0xFFFFFFFF` link-loss latch |
| [display-and-scanout.md](display-and-scanout.md) | `IOFramebuffer`, `IOAccelDisplayPipe`, DCN 4.01 scanout, AGDC capabilities, VRR, DDC | Inherit `IOFramebuffer` directly (no `IONDRVFramebuffer`); graduate `GarnetDisplayPipe` zero-copy VRAM flips over `rdna4scan`; keep AGDC CSC/Degamma isolated until calibrated; VRR default-ON standby |
| [hdcp.md](hdcp.md) | DCN 4.01 HDCP 1.4 / 2.3 and PSP v14.0.2 / v14.0.3 DTM + HDCP TA | Resolve secondary `isHpo`/`isFrl` in-kernel without `GarnetDisplayOps.h` ABI changes; 1-based DTM `controller`/`ddc_line` with explicit PHY/DIO IDs and eager multi-head registration; per-head async `thread_call` auth |
| [metal-and-surfaces.md](metal-and-surfaces.md) | `IOAccelResource2`, `IOSurface` zero-copy VRAM, `waitUntilScheduled`, OpenGL compatibility | Runtime `GarnetOffsetProber` (`ioaccel_vram`); accept arbitrary 64B-aligned `bytesPerRow` via kernel `vram_pitch`; same-task VRAM recycle pool; non-blocking `waitUntilScheduled`; dual-track OpenGL (`AppleMetalOpenGLRenderer` + Zink 4.6) |
| [memory-and-uma.md](memory-and-uma.md) | Buffer placement in VRAM or system memory, CPU access cost, unified-memory style code | Measured baseline only: large Shared buffers in VRAM are fast for the GPU and very slow for CPU reads |
| [video-and-media.md](video-and-media.md) | Hardware video decode/encode, VCN 5.0, JPEG 5.0 | Standardize userspace video on RADV Vulkan Video over kernel VCN0/VCN1 (indexes [ADR-0001](../adr/0001-defer-vcn5-native-decode.md)) |
| [telemetry-and-smc.md](telemetry-and-smc.md) | SMU 14.0.2/14.0.3 telemetry, `PerformanceStatistics`, `SMCGarnetGPU.kext`, `'GRTM'` read-only client | Conflict-free auto fan policy with competing `FNum` owner deferral (`SMCSuperIO`), deferred VirtualSMC registration + multi-GPU `GarnetSmcOpsV2`, pure-integer SVI3 `VG{i}C` and fail-closed `IG{i}C`, unprivileged 9-selector `'GRTM'` telemetry client |
| [power-and-overdrive.md](power-and-overdrive.md) | SMU 14.0.2/14.0.3 OverDrive V2, `IdleDpmGovernor` soft clock bounds, Smart Busy Boost, rollback | Undervolt-only GFX VF curve (`[max(boardMin, -120 mV), 0 mV]`), `GfxclkFoffset`, `SoftMin`/`SoftMax` preserved across idle/UMQ transitions, `UclkFmax`/`SetPptLimit` excluded, dual NVRAM + GPU-reset anti-brick rollback + `garnet-od=0` |
| [control-abi-and-xpc.md](control-abi-and-xpc.md) | `libgarnetctl` versioned C ABI (`GarnetControlABI.h`) and `SMAppService` XPC helper daemon | Direct unprivileged `'GRTM'` reads, Mach XPC (`org.garnet.ctl-helper`) privileged writes gated by `audit_token_t` code signature + root-owned allowlist + rate limiter |
| [build-and-recovery.md](build-and-recovery.md) | Release gates, installer, OpenCore baseline, recovery uninstall, `GarnetRecover.efi` | Refuse development Metal bundles by their lock-order message; release CI results fail closed; elevate a digest-checked copy of `garnetctl` |
| [legacy-retirement.md](legacy-retirement.md) | Cross-domain fallback and compatibility cleanup ledger | Tracks superseded fallbacks slated for `0.3.0` removal with explicit graduation gates, separated from permanent safety rails |

## Conventions

- **Record *why* and rejected options**: Every decision entry captures **Status**, **Context**, **Decision**, **Alternatives Considered** (with measured hardware or ISA evidence), and **Consequences**.
- **Append-only change log**: When a decision is revised or superseded, update its status and append a dated entry rather than deleting prior rationale.
- **Check drift via Git**: Before relying on a domain document during a refactor, verify whether implementation files moved ahead of it:
  ```sh
  git log -1 --format=%H -- <code-path>
  git log -1 --format=%H -- docs/decisions/<domain>.md
  ```
