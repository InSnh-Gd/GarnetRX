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
   - Probe and map the 4 KiB `'GRTL'` v1 read-only timeline page (up to 252 `{value, handle_gen}` slots) during `gm_timeline_sync_init()`. Invalid size, magic, version, or slot counts unmap immediately and fail closed to `RDNA4N_SEL_TIMELINE_QUERY`; older kexts without `0x80000004` fall back seamlessly.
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

## Change Log
- `2026-12-10`: Initial functional-domain consolidation (`b10f3daf`, `4fe4768d`, `baf78041`, `47d6c187`, `180cc044`, `0ba0ba4e`, `3ced94ac`, Mesa `547855b0870`).
- `2026-12-18`: Implemented userspace zero-syscall read-only timeline counter page consumer (`0x80000004`) and submit-boundary BAR0 `gm_bytes_ring` WC drain.
- `2026-12-20`: Wired `VK_EXT_depth_clip_enable` dynamic state and static pipeline fallback for Metal depth clip/clamp modes.
