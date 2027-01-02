# Kernel GPUVM, MMIO Link-Loss Protection, and GFX12 DCC Zeroing

## 1. Keep Verified GFX12 Inline DCC Zeroing Defaults and Defer `SDMA_OP_CONST_FILL(COMPRESS=1)` to an Opt-In Live RX 9060 XT A/B Experiment

- **Status**: Accepted (`SDMA_OP_CONST_FILL(COMPRESS=1)` deferred; opt-in live hardware A/B required before considering replacement)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_buffer_ops.cpp`, `src/garnet/src/amd/garnet_vram_alloc.cpp`, `src/garnet/src/amd/garnet_ioaccel_res.cpp`, `src/garnet/src/amd/sdma_dcc.h`, `src/garnet/src/amd/sdma_tiled_pure.h`)

### Context
GFX12 Inline DCC requires hardware compression metadata to be initialized coherently before a BO is first read by shaders or DCN 4.01 HUBP scanout. Live RX 9060 XT A/B bisection (`ad5469e9`, `19c194e5`) previously exposed 8×8/16×16 tiled flicker and garbled bands whenever DCC BOs were zeroed through `PTE.DCC=0` linear SDMA writes or paths that ignore `PTE.D`.

Two live-verified production zeroing paths are active on `cutting-edge`:
1. **Native `'GRNT'` BO creation (`n1c_bo_create` in `garnet_vram_alloc.cpp`)**: routes `dcc=true` BOs through `bo_zero_gfx_pt_unlocked(..., dcc=true)` (`ad5469e9`), while non-DCC BOs use batched `SDMA_OP_COPY` / `COPY_LINEAR` in `bo_zero_sdma_unlocked()` (explicitly avoiding `SDMA_OP_CONST_FILL`).
2. **Shared `GarnetSharedVramBo` `SW_64KB_2D` Inline DCC scanout BOs (`ensure_vram_bo_unlocked` in `garnet_ioaccel_res.cpp`)**: routes tiled Inline DCC scanout BOs through `bo_zero_sdma7_dcc_unlocked()` (`19c194e5`), issuing SDMA 7.0 `COPY_TILED_SUB_WINDOW` (`WRITE_CM=2`) over the dedicated `PTE.DCC=1` VMID 0 GART window (`gDccGartBaseMc`) from a dedicated read-only zeroed SysMem page (`gDccZeroLinearMc`), enforcing 256 KiB alignment (`FRAG=6` for MMHUB VMID 15) and async GL2 writeback/invalidation on free/recycle.

A recurring optimization question is whether `SDMA_OP_CONST_FILL(COMPRESS=1)` can replace `bo_zero_gfx_pt_unlocked()` (or `bo_zero_sdma7_dcc_unlocked()`) to clear DCC BOs with a single SDMA packet and zero source-page bandwidth.

### Decision
- **Keep `bo_zero_gfx_pt_unlocked()` (`ad5469e9`) as the default for `'GRNT'` `n1c_bo_create` DCC BOs, keep `bo_zero_sdma7_dcc_unlocked()` (`19c194e5`) as the default for `SW_64KB_2D` Inline DCC shared scanout BOs, and keep `bo_zero_sdma_unlocked()` (`COPY_LINEAR`) as the default for non-DCC BOs.**
- **Defer `SDMA_OP_CONST_FILL(COMPRESS=1)` as a future opt-in live RX 9060 XT (Navi 44) and Navi 48 A/B experiment.** It must NOT become the default unless a live hardware experiment passes all three gates:
  1. **Zero tiled DCC scanout flicker**: bit-exact visual and fault-free verification across `SW_64KB_2D` tiled Inline DCC scanout (both `128B` and `256B` `dcc_max_compressed_block` modes, single-pipe and 2:1 ODM HUBP mcache).
  2. **Explicit `SDMA0_DCC_CNTL` / `SDMA1_DCC_CNTL` interaction proof**: Garnet clears `NOPTE_COMP_EN` bits (`RDNA4_DCC_NOPTE_COMP_EN_MASK = 0x00015554u`) in `SDMA0_DCC_CNTL` (`0x0034`) / `SDMA1_DCC_CNTL` (`0x0634`, Navi 48) by default (`sdma_dcc.h`) so no-PTE VMID 0 / physical transfers never silently compress linear VRAM. Any `CONST_FILL(COMPRESS=1)` path must prove clean behavior under both default cleared `SDMA*_DCC_CNTL` and `PTE.DCC=1` GART/VMID mappings without breaking non-DCC linear SDMA transfers.
  3. **Measurable end-to-end win**: unconfounded multi-run live measurements demonstrating clear allocation-latency or throughput improvement over the existing `bo_zero_gfx_pt_unlocked` / `bo_zero_sdma7_dcc_unlocked` paths without introducing SDMA ring contention or timeout regressions.

### Alternatives Considered
- **Switch DCC BO zeroing directly to `SDMA_OP_CONST_FILL(COMPRESS=1)` offline without silicon verification**:
  - Rejected: `SW_64KB_2D` Inline DCC metadata encoding, `WRITE_CM` semantics, and `SDMA0_DCC_CNTL` no-PTE override interactions are silicon-sensitive on GFX12; shipping unverified compressed fills risks reintroducing 8×8/16×16 scanout flicker or stale GL2 metadata corruption.

### Consequences
- Preserves proven, flicker-free GFX12 Inline DCC coherence on both Navi 44 and Navi 48 while documenting the exact hardware verification gates required before revisiting `SDMA_OP_CONST_FILL(COMPRESS=1)`.

---

## 2. Host-RAM GPUVM Page-Table Shadow (`PtShadowPool` + `PtMem`)

- **Status**: Accepted and Implemented (`0.3.0`, default-ON with `garnet-pt-shadow=0` triage kill-switch; **Live Boot + GPUVM Churn Verified on RX 9060 XT Navi 44**, `2026-12-18`, `IRQFaults = 0`, `IRQCPErrors = 0`, `VramSlabHiFragBps = 0`; live S3 shadow restore and Navi 48 remain **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_gpuvm_shadow_pure.h`, `src/garnet/src/amd/garnet_submit_internal.hpp`, `src/garnet/src/amd/garnet_session_vm.cpp`, `src/garnet/src/amd/garnet_vram_alloc.cpp`, `src/garnet/tests/gpuvm_shadow_test.cpp`)

### Context
4-level GFX12 GPUVM operations (`pt_map_tx`, `pt_unmap_tx`, `pt_replace_tx`, `pt_fill_tx`, 2 MiB huge-page splits, and `PtMem::rollback`) read intermediate directory entries (`PDB2 -> PDB1 -> PDB0`) and child leaf `PTE[0]` via `PtMem::rd()`. Previously, every `PtMem::rd()` performed an uncached PCIe BAR0 WC read (`RBAR0_64`), stalling for a non-posted PCIe round-trip and flushing CPU write-combining buffers on every directory lookup (6 uncached BAR0 reads per 2 MiB span in `pt_map`).

