# GarnetMetal architecture and file layout

`GarnetMetal.bundle` separates its runtime into three parts:

1. Core runtime (`core/gm_*.{h,c}`): 20 `.c` and 22 `.h` files with zero Objective-C or Cocoa/Foundation dependencies. Every core module compiles and runs offline on Linux under AddressSanitizer and UndefinedBehaviorSanitizer against the mock Vulkan driver (`tests/mock_vk_device.{h,c}`).
2. Native GFX12 PM4 fast-path builders (`pm4/gm_pm4_*.{h,c}`): 5 `.c` and 6 `.h` files implementing opt-in direct compute, blit (`CP_DMA`), common 3D (`VS+FS`), and WindowServer 2D PM4 packet emission (`GARNET_NATIVE_PM4`) with fail-closed fallback to RADV.
3. Thin Objective-C ABI shell (`garnet_*.m`) and Metal 3/4, Ray Tracing, MetalFX/FSR 3.1.6, ICB, IOQueue, Dynamic Library/VFT, and Argument Buffer units: Cocoa/Metal selector dispatchers translating Apple's Objective-C Metal protocol calls into the flat core structs while maintaining the `RDNA4R` runtime facade.

## Core runtime modules (`core/`)

| Module | Responsibilities |
| --- | --- |
| `core/gm_common.h` | Acyclic lock-rank validator (Ranks 1 to 5), injectable `gm_vk_dispatch_t` Vulkan vtable, `gm_platform_ops_t` OS hooks, SHA-256, and FNV-1a 64. |
| `core/gm_radv_darwin_abi.h` | Standalone C/C++ mirror of the Mesa RADV Darwin compute PM4 ACO shader export and GPU timeline syncobj submission ABI (v1) so host tests compile without Mesa headers. |
| `core/gm_gate_policy.{h,c}` | Process classification, Seatbelt probe latch, primary and legacy denylist/kill-file checks, WindowServer feature isolation, MetalFX/FG routing, Vulkan 1.4 request mask, `'GRNT'` probe, CoreImage env helper, and dump directory ACL guard. |
| `core/gm_vk_device.{h,c}` | Vulkan 1.3/1.4 device lifecycle and feature negotiation, Dual-BAR Small-BAR/Full-BAR policy, tiered `GARNET_SHARED_VRAM=auto` configuration, Seatbelt-safe non-fatal `fsync` `VkPipelineCache` framing and async coalesced persistence, telemetry, and `VK_ERROR_DEVICE_LOST` quarantine latch. |
| `core/gm_memory_pool.{h,c}` | Slab sub-allocator, dedicated `_Atomic uint64_t` `vram_alloc_total` accounting isolated from host GTT allocations, fence-ordered deferred retirement, logical first-fit heap allocator, `MTLHeapTypeAutomatic` Private VRAM vs tiered Full-BAR Shared BAR0 VRAM (>= 1.5 MiB non-WS with 90% VRAM budget and OOM GTT fallback; `GARNET_SHARED_VRAM=0` kill-switch), `RDNA4_OPT_HOST_CACHED` staging placement, `MTLHeapTypePlacement` validation, and `NoCopy` alignment checks. |
| `core/gm_managed_lifecycle.{h,c}` | Dedicated VRAM headroom calculation, internal vs external 6-site BDA pinning split, monotonic `backing_gen`, immutable `contents` plus full-usage cached-GTT shadow, hybrid adaptive lazy promotion triggers, and 85%/70% hysteresis idle VRAM shadow-demotion with anti-thrash cooldown. |
| `core/gm_bytes_ring.{h,c}` | Per-command-buffer linear staging ring backed by pooled `HOST_VISIBLE \| HOST_COHERENT` Vulkan slab chunks for `setVertexBytes:`, `setFragmentBytes:`, and `setBytes:` with 256-byte offset alignment, automatic chunk growth, and GPU-serial chunk retirement. |
| `core/gm_texture_format.{h,c}` | Metal-to-Vulkan pixel format table (including native `A8Unorm` render targets), depth/stencil/MSAA validation, integer render-target clear saturation and write-mask mapping, descriptor/view/swizzle checks, layout transition barriers (including unified image layouts), and Host Image Copy bounds guards. |
| `core/gm_surface_display.{h,c}` | CRC32 and row-sampled diff signatures, IOSurface import and linear `VkImage` reuse cache, WindowServer `OPTIMAL` VRAM surface cache (scoped to non-`_disp` Class 2 write-observed intermediates; GFX12 DCC format lists, capture exclusion, VRAM pressure caps), byte-range alias detector, resource ledger, and unified DisplayPipe sync / fallback flush policy helpers. |
| `core/gm_shader_cache.{h,c}` | Pure `gm2vrt_*` ABI v2 (`GM2VRT_ABI_VERSION == 2`) `libgarnet_m2vrt.dylib` shader translation coordinator, persistent 64 MiB-stack worker pool (`garnet_shader_pool.h`) and 64-slot coalescer (`garnet_shader_inflight.h`), Tier-2 memcache, `O_NOFOLLOW` atomic disk cache and LRU trim, SPIR-V binary reflection, and WindowServer hot-swap state machine. |
| `core/gm_pipeline_core.{h,c}` | Flat PSO state structs, 256-entry Render PSO LRU, open-addressing compute specialization hash table, GPL cache plus `"GRBA"` archive merge, graphics-only opt-in async PSO, WindowServer pre-warm planner, and CoreML/MPS/MPSGraph WMMA dispatch hook (`gm_wmma_dispatch_hook`). |
| `core/gm_dynamic_render.{h,c}` | `VK_KHR_dynamic_rendering`, `VK_KHR_unified_image_layouts`, `VK_KHR_dynamic_rendering_local_read`, and `MTLStorageModeMemoryless` planning helpers. |
| `core/gm_shader_object.{h,c}` | Opt-in `VK_EXT_shader_object` per-stage lifecycle, disk-cacheable `VK_SHADER_CODE_TYPE_BINARY_EXT` fast-reload, linked-stage fallback, and `VK_EXT_extended_dynamic_state3` dirty-tracked emission table. |
| `core/gm_desc_buffer.{h,c}` | Opt-in `VK_EXT_descriptor_buffer` GPU-VA ring allocator, direct `vkGetDescriptorEXT` writer, alignment and wraparound checks, and fail-closed fallback to Set-0/Set-1 descriptor pools. |
| `core/gm_binding_encode.{h,c}` | `gm2vrt` ABI v2 Set-0 packing using non-pinning internal VAs, fence-gated Set-1 bindless heap slot recycling, draw-state dirty-mask and `backing_gen` deduplication cache, push-constant deduplication, continuation `LOAD_OP_LOAD` suppression, and read-only `NoCopy` stage checks. |
| `core/gm_draw_dirty.{h,c}` | Per-encoder hot-draw dynamic-state and Set-1 bindless descriptor dirty tracker that elides duplicate `vkCmdSet*` and Set-1 `vkCmdBindDescriptorSets` calls while invalidating on render-pass begin, sub-CB rollover, and pipeline or layout changes. |
| `core/gm_command_sched.{h,c}` | Bounded multi-CB pipelining (16-deep compute/app, 4-deep WindowServer, 1-deep serial kill-switch), superseded display-copy elision, strict FIFO completion, timeline semaphores, CB-scoped `Managed` dirty upload filtering with fail-closed indirect-addressing fallback, narrowed GFX12 barrier `dstStage`, read-only `NoCopy` writeback refusal, deferred IOSurface publication, and per-CB telemetry ring. |
| `core/gm_render_compute_encode.{h,c}` | Occlusion query pool state machine, Metal 4 `Suspending`/`Resuming` pass-chain lowering, render/compute/blit recording with read-only `NoCopy` command-buffer failure, integrated WMMA compute hook, `copyFromTensor:`, and `Private` indirect dispatch support. |
| `core/gm_sdma_blit.{h,c}` | Async SDMA 7.0 native blit/copy planner, multi-chunk segmenter (>= 1 MiB and > 16 MiB aligned non-overlapping buffer copies), and Vulkan transfer queue submission helper with fallback for small, unaligned, or overlapping copies. |
| `core/gm_states_residency.{h,c}` | Hardware sampler deduplication and budget tracking, depth-stencil Vulkan state builder, and generation-stamped residency snapshots with O(1) buffer-only per-dispatch skip and dedicated non-async texture/heap side arrays. |
| `core/gm_timeline_sync.{h,c}` | `'GRNT'` ABI 2.0/2.1 kernel client helpers: 64-bit timeline syncobj and IRQ async Mach notify (selectors 46 to 54), per-session 4 KiB read-only seqno page reader (`0x80000001`), VRAM pressure watermark checks, and MES 12.1 UMQ capability validation (refusing BAR2 Page 0 `0x80000002`). |
| `core/gm_hotpath_dispatch.{h,c}` | Runtime router coordinating RADV graphics (dynamic rendering, shader objects, descriptor buffers, memoryless attachments) with opt-in native GFX12 compute PM4 and WS2D PM4 paths, ordered per-CB RADV/PM4 commit segmentation, IB ring allocation, serial retirement, and KGQ-to-RADV state re-emission. |

