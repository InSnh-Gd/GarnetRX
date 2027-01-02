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
  - **Reconciled with Decision 11 (`0.4.0`)**: userspace preflight continues to accept 64B-aligned `IOSurface`s from any caller so zero-copy never regresses, while `Garnet.kext` now advertises `IOAccelConfig +0x50 = 255` (256B) up front so macOS allocators align new surfaces to 256B natively.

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

## 5. Timeline Shared-Page Zero-Syscall Reads & BAR0 Spill Submit-Boundary Coherency

- **Status**: Accepted (`0.3.0`)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet-metal/{core/gm_timeline_sync.{h,c},core/gm_bytes_ring.{h,c},garnet_commands.m,garnet_command_buffer.m}`)

### Context
- Monotonic `_lastObservedVal` caching on `RDNA4EventTimelineBox` avoids redundant `RDNA4N_SEL_TIMELINE_QUERY` (selector `48`) userclient calls once a target value has already been observed, but initial and advancing polls in sandboxed `com.apple.WebKit.GPU` still invoked selector `48` and emitted macOS Seatbelt `allow iokit-external-method` audit log entries. By contrast, `IOAcceleratorFamily2` (`IOAccelDevice2::getStampMemory()` / `IOAccelDeviceTestEventFast`) maps a read-only shared counter page into userland so completion checks execute without syscalls or Seatbelt audit records.
- On the Full-BAR GTT-OOM spill path in `gm_bytes_ring.c`, BAR0-spilled chunks are destroyed on retirement rather than retained in `free_list`, preventing post-OOM stickiness. While GTT OOM is actively occurring, however, calling `gm_bar0_wc_flush_after_memset()` (a 4-byte PCIe BAR0 readback) after each `setVertexBytes:` / `setFragmentBytes:` write paid one PCIe readback per draw instead of flushing once before GPU submission.

### Decision
1. **Read-only user-mapped timeline counter page (`0x80000004`)**:
   - Permit `RDNA4N_MEM_TIMELINE_RO_PAGE` (`0x80000004`) alongside `0x80000001` and `0x80000003` in `gm_grnt_map_handle_allowed()` while continuing to refuse BAR2 Page 0 (`0x80000002`).
   - Probe and map the 4 KiB `'GRTL'` v1 read-only timeline page (up to 252 `{value, handle_gen}` slots) during `gm_timeline_sync_init()`. Invalid size, magic, version, or slot counts unmap immediately and fail closed to `RDNA4N_SEL_TIMELINE_QUERY`; older kexts without `0x80000004` fall back cleanly.
   - Read slots lock-free in `gm_timeline_sync_try_read_ro()` with an acquire-ordered `handle_gen -> value -> handle_gen` check rejecting cleared, mismatched, out-of-range, or recycled slots.
   - Check the mapped RO page first in `gm_timeline_query()` (when kernel `state_flags` are not requested), `gm_timeline_wait_sync()`, `gm_timeline_wait_async()`, and `rdna4_event_propagate_gpu_signal_async()` so `MTLSharedEvent` polls and already-satisfied waits execute with no `TIMELINE_QUERY` ioctls, while genuinely unsatisfied waits still block in the kernel wait selectors.
2. **Submit-boundary WC drain for BAR0-spilled `gm_bytes_ring`**:
   - On `gm_bytes_ring_alloc()` into a `device_local` BAR0 OOM-spill chunk, record `bar0_dirty = true` and `bar0_last_ptr = dst` and note `gm_vk_note_hic_host_write()` once on the clean-to-dirty transition instead of running a 4-byte PCIe readback per write.
   - Execute one unified `sfence` + 4-byte aligned PCIe BAR0 readback drain via `gm_bytes_ring_flush_bar0_if_dirty()` at every GPU submission boundary (`rdna4SubmitCommitted:`, event-segment timeline/sync submits, PM4/RADV segment queue submits, and Metal 4 recording finalize), while preserving the invariant that BAR0-spilled chunks are destroyed on retirement and never retained in `bytesPool.free_list`.

---

## 6. Depth-Clip Enable Dynamic-State Wiring and Static Pipeline Fallback

- **Status**: Accepted
- **Date**: 2026-12-20
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_vk_device.{h,c}`, `core/gm_draw_dirty.{h,c}`, `core/gm_shader_object.{h,c}`, `garnet_backend.m`, `garnet_render_encoder.m`, `garnet_pipelines.m`, `garnet_mesh.m`)

### Context
`VK_EXT_depth_clip_enable` was enabled with `depthClipEnable = VK_TRUE`, so RADV stopped applying its `VK_MESA_DEPTH_CLIP_ENABLE_NOT_CLAMP` fallback. Garnet then left the Vulkan depth-clip state at zero (`VK_FALSE`) because it resolved neither `vkCmdSetDepthClipEnableEXT` nor the static pipeline state extension. `MTLDepthClipModeClip` therefore emitted disabled near/far Z clipping on GFX12.

### Decision
1. Resolve `vkCmdSetDepthClipEnableEXT` through the device dispatch table and track the EDS3 `extendedDynamicState3DepthClipEnable` feature separately from the base depth-clip feature.
2. Track Metal depth clip as a dynamic state with default `VK_TRUE`. `MTLDepthClipModeClip` emits `VK_TRUE` and `MTLDepthClipModeClamp` emits `VK_FALSE`, independently of the depth-clamp availability check and dirty bit.
3. Add `VK_DYNAMIC_STATE_DEPTH_CLIP_ENABLE_EXT` to render pipelines when the dynamic command is active. Chain `VkPipelineRasterizationDepthClipStateCreateInfoEXT` as the static fallback when dynamic depth-clip state is unavailable, with `depthClipEnable = VK_TRUE` on render pipelines. Mesh pipeline variants use the static state derived from their depth-clamp bit.
4. Keep EDS3 enabled on hosts without `VK_EXT_depth_clip_enable`. Include the clip command in the EDS3 readiness check only when `extendedDynamicState3DepthClipEnable` is active, and fail closed with the dirty bit retained if that active feature has no command pointer.

---

## 7. Sparse RADV Darwin Entrypoint Tables (`LC_DYLD_CHAINED_FIXUPS`) and Cold-Start Hardening

- **Status**: Accepted (live RX 9060 XT verified with AMFI enabled, `Garnet,BootState = ARMED`, `IRQFaults = 0`, `IRQCpErrors = 0`)
- **Date**: 2026-12-22
- **Repos**: `mesa` (`f97ac816cdd5c1e1d878c655e581ab76c13ea128` on `garnet-radv-darwin-v27-v030`, parent `5df509ae32e9a86587f34ab7ce9968ae731e64af`), `Garnet` (`src/garnet-metal/{core/{gm_macho_uuid.h,gm_common.h,gm_vk_device.c,gm_pretranslate.{h,c}},garnet_shaders.m,garnet_backend.m}`)