### Decision
- Maintain a strictly bounded, lazily allocated Host-RAM 1:1 mirror of 16 KiB PT blocks (`PtShadowPool` in `garnet_gpuvm_shadow_pure.h`), default-ON with a `garnet-pt-shadow=0` triage kill-switch:
  - **Strict memory bound**: blocks are allocated lazily on demand (16 KiB per `gPt[bIdx]` block) and strictly capped at `kPtShadowDefaultCapBlocks = 4096` blocks (`64 MiB` max Host RAM, matching `kPtGlobalCapMax`), indexed by a `16384`-slot backward-shift open-addressing hash table (`32 KiB` BSS, zero tombstones) plus a 4-entry stack MRU cache inside `PtMem` (covering `PDB2`/`PDB1`/`PDB0`/`PTB`).
  - **Lockstep coherence**: `PtMem::alloc_page()`, `PtMem::wr()`, and `PtMem::rollback()` keep Host-RAM shadow and BAR0 WC VRAM bit-identical with zero extra `storeFence()` calls on normal `wr()` batches and zero `RBAR0_64` reads on normal `rd()` paths.
  - **Fail-safe OOM / cap fallback**: if `IOMalloc(16384)` fails or `maxBlocks` is reached, `ensure_slot()` declines shadowing for that whole 16 KiB block (never creating half-shadowed blocks) and `PtMem::rd()` flushes any pending WC store and falls back cleanly to `RBAR0_64`.
  - **Zero-leak lifecycle & S3 resume**: `PtMem::quarantine_rollback()`, `pt_release_session_blocks(s, leak=true)`, and `n1c_shutdown()` immediately free Host-RAM shadow blocks via `IOFree`. Across S3 suspend/resume, `n1c_s3_restore_vram()` continues restoring VRAM from `S3EvictChunk` (preserving VCN sealed IB pages allocated in `gPt` and written via `bar0_memcpy_to_vram`) and refreshes shadowed PT blocks directly from the Host-RAM `S3EvictChunk` buffer (`sync_block_from_host()`, zero BAR0 reads).
  - **Production extraction parity**: `PtSnap` + `PtMem` remain verbatim-extractable by `test-native-ptmem-production.py`, preserving `native_ptmem_production_test` and `native_prt_sparse_test` alongside the new differential `gpuvm_shadow_test`.

### Alternatives Considered
- **Per-PT-page valid-entry / frag64k bitmasks only**:
  - Rejected: `PtMem::rd()` must return full 64-bit PDEs (child table PA) and 2 MiB huge leaves (PA + RWX/MTYPE/DCC flags for split and rollback reconstruction); a bitmask alone cannot eliminate BAR0 WC reads on directory walks or huge-page splits.
- **Overwrite VRAM from Host-RAM shadow on S3 resume**:
  - Rejected: `garnet_ring_gfx.cpp` allocates VCN 5.0 sealed IB staging pages (`videoIbPa`/`videoProbPa`) from `PtMem::alloc_page()` and populates them via `bar0_memcpy_to_vram()`; overwriting all `gPt` VRAM from shadow would wipe VCN IB contents. Syncing shadow from Host-RAM `S3EvictChunk` buffers on restore keeps both PT pages and VCN IB pages intact with zero BAR0 reads.

### Consequences
- Eliminates BAR0 WC read stalls from steady-state GPUVM map/unmap/replace/split/rollback paths while keeping kernel RAM bounded, leak-free, and fallback-safe on OOM.

---

## 3. Lightweight PCIe `0xFFFFFFFF` Link-Loss Fail-Closed Protection

- **Status**: Accepted and Implemented (`0.3.0`; offline ASan+UBSan verified, live macOS hardware verification **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_pcie_linkloss_pure.h`, `src/garnet/src/amd/amdgpu_regs.h`, `src/garnet/src/GarnetDriverStages.cpp`, `src/garnet/src/amd/amdgpu_init.cpp`, `src/garnet/src/amd/{gmc_v12_0,smu_v14_0,smu_dal,cp_v12_0,rlc_v12_0,mes_v12_1,sdma_v7_0,garnet_ring_gfx,garnet_ring_compute}.cpp`, `src/garnet/tests/pcie_linkloss_test.cpp`)

### Context
On PCIe AER reset or unexpected GPU disconnect, BAR5 MMIO reads return `0xFFFFFFFFu`. Previously:
- `poll_reg()` waiting for `(v & mask) == expected` with `expected == mask` (e.g., semaphore/ACK bits) could return `true` (fake success) on `0xFFFFFFFFu`, while loops waiting for bits to clear spun for their full timeout (100 ms – 10 s).
- Unconfirmed `v == 0xFFFFFFFFu` early exits risked false positives whenever a polled register legitimately held `0xFFFFFFFFu`.
- SysMem fence wait loops (`wait_gfx_seq`, `kcq_wait`, `mes_submit_pkt`, SDMA copy waits) did not detect mid-wait link loss until multi-second timeouts expired.

### Decision
- Introduce lightweight per-device atomic link-loss confirmation (`garnet_pcie::LinkLossState` on `DeviceContext`, exposed via `pcie_link_lost()`, `pcie_check_mmio_val()`, `pcie_link_probe_alive()`, `pcie_poll_link_lost()`, and `pcie_link_reset()`):
  - **Zero hot-path overhead**: normal non-`0xFFFFFFFFu` reads check only a single predicted-not-taken atomic bool load (`0` extra MMIO or PCI config reads).
  - **Confirmation read prevents false positives**: when a polled MMIO read returns `0xFFFFFFFFu`, `pcie_check_mmio_val()` confirms against PCI config Vendor/Device ID (`0x1002` + expected `pciDeviceId`, wired from `IOPCIDevice::configRead32` in `GarnetDriverStages.cpp`) and always-on NBIF `RCC_CONFIG_MEMSIZE` (`0x0DE3u`). A register legitimately holding `0xFFFFFFFFu` on a live GPU never triggers or latches link loss.
  - **Fail-closed latch & live re-probe reset**: confirmed link loss latches `DeviceContext::linkLoss.latched = true` (`__ATOMIC_RELEASE`), short-circuiting `RREG32`/`WREG32`, `poll_reg`, `poll_reg_adaptive`, `poll_psp_response`, and GMC/SMU/DALSMC/CP/RLC/MES/SDMA/GFX/KCQ wait loops immediately fail-closed (`kIOReturnNotAttached` / `false`) with zero spin loops. Stalled SysMem fence waits probe `pcie_poll_link_lost()` at a 50 ms slow-path cadence (zero MMIO reads on normal sub-50 ms waits). `linkLoss.latched` is cleared ONLY on clean device init or when `pcie_link_probe_alive()` passes live PCI + BAR5 confirmation in `bringup_hw_resume()`.
  - **Strict scope**: covers lightweight fail-closed link-loss protection only; full Thunderbolt `SafeEject` / hot-unplug teardown remains explicitly out of scope.

### Alternatives Considered
- **Treat any single `RREG32() == 0xFFFFFFFFu` as link loss without confirmation**:
  - Rejected: causes false positives on counters, masks, or scratch registers that legitimately read `0xFFFFFFFFu`.
- **Implement full Thunderbolt hot-unplug / `SafeEject` teardown in `0.3.0`**:
  - Rejected for scope: hot-unplug service/display/Metal teardown is a separate multi-layer lifecycle contract outside lightweight fail-closed MMIO protection.

### Consequences
- Prevents multi-second kernel stalls and `poll_reg` fake-success hazards during PCIe AER resets or unexpected GPU disconnects across Navi 44 and Navi 48, with zero false positives and zero fast-path overhead.

---

## 4. Dynamic `hw.memsize / 3` Global GTT Scaling, Deterministic `IOBSD` Deferred-VFS Notification, and PSP 14.0.x HDCP TA Follow-Up

- **Status**: Accepted and Implemented (`0.3.0`; offline ASan+UBSan and Linux dual-chip `LATEBIND={0,1}` cross-build KPI checks verified; live macOS BootKC/AuxKC verification of dynamic GTT scaling and `IOBSD` matching notification remains **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/amd/{garnet_submit_pure.h,garnet_vram_alloc.cpp,fw_vfs_loader.cpp,psp_ta.cpp}`, `src/garnet/src/{garnet_vfs_guard_pure.h,garnet_vfs_ready.h,GarnetDriver.hpp,GarnetDriverCore.cpp,webkit_mmap_hook.cpp,syskc_latebind.cpp}`, `src/garnet/tests/{native_s1c_test.cpp,webkit_mmap_hook_test.cpp,v030_kern_wire_test.cpp}`)

