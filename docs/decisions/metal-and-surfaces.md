# Metal Runtime, Cross-Process Surfaces, Scheduling, Statistics, and OpenGL

## 1. Zero-Copy `ioaccel_vram` With Runtime `GarnetOffsetProber` and Arbitrary 64B-Aligned `bytesPerRow`

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_ioaccel_res.{cpp,hpp}`, `garnet_ioaccel_res_pure.h`, `src/garnet-metal/core/gm_texture_format.c`, `src/garnet-metal/garnet_textures.m`)

### Context
Cross-process `IOSurface` sharing (Electron/Chromium/XMCL -> `WindowServer`) previously forced CPU staging (`host_import`) whenever `IOSurfaceGetBytesPerRow` was not 256-byte aligned. During continuous mouse window resize, macOS allocates 64B-aligned `IOSurface` widths, causing ~75% of drag frames to miss `ioaccel_vram`, fall back to `bytesNoCopy` + CPU copyback, and block `waitUntilScheduled` on `[self waitUntilCompleted]`.

### Decision
- Match native macOS `IOAcceleratorFamily2` shared-VRAM surface semantics: keep kernel `GarnetOffsetProber` (zero hardcoded `IOAccelResource2`/`VidMemory`/`IOSurface` struct offsets, AuxKC `OSMetaClass` fallback for slot-36 `getLength()` thunks in `b10f3daf`), accept arbitrary pixel/64B-aligned `surf_bpr` in `gm_ioaccel_tex_preflight_ok`, allocate GPU VRAM at `vram_pitch = align_up_256(surf_bpr)`, create `VkImage` directly with `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` (`rowPitch = vram_pitch`), and handle `vram_pitch != surf_bpr` via batched 2D pitched SDMA `pageon`/`pageoff` (`47d6c187`).
- Eliminate synchronous PCIe BAR0 CPU zeroing stalls during live resize via a bounded same-owner retired VRAM recycle pool (`PureVramRecyclePool`, strictly enforcing `ownerTask == callerTask && ownerPid == callerPid`, clearing owner on cross-task write, flushing on OOM/close/shutdown/S3/hang) plus batched SDMA `COPY_LINEAR` zeroing for cold `>= 64 KiB` allocations (`47d6c187`).

### Alternatives Considered
- **Hardcode macOS 26.x `IOAccelResource2` offsets**:
  - Rejected: brittle across macOS minor updates; runtime `GarnetOffsetProber` fails closed safely if Apple shifts struct layout.
- **Require `surf_bpr % 256 == 0` in userspace preflight**:
  - Rejected: broke zero-copy on ~75% of interactive mouse-resize widths (`cap2-gpu.sample` showed `96/169` texture creations falling back to CPU standin and `218.6 ms` resize frame spikes).

---

## 2. Decouple `waitUntilScheduled` and `commitAndHold` From Full GPU Completion

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-metal/garnet_command_buffer.m`, `garnet_commands.m`, `core/gm_surface_display.h`, `core/gm_command_sched.h`)

### Context
AppKit live window resize (`presentsWithTransaction = YES`) calls `-[MTLCommandBuffer waitUntilScheduled]` on the main/render commit path. Falling back to `[self waitUntilCompleted]` on zero-copy `ioaccel_vram` surfaces stalled AppKit's mouse-tracking loop even when GPU timeline synchronization (`MTLSharedEvent` + `PUBLISH_WRITE`) already ordered producer and `WindowServer`.

### Decision
Match Apple's `-[_MTLCommandBuffer waitUntilScheduled]` semantics (`0ba0ba4e`): return as soon as the command buffer is submitted to the GPU ring and `PUBLISH_WRITE` timeline metadata is recorded whenever all written `IOSurface`s are zero-copy `ioaccel_vram`. Keep synchronous `[self waitUntilCompleted]` strictly for genuine `host_import` CPU-staging writes (`gm_cb_has_non_ioaccel_ios_write`) and triage switch `GARNET_SYNC_WAIT_SCHEDULED=1`. Implement bounded FIFO deferred-wake `commitAndHold` with automatic flush on non-held commit/wait/present/finish (`GARNET_NO_COMMIT_AND_HOLD=1` kill-switch).

---