### Context
- Shipped `libvulkan_radeon.dylib` emitted **6,686** weak flat-namespace undefined imports across 11 generated Mesa Vulkan entrypoint prefixes (`vk_cmd_enqueue_unless_primary` 540, `vk_cmd_enqueue` 540, `wsi` 771, `ctx_roll` 697, `rmv` 695, `rra` 691, `utrace` 636, `sqtt` 613, `vk_common` 526, `radv` 499, `annotate` 478) plus **1** non-weak dynamically looked-up symbol (`_OBJC_CLASS_$_NSNumber` from `src/vulkan/wsi/wsi_common_metal_layer.m`, missing `Foundation.framework`). Those flat imports forced `-Wl,-undefined,dynamic_lookup` and caused Apple `ld64` to emit `LC_DYLD_INFO_ONLY` with a `297,472`-byte bind table (`310,520` B total dyld metadata), spending ~`201 ms` inside `dlopen()`.
- A single-table prototype eliminating only `ctx_roll` (697 / 6,686 = `10.4%`) reduced `bind_size` by `30,312` B (`-10.19%`) and `dlopen()` by `19.81 ms` (`-9.85%`, ~`28.4–29.7 us` per flat bind), confirming linear scaling across all 6,686 weak flat imports.
- Auditing the remaining `~26 ms` cold-start path in `GarnetMetal` revealed three avoidable regressions/duplications inside `GarnetMetal` (without disabling any feature):
  1. `rdna4x_file_uuid()` (`garnet_shaders.m`) had regressed from commit `f563058f` (`LC_UUID`) back to full-binary mmap + portable C SHA-256 over ~`35.5 MB` (`libgarnet_m2vrt.dylib` + `libvulkan_radeon.dylib`).
  2. `gm_pipecache_load_blob()` + `vkCreatePipelineCache()` ran twice per device open: once inside `gm_vk_device_open()` and again inside `gm_open_radv_attempt()` followed by `vkMergePipelineCaches()`.
  3. `gm_pretranslate_init()` spawned background worker pthreads eagerly during `initWithAcceleratorPort:` before any library was enqueued.

### Decision
1. **Archive-driven sparse Vulkan entrypoint tables in Mesa (auto-enabled on Darwin via `vulkan-sparse-entrypoints`)**:
   - Extend `src/vulkan/util/vk_entrypoints_gen.py` with optional `--out-h`/`--out-c` independence, `--header`, `--nm`, `--defined-from`, and `--symbol-prefix` (`_` on Darwin). Scan compiled `.a`/`.o` archives via `nm -g -P` for globally defined text/ifunc symbols (`T`, `W`, `V`, `I`), omit `#define VK_ENTRY_USE_WEAK 1` and weak aliases, and emit sparse tables (unimplemented slots zero-initialized to `NULL`). Fail closed if `nm` fails, finds 0 symbols, or `--tmpl-variants` is combined with `--defined-from`.
   - Split `src/vulkan/runtime/meson.build`, `src/vulkan/wsi/meson.build`, and `src/amd/vulkan/meson.build` (`libradv_core` -> `radv_entrypoints.c` -> `libvulkan_radeon` via `link_whole`) into header-then-archive-driven `.c` generation. Keep every implemented entrypoint and tracing/annotation/WSI/video/beta feature enabled identically (`1,508/1,508` slot-by-slot parity, zero mismatches).
   - Add `'Foundation'` to `appleframeworks` in `src/vulkan/meson.build` (resolving `_OBJC_CLASS_$_NSNumber` directly) and drop `-Wl,-undefined,dynamic_lookup` on Darwin when `with_vk_sparse_entrypoints` is enabled.
2. **GarnetMetal cold-start fixes**:
   - Restore bounded pure-C Mach-O `LC_UUID` extraction (`core/gm_macho_uuid.h`: `pread`, 1 MiB load-commands cap, `O_NOFOLLOW`, thin 32/64 LE/BE + fat/fat64 preferring `x86_64`, fail-closed on invalid/zero/missing UUID) in `rdna4x_file_uuid()`.
   - Add `defer_pipecache_load` to `gm_platform_ops_t` (default `false` so existing callers/tests stay unchanged); set it `true` in `gm_open_radv_attempt()` so the sentinel-guarded load creates `RDNA4R.coreDev.pc` / `RDNA4R.pc` once directly with empty-cache fallback and zero `vkMergePipelineCaches()` copy.
   - Keep `GARNET_PRETRANSLATE` default-ON, saving `target_workers`/`stack_bytes` in `gm_pretranslate_init()` and spawning worker pthreads lazily on first `gm_pretranslate_enqueue()`.
3. **Preserved intentionally (do not change)**:
   - Keep eager `rdna4_attach_video_bridge()` / `libgarnetvt.dylib` attach inside `initWithAcceleratorPort:` so VideoToolbox codecs remain registered in-process for clients (including `VTDecoderXPCService`) that do not create a Metal command queue.
   - Keep `LC_LOAD_DYLIB` entries on `GarnetMetal` for now; dropping them safely requires retaining the handle opened by `rdna4_argument_limit_prepare()` (which currently calls `dlopen` then `dlclose`).

### Measured Evidence (RX 9060 XT, macOS 26.x, AMFI Enabled)
- **RADV Mach-O**: size `16,976,464` -> `16,322,488` B (`-653,976` B, `-3.85%`); `LC_DYLD_INFO_ONLY` (`310,520` B) -> `LC_DYLD_CHAINED_FIXUPS` (`6,760` B, `-97.8%`) + `LC_DYLD_EXPORTS_TRIE` (`736` B); `<flat-namespace>` fixups `6,687` -> `0`; `nm -mu` weak externals `6,689` -> `3` (only `libSystem` `_pthread_mutexattr_{destroy,init,settype}`); `Foundation.framework` linked; `1,508/1,508` table slots exact.
- **`dlopen(libvulkan_radeon.dylib)` ABBA (`n=15` rounds)**: `RTLD_NOW` median `201.18 ms` -> `2.84 ms` (`-98.59%`, `70.9x`); `RTLD_LAZY` median `200.97 ms` -> `2.81 ms` (`-98.60%`, `71.5x`).
- **End-to-end `MTLCopyAllDevices()` (`n=15`, idle)**: `226.73 ms` -> `25.80 ms` (RADV fix, `-88.62%`, `8.79x`) -> `25.82 ms` (RADV + GarnetMetal fixes, `-88.61%`, `8.78x`; flat on `MTLCopyAllDevices()` because `RDNA4_LAZY=1` keeps `rdna4_radv_open()` on first `[dev newCommandQueue]`).
- **Full cold probe (`n=10` idle, original baseline vs RADV + GarnetMetal fixes)**: `MTLCopyAllDevices()` `227.02 -> 26.69 ms` (`-88.24%`, `8.51x`); `[dev newCommandQueue]` (`rdna4_radv_open()`) `109.91 -> 7.53 ms` (`-93.15%`, `14.60x`); `newBufferWithLength:4096` `0.18 -> 0.18 ms`; total `336.98 -> 34.30 ms` (`-89.82%`, `9.82x`).
- **System Settings ExtensionKit `0->4` (`n=3` cold trials, median)**: LockScreen first `796 -> 323 ms` (`-59.42%`, `2.46x`; repeat `101 -> 101 ms`), ControlCenter first `859 -> 501 ms` (`-41.68%`, `1.71x`; repeat `332 -> 314 ms`), Sound first `576 -> 312 ms` (`-45.83%`, `1.85x`; repeat `136 -> 134 ms`). All savings occur inside `3->4` (cold Metal/Garnet/RADV load + first queue); `0->1->2` and repeat passes are unchanged.
- **`garnetctl verify`**: Metal Selfcheck `TOTAL 163` -> `19` (RADV fix) -> `18` (warm 2nd run, `9.06x`), Hardware Video Selfcheck `PASS (4 passed)`.