### Context
- Raising `kGttCapMax` from `4 GiB` to `8 GiB` with `kGttHostImportReserve = 256 MiB` and gating early BootKC VFS reads on `garnet_vfs::root_mounted()` resolved multi-process GTT exhaustion on 16–32 GiB systems and eliminated pre-`bsd_init()` `vnode_open()` panics.
- On 64 GiB+ workstations running concurrent browsers, video, and MLX workloads, a fixed `8 GiB` GTT ceiling is still tighter than macOS `IOAcceleratorFamily2`'s `max(512 MiB, round_up_1GiB(hw.memsize / 3))` wired-sysmem budget.
- Deferred BootKC VFS work previously triggered via `syskc_latebind` / retry hooks rather than an explicit `IOBSD` resource publication callback.
- Live RX 9060 XT testing of the `0.3.0` PSP 14.0.2 HDCP/DTM TA loader also showed that `psp_ta_load(DTM)` returns a valid 0-based `session_id == 0` (previously rejected by `validate_load_response`) and `ta_invoke(HDCP, cmd=0)` returns `0xFFFF0000` when `TaFwType::Asd` is not loaded beforehand.

### Decision & Implementation
1. **Dynamic `hw.memsize / 3` global GTT ceiling**: Replaced the fixed `8 GiB` clamp in `gtt_limits()` (`garnet_submit_pure.h`) with `max(512 MiB, round_up_1GiB(physMem / 3))`, bounded by `min(physMem / 2, 64 GiB)` (`6 / 11 / 22 / 43 / 64 GiB` on `16 / 32 / 64 / 128 / 256 GiB` hosts), while preserving `kGttHostImportReserve = 256 MiB` exclusively for writable `n1c_bo_import_host` and `kGttMaxBoMax = 1 GiB` per-BO sanity caps.
2. **Deterministic `IOBSD` matching notification**: Registered `IOService::addMatchingNotification(gIOPublishNotification, IOService::resourceMatching("IOBSD"), ...)` in `GarnetDriver::setupIobsdNotifier()` (zero new SysKC undefs under `GARNET_BOOTKC_LATEBIND=1`), backed by freestanding `garnet_vfs::DeferredVfsState` (`garnet_vfs_guard_pure.h`) with mandatory `garnet_vfs::root_mounted()` fail-closed gating, atomic once-trigger deduplication, serialized `webkit_mmap_hook` lifecycle locking, `garnet_vfs::wait_iobsd_or_sleep_ms()` wakeup for external `fw_vfs_loader`, watchdog post-mount strike re-check, and single-remove/drained teardown in `stop()`, `free()`, and early `start()` failure exits.
3. **PSP 14.0.x HDCP TA bring-up completion**: Implemented `psp_asd_initialize()` (`TaFwType::Asd` extraction + `PSPGfxCmd::LOAD_ASD`) and 0-based `session_id == 0` support (`kInvalidTaSessionId = 0xFFFFFFFFu`); live RX 9060 XT boot (`2026-12-18`, Navi 44 PSP `14.0.2`) verified `Garnet,PspAsdLoaded = Yes` with `Garnet,PspAsdSessionId = 0`. Live DTM/HDCP TA invocation, DP AUX / HDMI I2C HDCP 1.4/2.3 link encryption, Navi 48 PSP `14.0.3`, and S3 TA teardown remain **`UNTESTED / RELEASE-BLOCKING`**.

---

## 6. Per-Session Read-Only Shared Timeline Counter Page (`RDNA4N_MEM_TIMELINE_RO_PAGE = 0x80000004`)