## Native GFX12 PM4 modules (`pm4/`)

| Module | Responsibilities |
| --- | --- |
| `pm4/gm_pm4_gfx12_defs.h` | AMD GFX12 (`gfx1200` / `gfx1201`) PM4 Type-3 packet opcodes, register byte offsets, bitfields, and status codes shared by the compute, blit, GFX3D, and WS2D builders. |
| `pm4/gm_pm4_shader_cache.{h,c}` | Shared RADV/ACO GFX12 shader binary feeder (compute and paired VS+PS graphics `ELF64` / `VK_KHR_pipeline_binary` / `libaco`), single-BO VRAM code-heap suballocator, persistent SHA-256 disk cache, and `GARNET_NATIVE_PM4` kill-switch. |
| `pm4/gm_pm4_compute.{h,c}` | Direct GFX12 KCQ/UMQ compute PM4 IB builder bypassing `VkCommandBuffer` and `VkDescriptorSet`, with dirty-state elision, bounds-checked IB growth, per-encoder RADV fallback classification, and `RDNA4N_SEL_SUBMIT` framing. |
| `pm4/gm_pm4_blit.{h,c}` | Direct GFX12 `PKT3_DMA_DATA` (`CP_DMA`) blit PM4 IB builder for `MTLBlitCommandEncoder` (`GARNET_NATIVE_PM4_BLIT=0` kill-switch) with fail-closed eligibility classification, 32736-byte chunked buffer copies and 4-byte-aligned constant fills, provably-linear non-DCC 2D buffer-texture copies, and per-CB RADV/PM4 GL2 writeback+invalidate handoff tracking. |
| `pm4/gm_pm4_gfx3d.{h,c}` | Direct GFX12 common 3D (`VS+FS`) PM4 IB builder (`GARNET_NATIVE_PM4_GFX3D=0` kill-switch) consuming RADV-exported pipeline templates and CB/DB/FDCC/HiZ surface descriptors with fail-closed pass/draw eligibility, dirty-state elision, indexed/instanced/indirect draws, GFX12 HiZ partial workaround BOP packets, and full CB/DB/GL2 RADV handoff barriers. |
| `pm4/gm_pm4_ws2d.{h,c}` | WindowServer 2D composite PM4 path with strict per-pass eligibility checks (falling back to RADV for blur, custom CoreImage/QuartzCore filters, 3D transforms, unsupported blends/formats, MSAA/MRT, or depth/stencil) and SDMA direct-copy present planning. |