---

---

## 8. Metal 4 Managed Uploads and Queue Faults (`0.3.1`)

- Metal 4 Managed uploads cover every dirty buffer at commit time, because argument tables hold bare addresses. Rejected: uploading inline while encoding (the behaviour before 2d66cbd6): it cannot see CPU writes made between encoding and commit. Cost: one atomic load per commit when nothing is dirty; with dirty buffers, one transient command pool per commit (pool reuse is the obvious optimisation if a profile shows it).
- Metal 4 queue faults: sticky only for device loss, quarantine, a submit error that may have left work on the GPU, or retirement that never completes. Event-wait, surface-wait, sparse-drain and sparse-mapping failures are reported by the next commit. A timed-out `waitForEvent:` lets later work run without the dependency; the alternative was a queue dead until the app restarts.

---

## 6. Single-level tiled 2D color copies

**Superseded for the native backend.** All buffer and texture copies inside a command buffer are compute dispatches, linear surfaces included, and small or interleaved buffer copies are too. Work on the DMA engine cannot be ordered against the other queues on the GPU, so each switch blocked the CPU until the previous engine was idle. On an RX 9060 XT, a command buffer alternating 60 dispatches and copies went from 7.7 ms to 1.4 ms for buffers and from 3.5 ms to 0.6 ms for textures. The DMA engine is kept for large copies in command buffers without other GPU work, and for uploads outside command buffers. The text below describes the earlier choice.

**Previously accepted.** SDMA7 can copy uncompressed color between buffers and tiled surfaces. Direct tiled-to-tiled copies require matching layouts and formats, distinct addresses, and origins and extents aligned to the 256-byte microtile. Both addresses include the surface tile XOR.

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
- **Rationale**: `RELEASE_MEM(TIMESTAMP)` shares the exact 100 MHz REFCLK / Golden TSC domain with `acd_kext_query_timestamp`, guaranteeing monotonic comparability without Vulkan query pools. Rejecting `clock_crystal_freq <= 1` prevents Mesa's fallback sentinel from inflating timestamps by ~10^5x. Keeping `Draw=NO` (and, at that time, `amp_count > 1`) fail-closed avoids claiming unimplemented per-draw GFX sampling or unsupported `[[amplification_id]]` lowering.
- **Evidence**: Linux ASan+UBSan offline suites (`test_native_m3_counters` 7/7, `test_native_runner_shutdown` 91/91, `test-counters-amp` PASS) and isolated RX 9060 XT Release run (`METAL3_COUNTERS_AMP_PASS counters=1 amp_views=1`, zero faults/VM errors, zero `libvulkan_radeon`/`libgarnet_m2vrt` deps, zero SPIR-V violations).
- **Follow-up status**: `GarnetNativeMTL4CounterHeap` now records real GPU timestamps via GFX12 `RELEASE_MEM(BOTTOM_OF_PIPE_TS)` (`gmAppendSampleTimestamp:`), and `endOfVertexSampleIndex` emits `GM_NATIVE_EVENT_VS_PARTIAL_FLUSH` before sampling.

## OpenGL and system integration in the native backend

The system OpenGL renderer hands over shaders in a private form that only macOS's own GPU compiler turns into AIR. The native backend loads that system library on first use, as the older backend does, and compiles the resulting AIR itself. The bundle gate accepts this one exact path as a string; linking or bundling LLVM still fails. The GL surface bridge and the shader conversion live in headers shared by both backends. Video codecs open their own Vulkan video device, because the native backend has none to share.

## Managed buffer copies run inside the command buffer

- **Decision**: Record uploads before the first use and `synchronizeResource:` readbacks at their place in the command buffer. The copies take the same compute or SDMA route as other blits. Uploads small enough for the CPU to write into VRAM still go that way.
- **Why**: Each copy used to block `commit` on its own SDMA job. Work that syncs in every command buffer paid for two waits.
- **Two queues**: The queue that takes the dirty ranges owns the upload and signals its queue timeline. The first submission of another queue waits for that value on the GPU. Newer dirty ranges are uploaded behind the same wait.
- **When the CPU still waits**: for the first upload before a buffer is known to be shared, before a small copy that the CPU makes itself, and when the owner does not submit within 1 ms. The last case covers an owner that waits for an event of the other queue; the ranges are then copied twice.
- **Why only shared buffers signal**: A timeline signal keeps compute work off the user-mode queue, and most buffers belong to one queue.
- **Rejected**: One buffer-wide lock from the start of the upload to the end of its command buffer. It would serialize queues that only read the buffer.
- **Measured** on Navi 44, upload, dispatch and readback per command buffer, all waited for: 256 KiB 83 to 55 µs. 2 MiB (284 and 286 µs) and 16 MiB (1459 and 1477 µs) stay the same, because the copy itself takes most of the time.

## GPU waits end when progress ends

- **Decision**: The CPU waits for the GPU in slices of 2 s. A wait fails after 10 s without progress in `WindowServer` and after 120 s in other processes. `GARNET_GPU_WAIT_TIMEOUT_MS` replaces both limits.
- **Why**: A fixed limit of 10 s failed long compute work that was still running. The kernel resets a hung compute ring after 30 s, so a limit above that lets the kernel report the cause.
- **What counts as progress**: the retired sequence numbers of this process's graphics and compute rings. The SDMA ring has no such number, so its waits use the plain limit.
- **After a failed wait**: the command buffer reports an error at once. Its memory is released when its work has retired, which is checked after 2 s and then at growing intervals of up to 64 s.

## Primitive binning in the native backend