- **Status**: Accepted and Implemented (`0.3.0`; offline ASan+UBSan and Linux dual-chip cross-build verified; live macOS end-to-end verification remains **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/GarnetNativeABI.h`, `src/garnet/src/amd/{session_seqno_page_pure.h,timeline_syncobj_pure.h,timeline_syncobj.{hpp,cpp},garnet_submit_internal.hpp,garnet_session_vm.cpp,garnet_vram_alloc.cpp}`, `src/garnet/tests/{kernel_tiers_test.cpp,v030_kern_wire_test.cpp}`)

### Context
Polling 64-bit timeline syncobj progress via `IOConnectCallMethod(RDNA4N_SEL_TIMELINE_QUERY)` (selector 48) incurs a Mach trap per query on hot Metal/Vulkan status checks, while directly exposing the global GPU writeback page would break per-session isolation.

### Decision
- Allocate one zeroed 4 KiB `rdna4n_timeline_ro_page_t` (`magic = 'GRTL'`, `version = 1`, `slot_count = 252`, exact `4096 B`) per `GarnetNativeClient` session in `n1c_open()`, mapped strictly `kIOMapReadOnly` via `clientMemoryForType(RDNA4N_MEM_TIMELINE_RO_PAGE = 0x80000004u)` while keeping `RDNA4N_MEM_BAR2_DOORBELL_DENY` (`0x80000002u`) and all unknown `0x8xxxxxxx` handles fail-closed (`kIOReturnNotPermitted`).
- Bind active session timeline handles (`(handle - 1) % 252` preferred, linear probe fallback) with a strictly monotonic per-session 32-bit generation counter (`handle_gen = handle | (gen << 32)`):
  - **Create/import**: store `value = initial_val` before release-storing `handle_gen`.
  - **Signal/GPU completion/ring reset**: invalidate NBIF HDP 7.0 read cache strictly BEFORE atomic CAS monotonic publication (`value` never decreases).
  - **Destroy/poison/drain**: release-store `handle_gen = 0` strictly BEFORE freeing the handle (and detach the page pointer inside `TimelineSyncobjManager::drainSession()` strictly BEFORE `n1c_close()` completes/releases the backing `IOBufferMemoryDescriptor`).
- Preserve `RDNA4N_SEL_TIMELINE_QUERY` (selector 48) and `RDNA4N_SEL_TIMELINE_WAIT` (selector 50) 100% intact for backward compatibility, poisoned state inspection, and handles outside direct slot caching.

---

## 5. Standalone Internal Frame-Path Pipeline Latency CLI Tool (`garnet-framepath`)

- **Status**: Accepted and Implemented (`0.3.0`; **Live-Verified on RX 9060 XT Navi 44**, `2026-12-18`, zero `Garnet.app` UI changes)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet/src/amd/{garnet_framepath_pure.h,garnet_trace_ring_pure.h,garnet_trace_ring.{hpp,cpp},garnet_telemetry_pure.h,garnet_ring_gfx.cpp,garnet_ring_compute.cpp,garnet_vcn_device.cpp,native_disp.cpp}`, `src/garnet/src/{GarnetPrimaryFbVblHpd,GarnetDisplayNub}.cpp`, `src/garnet/tests/garnet_framepath_test.cpp`, `tools/rdna4/native/garnet-framepath.cpp`, `tools/rdna4/build-native-tools.sh`)

### Context
Diagnosing end-to-end display/compositor/video jitter requires measuring each frame-path hop (VCN/P010 decode -> GFX submit, queue accept, GPU completion confirm, SDMA/copy fallback vs zero-copy flip, per-display flip/VBL rates, frame-budget misses, timeouts, and held-busy retries) without adding UI complexity or always-on overhead to `Garnet.app`.

### Decision
- Keep frame-path profiling strictly inside standalone internal test tooling (`tools/rdna4/native/garnet-framepath.cpp`, built via `build-native-tools.sh`), never in `Garnet.app` UI.
- Complete the zero-ABI-break kernel producers for the existing on-demand 4 MiB `garnet_trace_ring` (`RDNA4N_SEL_TRACE_CTRL` / `RDNA4N_SEL_TRACE_READ`, gated by a single atomic `trace_ring_enabled()` check so inactive overhead is zero): `GFX_SUBMIT` (doorbell accept ns + WindowServer flag), `GFX_RETIRE` / `KCQ_SUBMIT` / `KCQ_RETIRE` (per-seqno completion ns + real timeout flag), `VCN_SUBMIT` / `VCN_RETIRE`, `OTG_VBLANK` (period + delta + late/SW-fallback flags), and `OTG_FLIP` (per-display zero-copy / copy-fallback / held-busy / pageon / DCC flags + latency ns).
- Implement all sliding-window quantiles (`avg/p50/p95/p99/max`), VCN->submit correlation, per-display rates, latest-head chain, and replay ring in freestanding `garnet_framepath_pure.h` (verified offline by Linux ASan+UBSan `garnet_framepath_test`), with text, `--replay`, `--json`, and `--perfetto <file.pftrace>` CLI modes.

### Consequences
- Live RX 9060 XT verification (`2026-12-18`, dual display `DP 4K@160Hz` + `HDMI 4K@120Hz` under FSR 3.1.6 PathTracer + `garnet_perf_bench`) captured real end-to-end hops (`Queue Accept 0.002–0.004 ms`, `WindowServer GPU Confirm p50 0.055–0.115 ms`, `Zero-Copy Flip 0.043–0.050 ms`, `GPU Copy = 0` pure zero-copy, `GPU>=6.25ms = +0`, `GPU_timeout = +0`, `held_or_stale = +0`, `ring_drop = +0`, `7.7 KiB` Perfetto export, `IRQFaults = 0`).

---

## 7. Prefer 2 MiB Placement for Every Large VRAM Buffer

- **Status**: Accepted (measured on RX 9060 XT)
- **Date**: 2026-12-23
- **Repos**: `Garnet` (`src/garnet/src/amd/{amdgpu_vram.h,garnet_submit_pure.h,garnet_vram_slab.cpp,garnet_vram_alloc.cpp}`)

### Context
Only buffers whose size was an exact multiple of 2 MiB were placed on a 2 MiB boundary. Any other large buffer usually started off one and was mapped with 4 KiB PTEs. Random GPU reads over such buffers were slower than over aligned ones by 2.15x at 64 MiB, 1.75x at 128 MiB, 1.74x at 256 MiB and 1.63x at 512 MiB.

### Decision
- Ask for 2 MiB placement for every range-allocated buffer of at least 2 MiB, without growing its size. If no span allows it, use the alignment the buffer needs.
- A size that is not a multiple of 2 MiB leaves a gap. Those sizes stop asking once less than a fifth of the pool is free, because a buffer that no longer fits moves to system memory, which costs more than the TLB misses.
- `garnet-align2m=0` restores the old placement.

### Alternatives Considered
- **Buddy allocator**: rejected in an allocation simulation, before any hardware run.
- **Two-ended placement (small and large buffers from opposite ends)**: no advantage over preferred alignment in the same simulation, and more code.
- **PTE fragments for the remaining 4 KiB mappings**: not implemented. Random reads over 512 separate 1 MiB buffers were 8% to 9% slower than over one buffer of the same span. `GarnetMetal` now places Private buffers of up to 1 MiB in its 4 MiB slabs (`GM_POOL_PRIVATE_SUBALLOC_MAX_BYTES`), which removes that gap without touching the page-table code. Mapped memory keeps the 256 KiB limit.

### Consequences
- The same probe measures 0.999x to 1.003x at all four sizes. Copy bandwidth matches the previous kernel when both are measured in the same state after a reboot.
- A nearly full or fragmented pool still produces 4 KiB mappings.
- The user-space driver must also reserve a 2 MiB aligned GPU address, as RADV does. `GarnetMetal` missed this until 2026-12-30 and still got 4 KiB pages. Fixing it cut a 3D table lookup from 2.59 ms to 1.54 ms and a vertical convolution from 1.14 ms to 0.78 ms on RX 9060 XT; sequential copies did not change.

---

---

## 8. Queue Waits, Resets, Page-Table Rollback and SDMA Completion (`0.3.1`)

### A 2-second wait is not a hang