## 3. Native `IOReport` Channels in `GarnetStatistics` (AuxKC + BootKC Parity)

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-accel/src/{GarnetAccel.cpp,accel_latebind*.{cpp,inc,h},garnetaccel_pure.h}`)

### Context
Overriding only `writePerformanceStats` (`_vslot36`) populated `PerformanceStatistics` in IORegistry, leaving macOS `IOReport` clients (Activity Monitor GPU History, `powermetrics`) without live GPU channel data.

### Decision
Wire `IOAccelStatistics2` slots `39/40/41` (`setupChannels`, `configureReport`, `updateReport`) in both AuxKC and BootKC late-bind (resolving symbols dynamically via `resolveSym` with fail-closed prologue verification, `3ced94ac`) using lock-free atomic busy-time accounting and zero locks held across parent calls.

---

## 4. Dual-Track OpenGL Strategy: Complete `AppleMetalOpenGLRenderer` SPIs + Harden Zink GL 4.6

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-metal/`, `src/garnet-gl/`), `mesa` (`src/gallium/drivers/zink/zink_kopper.c`, `src/egl/drivers/dri2/platform_macos.m`, `src/vulkan/wsi/wsi_common_metal_layer.m`)

### Context
Unmodified native macOS productivity apps (CAD, 3D slicers, Adobe suites, wxGLCanvas/Qt/Cocoa `NSOpenGLView`) link Apple's `OpenGL.framework -> AppleMetalOpenGLRenderer -> GarnetMetal.bundle` (OpenGL 2.1/3.2/4.1). Hardened Runtime and AMFI prevent injecting a replacement `OpenGL.framework` into signed commercial apps. Meanwhile, LWJGL/GLFW apps and Wine/CrossOver need OpenGL 4.6 features (SSBOs, compute, DSA) beyond Apple's deprecated GL 4.1.

### Decision
- **Native macOS productivity apps**: Implement the full `AppleMetalOpenGLRenderer` Metal SPI surface directly over RADV Vulkan extensions (`LogicOp`, `ProvokingVertex`, `PrimitiveRestart` including custom index rewrite, `VK_EXT_custom_border_color` + `ClampToZero` fix, `SampleMask`/`SampleCoverage` with stale `sampleCoverageInvert` guard, `yInvert` MSAA resolve, `GarnetGLDrawable` 256-slot 8/10/16F formats + swap interval/rect, `newTextureWithSurface:buffer:`, `libGLDPlugin` GLIR lowering, SkyLight `IOAccel*Surface` interposition).
- **Modern GL 4.6 apps & Wine/CrossOver**: Maintain and harden Mesa Zink (`libGLzink.c`, `garnet_gl_denylist.c`, `zink_kopper.c`, `platform_macos.m`).

### Alternatives Considered
- **Intercept Apple `OpenGL.framework` / `CGL` system-wide into Zink via `DYLD_INSERT_LIBRARIES`**:
  - Rejected: blocked by AMFI / Hardened Runtime on signed commercial productivity software.

---

## Shared display targets, descriptor directions, and boot health

The affected single-display boots restore scanout successfully for the 4K120 DSC modeset, but retire only one present before restore and do not acquire a second generation. The kernel capture does not contain Metal's frame-admission decisions or the full slot 55 backtrace. The transition guard, caller-classification gap and descriptor direction mismatch are independently identifiable in source; live attribution requires a trace of the affected path.

Keep `ioaccel_vram` for shared surfaces. A render target wrapped before a recognizable display caller can later become the primary DisplayPipe source. Record that role only on an exact resource and IOSurface match, return it in an additive flag on the authorized sync reply, and use it alongside the legacy classifier. Confirmed primary composites can submit without a preceding named `GPUPass`; capture and incomplete writes still cannot. When a shared-VRAM render has no recorded GPU snapshot, leave presentation to DisplayPipe rather than presenting its potentially stale host contents.

Use `Out` for system-to-VRAM paging and `In` for VRAM-to-system paging, with balanced completion and no dependency on `IOAccelResource2` prepare depth. A DisplayPipe cache entry uses `InOut` only for an exact tracked shared descriptor, so a later page-off does not need to upgrade a Garnet-owned read-only wire. Reject failed prepares rather than assuming a display resource is exempt from paging.

Keep watchdog health criteria and dwell unchanged. Match buffered registry output without an early-exiting pipe consumer: under `pipefail`, a matching `grep -q` or an early `awk` exit can cause the producer to fail with `SIGPIPE` and invert the test. A large registry fixture reproduces this independently of frame rate. The historical failing predicate was not captured.