- **Decision**: Primitive binning is on for GFX12 render passes. `GARNET_NATIVE_HW_BINNING=0` turns it off. The native backend had left it off without a recorded reason.
- **Why**: RADV and radeonsi both turn it on by default for discrete GFX12 GPUs. It lets the color and depth caches work on one screen tile at a time.
- **Selection**: The same rules as `radv_should_enable_binning()` and `radv_gfx10_compute_bin_size()` in Mesa. The bin size follows from the render backends, the L2 slices, the bytes per pixel of the written color targets and the depth and stencil tests. Binning is off for draws whose pixel shader can drop samples that an early depth test could already have rejected (discard, sample mask or alpha to coverage).
- **State changes**: Each bin holds one context state and one persistent state, as in Mesa, because higher values hang GFX10 and later at random. RADV sends `BREAK_BATCH` only for higher values, so the native backend does not send it. `FLUSH_ON_BINNING_TRANSITION` handles switching between on and off.
- **Alternative**: radeonsi turns binning off for those shaders only when the draw can also write a depth buffer, so passes without depth keep it. Mesa calls this an efficiency rule. The native backend follows RADV.
- **Measured** on Navi 44, 600 large triangles at 5120x2880 into `RGBA16Float`: stencil 6.9 to 3.5 ms, depth 3.2 to 2.2 ms, blending 5.7 to 4.1 ms, two targets 5.2 to 3.6 ms, 4x MSAA 27.8 to 21.1 ms. Draws that keep it off (discard, depth export, alpha to coverage) take the same time. `test-primitive-binning.m` compares pixels and occlusion counts with binning on and off.

## Native-first command coalescing, SDMA kernel timelines, and bounded IOSurface caches

- **Decision**:
  1. **Single-IB multi-subpass render coalescing** (`gm_native_objc_command_render_coalesce.h`, `gm_native_objc_render_subpass.mm`, `gm_native_gfx_runner.cpp`): coalesce consecutive compatible `RenderPass` batches in a command buffer into one GFX IB with inter-subpass GFX12 PWS CB/DB->TC barriers emitted only on RAW/WAW attachment or alias hazards (`GARNET_NO_RENDER_COALESCE=1` kill-switch, default ON). Skip `IOSurface` writeback marking on `MTLStoreActionDontCare`.
  2. **Full-stack SDMA 7.0 kernel timelines + 1 MiB compute-blit threshold** (`RDNA4N_CAP_SDMA_TIMELINE` bit 24, `acd_has_sdma_timeline`, `gm_native_compute_sdma_helpers.h`): route `< 1 MiB` blits through inline Compute UMQ and `>= 1 MiB` blits through GPU-pipelined SDMA timeline submits, failing closed back to Compute UMQ with preserved timeline waits/signals on older kexts (`-ENOTSUP`) or 2-slot Navi 44 SDMA exhaustion (`-ENOMEM`/`-ENOSPC`).
  3. **Bounded `std::shared_ptr` `IOSurface` resource caches** (`NativeIoAccelVramCache` + `NativeHostImportCache`, `GARNET_NO_IOACCEL_VRAM_CACHE=1` / `GARNET_NO_HOST_IMPORT_CACHE=1` kill-switches, default ON): cache both `ioaccel_vram` and `host_import` (including planar NV12/P010) backings with geometry/VA/pitch validation, `IOSurfaceSetPurgeable` non-volatile gating, `IOSurfaceRef` retention, idle-only LRU eviction via deferred BO retirement, exact `planeW`/`planeH` admission, `'RGBA'`/`'AB30'` scanout parity, and selector-60 `BAD_ARG` flag-clearing retries. Keep `host_import` planar offsets strictly 256B aligned for GFX12 hardware (`surf_base_va[7:0]` truncation), allowing 4B offsets only on the CPU mirror fallback.
  4. **Direct + indirect `> 65,535` Y/Z compute dispatch support** (`gm_native_compute_dispatch_helpers.h` + ACO `fold_indirect_grid`): split direct dispatches via `COMPUTE_START_*` and dispatch a GPU fold pre-pass with the folded shader variant for indirect grids; defer software-emulated Object+Mesh and indirect RT/MTL4 AS parity to a later milestone.
- **Rationale**: Eliminates per-subpass UMQ/EOP stalls, CPU-blocking SDMA waits, and per-frame `IOSurface` BO/VA re-import churn in multi-window compositing while preserving strict GFX12 hardware alignment, fail-closed ABI compatibility across older kexts, and bounded memory footprints.
- **Evidence**: Linux ASan+UBSan full Meson suite (75/75 PASS), kernel `kernel_tiers_test` (932/932) & `sdma_user_ring_test` (188/188), Mesa Darwin DRM tests, `NativeMetal-AMD` Dual-Mesa Debug+Release + 25,000-iter bitcode fuzz, `verify-native-manifests.py` PASS, and `check-public-hygiene.sh` PASS.

## Apple XR10 (`BGRA10_XR` / `BGR10_XR`) and `'w30r'` Surface Handling

- **Status**: Accepted (`UNTESTED / RELEASE-BLOCKING` on physical macOS hardware; Linux ASan+UBSan unit suites pass)
- **Date**: 2026-12-30 (updated 2027-01-02 for D6 finite-FP16 `[31:30]` preservation + inline Compute UMQ GPU XR10 pack/unpack)
- **Repos**: `Garnet` (`src/garnet-metal/native/{gm_native_xr10_pure.h,gm_native_surface.{h,cpp},gm_native_gfx_state.h,gm_native_mtl_gfx_state.cpp,gm_native_iosurface.{h,cpp},gm_native_objc_texture.{h,mm},gm_native_objc_gl.mm,gm_native_objc_blit_copy.mm,gm_native_objc_image_copy.mm,gm_native_objc_device_extra.mm,gm_native_sparse_prt.cpp}`, `src/garnet-metal/core/gm_texture_format.{h,c}`, `src/garnet/src/amd/native_disp_pure.h`), `NativeMetal-AMD` (`amd/compiler/{gm_nir_meta_compute.h,meta_compute/gm_nir_meta_blit.cpp}` commit `16c5026`)

### Context
CoreVideo `'w30r'` (`kCVPixelFormatType_30RGBLEPackedWideGamut`, 32-bit packed `B[9:0] G[19:10] R[29:20]`, top spare bits `[31:30]`) was previously misclassified across `GarnetMetal` and `Garnet.kext` DisplayPipe as ST.2084 PQ `BGR10A2Unorm` (`[0, 1]`). In Apple's color model, `'w30r'` is `BGR10_XR` (and `'w40a'` / `'w40m'` are 64-bit `BGRA10_XR`, four 16-bit lanes with 10-bit payload in bits `[15:6]`). Every 10-bit XR10 codepoint $u \in [0, 1023]$ encodes $(u - 384) / 510$ (`0 -> -0.752941`, `384 -> 0.0`, `894 -> 1.0`, `1022 -> +1.250980`, `1023 -> +1.252941`), with signed-reflection extended sRGB (`sign(x) * sRGB(|x|)`) on RGB for `_sRGB` variants and linear `[0, 1]`-clamped alpha for `BGRA10_XR*` (implicit `1.0` alpha for `BGR10_XR*`). Feeding raw `'w30r'` directly into GFX12 `BGR10A2Unorm` or DCN 4.01 `HUBP=10` (`ARGB2101010`) displays black (`384/1023`) as gray and crushes SDR white (`894/1023`). On Apple M5, `BGR10_XR*` copies preserve bits `[31:30]` verbatim while render draws and clears overwrite `[31:30]` with `11`.