- **Decision**: A capped wait resets a queue only if the queue completed nothing for 2 seconds. Free, unmap, close and system sleep keep waiting for up to 30 seconds while work completes. Runtime power management does not.
- **Why**: The old rule reset queues that were only long, dropped their jobs, and blamed whichever session was first in the queue.
- **Cost**: Free, unmap and close hold the session lock while they wait, so other threads of the same program can be blocked for about 30 seconds in total, plus a few seconds of final waits. Other programs and the reset path do not need that lock.
- **At the limit**: Unmap returns a timeout and changes nothing. Free returns busy and keeps the buffer until it is freed again or the session closes, because unmapping under a running job makes it fault. Close keeps all memory of the session until reboot.
- **Rejected**: Quarantine and unmap on free at the limit. That was safe only while a timeout meant the queue had been reset.

### Dropped jobs are recorded, not reported

- **Decision**: A reset counts the jobs it dropped, in total and per session. Waits still report them as complete.
- **Why**: Returning an error also reaches the window server and could end the login session.
- **Not used**: `fAffectedByReset` in the accelerator kext. It is the return value of `affectedByHardwareReset()`, which the system's accelerator code can call, so writing it changes behaviour.

### Unanswered queue requests keep their memory

- **Decision**: A queue whose ADD_QUEUE was submitted but not answered keeps its backing and its slot until reboot, also at wake.
- **Why**: No recorded reason supported the earlier release at wake, and the firmware may still act on the request.
- **Cost**: One queue slot and its buffers per event.

### Blocks of a failed mapping wait for the TLB flush

- **Decision**: Hold the blocks off the free list, flush without `gVramPoolLock`, then free or quarantine them.
- **Why**: The flush needs the GFXOFF guard (Rank 0), so it cannot start under `gVramPoolLock` (Rank 2).
- **Rejected**: Taking the GFXOFF guard before every mapping. It would add cost to each successful map for a rare failure.
- **Cost**: One TLB flush per failed mapping. A failed flush loses the new blocks (16 KiB each) until reboot, and up to three pages of the session's last block until it closes.

### One last SDMA sequence number per slot

- **Decision**: Sessions and the VMID pool keep the last job of each of the four slots.
- **Why**: Each slot is first in, first out, so its last job covers all earlier ones. Slots are independent of each other.
- **Rejected**: The contiguous watermark. It stops at the oldest unfinished job of any session, so one long copy would make every other session wait, time out on unmap, and hold its VMID.
- **Cost**: Submit does one extra 8-byte store under a lock it already holds. No added lock, register access or wait. A session grows by 32 bytes and each VMID entry by about 32.

### Idle SDMA slots move between sessions

- **Decision**: When no slot is free, a submit takes over the slot that was idle for longest. The hardware queue keeps running.
- **Why**: Navi 44 has two slots for all processes, and desktop processes stay open. The kernel owns the rings and each job names its VMID, so a new owner needs no register write.
- **Rejected**: Several sessions on one busy ring. Closing one session stops the ring and would have to wait for the others.
- **Cost**: One pass over at most four slots, only when all are taken. While every slot is busy, copies still use compute.

### SDMA work that never finishes

- **Decision**: If a queue does not drain when its session closes, its jobs count as running until their fence arrives, in practice until reboot. The slot, the ring and the session's memory are kept.
- **Cost**: The rings then also count as busy, so the GPU no longer enters GFXOFF until reboot.
- **Free**: Freeing a mapped buffer returns busy while SDMA runs. SDMA has no hang recovery of its own, so behind a stuck copy it stays busy until the session closes.

### The VRAM pool lock and the VMID lock are never held together

- **Decision**: The failed-clear path releases `gVramPoolLock` before it takes `gVmidLock`.
- **Why**: VMID reuse takes the SDMA lock under `gVmidLock`, and SDMA ring allocation takes `gVramPoolLock` under the SDMA lock. A third nesting closes the circle.
- **Evidence**: Source review of every nesting of the three locks. There is no regression test.

---

---

## 9. Repeated Failed Boots Without Persistent NVRAM (`0.3.1`)

- **Decision**: Acceleration stays off until the strike file on disk was read. An unreadable file closes acceleration for one boot after the timeout and leaves the count alone, so the next boot tries again.
- **Decision**: Changing the driver, macOS or a garnet boot argument voids old disk strikes, so a repaired install is never kept parked.
- **Decision**: Argument hashes are added per argument instead of sorting, which gives the same order independence without a sort buffer on the kernel stack.

## 10. Power Loss After an Uncompleted Suspend (`0.3.1`)

- **Decision**: Power loss without any saved state quarantines instead of cold re-initialising, because the VMID 0 page table is random then.
- **Decision**: A suspend that cannot save user VRAM gives up the sessions and keeps the display. `garnet-s3-lossy=0` restores the refusal.
- **Open**: Not tested on hardware, including how WindowServer reacts to losing its session.

---

## 11. Keep MMHUB/GFXHUB Hardware GART Contexts and DMCUB Resident Across S5 Shutdown

- **Status**: Accepted and Implemented (`src/garnet/src/amd/amdgpu_init.cpp`)
- **Date**: 2026-12-23
- **Repos**: `Garnet` (`src/garnet/src/amd/amdgpu_init.cpp`, `src/garnet/src/GarnetDriverPmS3.cpp`)

### Context
During S5 shutdown, macOS keeps the primary OTG/HUBP console scanout live until `pci_s5_quiesce_device()`. Blanking the console in the shutdown path conflicts with shutdown UX and the primary display invariants (`INVARIANTS.md` §2). Disabling MMHUB/GFXHUB hardware GART contexts while HUBP is actively scanning produces continuous GPUVM/TLB faults and can wedge the shutdown sequence.

### Decision
- Keep MMHUB/GFXHUB hardware GART contexts and DMCUB resident during S5 suspend; do not disable them before `pci_s5_quiesce_device()`.
- Accept the VFIO bus-reset trade-off: S5 shutdown is not a full device reset and does not leave MMHUB/GFXHUB contexts or DMCUB disabled for handoff. VFIO/guest assignment must rely on an explicit bus/function reset and rebind rather than assuming S5 teardown quiesced these blocks.

### Consequences
- Preserves live console scanout through S5 entry without GPUVM fault storms.
- Reset or reassignment workflows must perform their own full hardware reset rather than reusing S5 shutdown state.

---

## 12. Sliding-Window Recovery Budget, Split Hang Thresholds, Restart Callback, and Selective S3 Discard (`0.3.5` + `0.4.0-alpha`)

- **Status**: Accepted and Implemented (`0.3.5` merged into `0.4.0-alpha`)
- **Date**: 2026-12-29
- **Repos**: `Garnet` (`src/garnet/src/amd/{garnet_multisession_pure.h,garnet_submit_pure.h,garnet_submit_internal.hpp,garnet_hang_recovery.cpp,garnet_ring_gfx.cpp,garnet_ring_compute.cpp,garnet_ioaccel_res_pure.h,garnet_ioaccel_res.hpp,garnet_ioaccel_res.cpp,garnet_vram_alloc.cpp}`)