## 5. Planned `0.3.0` Timeline Shared-Page & BAR0 Spill Coherency Refinements

- **Status**: Planned (`0.3.0`)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet-accel/src/`, `src/garnet/src/amd/`, `src/garnet-metal/{garnet_commands.m,core/gm_bytes_ring.c,core/gm_memory_pool.c}`)

### Context
- Monotonic `_lastObservedVal` caching on `RDNA4EventTimelineBox` avoids redundant `RDNA4N_SEL_TIMELINE_QUERY` (selector `48`) userclient calls once a target value has already been observed, but initial/advancing polls in sandboxed `com.apple.WebKit.GPU` still invoke selector `48` and emit macOS Seatbelt `allow iokit-external-method` audit log entries. By contrast, `IOAcceleratorFamily2` (`IOAccelDevice2::getStampMemory()` / `IOAccelDeviceTestEventFast`) maps a read-only shared counter page into userland so completion checks execute with zero syscalls and zero Seatbelt audit records.
- On the Full-BAR GTT-OOM spill path in `gm_bytes_ring.c`, BAR0-spilled chunks are now destroyed on retirement rather than retained in `free_list`, preventing post-OOM stickiness. While GTT OOM is actively occurring, however, `gm_bytes_ring_alloc` still calls `gm_bar0_wc_flush_after_memset()` (a 4-byte PCIe BAR0 readback) after each `setVertexBytes:` / `setFragmentBytes:` write instead of flushing once before GPU submission.

### Planned Direction
1. **Read-only user-mapped timeline counter page**: Map a single read-only shared page (`IOConnectMapMemory`) containing per-timeline monotonic `uint64_t` completed values written by kernel/GPU completion paths. Have `RDNA4EventTimelineBox` poll via `atomic_load_explicit(..., memory_order_acquire)` with zero syscalls, falling back to a kernel wait selector only when blocking on an incomplete value.
2. **Submit-boundary WC/HDP drain for BAR0-spilled `bytesRing`**: Record a per-CB dirty flag + `gm_vk_note_hic_host_write()` on BAR0 `bytesRing` writes and perform a single `sfence` + HDP/PCIe drain at command-buffer commit instead of per-draw BAR0 readbacks, while keeping BAR0-spilled chunks excluded from `bytesPool.free_list`.

---

## 6. Single-level tiled 2D color copies

**Accepted.** SDMA7 can copy uncompressed color between buffers and tiled surfaces. Direct tiled-to-tiled copies require matching layouts and formats, distinct addresses, and origins and extents aligned to the 256-byte microtile. Both addresses include the surface tile XOR.

For DCC color and unaligned regions, use compute with unsigned views of the same element size. This preserves the source bits across normalized and floating-point formats. Keep the descriptor storage alive until the submission retires. A linear byte copy would ignore the tile layout and compression state.

Depth and stencil still require a separate graphics path. Keep the overall tiled blit capability disabled until the remaining cases pass.

## Metal tensor views and native GEMM

Use the reflected argument kind to choose between a backing address and a GPU descriptor. Both occupy a buffer slot. A texture or sampler with the same index remains a separate binding. A single index map for all resources would reject valid kernels and apply the buffer table limit to texture indices.

Metal describes a row of K elements across M rows as `[K, M]` with element strides `[1, pitch]`. The native 272-byte descriptor stores `[M, K]` with byte strides `[pitch * element_bytes, element_bytes]`. Convert both arrays at the Metal boundary so the compiler and prebuilt kernels keep their existing row-major ABI. Allocation and buffer views use the same checked span, including padding between rows. Hazard tracking keeps the backing buffer identity and view offset separate.

The prebuilt WMMA kernel accepts a leading dimension for each matrix and requires contiguous elements within a row. Reject incompatible views before dispatch. The MPP external call uses local tensor wrappers and a separate operation descriptor. Its operands cannot be passed directly to the three-descriptor intrinsic.

A single MPP matrix multiply can use a different physical tile size when the dispatch covers the entire result. NativeMetal verifies the descriptor, argument slots, slice offsets and SIMD group count in AIR. Garnet retains that logical grid on the pipeline and checks it at dispatch. Partial grids and output views that overlap either input are unsafe to retile.

The tensor sizes are unknown at pipeline creation. Build the bounds-checked 64×64 kernel and an optional aligned 128×128 variant. Use the latter for whole tiles with 16-byte aligned addresses and row pitches, and K divisible by 32 for 16-bit inputs or 64 for 8-bit inputs. Otherwise use the bounds-checked kernel. Floating-point operations accumulate in FP32 and convert on output. This specialization leaves the generic AIR path and Metal family capability checks unchanged.

## Framework metallib paths

MetalFX passes its default library as an absolute URL path. Foundation's URL reader requires a scheme. Convert just this form using the decoded path and keep the existing reader and library validation for every input. Treating every URL as a path would discard authority, query and fragment semantics. Loading the library alone does not establish scaler readiness.

## GFX12 multisample coverage

Emit the sample radius alongside the sample locations in the render pass state. GFX12 uses a separate register for the radius, so changing the sample count in `PA_SC_AA_CONFIG` alone leaves coverage bounds incomplete. Keep the existing sample pattern and per-sample shading controls. Compare individual sample masks at subpixel edges because a fully covered triangle can resolve correctly with an incorrect radius.

## Pure-native GPU timestamp counters and vertex amplification baseline

- **Decision**: Implement pure-native `MTLCounter` / `MTLCounterSet` / `MTLCounterSampleBuffer` and `sampleTimestamps:gpuTimestamp:` directly over GFX12 compute-ring `RELEASE_MEM(TIMESTAMP)` (`DATA_SEL=3`, `INT_SEL=SEND_DATA_AFTER_WR_CONFIRM(3)`, `SHADER_TYPE_COMPUTE`) and kernel SMUIO Golden TSC (`acd_kext_query_timestamp`, 100 MHz domain), reusing `garnet_counters.h` (`rdna4cnt_*`). Fuse adjacent `SampleTimestamp` batches into the compute IB when possible, use standalone `submit_timestamp_write_async` for empty/blit/render pass boundaries (honestly reporting `Stage`/`Dispatch`/`Blit=YES` and `Draw`/`TileDispatch=NO`), and gate the feature behind `GARNET_NATIVE_COUNTERS=0` kill-switch (default ON). Align pure-native vertex amplification to the legacy baseline (`supportsVertexAmplificationCount:` returns `count == 1` only; `maxVertexAmplificationCount != 1` and non-zero `viewMappings` offsets fail closed via `rdna4amp_*`).
- **Rationale**: `RELEASE_MEM(TIMESTAMP)` shares the exact 100 MHz REFCLK / Golden TSC domain with `acd_kext_query_timestamp`, guaranteeing monotonic comparability without Vulkan query pools. Rejecting `clock_crystal_freq <= 1` prevents Mesa's fallback sentinel from inflating timestamps by ~10^5x. Keeping `Draw=NO` and `amp_count > 1` fail-closed avoids claiming unimplemented per-draw GFX sampling or unsupported `[[amplification_id]]` lowering.
- **Evidence**: Linux ASan+UBSan offline suites (`test_native_m3_counters` 7/7, `test_native_runner_shutdown` 91/91, `test-counters-amp` PASS) and isolated RX 9060 XT Release run (`METAL3_COUNTERS_AMP_PASS counters=1 amp_views=1`, zero faults/VM errors, zero `libvulkan_radeon`/`libgarnet_m2vrt` deps, zero SPIR-V violations).
- **Superseded / follow-up cleanup**: `src/garnet-metal/native/gm_native_objc_mtl4.mm` still writes CPU `CACurrentMediaTime()` into `GarnetNativeMTL4CounterHeap` (around line 1264); it MUST NOT be reused by `MTLCounterSampleBuffer` and is slated to be replaced with the same GPU `RELEASE_MEM(TIMESTAMP)` seam or fail-closed. Mid-pass render `startOfFragment`/`endOfVertex` currently map to pass-boundary timestamps until render passes split mid-pass submissions.

## Change Log
- `2026-12-10`: Initial functional-domain consolidation (`b10f3daf`, `4fe4768d`, `baf78041`, `47d6c187`, `180cc044`, `0ba0ba4e`, `3ced94ac`, Mesa `547855b0870`).
- `2026-12-18`: Recorded planned `0.3.0` refinements for a read-only mapped timeline counter page and submit-boundary BAR0 `bytesRing` WC/HDP draining.
- `2026-12-22`: Added pure-native GFX12 `RELEASE_MEM(TIMESTAMP)` counter sample buffers and vertex amplification baseline (`count == 1`), plus follow-up note for `gm_native_objc_mtl4.mm` CPU timestamp replacement.