### Decision
1. **Linear `RGBA16Float` GPU backing with NaN-free finite-FP16 `[31:30]` preservation (`gm_native_xr10_pure.h`, `gm_native_gfx_state.h`, `gm_native_mtl_gfx_state.cpp`)**:
   - AMD GFX12 (`SQ_IMG_RSRC` / `CB_COLOR_INFO`) has no native `(u - 384) / 510` fixed-point format, and direct packed `2_10_10_10_UNORM` / `16_16_16_16_UNORM` backing is blocked for `0.4.0` by five confirmed issues (polymorphic/bindless sampled texture format unknown at PSO compile time, premultiplied-alpha and `BGRA10_XR` biased-alpha blend distortion, `BGRA10_XR` `[5:0]` UNORM noise, absent pre-blend DCN 4.01 DPP 1D LUT, and DCN `ALPHA_EN=1` transparent-black risk on `pad[31:30]=0`). Retain linear `PIPE_FORMAT_R16G16B16A16_FLOAT` (`8` BPE) and `GM_COLOR_FMT_RGBA16_FLOAT` (`CB_COLOR_INFO` `BLEND_CLAMP = 0`, `SIMPLE_FLOAT = 1`), where all 1,024 linear and extended-sRGB XR10 codepoints round-trip bit-exactly across hardware filtering, bindless sampling, and blending.
   - Encode `BGR10_XR` / `BGR10_XR_sRGB` bits `[31:30]` (`{00, 01, 10, 11}`) into the unused `RGBA16Float` alpha lane as NaN-free finite normal/zero FP16 values `{0.0, 0.25, 0.5, 1.0}` (`{0x0000, 0x3400, 0x3800, 0x3C00}`), decoded via midpoints `{0.125, 0.375, 0.75}` (zero NaN injection).
   - Keep `SQ_IMG_RSRC` read swizzle `{X, Y, Z, 1}` so shader sampling/filtering always observes `a == 1.0`.
   - On render draw/clear to `BGR10_XR*`: set GFX12 `CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1 = 1` automatically (`gm_native_gfx_format_forces_dst_alpha_1`), unmask alpha writes (`write_mask |= 0x8u`) whenever any RGB channel is written (suppressing alpha-only writes when no RGB channel is written), enable separate-alpha CB blending (`ZERO * src_a + ONE * FORCE_DST_ALPHA_1 = 1.0 = 0x3C00 -> [31:30] = 11`, matching Apple M5 even when the fragment shader exports non-1.0 alpha), and remap destination-alpha RGB blend factors assuming `dst_a == 1.0`. Texture-to-texture GPU copies transfer all four FP16 lanes (`R32G32_UINT` 8 BPE) and preserve non-`11` `[31:30]` bits verbatim.
2. **Inline Compute UMQ GPU XR10 pack/unpack (`gm_nir_meta_blit`, `gm_native_objc_image_copy.mm`, `gm_native_objc_blit_copy.mm`, `gm_native_objc_texture.mm`)**:
   - Dispatch `NativeMetal-AMD` `gm_meta_compile_xr10_copy` (Wave64, `WG=[8,8,1]`, 0 LDS, 0 scratch, `ACCESS_NON_TEMPORAL` streaming stores) over the 2-SGPR `gm_meta_image_copy_params` ABI for:
     - `copyFromBuffer:toTexture:` and `copyFromTexture:toBuffer:` on XR10 textures (lifting the previous refusal at `gm_native_objc_blit_copy.mm` when GPU XR10 is enabled and 4-byte aligned; staying fail-closed if kernel compilation fails or `GARNET_NATIVE_GPU_XR10=0`).
     - `MTLBuffer`-backed XR10 textures (including non-CPU `Private` buffers, which fail closed if GPU XR10 is unavailable) and GPU-mapped `'w30r'` / `'w40a'` / `'w40m'` `IOSurface` syncs (`>= 4096` pixels via lazily-imported host BO), keeping the bit-exact CPU row transcoder as zero-overhead fallback for small (`< 4096` pixels), unaligned, or non-GPU-mapped host buffers.
   - Default-ON with explicit `GARNET_NATIVE_GPU_XR10=0` kill-switch for live macOS triage; compile-time SFINAE bridge in `gm_native_objc_image_copy.mm` stays build-compatible across both pre- and post-`16c5026` `NativeMetal-AMD` pins.
   - Preserve the compositor convention where linear `BGRA10_XR` wrapping an FP16 `'RGhA'` IOSurface skips XR10 transcoding.
3. **Accurate IOSurface & DisplayPipe `'w30r'` routing**:
   - Exclude `'w30r'`, `'w40a'`, and `'w40m'` from raw DCN 4.01 `ioaccel_vram` zero-copy scanout (`is_displayable_scanout_fourcc`, `resolve_dcn_scanout_format`, `vram_flip_resolve_surface_format`) while keeping `'l10r'`, `'AB30'`, `'R10k'`, and `'RGhA'` untouched.
   - Route XR10 IOSurfaces to `IoSurfaceBackingPath::CpuMirror` in `plan_iosurface_import()` (upgrading large GPU-mappable syncs to Compute UMQ pack/unpack) and keep pure-integer `kCopyW30rToBgra` / `kCopyW30rToL10r` fallback conversion in kernel `native_disp_pure.h` for `perform_inner`.
   - Keep cross-sRGB / FP16 texture views (`base_class_id = kFC_None`), MSAA buffer-texture copies, and unaligned `< 4B` GPU XR10 buffer copies fail-closed.

### `0.4.2+ / 0.5.0` Architecture RFC Note (Native Packed 4/8-BPE XR10 + DCN 4.01 Scanout)
Moving off the `RGBA16Float` GPU backing to native packed 4-BPE `BGR10_XR` / 8-BPE `BGRA10_XR` storage + direct DCN 4.01 scanout is explicitly deferred to a `0.4.2+ / 0.5.0` RFC (`UNTESTED / RELEASE-BLOCKING` on live macOS hardware) that resolves all five blockers: (a) bindless/polymorphic sampled texture-format dispatch without PSO explosion, (b) FBF/shader blend lowering for premultiplied alpha and biased `BGRA10_XR` alpha, (c) `R32_UINT`/`RGBA16_UINT` bit-exact `[31:30]` and `[5:0]=0` color export, and (d) live DCN 4.01 hardware probes for FP19 negative FCNV, `ALPHA_EN=0`, and pre-blend `CM_GAMCOR`/`MPCC_MCM`.

## Clearing recycled Private buffers

- **Decision**: An allocation starts a GPU clear for the dirty blocks of its size and returns at once with a clean block or a new one from the kernel. Those blocks are used after their clear has finished.
- **Why**: The clear ran in the allocation and queued behind the work of other command queues. With compute work of 2.3 ms per command buffer an allocation took 6.5 ms (median), under the lock that every submit needs. It now takes 0.003 ms (median) and 0.1 ms (99th percentile).
- **Cost**: The first allocations after a release take new memory instead of the block just released, within the limit of the pool.
- **Alternative**: Clearing when a block is released. Rejected: a release can happen inside a submit, and memory that nobody asks for again would be cleared too.