### Context
Three separate failure-handling gaps were addressed for `0.3.5`:
1. `RecoveryBudget` previously expired charges only relative to the single most recent reset timestamp, so a late reset pushed out earlier unrelated charges.
2. A single 2 s zero-progress hang threshold applied identically to both graphics and compute queues, risking premature resets on longer-running compute dispatches while still lacking a lock-free notification path into `GarnetAccel`.
3. Quiesced S3 suspend copied out all live `GarnetSharedVramBo` ranges indiscriminately, including `Volatile`/`Empty` caches, and lacked a unified per-PID and driver-private VRAM/GTT allocation accounting query.

### Decision
- **Evolve `RecoveryBudget` in place** into a 3-entry sliding-window timestamp ring (`stamps[kMaxAutoRecoveries]`, `count`) with independent per-stamp `kRecoveryRefillNs` (10 min) expiry, fail-closed clock-regression handling, and the existing `garnet-recovery-refill=0` kill-switch. Do **not** add a second competing kernel recovery budget.
- **Keep split zero-progress hang thresholds** (`kHangNs = 2 s` on KGQ and WindowServer-pending KCQ; `kComputeHangNs = 30 s` default on non-WS KCQ, tunable via `garnet-compute-hang-ms` in `[2 s, 300 s]`) in `wait_gfx_seq`, `kcq_wait`, `hang_poll`, and `process_utcl2_fault_async`, keeping `2 s` `RDNA4N_WAIT_CAP_NS` slices and progress-based waits unchanged. This supersedes the earlier flat `8 s` GFX / `20 s` KCQ constants from `0.3.5` so desktop compositing stays responsive while long non-WS compute dispatches get a tunable 30 s default.
- **Lengthen the 2 s threshold while other compute work is outstanding** (`shared_hang_threshold_ns`). Graphics that waits behind a long dispatch completes nothing, which looks the same as a hang. The price: a real graphics hang during long compute work is noticed after the compute threshold instead of 2 s.
- **Emit restart notifications strictly outside locks** via `n1c_set_gpu_restart_callback()` / `n1c_notify_gpu_restart()` (`kRestartRingGfx`, `kRestartRingKcq`, `kRestartRingLatch`), snapshotting the callback pointer under `gHangLock` and invoking it only after releasing ring, VMID, and hang locks.
- **Discard purgeable shared VRAM during quiesced S3** inside `s3_collect_vram_ranges()` / `n1c_s3_evict_vram()` before queueing SDMA7 copy-out, skipping non-scanout-pinned `Volatile`/`Empty` BOs (marking `purged = true` so post-wake `NonVolatile` returns `kPurgeEmpty`) while preserving all `NonVolatile` live and orphaned `gLiveSharedBos` ranges with DCC deduplication.
- **Aggregate allocations without double-counting** in `ioaccel_res_describe_allocations()` (`GarnetPidAllocEntry`, `GarnetDriverAllocSummary`), covering active session BOs, driver page-table/parked-root/deferred/recycle/zero-page pools, and non-purged `gLiveSharedBos` without double-counting aliased `sharedVramBo` handles or holding locks across allocations.
- **Defer opt-in Mode-1 TDR to `0.3.6`** so `0.3.5` validates ring-reset recovery budgets, split thresholds, and restart notification first without changing system-wide reset blast radius.

### Alternatives Considered
- **Add a second parallel recovery budget for restart notifications**: rejected; a single evolved `RecoveryBudget` prevents budget drift between kernel hang recovery and `GarnetAccel` notifications.
- **Enable full Mode-1 GPU TDR by default in `0.3.5`**: deferred to `0.3.6` as an opt-in path; ring-level recovery and fail-closed latching remain safer while `GarnetMetalOps` ABI 8 settles.

---

## 13. Short MES Gang Quantum for User Queues

- **Status**: Accepted, measured on RX 9060 XT
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet/src/amd/mes_umq_pure.h`)

### Context
The MEC has two pipes with four queues each, and queue 0 of each pipe belongs to the kernel, so MES has six slots for compute user queues. With more queues in use it takes turns. One program ran 2.4 ms compute jobs back to back while others sent a tiny job every 16 ms. About one in six of the long jobs waited an extra 5 ms.

### Decision
Set the gang quantum to 1000 instead of 10000. The process quantum and the oversubscription timer keep their values.

| Programs with tiny jobs | 10000: jobs/s, tiny job p90 | 1000: jobs/s, tiny job p90 |
|---|---|---|
| 0 | 419, 0.5 ms | 417, 0.5 ms |
| 7 | 307, up to 3.0 ms | 404, 0.6 ms |
| 9 | 294, 5.6 ms | 402, 0.7 ms |
| 12 | 201, 5.9 ms | 395, 1.1 ms |

Two, four and eight programs with only long jobs reach 436, 457 and 460 jobs/s in total, so switching more often costs no throughput.

### Rejected
- **Shorter oversubscription timer (5 instead of 50)**: 296 jobs/s next to 7 programs, so the timer is not what holds the slot. With the short quantum both values give the same result.
- **Kernel ring for some programs**: avoids MES completely, but all programs then share one ring and a tiny job waits for the long job in front of it.

---

## 14. Read-Only Paginated MES UMQ Snapshot Diagnostics (`kGarnetUcGetUmqSnapshot = 30`)

- **Status**: Accepted and Implemented (`feat/040-umq-diag`, offline tested; live RX 9060 XT verified on `0.4.0-alpha`)
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet/src/{GarnetUserClientABI.h,GarnetUserClient.cpp,garnet_uc_readonly_pure.h}`, `src/garnet/src/amd/{mes_umq.{hpp,cpp},garnet_session_vm.cpp,native_s1c.h}`, `src/garnet-app/Sources/GarnetCore/GarnetOdV2Control.swift`, `src/garnet-app/Sources/GarnetCLI/{OdV2CLI.swift,main.swift}`, `tools/rdna4/native/garnettest.c`)

### Context
Diagnosing MES UMQ contention, tombstoned zombie slots, and unmap-unconfirmed queues during live compute and desktop testing required per-queue visibility (`rptr`, `wptr`, `lastObservedWptr`, `lastObservedComputeWptr`, owning PID, flags, and `gang_quantum_us`) without root privileges or MMIO access.

