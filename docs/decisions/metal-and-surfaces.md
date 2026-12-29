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
- **Superseded / follow-up cleanup**: `src/garnet-metal/native/gm_native_objc_mtl4.mm` still writes CPU `CACurrentMediaTime()` into `GarnetNativeMTL4CounterHeap` (around line 1264); it MUST NOT be reused by `MTLCounterSampleBuffer` and is slated to be replaced with the same GPU `RELEASE_MEM(TIMESTAMP)` seam or fail-closed. Mid-pass render `startOfFragment`/`endOfVertex` currently map to pass-boundary timestamps until render passes split mid-pass submissions.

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

## Native-first command coalescing, SDMA kernel timelines, and bounded IOSurface caches

- **Decision**:
  1. **Single-IB multi-subpass render coalescing** (`gm_native_objc_command_render_coalesce.h`, `gm_native_objc_render_subpass.mm`, `gm_native_gfx_runner.cpp`): coalesce consecutive compatible `RenderPass` batches in a command buffer into one GFX IB with inter-subpass GFX12 PWS CB/DB->TC barriers emitted only on RAW/WAW attachment or alias hazards (`GARNET_NO_RENDER_COALESCE=1` kill-switch, default ON). Skip `IOSurface` writeback marking on `MTLStoreActionDontCare`.
  2. **Full-stack SDMA 7.0 kernel timelines + 1 MiB compute-blit threshold** (`RDNA4N_CAP_SDMA_TIMELINE` bit 24, `acd_has_sdma_timeline`, `gm_native_compute_sdma_helpers.h`): route `< 1 MiB` blits through inline Compute UMQ and `>= 1 MiB` blits through GPU-pipelined SDMA timeline submits, failing closed back to Compute UMQ with preserved timeline waits/signals on older kexts (`-ENOTSUP`) or 2-slot Navi 44 SDMA exhaustion (`-ENOMEM`/`-ENOSPC`).
  3. **Bounded `std::shared_ptr` `IOSurface` resource caches** (`NativeIoAccelVramCache` + `NativeHostImportCache`, `GARNET_NO_IOACCEL_VRAM_CACHE=1` / `GARNET_NO_HOST_IMPORT_CACHE=1` kill-switches, default ON): cache both `ioaccel_vram` and `host_import` (including planar NV12/P010) backings with geometry/VA/pitch validation, `IOSurfaceSetPurgeable` non-volatile gating, `IOSurfaceRef` retention, idle-only LRU eviction via deferred BO retirement, exact `planeW`/`planeH` admission, `'RGBA'`/`'AB30'` scanout parity, and selector-60 `BAD_ARG` flag-clearing retries. Keep `host_import` planar offsets strictly 256B aligned for GFX12 hardware (`surf_base_va[7:0]` truncation), allowing 4B offsets only on the CPU mirror fallback.
  4. **Direct + indirect `> 65,535` Y/Z compute dispatch support** (`gm_native_compute_dispatch_helpers.h` + ACO `fold_indirect_grid`): split direct dispatches via `COMPUTE_START_*` and dispatch a GPU fold pre-pass with the folded shader variant for indirect grids; defer software-emulated Object+Mesh and indirect RT/MTL4 AS parity to a later milestone.
- **Rationale**: Eliminates per-subpass UMQ/EOP stalls, CPU-blocking SDMA waits, and per-frame `IOSurface` BO/VA re-import churn in multi-window compositing while preserving strict GFX12 hardware alignment, fail-closed ABI compatibility across older kexts, and bounded memory footprints.
- **Evidence**: Linux ASan+UBSan full Meson suite (75/75 PASS), kernel `kernel_tiers_test` (932/932) & `sdma_user_ring_test` (188/188), Mesa Darwin DRM tests, `NativeMetal-AMD` Dual-Mesa Debug+Release + 25,000-iter bitcode fuzz, `verify-native-manifests.py` PASS, and `check-public-hygiene.sh` PASS. Live RX 9060 XT hardware verification and compute/graphics benchmark sign-off are pending (`UNTESTED / RELEASE-BLOCKING` until bench run passes).

## Change Log
- `2026-12-26`: Documented native-first single-IB render-pass coalescing, full-stack SDMA 7.0 kernel timelines + 1 MiB Compute UMQ blit threshold, bounded `std::shared_ptr` `ioaccel_vram`/`host_import` caches with strict 256B GFX12 planar alignment, and `> 65,535` Y/Z direct/indirect compute dispatch support.
- `2026-12-24`: The native backend decides what WindowServer gets in one place (`gm_native_ws_policy.h`). Tessellation, mesh and object shaders, tile shaders, visible function tables, dynamic libraries, binary archives, no-copy buffers and the disk ISA cache are on there; asynchronous render, commit hold and zero-copy IOSurfaces stay off until the display ordering is verified. Live verification in WindowServer is outstanding.
- `2026-12-22`: Implemented archive-driven sparse RADV Darwin entrypoint tables (`LC_DYLD_CHAINED_FIXUPS`, `-Wl,-undefined,dynamic_lookup` removed) and GarnetMetal cold-start fixes (`LC_UUID`, single pipecache load, lazy pretranslate worker spawn).
- `2026-12-10`: Initial functional-domain consolidation (`b10f3daf`, `4fe4768d`, `baf78041`, `47d6c187`, `180cc044`, `0ba0ba4e`, `3ced94ac`, Mesa `547855b0870`).
- `2026-12-18`: Implemented userspace zero-syscall read-only timeline counter page consumer (`0x80000004`) and submit-boundary BAR0 `gm_bytes_ring` WC drain.
- `2026-12-20`: Wired `VK_EXT_depth_clip_enable` dynamic state and static pipeline fallback for Metal depth clip/clamp modes.
- `2026-12-22`: Added pure-native GFX12 `RELEASE_MEM(TIMESTAMP)` counter sample buffers and vertex amplification baseline (`count == 1`), plus follow-up note for `gm_native_objc_mtl4.mm` CPU timestamp replacement.
- `2026-12-24`: Vertex amplification is on by default, superseding the `count == 1` baseline: `[[amplification_id]]` lowering and per-view draw replay exist; `GARNET_NATIVE_VERTEX_AMP=0` turns it off. Mesh pipelines and indirect command buffers still refuse a count above 1.