## Clearing recycled Shared and Managed buffers

- **Status**: Accepted
- **Date**: 2026-12-31

### Context
Metal defines that `newBufferWithLength:` returns cleared memory. The kernel clears new memory, but the recycle pool returned blocks of the same process with their old contents. Only Private buffers were cleared.

### Decision
Clear on the CPU when an app creates a buffer without contents and its memory was used before (`NativeBuffer::is_stale`). Buffers with initial contents, new memory and the driver's own allocations cost nothing extra.

### Rejected
- **Clearing in the pool for every caller**: the driver allocates staging and table memory there and overwrites it anyway.

## Compositor frame cost: merged passes, recycled layers, inline submits

- **Status**: Accepted
- **Date**: 2026-12-30

### Context
WindowServer starts a frame only after the previous flip has latched. On a 5K display at 160 Hz one frame of the Show Desktop animation took a little longer than two refresh periods, so most frames slipped to three. The GPU was busy for a third of the time: CPU time per frame was the limit.

### Decision
- Merge passes that draw into the same Private color target again, with a barrier where a pass reads what an earlier one wrote. Passes that touch an IOSurface, write memory from a shader or read undeclared resources stay apart.
- Recycle compressed layer memory inside WindowServer. The layers change size in every frame, so a request takes the smallest free block that wastes at most a third. The cache holds 512 MiB, as one animation cycles through more than 256 MiB.
- Submit on the calling thread when it waits for the submission anyway. Nothing may be queued before the commit and the command buffer may not wait for an event.
- Record less per draw and per pass. A frame at 5K records about 415 passes, and most of the driver's share was clearing and copying memory that nobody used:
  - Draws without a new binding in between share one buffer table (`StageBufferBindings`). State of mesh, object, tile and patch draws lies behind a pointer (`NativeGfxDrawCall::special()`).
  - The binding slots of an encoder live in the recycled `RenderEncoderPools`, so only used slots are cleared.
  - Command buffer, submission and coalescing group share one `RenderPassPrepareBlock` instead of four copies.
  - One pass of a frame has about 500 draws, the others a few. Pools keep room for 32 draws and borrow larger lists from a shared store (`DrawList`). With room for 1024 in every pool, the large pass reached all pools in time and WindowServer kept 200 MB of draw records.
  - The recycle limits follow a real frame: 512 encoder pools, and as many table arenas as were in flight lately (256 to 1024).
- Report Apple family 3 to WindowServer only. Core Animation waits for the GPU after every 128 surface switches on devices without it. It asks for this family only for that wait and for one two-plane XR10 format. The first attempt showed no gain, because the main thread was busy for the whole frame. After the savings above, the restore animation went from 81 to 88 frames per second and WindowServer uses 50 MB less memory.

### Rejected
- **Recycling compressed memory in applications**: it comes back with its old contents, and only the compositor is known to clear or draw every new layer first.
- **Skipping more IOSurface seed checks**: read-only surfaces are already checked once per pass and once per group of passes. The remaining checks are first uses and writes, which must stay, and cost less than 2 % of the main thread.
- **Limit of the restore animation at 5K 160 Hz (measured 2026-12-31)**: a frame needs about 9.8 ms from the vertical blank to the flip, so it always takes two refresh periods (84 fps). The render thread of WindowServer is busy all that time; the GPU finishes 0.4 ms after the last submission. About 56 % of the CPU time is Core Animation itself and 40 % the driver. Without any driver cost a frame would still take about 5.9 of the 6.25 ms, so smaller savings in the driver do not change the frame rate. Only work moved off the render thread could.
- **Merging more passes (tried, not kept)**: a restore frame at 5K has about 415 passes and 660 draws. Joining passes that rewrite one surface texture or contain a barrier, with a limit of 64 instead of 16 subpasses, cut the submissions per frame from 55 to 21 and showed no pixel differences, but no gain in frame rate: the GPU is busy for about 5 of the 12.5 ms and starts later with larger groups.
- **Claiming an Apple GPU family in applications**: it would select shaders and storage modes that this GPU does not have.

## 9. UMQ-Safe Singular `setPurgeable`, Bounded `VkDevice` Recovery Gate, and `GarnetMetalOps` ABI 8 (`0.3.5`)

- **Status**: Accepted and Implemented (`0.3.5`)
- **Date**: 2026-12-29
- **Repos**: `Garnet` (`src/garnet/src/amd/{garnet_ioaccel_res_pure.h,garnet_ioaccel_res.hpp,garnet_ioaccel_res.cpp}`, `src/garnet-metal/core/gm_vk_device.{h,c}`, `src/garnet-metal/tests/test-core-vk-device.c`)

### Context
Native macOS graphics stacks rely on `IOAccelResource2::setPurgeable` for memory pressure reclamation and on bounded device-lost recovery so transient GPU resets do not permanently wedge clients. On Garnet, however, active MES user-mode queues (UMQs) and DisplayPipe scanout hold live hardware references to mapped `GarnetSharedVramBo` backing store, and Garnet does not yet support live UMQ preemption strictly for purge reclamation.

### Decision
- **Implement singular UMQ-safe `setPurgeable` only (no plural `s_set_resources_purgeable`)**: track `purgeable_state`, `purged`, `session_refcnt`, `scanout_pin_cnt`, `active_io_cnt`, and `prepare_depth` per `GarnetSharedVramBo`. Reclaim `Empty` backing VRAM immediately only when safely unmapped and unpinned (detaching under leaf `gResRegLock` and executing IOVA/DisplayVM eviction, GL2 DCC invalidation, and `vram_reclaim_or_defer()` strictly outside `gResRegLock` and Ranks 0..4). Fail closed with `kIOReturnBusy` while UMQ-mapped, scanout-pinned, prepared, or under in-flight I/O.
- **Defer live UMQ preemption to `0.4.0`**: do not forcibly unmap or reclaim UMQ-resident resources while queues are live; rely on quiesced S3 selective discard (`Volatile`/`Empty`) for suspended memory reclamation until `0.4.0`.
- **Probe before lifting a `VkDevice` quarantine**: while quarantined, new command buffers and Metal 4 commits schedule `gm_vk_try_recover()` on a background queue. It submits an empty batch to every queue and lifts the quarantine only when all fences signal, so a wait that merely took too long no longer disables the application. A `VkDevice` that the driver itself reports lost and a latched kernel hang are not recoverable this way and stay quarantined until the application restarts.
- **Gate `VkDevice` quarantine clearing with a 5-minute sliding window**: `gm_vk_recovery_budget_used()`, `gm_vk_recovery_allowed()`, and `gm_vk_try_clear_quarantine()` clear `VK_ERROR_DEVICE_LOST` quarantine only when kernel health and a clean probe succeed within `GM_VK_RECOVERY_MAX_ATTEMPTS = 3` over `GM_VK_RECOVERY_WINDOW_NS = 300 s`, failing closed on budget exhaustion, non-`VK_ERROR_DEVICE_LOST` errors, or clock regression.
- **Extend `GarnetMetalOps` to ABI 8**: append `reportGPURestart`, `describeDriverAllocations`, singular `setPurgeable`, `validateTransaction`, `triage`, `reportVRRStampInfo`, `systemWillSleep`, `systemDidWake`, `displayModeWillChange`, `displayModeDidChange`, and `submitSwapCopy`. `ioaccel_res_describe_allocations()` excludes purged BOs and avoids double-counting aliased `sharedVramBo` handles.