### Decision
- Add read-only selector `kGarnetUcGetUmqSnapshot = 30u` (`RDNA4_UC_ABI_MINOR = 2`, `kGarnetUcSelectorCount = 31u`) and allowlist it on `RDNA4_UC_TYPE_TELEMETRY` (`'GRTM'`, now exact 10 selectors; selector 31+ remains refused fail-closed).
- Pack `RDNA4UmqSnapshot` at exactly `3904 B` (`64 B` header + `60 * 64 B` entries, fitting within `RDNA4_UC_MAX_XFER = 4096 B`) with pagination (`start_index` -> `next_start_index`, `0xFFFFFFFFu` sentinel).
- Heap-allocate the snapshot via `IOMalloc`/`IOFree` in `GarnetUserClient::externalMethod` so the kernel stack frame stays `<= 1536 B`.
- Keep `MesUmqManager::snapshotQueues()` strictly read-only under `MesUmqManager::lock_` (zero MMIO, zero GART/VRAM hooks, zero `gSessionTableLock`), and resolve owning PIDs in `n1c_umq_snapshot()` under `gSessionTableLock` only after `MesUmqManager::lock_` is released.
- Expose the paginated snapshot via `garnettest umqstat` and `garnetctl umq-status [--json]`, opening `'GRTM'` first with root type-0 fallback.

### Consequences
- Unprivileged diagnostics can inspect live, tombstoned, and unmap-unconfirmed UMQ slots safely without introducing lock nesting, MMIO traffic, or ABI breaks for older clients (major ABI stays `8`).

---

## 15. Keep Waiting for the GPU Under the Session Lock When Memory Is Released

- **Status**: Rejected alternative
- **Date**: 2026-12-30

### Context
`n1c_bo_free()` and the unmap operations of `n1c_gem_va()` wait for the session's kernel-ring work while they hold the session lock. Other threads of the process cannot submit or allocate meanwhile. Waiting with the lock released first, and only then checking again under the lock, was tried.

### Decision
- Keep the wait under the lock. Clients use user queues by default, and there the release does not wait at all: results were the same with and without the change.
- With user queues turned off, a compute load and one 300 MiB release every 100 ms, the 99th percentile of an allocation was 3.5 ms before and 2.7 to 2.9 ms after. That does not justify a second path through the code that keeps the GPU away from freed memory.
- The stalls seen in applications came from clearing recycled Private buffers in the Metal driver (see `metal-and-surfaces.md`).

---

## 16. A Hung User Queue Costs Its Program, Not the GPU

- **Status**: Accepted and Implemented
- **Date**: 2026-12-31

### Context
With user queues a program writes to the hardware directly. A draw that never ends then holds the graphics engine, and the kernel queue of `WindowServer` waits behind it. The kernel saw only its own queue stand still, blamed `WindowServer`, and stopped all GPU work until reboot. The same draw on the kernel queue cost only the program that made it.

MES cannot help here. It waits for the hung queue too: hang detection, a reset by doorbell and an ordinary remove all timed out.

### Decision
- When a kernel queue is due for recovery, look first at the queue the graphics engine works on (`CP_GFX_HPD_STATUS0`). If a user queue sits there and does not move, end the session that owns it and give the kernel queues a new period.
- Reset a user queue that sits on a hardware slot through registers, as Linux does for GFX12, and only then ask MES to remove it. Any other queue is still reset by MES.
- When MES does not answer the remove of a user queue within 300 ms, reset that queue through registers while the command waits. This covers a program that quits with an endless compute job, whose ring already looks drained.
- Recover `WindowServer` like any other session, within the same budget, but do not refuse its later work. Stopping the GPU ended the desktop anyway.

### Consequences
Checked on an RX 9060 XT: an endless draw costs its program 2.3 to 2.7 s and an error, and the desktop goes on. An endless compute job does not disturb other programs and is removed when its program ends. Nothing stops such a job while its program goes on waiting for it.

---

## 17. Hybrid GFX12 SQ Shader Trap Handler, 2-Page TBA/TMA VA Pre-Reservation, and UTCL2 Burst-Storm Quarantine (`0.4.0`, `D4`)

