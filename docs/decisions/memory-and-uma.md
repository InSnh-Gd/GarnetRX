# Memory Placement and Unified-Memory Code

What Metal code written for unified memory costs on a discrete GPU, and where buffers live.

---

## 1. Baseline on RX 9060 XT (`0.4.0-alpha`)

- **Status**: Measured, no decision taken yet
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet-metal/tests/test-uma-sampling.m`, `run-uma-sampling.sh`)

One run of `run-uma-sampling.sh baseline` on macOS 26 with the default settings. All data checks passed and the GPU reported no fault. `0.3.2` gives the same CPU and readback numbers for the two default probes that were repeated on it.

### Bandwidth by storage mode

| Mode | CPU write, 1 thread | CPU read, 1 thread | CPU streaming read, 1 thread | One CPU load | GPU read | GPU store |
|---|---|---|---|---|---|---|
| Shared (in VRAM) | 19 GB/s | **18 MB/s** | 1.1 GB/s | 693 ns | 305 GB/s | 193 GB/s |
| Shared with `GARNET_SHARED_VRAM=0` (in system memory) | 28 GB/s | 28 GB/s | 29 GB/s | 13 ns | 17 GB/s | 24 GB/s |
| Managed | 29 GB/s | 29 GB/s | 25 GB/s | 14 ns | 305 GB/s | 175 GB/s |
| `newBufferWithBytesNoCopy` | 29 GB/s | 29 GB/s | 30 GB/s | 12 ns | 17 GB/s | 24 GB/s |
| Private | - | - | - | - | 305 GB/s | 174 GB/s |

### Common operations

| Operation | Default | `GARNET_SHARED_VRAM=0` |
|---|---|---|
| Copy 32 MiB from Private to Shared and read it on the CPU | **1878 ms** | 4.3 ms |
| The same into a NoCopy buffer | 4.4 ms | 4.4 ms |
| Commit, wait, read 4 bytes (4 KiB buffer) | 24 us | 25 us |
| `synchronizeResource:` on 64 MiB after a 4 KiB GPU write | 2645 us | not measured |
| Blit of only the 4 KiB that changed | 27 us | not measured |
| Create a NoCopy buffer of 32 MiB / 256 MiB | 0.6 ms / 5.3 ms | not measured |
| Read-only mapped file of 256 MiB, GPU read | 303 GB/s | not measured |

### Open problems
- A Shared buffer in VRAM is slow to read for the CPU, because every load goes over PCIe uncached. A program that reads GPU results from a large Shared buffer is over 400 times slower than from system memory. Putting all Shared buffers in system memory is no answer: the GPU then reads them at 17 instead of 305 GB/s.
- `synchronizeResource:` copies the whole buffer, also when the GPU wrote only a small part of it.

---

## 2. Dirty-Range Managed Readbacks, `<= 2 MiB` Inline Compute-Copy Fusion, Conservative Shared GTT Migration, and 256 KiB WC BAR0 Chunking (`0.4.0-alpha`)

- **Status**: Implemented offline and unit-tested (`feat/040-uma-wc`); live RX 9060 XT before/after throughput measurements remain **`UNTESTED / RELEASE-BLOCKING`**
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet-metal/native/{gm_native_managed_lifecycle.{h,cpp},gm_native_objc_managed_copy.h,gm_native_objc_command_render_coalesce.h,gm_native_blit_pure.h,gm_native_mem.h,gm_native_objc_objects.mm,gm_native_objc_blit_copy.mm,gm_native_objc_image_copy.mm,gm_native_objc_encoders.mm}`)

### Context
1. **1 MiB Compute+Readback UMQ Split**: The default inline compute-copy threshold (`< 1 MiB`) missed exact `1 MiB` Managed dual-copy readbacks by 1 byte, splitting the readback into a separate BlitCopy IB and emitting an unused queue timeline signal that forced the preceding Compute batch off Same-VMID UMQ onto kernel `SUBMIT_TIMELINE`.
2. **Full-Buffer Managed `synchronizeResource:` Readbacks**: A `4 KiB` GPU write inside a `64 MiB` Managed buffer forced a full `64 MiB` VRAM-to-GTT readback (`2645 us` vs `27 us` for the dirty slice).
3. **Shared VRAM Readback Destinations**: `>= 64 KiB` `MTLStorageModeShared` buffers allocated in Full-BAR VRAM and used solely as blit readback destinations from Private/Managed/Texture sources forced uncached PCIe BAR0 CPU reads (`18 MB/s`).
4. **AuthenticAMD macOS x86_64 WC BAR0 Transfers**: Unchunked `libplatform` `memcpy` over WC BAR0 degrades upload throughput on AuthenticAMD x86_64 CPUs, and emergency CPU BAR0 readbacks without streaming loads stall per cache line.