## Pure-native AIR -> NIR -> ACO runtime (`native/`)

Zero-Vulkan, zero-`metal2vulkan`, zero-runtime-SPIR-V, zero-`libLLVM` pure-native GFX12 compute, blit, 3D graphics, AI/WMMA, Metal 4, and serialized-NIR FX modules built over `NativeMetal-AMD` and direct `'GRNT'` PM4/SDMA/UMQ submission:

| Module | Responsibilities |
| --- | --- |
| `native/gm_native_compute_pure.h`, `native/gm_native_compute_runner.{h,cpp}`, `native/gm_native_compute_runner_internal.h`, `native/gm_native_compute_compile.cpp` | Direct GFX12 compute PM4/UMQ, `PKT3_DMA_DATA`, SDMA v7.0, AIR/serialized-NIR/meta compilation, hazard tracking, and VRAM code-heap runner. |
| `native/gm_native_gfx_pure.h`, `native/gm_native_gfx_runner.{h,cpp}` | Direct GFX12 3D graphics PM4 builder (`VS+FS`, CB/DB/FDCC/HiZ, dynamic state elision, IOSurface import/export). |
| `native/gm_native_nir_bundle.{h,cpp}` | Self-contained `GMNIRB1` serialized-NIR container (`O_NOFOLLOW` `read()`, Mesa ABI hash enforcement, full-file + per-entry FIPS 180-4 SHA-256, volatile-masked zero-SPIR-V-magic scanner). |
| `native/gm_native_ai_wmma.{h,cpp}` | Native MLX (`steel_gemm_fused_*`) and MPS Conv2D/GEMM WMMA recognizers, WindowServer/kill-switch policy (`GARNET_MLX_WMMA=0`), and fail-closed `64x64`/`128x128` dispatch planner across all 6 RDNA 4 SKUs. |
| `native/gm_native_mtl4.{h,cpp}` | 272-byte `NativeTensorGpuDescriptor`, `NativeMtl4CommandAllocator`, `NativeMtl4ArgumentTable`, and `mtl4_indirect_threads` planner + CPU oracle. |
| `native/gm_native_fx_runner.{h,cpp}` | Pure-native `garnet-fx` MLFG Wave32 WMMA (`f16`/`fp8`), spatial denoise, and temporal denoise planners over `GMNIRB1`. |
| `native/gm_native_fsr3_layout.{h,cpp}` | Pure-native FSR 3.1.6 key selector, `GMFL1` reflection metadata codec (`ClassB_FxMeta`), and GFX12 compute dispatch planner (`optical_search_wave` policy) over `GMNIRB1`. |
| `native/gm_native_mtl_state.{h,cpp}`, `native/gm_native_mtl_gfx_state.{h,cpp}`, `native/gm_native_mtl_heap_sync_state.{h,cpp}` | Host-testable pure C++17 validation/bounds/layout/region-copy/sampler/depth-stencil/render-pipeline/render-pass/GFX12-RSRC encoding helpers, `MTLHeap` aligned free-list/placement/aliasing sub-allocator, monotonic `MTLEvent`/`MTLSharedEvent`/`MTLFence` timeline & deadlock validation, and MSAA resolve validation (zero ObjC/Darwin/Mesa deps). |
| `native/gm_native_objc_shell.{h,mm}`, `native/gm_native_objc_objects.{h,mm}`, `native/gm_native_objc_objects_internal.h`, `native/gm_native_objc_command.mm`, `native/gm_native_objc_encoders.mm`, `native/gm_native_objc_heap.{h,mm}`, `native/gm_native_objc_sync.{h,mm}` | Exported `GarnetDevice` principal class + hidden buffer/function/library/compute-PSO (`gm_native_objc_objects.mm`), command-queue/command-buffer (`gm_native_objc_command.mm`), compute/blit command encoders and Class A GPU ICB expansion (`gm_native_objc_encoders.mm`, private cross-TU declarations in `gm_native_objc_objects_internal.h`), heap (`MTLHeap` automatic+placement over real VRAM/GTT BO), and sync (`MTLEvent`, `MTLSharedEvent` with real `MTLSharedEventListener` dispatch queue, `MTLFence`) ObjC++ shell (`-fobjc-arc`, `-fvisibility=hidden`). |
| `native/gm_native_objc_binary_archive.{h,mm}`, `native/gm_native_objc_counters.{h,mm}`, `native/gm_native_objc_io_queue.{h,mm}` | Hidden ObjC++ `MTLBinaryArchive` (`GRBA` v4), timestamp counter sets and `MTLCounterSampleBuffer` (`RELEASE_MEM` + Golden TSC), and Metal 3 `MTLIOCommandQueue` / `MTLIOCommandBuffer` / `MTLIOFileHandle` implementations. |
| `native/gm_native_objc_dynlib.{h,mm}`, `native/gm_native_objc_vft.{h,mm}`, `native/gm_native_objc_ift.{h,mm}` | Hidden ObjC++ `MTLDynamicLibrary` (symbol dedup/ambiguity rejection and `GARNET_NATIVE_DYNLIB` gate), `MTLVisibleFunctionTable` (`GARNET_NATIVE_VFT` gate), and `MTLIntersectionFunctionTable` (RT remap slot table) implementations. |
| `native/gm_native_mesh_gang_pure.h`, `native/gm_native_objc_mesh.{h,mm}`, `native/gm_native_rt_cm_pure.h` | Pure-native Object+Mesh ACE/GFX gang PM4 descriptor/validation helper and ObjC++ mesh pipeline/encoder bridge (`GARNET_NATIVE_MESH_OBJECT` gate), plus pure curve and motion-blur ray-tracing format/gating helpers (`GARNET_RT_CURVES` / `GARNET_RT_MOTION` gates). |
| `native/gm_native_objc_image_copy.mm` | Builds raw unsigned image views and caches the three compute kernels for single-level 2D color blits. The compute runner stores each descriptor pair in the submission's ring slot. |
| `native/gm_native_objc_blit_fill.mm` | Blit encoder texture fills, 32 bit pattern fills and tensor copies, all recorded as copies (fills from a staging buffer). |
| `native/gm_native_objc_log.{h,mm}` | `MTLLogState`: one log buffer per command buffer, printed before its completion handlers; format strings are found by key among the constants of every function that logs. Also `MTL_LOG_LEVEL`, `MTL_LOG_BUFFER_SIZE` and `MTL_LOG_TO_STDERR`. |
| `native/gm_native_objc_stage_input.mm` | Kernel `[[stage_in]]`: carries the stage input descriptor of a compute pipeline with its function constants. |
| `native/gm_native_render_arena.h` | Async render-pass stage-table bump-arena lease pool and per-CB recycled encoder pool for zero-allocation hot-path command encoding. |
| `native/gm_native_submit_lag.h` | Tracks command buffers whose `commitAndWaitUntilSubmitted` returned before the submission, and makes other queues wait for them. |
| `native/gm_native_managed_lifecycle.{h,cpp}` | Pure-native `MTLStorageModeManaged` dual-copy (GTT shadow + Private VRAM) promotion/demotion state machine with 85%/70% VRAM hysteresis, dirty bounding-box coalescing, and 6 BDA-pin sites. |
| `native/gm_native_objc_sparse.mm`, `native/gm_native_sparse_{pages,prt,mapping}.{h,cpp}` | Sparse textures and buffers as PRT address ranges: tile layout, the 4 KiB pages of every tile (from the address library, per sample for multisample surfaces), and mapping commands that publish allocation changes only after VM completion. |
| `native/gm_native_objc_texture.{h,mm}`, `native/gm_native_objc_render.{h,mm}`, `native/gm_native_objc_render_internal.h`, `native/gm_native_objc_render_encoder.mm`, `native/gm_native_objc_drawable.{h,mm}` | Hidden ObjC++ `GarnetNativeTexture` (1D/2D/3D/Cube/2DArray/2DMultisample/views/IOSurface/heap-backed), `GarnetNativeSamplerState`, `GarnetNativeDepthStencilState`, `GarnetNativeRenderPipelineState` (`gm_native_objc_render.mm`, `AIR -> NIR -> ACO GFX12`, incl. depth-only, plus shared stage-table and meta-pipeline helpers in `gm_native_objc_render_internal.h`), `GarnetNativeRenderCommandEncoder` (`gm_native_objc_render_encoder.mm`, depth/stencil incl. `D24S8`/`D32FS8`, MSAA 2x/4x/8x + real meta-shader resolve, VS/FS texture+sampler Stage Table binding, encoder fences), `GarnetNativeDrawable`, and texture<->buffer/texture<->texture SDMA blits. |
| `native/gm_native_objc_render_ds.mm` | The depth block view of the depth and stencil attachments, which may be one texture or two. |
| `native/gm_native_objc_view_pool.mm` | Texture view pools: views with consecutive resource IDs in the resource heap. |
| `native/gm_native_objc_color_inputs.mm` | Checks and binds the color targets that fragment functions read through `[[color(n)]]`. |
| `native/gm_native_color_map_pure.h` | Which attachment each color slot uses under a color attachment map, and the layers a framebuffer fetch can reach. |
| `native/gm_native_objc_color_map.mm` | Reads color attachment maps and records which pipelines inherit them. |
| `native/gm_native_objc_sample_positions.mm` | Reads the sample positions of render passes and writes them into the stage table for shaders. |
| `native/gm_native_objc_parallel_render.mm` | Parallel render encoders: children record on their own, one pass takes their draws in creation order. |
| `native/gm_native_objc_compute_pipeline_spi.mm` | Queries of compute pipelines, buffers and textures that Metal declares as required, and pipelines extended with binary functions. |
| `native/gm_native_objc_render_pipeline_spi.{h,mm}` | Queries shared by vertex, mesh and tile pipelines, and pipelines extended with binary functions. |
| `native/gm_native_{mem,cache,surface,iosurface,sync,hazard}.h` and their `.cpp` | VRAM and system memory pools, disk cache of compiled shaders, surface layout, IOSurface import, kernel timeline events, and hazard tracking. |
| `native/gm_native_compute_{bindings,descriptors}.h`, `native/gm_native_kernel_bindings.h`, `native/gm_native_inline_sampler.h` | Stage tables and descriptors of compute dispatches. |
| `native/gm_native_objc_{resource,resource_heap,residency,reflection}.{h,mm}`, `native/gm_native_objc_resource_classes.mm`, `native/gm_native_objc_argument_encoder.mm` | Resource classes, the global descriptor heap behind `gpuResourceID`, residency sets, reflection and argument encoders. |
| `native/gm_native_objc_blit_copy.mm`, `native/gm_native_objc_blit_spi.mm`, `native/gm_native_{copy,blit}_pure.h`, `native/gm_native_hybrid_blit.{h,cpp}` | Texture copies recorded as compute dispatches, private blit entry points, copy layout rules and route planning. |
| `native/gm_native_objc_render_{state,resolve}.mm`, `native/gm_native_objc_render_encoder_internal.h`, `native/gm_native_objc_stencil.{h,mm}`, `native/gm_native_gfx_state.h` | Render state objects, multisample resolves, stencil copies and GFX12 state encoding. |
| `native/gm_native_icb.{h,cpp}`, `native/gm_native_icb_{draw.cpp,internal.h}`, `native/gm_native_gfx_icb.h`, `native/gm_native_objc_icb.{h,mm}`, `native/gm_native_objc_icb_render.{h,mm}` | Compute and render indirect command buffers: storage, expansion and execution. |
| `native/gm_native_objc_mtl4_{compute,render,as}.mm`, `native/gm_native_objc_mtl4_internal.h`, `native/gm_native_objc_compiler_mtl4.mm`, `native/gm_native_mtl4_ml.h` | Metal 4 encoders, compiler interface and machine learning encoder. |
| `native/gm_native_objc_rt.{h,mm}`, `native/gm_native_rt_{bvh8,ift}.{h,cpp}`, `native/gm_native_rt_accel_pure.h` | Ray tracing: acceleration structure builds, prebuilt build kernels and intersection function tables. |
| `native/gm_native_mesh_tess.{h,cpp}`, `native/gm_native_mesh_stage_a_pure.h`, `native/gm_native_tile.{h,cpp}`, `native/gm_native_vft_pure.h`, `native/gm_native_dynlib_pure.h` | Host-testable mesh, tessellation, tile, function table and dynamic library rules. |
| `native/gm_native_air_link.{h,cpp}`, `native/gm_native_nmairpk1.{h,cpp}`, `native/gm_native_{binary_archive,counter,io_queue}_pure.h` | AIR linking, the prebuilt shader pack, and archive, counter and IO queue rules. |
| `native/gm_native_objc_sparse.h`, `native/gm_native_objc_sparse_{mtl4,regions}.mm` | Metal 4 mapping updates and region conversion for sparse resources. |
| `native/gm_native_objc_{command,compiler,device,library,state}_spi.mm`, `native/gm_native_objc_device_extra.mm`, `native/gm_native_objc_sharing.mm` | Private entry points that system frameworks call, and objects passed between processes. |
| `native/gm_native_system.{h,m}`, `native/gm_native_objc_gl.{h,mm}`, `native/gm_native_ws_policy.h` | Integration outside Metal: driver check, video codecs, OpenGL surfaces, and which features the compositor process gets. |
| `native/gm_native_border_colors_pure.h` | Reference counted entries of the custom border colour table. |
| `native/gm_native_large_buffer.{h,cpp}`, `native/gm_native_memory_caps_pure.h`, `native/gm_native_gpu_profile.h` | Buffers above the size of one kernel allocation, the memory limits a device reports, and the GPU profile both runners derive from Mesa's `radeon_info`. |
| `garnet_msl_check.h` | Source limits that the shader compiler service does not enforce, for both backends. |
| `native/gm_native_objc_tile.{h,mm}`, `native/gm_native_objc_tess.{h,mm}` | Hidden ObjC++ Tile Shader / Imageblock pipeline and encoder state (`GARNET_NATIVE_TILE` gate) and Tessellation descriptor validation + render-encoder category (`GARNET_NATIVE_TESS` gate). |
| `native/gm_native_mtl_apps_state.{h,cpp}` | Host-testable pure C++20 validation/hashing for `MTLFunctionConstantValues`, `NoCopy` buffers, Metal 4 tensor layouts, MPP grid validation, WMMA dispatch planning, counter-heap descriptors, MetalFX FSR 3.1.6 config/grid math, WMMA dtype mapping, and honest `supportsFamily:`/`supportsMetal3` audit (zero ObjC/Darwin/Mesa deps). |
| `native/gm_native_objc_fx_backend.{h,mm}`, `native/gm_native_objc_fx_hooks.mm`, `native/gm_native_fx_pure.h` | Native MetalFX: `FfxInterface` backend that records FSR 3.1.6 passes as native Metal dispatches (no Vulkan), descriptor factory hooks, and the format, validation and timing rules tested offline. |
| `native/gm_native_address_check.h` | Live GPU ranges and the check that a MetalFX pass's table, buffers, images, code and scratch are in owned memory before it is submitted. |
| `native/gm_native_objc_compiler.{h,mm}`, `native/gm_native_objc_mtl4.{h,mm}`, `native/gm_native_objc_fx.{h,mm}` | Hidden ObjC++ runtime MSL->Apple AIR compiler bridge (`MTLCompilerService.xpc` via dynamic hidden `MTLIOAccelDevice` host, CLT-only macOS 26 compatible) + real `MTLFunctionConstantValues` specialization, MLX `steel_gemm_fused` WMMA dispatch routing (`GARNET_MLX_WMMA=0`), Metal 4 core (`MTL4CommandQueue`/`Allocator`/`CommandBuffer`/`ArgumentTable`/`Compiler`/`CounterHeap`/`MTLTensor` + GFX12 WMMA GEMM), and MetalFX FSR 3.1.6 bridge (`MTLFXTemporalScaler`/`MTLFXFrameInterpolator` over `fsr3_gfx12.gmnirb1` + `gm_mesa_lower_fsr3_nir_for_gfx12`). |