### Alternatives Considered
- **Add plural `s_set_resources_purgeable` or live UMQ preemption in `0.3.5`**: deferred to `0.4.0`; partial multi-resource purge rollback and live UMQ preemption significantly expand deadlock and GPUVM fault risk relative to singular fail-closed `setPurgeable`.
- **Unconditionally clear `submit_fault` on device-lost retry**: rejected; unbounded clears risk retry loops against a genuinely hung or link-lost GPU.

---

## 10. Pure-Native Background Pretranslation Opt-In Default (`GARNET_NATIVE_PRETRANSLATE=1`)

- **Status**: Accepted (`0.4.0-alpha`), evaluated again on 2026-12-31
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`src/garnet-metal/native/gm_native_cache.h`, `src/garnet-metal/native/gm_native_objc_objects.mm`)

### Context
The worker compiles a kernel when an application asks a library for the function, so that the pipeline is ready when the application asks for it. The first reason to keep it off is gone: the compiler no longer runs under `runnerMutex`.

### Decision
- Keep it opt-in, and always off in `WindowServer` and sandboxed processes.
- Shorten the first pipeline of a process instead: one process a day scans the disk cache (`NativeIsaDiskCache::trim`), not every process.

### Rationale and Retirement Criteria
Measured with 40 new kernels: a pipeline takes 2.5 ms, and the first one of the process took 173 ms, of which 162 ms were the scan of the disk cache and none was compilation. Pretranslation changed neither.

- It only handles kernels with a fixed threadgroup size, because the size is part of the compiled code. Few applications declare one.
- Applications usually create the pipeline right after the function. The worker then compiles the same kernel at the same time as the application, which costs CPU time and saves none.

Turn it on when it covers kernels of any size, and when a pipeline that needs a kernel in compilation waits for it instead of compiling it again.
---

## 11. `IOAccelConfig` `+0x50 = 255` (256B Row Alignment) and `+0x54 = 0x7fffffff` (`0.4.0`)

- **Status**: Accepted (`UNTESTED / RELEASE-BLOCKING` on live macOS hardware; Linux ASan+UBSan `native_metal_test` / `bootargs_alias_test` / `native_disp_test` pass)
- **Date**: 2027-01-02
- **Repos**: `Garnet` (`src/garnet/src/amd/native_metal_pure.h`, `src/garnet/src/GarnetAccelLink.cpp`, `src/garnet/tests/native_metal_test.cpp`)

### Context
`garnetmetal::kCfgStores` previously left `IOAccelConfig +0x50` (row-alignment mask) and `+0x54` (maximum `bytesPerRow`) untouched, relying on whatever defaults `IOAcceleratorFamily2` pre-populated (typically 64B/128B row alignment). On GFX12, linear/tiled surface pitches prefer 256B alignment, so surfaces allocated with narrower strides hit pitch-mismatch paths.

### Decision
- Append `{ 0x50u, 4u, 255ull }` (256B row alignment mask) and `{ 0x54u, 4u, 0x7fffffffull }` (max `bytesPerRow`) to `garnetmetal::kCfgStores[12 -> 14]` in `src/garnet/src/amd/native_metal_pure.h`, preserving indices `[1]` (`+0x08`) and `[6]` (`+0x28`) verified by `static_assert` in `native_disp_pure.h`, and preserving the fail-closed `+0x4c == 0` check.
- Reconcile with **Decision 1** above: Decision 1 rejected *refusing* 64B-aligned `IOSurface`s in userspace preflight (which broke zero-copy on ~75% of resize widths). Userspace preflight continues to accept 64B-aligned `IOSurface`s from any caller; advertising `+0x50 = 255` up front in `IOAccelConfig` is complementary, steering macOS surface allocators toward native 256B pitches without rejecting narrower surfaces.
- Provide instant live macOS A/B rollback via boot-arg `garnet-ioaccel-align-mask` (default `255`; accepts valid power-of-two-minus-one masks `63`, `127`, `255`; invalid values fall back to `255`), e.g. `garnet-ioaccel-align-mask=127` if any application expects `<= 128B` alignment.
- **Verification Status (`UNTESTED / RELEASE-BLOCKING`)**: Requires live macOS hardware verification (Safari `5000x2600` compositing, `WindowServer` live resize, and AppleGVA video surfaces) before `0.4.0` release.

---

## 12. GFX12 Color Rounding, Single-Draw Viewport/RT, Tessellation, `BC_SWIZZLE`, and `MTLBinaryArchive` M5 Parity (`0.4.0`)

- **Status**: Accepted (Linux ASan+UBSan unit suites pass; live macOS GPU probes pending)
- **Date**: 2027-01-02
- **Repos**: `Garnet` (`src/garnet-metal/native/{gm_native_gfx_pure.h,gm_native_gfx_state.h,gm_native_mesh_tess.{h,cpp},gm_native_surface.{h,cpp},gm_native_objc_binary_archive.mm}`)