### Decision
- **Inline `<= 2 MiB` Managed compute-copy fusion (`gm_native_blit_use_compute_copy_managed`)**: Keep Managed dual-copy uploads/readbacks up to `2 MiB` inline in the adjacent Compute UMQ IB when compute blits are enabled at the default threshold, eliminating the split IB and unused timeline signal without altering non-Managed blit thresholds. Honors `GARNET_NATIVE_COMPUTE_BLIT=0` and explicit downward `GARNET_NATIVE_COMPUTE_BLIT_MIN_BYTES` overrides.
- **Per-buffer GPU dirty-range tracking (`NativeManagedBufferState`)**: Track up to 16 sorted coalesced GPU dirty ranges per Managed buffer (`record_gpu_dirty_range`, `consume_readback_ranges`, `restore_readback_ranges`, `plan_readback_ranges`) and emit only written slices in `synchronizeResource:`. Fail closed to `gpu_dirty_full` on render passes, indirect writes, `retainList` pointer exposure, texture views, `External`/`AsyncWork` batches, `writes_pointers`, `uses_heap`, `unknownWrites`, VA/offset mismatch, zero-length/full-span writes, and `ManagedCopyGuard` submit-failure unwind. Keep `ManagedUseMemo` at `Use::Read` for exact partial writes so disjoint writes across multiple dispatches are never dropped, and close `ManagedCopyGuard` only on `managedCopyLast`.
- **Conservative `>= 64 KiB` Shared readback GTT migration (`plan_shared_readback_gtt_migration`)**: Default-ON for non-WindowServer processes (`GARNET_SHARED_READBACK_GTT=0` kill-switch). Migrates a Shared VRAM destination buffer to `HOST_CACHED` GTT on Private/Managed/Texture blit-readback encoding strictly when `!contents_exposed`, `!gpu_va_bound`, `!is_bda_pinned`, `!is_heap_backed`, `!is_nocopy`, `!is_write_combined`, and `!has_cpu_init_bytes || full_overwrite`, re-checked under `runnerMutex -> _managedMu -> bufferMutex`. `newTextureWithDescriptor:` marks both `_sharedGpuVaBound` and `_contentsExposed`. The old VRAM BO is freed immediately only because its VA and CPU pointer were never exposed. (Shared buffers whose `contents` was already exposed before blit or written directly by shaders remain on VRAM; addressing those safely is tracked for a future UMA iteration rather than degrading GPU-hot Shared bandwidth.)
- **256 KiB WC BAR0 chunking and SSE4.1 `MOVNTDQA` read fallback (`gm_native_mem.h`)**: Route all 4 WC BAR0 upload sites in `gm_native_objc_objects.mm` through `wc_bar0_memcpy` (256 KiB chunks on AuthenticAMD macOS x86_64 via CPUID check) followed by `flush_write_combined_store_fence()`, and route the emergency SDMA-failure readback fallback through `wc_bar0_read_memcpy` (SSE4.1 `MOVNTDQA` with `mfence` bracketing and plain `memcpy` head/tail).

### Consequences
- Non-Managed blit thresholds, WindowServer Shared placement, and already-exposed Shared buffers remain unchanged.
- Live RX 9060 XT verification of all four optimizations (bandwidth, latency, `IRQFaults = 0`, `AutoDisarmCause = "none"`) is required before cutting `0.4.0-alpha`.

---

## 3. Shared Results of Compute Shaders Move to Host Memory at the First CPU Access (`0.4.0-alpha`)

- **Status**: Accepted
- **Date**: 2026-12-31
- **Repos**: `Garnet` (`src/garnet-metal/native`)

### Context
Decision 2 moves only the destinations of blits. A buffer written by a compute shader stayed in VRAM, where the CPU reads 18 MB/s: 16 MiB of results took 3 s. The usual code is create, dispatch, wait, `contents`.

### Decision
- The first `contents` call after a shader wrote the buffer moves it to cached host memory (64 KiB to 256 MiB). SDMA copies the data and the kernel replaces the mapping, so the GPU address stays the same. This matters because the address may already be in argument buffers.
- It happens only while no committed command buffer is outstanding. The count is raised before a submission takes `runnerMutex`, so the check under that lock is exact.
- `GARNET_SHARED_READBACK_GTT=0` turns this off together with Decision 2.
- Binding a buffer no longer counts as taking its CPU pointer.
- `VTEncoderXPCService` gets all its Shared buffers in host memory. Apple's encoder takes the pointers when it creates the buffers and reads the statistics of every frame through them.

### Consequences
- The first read of 16 MiB takes 12 ms, with the move.
- After the move the GPU reads and writes the buffer over PCIe (17 and 24 instead of 305 and 193 GB/s). A program that looks at a large buffer once and then only computes with it loses speed. It should copy the few values it needs to a small buffer.
- Not covered: a buffer whose pointer the program took before the GPU wrote it. Its CPU address may be in use at any time, and swapping the memory below it could lose a CPU write.

## Change Log
- `2026-12-30`: Added the first baseline.
- `2026-12-30`: Added Decision 2 documenting Managed dirty-range readbacks (atomic take + cross-queue `WaitEvent`/`WaitFence` full-copy fallback), `<= 2 MiB` inline compute-copy fusion, conservative `>= 64 KiB` Shared readback GTT migration, and 256 KiB AMD x86_64 WC BAR0 chunking.
- `2026-12-31`: Added Decision 3.