## Objective-C ABI shell units (`garnet_*.m`)

Production builds (`build.sh`) compile 41 independent Objective-C units with `-DGARNET_METAL_MODULAR_BUILD=1 -fvisibility=hidden` (`GarnetDevice.m` is a single-TU compatibility bridge for host/mock tests):

| Group | Compilation units | Responsibilities |
| --- | --- | --- |
| Device, backend, and resources | `garnet_device.m`, `garnet_backend.m`, `garnet_resources.m`, `garnet_textures.m`, `garnet_heaps.m`, `garnet_states_residency.m`, `garnet_sparse.m`, `garnet_io_queue.m` | `GarnetDevice` (`MTLIOAccelDevice` / Metal 2/3/4 factories), RADV `dlopen` dispatch, buffers, textures, heaps, samplers/residency sets, sparse PRT, and Metal 3 IOQueue |
| Surface and display | `garnet_surface.m`, `garnet_video_device.m` | WindowServer non-`_disp` Class 2 `OPTIMAL` VRAM fallback pool (`g_vsCache`), `ioaccel_vram` shared VRAM sync/publish, `host_import` writeback & pending-publish tracking, and `libgarnetvt` video queue bridge |
| Shaders and pipelines | `garnet_m2vrt.h`, `garnet_m2vrt_loader.h`, `garnet_m2vrt_bind.h`, `garnet_shaders.m`, `garnet_spvcache.m`, `garnet_pipelines.m`, `garnet_compute_pipelines.m`, `garnet_pipeline_bindings.m`, `garnet_binary_archive.m`, `garnet_dynlib_vft.m`, `garnet_mesh.m` | Deep-forked `metal2vulkan-runtime` ABI v2 (`libgarnet_m2vrt.dylib`, `GM2VRT_ABI_VERSION == 2`) covering Core + RT + Mesh + Metal 4 + GPL + GRBA v2 + MTLTensor 1-16D + external DRM/timeline sync, single-dispatch partial-TG / `grid_tile` compute lowering, Tier-1/Tier-2 cache, render/compute PSOs, `MTLBinaryArchive`, `MTLDynamicLibrary`/VFT, and mesh/object shaders |
| Commands and encoders | `garnet_commands.m`, `garnet_command_buffer.m`, `garnet_render_encoder.m`, `garnet_compute_blit_encoder.m`, `garnet_counters.m`, `garnet_logstate.m` | Command queues, bounded FIFO command buffers, render/compute/blit encoders, timestamp counter sampling, and `MTLLogState` |
| Arguments and indirect execution | `garnet_arguments.m`, `garnet_argument_encoder.m`, `garnet_argument_summary.m`, `garnet_argument_summary_owners.m`, `garnet_icb.m`, `garnet_icb_execute.m`, `garnet_dgc_execute.m` | Argument buffers, GPU pointer summary shader coordination, indirect command buffers (`MTLIndirectCommandBuffer`), and `VK_EXT_device_generated_commands` |
| Ray tracing | `garnet_rt_runtime.m`, `garnet_rt_accel.m`, `garnet_rt_plan.m`, `garnet_rt_encoder.m` | Hardware ray tracing BLAS/TLAS build/refit plans, curves/motion, `MTLAccelerationStructureCommandEncoder`, and intersection function tables |
| Metal 4 and MetalFX | `garnet_mtl4_cmd.m`, `garnet_mtl4_enc.m`, `garnet_mtl4_compiler.m`, `garnet_mtl4_ml.m`, `garnet_metalfx.m`, `garnet_fsr3_metal.m` | `MTL4CommandQueue`/allocator/encoders/compiler/tensors/ML pipelines, plus `MTLFXTemporalScaler`/`MTLFXFrameInterpolator` backed by `src/garnet-fx/` |