- **Status**: Accepted and Implemented (`0.4.0`, default-ON with `garnet-sq-trap=0` triage kill-switch; Linux ASan+UBSan offline tests verified; live macOS RX 9070 XT / RX 9060 XT silicon verification — bad shader reads/writes, illegal instructions, endless draws, S3 resume TBA reload — remains **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2027-01-02
- **Repos**: `Garnet` (`src/garnet/src/amd/{sq_trap_pure.h,amdgpu_gfx.h,amdgpu_mes.h,gfx_v12_0.cpp,mes_v12_1.cpp,mes_umq.hpp,mes_umq.cpp,mes_umq_pure.h,native_metal_pure.h,utcl2_fault_pure.h,garnet_submit_pure.h,garnet_submit_internal.hpp,garnet_session_vm.cpp,garnet_hang_recovery.cpp,garnet_ring_gfx.cpp}`, `src/garnet/tests/{kernel_tiers_test,utcl2_fault_test,gfx_golden_test,mes_resources_test,native_metal_test,bootargs_alias_test}.cpp`)

### Context
Without a GFX12 SQ first-level trap handler, any shader touching unmapped memory (`MEM_VIOL`) or executing an illegal instruction halts its wave permanently; on graphics draws this wedges the geometry/raster pipe until reboot. Conversely, blindly resuming every `MEM_VIOL` without coordinating with `utcl2_fault_pure.h` would either trigger immediate 1st-fault session quarantine / WindowServer full-hang on recoverable faults or silently mask sustained memory-violation storms.

### Decision
1. **2-Page Reserved Kernel GPU VA (`D4`) across ALL VMs `1..15`**:
   - Carve out 2 fixed kernel-owned 4 KiB pages at the top of the low kernel-reserved GPU VA window `[0x0000..0x3FFFF]` (strictly disjoint from null guard `0x0000`, `kBufferIbVa` `0x1000`, and 4-slot VCN5 staging `0x2000..0x39FFF`, and strictly below `kVaFirst = 0x40000`):
     - **Page 0 (`0x3E000`)**: RO+X GFX12 first-level SQ shader trap handler (`TBA`), mapped `kPteValid | kPteRead | kPteExec` (never writable) into every client/UMQ VM in `n1c_open()`.
     - **Page 1 (`0x3F000`)**: Reserved kernel-private `TMA` fault-PC ring page (unmapped in `0.4.0`, populated in `0.4.1` for zero VA/ABI rework).
   - Enforce collision rejection in `pt_va_precheck()` / `gemva_check()` (`VA_OP_MAP`/`UNMAP`/`CLEAR`/`REPLACE`), `garnet_umq_va_ok()` (`GARNET_UMQ_USER_VA_MIN = 0x40000`), and `native_metal_pure.h` (`kTaskVaReserve = 0x40000`).
2. **GFX12 First-Level Trap Handler Page (`sq_trap_pure.h`)**:
   - Exact 22-word GFX12 ISA handler (`llvm-mc -triple=amdgcn-amd-amdhsa -mcpu=gfx1201` verified, padded to 4 KiB with `s_endpgm`): saves `SCC` (`HW_REG_WAVE_STATE_PRIV` bit 9) in `ttmp12`; on `ILLEGAL_INST | HOST_TRAP` (`0xc0`) or non-zero `s_trap` (`ttmp1[31:28]`), checks `HW_REG_WAVE_STATUS.MUST_EXPORT` (bit 27), emits `exp mrt0 off, off, off, off done` when required, and terminates with `s_endpgm`; otherwise clears `HW_REG_WAVE_EXCP_FLAG_PRIV.MEM_VIOL` (bit 4), masks `ttmp1 &= 0xffff`, restores `EXECZ`/`VCCZ`/`SCC`, and resumes via `s_rfe_b64 [ttmp0, ttmp1]`.
   - Shared single 4 KiB VRAM page (`gSqTrapPageVram`), re-uploaded on S3 resume (`n1c_s3_restore_contexts()`).
3. **Register, MES & Lock-Order Wiring**:
   - Program `SQ_SHADER_TBA_LO/HI` (`GC 1, 0x09E6/0x09E7`) and `SPI_GDBG_PER_VMID_CNTL.TRAP_EN` (`GC 0, 0x1F72`) across ALL non-kernel VMIDs `1..15` (`gfx_program_sq_trap_vmids()` in `gfx_v12_0.cpp`, never touching VMID 0 and preserving the `SH_MEM_CONFIG`/`SH_MEM_BASES` ownership split).
   - Wire `MESAddQueueInput::{trap_handler_addr, trap_en}` into `MES_AddQueue` (`mes_add_hw_queue()`) and `MesUmqManager::createQueue()`.
   - On 2 s draw/dispatch hang (`g2_recover()` / `evict_hung_user_queue()`), broadcast `SQ_CMD` (`GC 0, 0x111B`, `CMD=5`, `MODE=1`, `CHECK_VMID=1`, `DATA=1`, `vmid << 28`) across all SEs (`GRBM_GFX_INDEX = 7u << 29`) strictly under Rank-0 `ScopedGfxOffGuard` + per-pulse `ScopedGrbmSelect` + `rlc_safe_mode` + `gfx_index_mutex` (never inside `gVramPoolLock`, `gVmidLock`, or `gRingLock`, and never holding hardware mutexes across sleep). Fall back to existing KGQ/HQD reset if waves do not drain.
4. **UTCL2 Burst-Storm Quarantine & Decision 8 / 16 Alignment**:
   - Under `garnet-sq-trap` (default ON), `decide_fault_action()` returns `FaultAction::TrapContinue` for recoverable `MEM_VIOL` faults below `kDefaultBurstStormThreshold = 64` faults per `1 s` sliding window (including IH-coalesced counts), updating per-VMID and per-session fault telemetry (`trapFaultCount`), and quarantines/isolates/escalates (`EscalationReason::BurstStormThreshold`) once the burst threshold is exceeded.
   - `FED`, `UCE`, kernel `VMID 0`, and unowned MES VMIDs ALWAYS immediately `EscalateFullHang`. Setting `garnet-sq-trap=0` disables TBA/TRAP_EN/MES `trap_en` and restores legacy 1st-fault isolation/escalation.
   - **Decision 8 preserved**: aborted-fence one-shot timeout reporting (`sqTrapAbortedSeq`) applies strictly to guilty non-`WindowServer` clients; `ownerIsWs` (`kWsVmid = 8`) is unconditionally exempt.
   - **Decision 16 preserved**: the 300 ms `kMesStuckQueueUs` `mes_reset_user_hqd()` control-plane timeout remains strictly separate from the 2 s draw-hang timeout (`kSqTrapHangPulseMaxMs = 2000 ms`).

### Consequences
- Single bad shader memory accesses return 0 / drop writes and finish instead of halting graphics or hanging `WindowServer`; illegal instructions and endless draws terminate cleanly without wedging peer sessions.
- Sustained fault storms still trigger deterministic per-VMID/UMQ quarantine or fail-closed escalation.
- **`0.4.1` follow-up**: populate Page 1 (`0x3F000`) `tma_addr` fault-PC telemetry ring and queue-scoped `MES_SchOp::SUSPEND/RESUME/RESET` with zero VA/ABI rework.

---

## Change Log
- `2027-01-02`: Added Decision 17 documenting the hybrid GFX12 SQ shader trap handler, 2-page TBA/TMA VA pre-reservation (`0x3E000`/`0x3F000`), UTCL2 burst-storm quarantine, and Decision 8/16 alignment (`UNTESTED / RELEASE-BLOCKING`).
- `2026-12-31`: Added Decision 16 on hung user queues.
- `2026-12-29`: Added Decision 12 recording the `0.3.5` in-place sliding-window `RecoveryBudget`, tiered `8 s`/`20 s` hang thresholds, lock-free restart hook, selective quiesced S3 discard, driver allocation accounting, and deferral of opt-in Mode-1 TDR to `0.3.6`.
- `2026-12-18`: Created functional-domain kernel/GPUVM decision ledger documenting the SDMA 7.0 `CONST_FILL(COMPRESS=1)` deferral, Host-RAM GPUVM page-table shadow (`PtShadowPool` + `PtMem`), and lightweight PCIe `0xFFFFFFFF` link-loss fail-closed protection.
- `2026-12-18`: Recorded planned `0.3.0` items for dynamic `RAM / 3` GTT budgeting, `IOBSD` resource-matching notification for deferred BootKC VFS work, and PSP 14.0.x HDCP TA `ASD` + `session_id == 0` follow-up.
- `2026-12-18`: Verified `PtShadowPool` live boot/churn, `Garnet,PspAsdLoaded = Yes (sid=0)` on Navi 44 PSP `14.0.2`, and added Decision 5 documenting the standalone `garnet-framepath` internal CLI profiler.
- `2026-12-18`: Implemented Decision 4 dynamic `hw.memsize / 3` GTT scaling and deterministic BootKC `IOBSD` matching notification, and added Decision 6 documenting the per-session read-only shared timeline counter page (`0x80000004`).
- `2026-12-23`: Added Decision 7 on preferred 2 MiB placement for large VRAM buffers and Decisions 8–10 for `0.3.1` queue/reset/watchdog/S3 behavior.
- `2026-12-23`: Added Decision 11 documenting why S5 shutdown keeps MMHUB/GFXHUB hardware GART contexts and DMCUB resident before `pci_s5_quiesce_device()`, including the VFIO bus-reset trade-off.
- `2026-12-30`: Added Decision 12 on the MES gang quantum of user queues.
- `2026-12-30`: Added Decision 13 documenting selector 30 `'GRTM'` read-only paginated MES UMQ snapshot diagnostics.
- `2026-12-30`: Added Decision 14 on the wait for the GPU when memory is released.

## Sparse mapping publication and rollback

A planner update describes an intended state. Publish it only after every VM operation succeeds. Translate the planner flags at the DRM boundary, including PRT and noncoherent read/write mappings. Retain both the reservation and backing allocation through the final clear.

A reported flush error can follow a successful PTE edit. Rebuild the reservation from the last committed physical page indices, including mip tails, instead of undoing only calls that returned success. Failed recovery hides the table until a successful retry. Callers must retire GPU users before updates. This does not provide cross-queue synchronization.