### Decision
1. **Color export rounding & 8-bit SX downconvert**: Confirmed `CB_COLOR0_INFO.ROUND_MODE[18]` uses `0` (`ROUND_BY_HALF`) for all UNORM/SNORM/sRGB targets and `1` (`ROUND_TRUNCATE`) for FLOAT/UINT/SINT. Added missing 8-bit sRGB/SNORM cases (`R8Unorm_sRGB`, `RG8Unorm_sRGB`, `R8Snorm`, `RG8Snorm`, `RGBA8Snorm`) to `gm_native_gfx_sx_mrt_params()` and exposed `gm_native_gfx_format_needs_fp16_rne_export()` (10-bit UNORM already exports full FP32 via `SPI_SHADER_32_ABGR`; FP16 targets keep RTZ). Switching 8-bit normalized `SPI_SHADER_FP16_ABGR` packing from `v_cvt_pkrtz_f16_f32` to round-to-nearest-even (`v_cvt_f16_f32`) is tracked as a compiler-side follow-up in `NativeMetal-AMD`.
2. **Single-draw flat viewport/RT array index & tessellation bounds**: Kept `PA_CL_CLIP_CNTL.VTE_VPORT_PROVOKE_DISABLE = 0`, wired `vs_writes_rt_index` / `vs_writes_viewport_index` in `gm_native_gfx_encoder_set_raster_state()`, and added `gm_native_gfx_encode_ps_input_cntl_flat()`. In `gm_native_mesh_tess.cpp`, `encode_tess_pipeline_regs()` clamps `VGT_HOS_MAX_TESS_LEVEL` for `FractionalOdd` to the largest odd integer `<= maxTessellationFactor` (e.g. `64 -> 63`, `16 -> 15`), and `quantize_tess_factor_scale_fp16()` provides IEEE-754 binary16 RNE factor scale quantization. Shader-side tessellation `[[primitive_id]]` vs `[[patch_id]]` separation and encoder-side `quantize_tess_factor_scale_fp16()` wiring in `gm_native_objc_tess.mm` remain follow-ups.
3. **`SQ_IMG_RSRC` `BC_SWIZZLE` & sampler LOD sanitization**: `compute_gfx12_bc_swizzle()` derives GFX12 `SQ_IMG_RSRC_WORD3.BC_SWIZZLE` directly from each format's base channel swizzle (mapping ARGB `{Y,Z,W,X}` and A8 to `WXYZ` so opaque black borders never read blue, and leaving stencil `S8_UINT` at `XYZW`). `sanitize_gfx12_sampler_lod()` sanitizes `NaN` and out-of-range LOD inputs (`-128`, `FLT_MAX`, `min > max`) to valid GFX12 `[0..17]` / `[-32..31]` fixed-point bounds; Apple's `-128.0f` zero-derivative `calculate_unclamped_lod` result is a shader-side lowering (`image_get_lod` + zero-slope select) tracked in `NativeMetal-AMD`.
4. **`MTLBinaryArchive` compute linked/preloaded & stitched libraries**: Replaced explicit refusals in `gm_native_objc_binary_archive.mm` with real `linkedFunctions`/`preloadedLibraries`/`maxTotalThreadsPerThreadgroup` validation, order-independent canonical hashing, and `compile_air_bitcode_fc` archiving, plus `addLibraryWithDescriptor:error:` (`MTLStitchedLibraryDescriptor`) multi-function GRBA v4 archiving. Wiring `FailOnBinaryArchiveMiss` lookup for linked compute and stitched libraries in `gm_native_objc_shell.mm` / `gm_native_objc_compiler_spi.mm` is the companion integration follow-up.

---

## Change Log
- `2027-01-02`: Updated Apple XR10 decision (D6): added NaN-free finite-FP16 `[31:30]` preservation (`{0.0, 0.25, 0.5, 1.0}`), GFX12 `FORCE_DST_ALPHA_1` + separate-alpha blend `1.0 -> 11` on `BGR10_XR*` draws, inline Compute UMQ GPU XR10 pack/unpack (`gm_nir_meta_blit`, `GARNET_NATIVE_GPU_XR10=0` kill-switch) for buffer<->texture copies, `MTLBuffer`-backed XR10, and GPU-mapped `'w30r'`/`'w40a'` IOSurface syncs, plus `0.4.2+/0.5.0` RFC note (`UNTESTED / RELEASE-BLOCKING` on live macOS HW).
- `2027-01-02`: Added Decision 12 (CB rounding & SX 8-bit parity, single-draw viewport/RT & tessellation `fractional_odd`/`fp16` scale, `SQ_IMG_RSRC.BC_SWIZZLE` & sampler LOD sanitization, `MTLBinaryArchive` compute linked/stitched support) and removed stale `CACurrentMediaTime()` follow-up note.
- `2027-01-02`: Added Decision 11 advertising `IOAccelConfig +0x50 = 255` (256B) and `+0x54 = 0x7fffffff` with `garnet-ioaccel-align-mask=127` rollback, reconciled with Decision 1 (`UNTESTED / RELEASE-BLOCKING`).
- `2026-12-31`: Measured background pretranslation; it stays opt-in, and the scan of the disk cache runs once a day.
- `2026-12-30`: Recorded why pure-native `GARNET_NATIVE_PRETRANSLATE=1` remains opt-in in `0.4.0-alpha` (compiler runs under `runnerMutex`).
- `2026-12-30`: Recorded two rejected ways to lower the compositor frame cost.
- `2026-12-30`: Added the compositor frame cost decision.
- `2026-12-30`: Recycled Private buffers are cleared in the background.
- `2026-12-30`: Turned on GFX12 primitive binning in the native backend with the selection rules of RADV.
- `2026-12-30`: Replaced broken `'w30r'` -> PQ `BGR10A2Unorm` mis-mapping with accurate Apple XR10 (`BGRA10_XR` 552, `BGRA10_XR_sRGB` 553, `BGR10_XR` 554, `BGR10_XR_sRGB` 555) support backed by linear `RGBA16Float` on GFX12, XR10 <-> FP16 boundary transcoding, and pure-integer DisplayPipe fallback conversion.
- `2026-12-29`: Added Decision 9 documenting `0.3.5` singular UMQ-safe `setPurgeable` (deferring live UMQ preemption to `0.4.0`), bounded 5-minute `VkDevice` recovery gating, and `GarnetMetalOps` ABI 8 contracts.
- `2026-12-26`: Documented native-first single-IB render-pass coalescing, full-stack SDMA 7.0 kernel timelines + 1 MiB Compute UMQ blit threshold, bounded `std::shared_ptr` `ioaccel_vram`/`host_import` caches with strict 256B GFX12 planar alignment, and `> 65,535` Y/Z direct/indirect compute dispatch support.
- `2026-12-24`: The native backend decides what WindowServer gets in one place (`gm_native_ws_policy.h`). Tessellation, mesh and object shaders, tile shaders, visible function tables, dynamic libraries, binary archives, no-copy buffers and the disk ISA cache are on there; asynchronous render, commit hold and zero-copy IOSurfaces stay off until the display ordering is verified. Live verification in WindowServer is outstanding.
- `2026-12-22`: Implemented archive-driven sparse RADV Darwin entrypoint tables (`LC_DYLD_CHAINED_FIXUPS`, `-Wl,-undefined,dynamic_lookup` removed) and GarnetMetal cold-start fixes (`LC_UUID`, single pipecache load, lazy pretranslate worker spawn).
- `2026-12-10`: Initial functional-domain consolidation (`b10f3daf`, `4fe4768d`, `baf78041`, `47d6c187`, `180cc044`, `0ba0ba4e`, `3ced94ac`, Mesa `547855b0870`).
- `2026-12-18`: Implemented userspace zero-syscall read-only timeline counter page consumer (`0x80000004`) and submit-boundary BAR0 `gm_bytes_ring` WC drain.
- `2026-12-20`: Wired `VK_EXT_depth_clip_enable` dynamic state and static pipeline fallback for Metal depth clip/clamp modes.
- `2026-12-22`: Added pure-native GFX12 `RELEASE_MEM(TIMESTAMP)` counter sample buffers and vertex amplification baseline (`count == 1`), plus follow-up note for `gm_native_objc_mtl4.mm` CPU timestamp replacement.
- `2026-12-24`: Vertex amplification is on by default, superseding the `count == 1` baseline: `[[amplification_id]]` lowering and per-view draw replay exist; `GARNET_NATIVE_VERTEX_AMP=0` turns it off. Mesh pipelines and indirect command buffers still refuse a count above 1.