## Pure-logic headers and host test pairs

Alongside the `core/` (`tests/test-core-*.c`) and `pm4/` (`tests/test_pm4_fastpath.c`, `tests/test_pm4_blit.c`, `tests/test_pm4_gfx3d.c`) suites, standalone pure-logic headers pair with host ASan+UBSan tests under `tests/`:

| Pure-logic header | Host test file (`tests/`) |
| --- | --- |
| `garnet_dgc_pure.h` | `test-compute-icb.c` |
| `garnet_icb_abi.h` | `test-compute-icb.c`, `test-icb-fold.c` |
| `garnet_gl_surface_pure.h` | `test-gl-surface.c` |
| `garnet_logstate_pure.h` | `test-logstate.c` |
| `garnet_mtl4_pure.h` | `test-mtl4-pure.c` |
| `garnet_mtl4_ml_pure.h`, `garnet_mtl4_ml_graph.h` (shared by both backends; natively used by `native/gm_native_mtl4_ml.m`) | `test-mtl4-ml.c`, `test-metal4-ml.m` |
| `garnet_radv_v021_pure.h` | `test-radv-v021.c` |
| `garnet_tensor_pure.h` | `test-mtl4-tensor.c` |
| `garnet_tensor_matrix_pure.h` | `test-tensor-matrix-pure.c` |

## Portable Metal shader headers

- `garnet_wmma_ext.h`: portable MSL dense FP8 WMMA helper targeting GFX12 cooperative matrix lowering.
- `garnet_sparse_wmma.h`: portable MSL 2:4 structured-sparse WMMA helper targeting GFX12 `v_swmmac` lowering.

## Building and offline testing

Run the Linux or macOS host ASan+UBSan regression suite (`core`, `pm4`, `host`, `assembled`, and `py` targets):

```sh
make -C src/garnet-metal/tests CC=clang all
```

Build the pure-native (zero-Vulkan, zero-`m2vrt`, zero-runtime-SPIR-V) macOS bundle with `tools/rdna4/build-native-metal.sh`, and verify native file size limits and build manifests with `tools/ci/verify-native-manifests.py`. The legacy RADV/`libgarnet_m2vrt.dylib` bundle uses `src/garnet-metal/build.sh`.
