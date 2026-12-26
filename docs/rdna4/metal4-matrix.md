# Metal 4 capability and acceptance matrix

This document defines Garnet's Metal 4 (`MTLGPUFamilyMetal4`, MSL 4.0) support
surface on AMD RDNA 4 discrete GPUs, extending the Metal 2 and Metal 3 baselines
in [metal2-matrix.md](metal2-matrix.md) and [metal3-matrix.md](metal3-matrix.md).

An entry counts as verified only after its execution oracle and negative checks
pass on target hardware. Linux sanitizer suites, `spirv-val`, LavaPipe/local
Vulkan runs, and Mach-O cross-builds verify intermediate layers only.

## Target stack, gate policy, and prerequisites

| Item | Contract |
| --- | --- |
| Target hardware | AMD RDNA 4 discrete GPUs (Navi 44 / Navi 48, `gfx1200` / `gfx1201`), x86_64 macOS 26.x (`25G332` baseline), macOS 26.5 SDK |
| Userspace scope | `GarnetMetal.bundle` and the Mesa RADV and `metal2vulkan` forks pinned in [`deps/deps.lock`](../../deps/deps.lock), running over `Garnet.kext` (`'GRNT'` native ABI `2.1`) with no Metal 4-specific kernel ABI extensions |
| Public family gate | `MTLGPUFamilyMetal4` (`5002`) is enabled by default for admitted non-`WindowServer` applications (`GARNET_METAL4=0` disables) when Vulkan 1.4 instance and physical-device prerequisites are met; `WindowServer` always reports `NO` and `MTLGPUFamilyApple1..10` (`1001..1010`) always remain `NO` |
| Vulkan 1.4 prerequisites | Both Vulkan instance and physical device API >= 1.4, `synchronization2`, timeline semaphores, `bufferDeviceAddress`, and valid timestamp queries; missing prerequisites refuse Metal 4 without changing Metal 2/3, ray tracing, or stock Apple MetalFX |
| WMMA / cooperative matrix prerequisites | `VK_KHR_cooperative_matrix`, `VK_KHR_vulkan_memory_model`, `subgroupSizeControl`, `computeFullSubgroups` with Wave32 (`32` lanes), exact `16x16x16` subgroup-scope non-saturating matrix tuples, `storageBuffer16BitAccess` / `storageBuffer8BitAccess`, `VK_KHR_shader_bfloat16` (for BF16), and `VK_EXT_shader_float8` (for FP8) |
| Preserved baselines | All [metal2-matrix.md](metal2-matrix.md) and [metal3-matrix.md](metal3-matrix.md) rows remain non-regression gates |

## Runtime selector and AIR inventory

Probing the macOS 26.7.2 x86_64 `Metal.framework` and `MetalFX.framework`
Objective-C runtime identifies 109 Metal 4 and tensor classes: 47 public
descriptor and type classes (`MTL4*`, `MTLTensorDescriptor`, `MTLTensorExtents`,
`MTLTensorReferenceType`), 27 framework base classes (`_MTL4*`, `_MTLTensor`,
`_MTL4FX*`), and 35 validation and tooling wrappers (`MTL4Tools*`, `MTL4Debug*`,
`MTL4GPUDebug*`).

### Device and buffer factory selectors (`MTLDevice` / `MTLBuffer`)

| Receiver | Selector | Garnet behavior |
| --- | --- | --- |
| `MTLDevice` | `supportsFamily:(MTLGPUFamilyMetal4)` | `YES` by default for non-`WindowServer` processes with verified Vulkan 1.4 prerequisites (`GARNET_METAL4=0` disables); `NO` for `WindowServer` |
| `MTLDevice` | `newCommandAllocator`, `newCommandAllocatorWithDescriptor:error:` | Implemented (`RDNA4MTL4CommandAllocator`) |
| `MTLDevice` | `newCommandBuffer` | Implemented (`RDNA4MTL4CommandBuffer`) |
| `MTLDevice` | `newMTL4CommandQueue`, `newMTL4CommandQueueWithDescriptor:error:` | Implemented (`RDNA4MTL4CommandQueue`, including placement-sparse queue mappings and `signalDrawable:`/`waitForDrawable:`) |
| `MTLDevice` | `newArgumentTableWithDescriptor:error:` | Implemented (`RDNA4MTL4ArgumentTable`) |
| `MTLDevice` | `newCompilerWithDescriptor:error:` | Implemented (`RDNA4MTL4Compiler`, including stitching, linking, specialization, and ML pipelines via `MPSGraph`) |
| `MTLDevice` | `newCounterHeapWithDescriptor:error:`, `sizeOfCounterHeapEntry:` | Implemented (`RDNA4MTL4CounterHeap`, `8` bytes for `MTL4CounterHeapTypeTimestamp`) |
| `MTLDevice` | `newLogStateWithDescriptor:error:` | Implemented (`RDNA4LogState` in `garnet_logstate.m`, offline-verified, pending live macOS 26 verification) |
| `MTLDevice` | `tensorSizeAndAlignWithDescriptor:`, `newTensorWithDescriptor:error:` | Implemented (`RDNA4Tensor`; standalone tensors reject explicit `strides`, size query accepts packed and strided buffer descriptors, including `Int4`/`UInt4` and `MTLTensorUsageMachineLearning`) |
| `MTLBuffer` | `newTensorWithDescriptor:offset:error:` | Implemented on standalone and heap-backed `RDNA4Buffer` instances (including placement heaps; `MTLHeap` itself declares no direct tensor factory in macOS 26.5 SDK) |
| `MTLDevice` | `newArchiveWithURL:error:`, `newPipelineDataSetSerializerWithDescriptor:error:` | Implemented for Garnet native archives and pipeline dataset serialization; foreign Apple binary archive slices return `NSError` |

### Observed MSL 4.0 AIR (`air64_v28-apple-macosx26.7.0`) intrinsics

Apple Clang 21 compiles `MTLLanguageVersion4_0` shaders using `#include <metal_tensor>`
and `<MetalPerformancePrimitives/MetalPerformancePrimitives.h>` into the
following observed AIR forms:

| MSL 4.0 construct | Observed AIR signature / metadata | Translator lowering (`garnetxlate`) |
| --- | --- | --- |
| `tensor<device T, dextents<int, R>>` indexing and slicing (`R = 1..16`) | Argument metadata `!"air.tensor"`, `!"air.address_space", i32 1`, `!"air.arg_type_name", !"tensor<...>"`; intrinsic `@air.get_data_pointer_typed_global_tensor.s.i32.global(ptr addrspace(1), i16 rank, ptr coords, i8 slice)` | Rewrites tensor argument to 272-byte `garnet_tensor_descriptor_v1` buffer binding, checks rank, element byte width, and per-axis bounds, computes strided 64-bit BDA address, and emits guarded loads (`float`, `half`, `i32`, `i16`, `i8`) through buffer address registry v3 |
| `mpp::tensor_ops::matmul2d` direct (`mode 0`) | 20-byte `%"struct.mpp::tensor_ops::matmul2d_descriptor" { i32 M, i32 N, i32 K, i8, i8, i8, i32 mode }`; `@air.get_simdgroup_size.i32()`; `@__tensorops_impl_matmul2d_op_run_dv_{f16,b16,i8,u8}_dv_{f16,b16,i8,u8}_dv_{f32,i32,u32}` | Emits Wave32 `SPV_KHR_cooperative_matrix` (`OpCooperativeMatrixLoadKHR`, `OpCooperativeMatrixMulAddKHR`, `OpCooperativeMatrixStoreKHR`) over 16x16x16 tiles with K-looping (`K=0` dynamic and non-multiple-of-16 edge clamping) and reflection `"tensor_matrix": "f16"|"bf16"|"i8"|"u8"` |
| `mpp::tensor_ops::matmul2d` cooperative (`mode 1`) | `.MTL_SIZEAS()` / `thread_storage_sizeEv()`, `@__tensorops_impl_matmul2d_op_cooperative_tensor_{init,load_dv_f32,get_element_pointer,store_dv_f32}`, `@__tensorops_impl_matmul2d_op_run_cooperative_dv_f16_dv_f16_f32` | Lowers accumulate-into-C cooperative FP16 graph to `SPV_KHR_cooperative_matrix` with pre-load and guarded store |

## Tier A capability matrix (command, pipeline, RT, counter, and MetalFX 4)

| ID | Feature | Public API / selector | Vulkan / Garnet implementation | Verification oracle & negative checks |
| --- | --- | --- | --- | --- |
| M4A01 | Vulkan 1.4 prerequisite and Metal 4 family gate | `supportsFamily:(MTLGPUFamilyMetal4)`, `GARNET_METAL4=0` kill-switch | `garnet_gate.h`, `garnet_devcaps.h`, `garnet_backend.m` | WindowServer stays `NO`; `Apple1..10` stay `NO`; admitted apps default to `YES` with live Vulkan 1.4 unless `GARNET_METAL4=0`; missing Vulkan 1.4 features refuse Metal 4 without breaking Metal 3 (`test-gate.c`, `test-devcaps.c`) |
| M4A02 | Reusable command allocator | `MTL4CommandAllocator` (`allocatedSize`, `reset`) | `garnet_mtl4_pure.h`, `garnet_mtl4_pool.h`, `RDNA4MTL4CommandAllocator` (`VkCommandPool` + command buffer arena + generation counter) | `reset` rewinds pool in O(1) and reuses Vulkan command buffers across frames; resetting while any buffer is recording or pending raises `NSInternalInconsistencyException`; stale pre-reset recordings cannot commit (`test-mtl4-pure.c`, `test-metal4-pool-vulkan.c`, `test-metal4-arguments.m`) |
| M4A03 | Reusable command buffer | `MTL4CommandBuffer` (`beginCommandBufferWithAllocator:`, `options:`, `endCommandBuffer`, `useResidencySet:`, `useResidencySets:count:`, `machineLearningCommandEncoder`, debug groups) | `RDNA4MTL4CommandBuffer` over allocator-owned `VkCommandBuffer` and `RDNA4CommandBuffer` recording adapter, attaching same-device `RDNA4LogState` ring buffers | Reuse as soon as `commit` returns, with another allocator for each frame in flight, rejection of active-encoder `endCommandBuffer`, foreign allocator/residency set, and foreign-device `logState` (`test-metal4-arguments.m`, `test-logstate.c`) |
| M4A04 | Batch command queue, sync, and commit feedback | `MTL4CommandQueue` (`commit:count:`, `commit:count:options:`, `signalEvent:value:`, `waitForEvent:value:`, `addResidencySet:`, `removeResidencySet:`), `MTL4CommitFeedback` (`GPUStartTime`, `GPUEndTime`, `error`) | `RDNA4MTL4CommandQueue` serial work/retirement queues, single tail `VkFence` per batch, `rdna4mtl4_timing` GPU start/end queries, calibrated or submit-window host clock conversion (`garnet_mtl4_counter.h`) | Multi-buffer batch executes in order, signals `MTLSharedEvent`, reports host-aligned `GPUStartTime <= GPUEndTime`, propagates queue/submission errors to `feedback.error`, and feeds queue-wide residency sets into the BDA registry (`test-metal4-pool-vulkan.c`, `test-metal4-arguments.m`) |
| M4A05 | Argument table and 64-bit BDA reverse registry | `MTL4ArgumentTable` (`setAddress:atIndex:`, `setAddress:attributeStride:atIndex:`, `setResource:atBufferIndex:`, `setTexture:atIndex:`, `setSamplerState:atIndex:`) | `rdna4mtl4_arguments` snapshot (`31` buffers, `128` textures, `16` samplers) + sorted `garnet_bda_map_t` interval map (`garnet_mtl4_pure.h`, `garnet_resources.m`) | Independent banks, unset vs explicit `nil`, attribute stride gating, snapshot immutability, exact range containment, overflow/overlap/post-remove rejection (`test-mtl4-pure.c`, `test-metal4-arguments.m`) |
| M4A06 | Explicit stage barriers and cross-buffer fences | `barrierAfterEncoderStages:beforeEncoderStages:visibilityOptions:`, `barrierAfterQueueStages:...`, `barrierAfterStages:...`, `updateFence:afterEncoderStages:`, `waitForFence:beforeEncoderStages:` | `rdna4mtl4_barrier()` -> `vkCmdPipelineBarrier2`; intra-CB, same-batch ordered, and cross-commit `RDNA4FenceCheckpoint` waiting (`garnet_mtl4_pure.h`, `garnet_mtl4_enc.m`, `garnet_mtl4_cmd.m`) | Computes/blits/renders respect visibility scopes; unavailable optional stages (`Object`, `Mesh`, `AccelerationStructure`) rejected; reverse-order same-batch fence cycles rejected cleanly; failed/discarded producers fail waiting commits instead of hanging (`test-mtl4-pure.c`, `test-metal4-arguments.m`) |
| M4A07 | Unified compute, blit, and RT encoder | `MTL4ComputeCommandEncoder` (compute dispatch/indirect/ICB, buffer/texture/ICB blit ops, AS build/refit/copy/compact/compacted-size, timestamps) | `RDNA4MTL4ComputeCommandEncoder` uniting `RDNA4ComputeEncoder`, `RDNA4BlitEncoder`, and `GarnetAccelerationStructureCommandEncoder` (`garnet_mtl4_enc.m`) | Compute -> barrier -> blit copy and indirect dispatch match references; invalid indirect alignment/ranges throw `NSInvalidArgumentException` (`test-metal4-arguments.m`) |
| M4A08 | Metal 4 acceleration structure descriptors | `MTL4PrimitiveAccelerationStructureDescriptor`, `MTL4InstanceAccelerationStructureDescriptor`, `MTL4IndirectInstanceAccelerationStructureDescriptor`, triangle/AABB/curve and motion triangle/AABB geometry descriptors | `MTL4BufferRange` adapters in `garnet_rt_plan.m` feeding Garnet's Vulkan AS builders | Triangle build + refit and default-ON motion triangle + indirect motion TLAS builds (`GARNET_RT_MOTION=0` disables) succeed; undersized scratch/ranges fail cleanly (`test-rt-accel.c`, `test-rt-motion.c`, `test-metal4-arguments.m`) |
| M4A09 | Metal 4 render encoder and pass descriptor | `MTL4RenderCommandEncoder`, `MTL4RenderPassDescriptor` (`setArgumentTable:atStages:`, direct/indexed/indirect/indirect-indexed/mesh/ICB draws, render-stage timestamps) | `RDNA4MTL4RenderCommandEncoder` adapting `MTL4RenderPassDescriptor` to `RDNA4RenderEncoder` (`garnet_mtl4_enc.m`) | Vertex/fragment/mesh argument tables bind per stage; indexed and indirect-indexed `MTLGPUAddress` ranges validate alignment and bounds; tile/imageblock/RRM pass options return `nil` |
| M4A10 | Metal 4 compiler, async tasks, archives, and binary kernels | `MTL4Compiler`, `MTL4CompilerTask`, `MTL4BinaryFunction`, `MTL4Archive`, `MTL4PipelineDataSetSerializer` (`newLibraryWithDescriptor:`, compute/render/mesh/ML pipeline descriptors, stitching, linking, specialization, standalone binary kernels, sync + completionHandler overloads) | `RDNA4MTL4Compiler` serial GCD queue over Garnet's existing `libgarnetxlate` + Vulkan pipeline builders (`garnet_mtl4_compiler.m`) and `MPSGraph` ML bridge (`garnet_mtl4_ml.m`) | Sync and async compute/render/mesh/ML builds, native archives, stitching, linking, and specialization succeed; `MTL4TileRenderPipelineDescriptor` and foreign Apple archive slices return deterministic `NSError`s (`test-metal4-arguments.m`, `test-mtl4-ml.c`) |
| M4A11 | Timestamp counter heap | `MTL4CounterHeap` (`resolveCounterRange:`, `invalidateCounterRange:`), `writeTimestampIntoHeap:atIndex:`, `resolveCounterHeap:withRange:intoBuffer:waitFence:updateFence:` | `RDNA4MTL4CounterHeap` (`VkQueryPool(TIMESTAMP)` + shared resolve mirror + `vkCmdCopyQueryPoolResults` to BDA target buffer) | CPU and GPU resolves match byte-for-byte with monotonic non-zero timestamps; invalidate zeroes range; out-of-bounds range or misaligned target throws (`test-metal4-pool-vulkan.c`, `test-metal4-arguments.m`) |
| M4A12 | MetalFX 4 spatial, temporal, and denoised scalers | `[MTLFXSpatialScalerDescriptor supportsMetal4FX:]`, `MTL4FXSpatialScaler`, `MTL4FXTemporalScaler`, `MTL4FXTemporalDenoisedScaler` | Built-in FSR 3.1.6 and external provider routing (`garnet_metalfx.m`, `garnet_fsr3_metal.m`) plus stock Apple spatial scaler fallback gated on `supportsFamily:5002` | Offline-verified (`test-denoised.c`, `test-metalfx-factory.m`); pending live RX 9060 XT pixel oracle and timing verification for `MTL4FX` temporal denoised scalers |
| M4A13 | Shader logging (`MTLLogState`, formerly `M4EX04`) | `MTLLogState`, `MTLLogStateDescriptor`, `newLogStateWithDescriptor:error:`, `MTL4CommandBufferOptions.logState`, `addLogHandler:` | `RDNA4LogState` and lockless GPU atomic-append ring buffer (`garnet_logstate.m`, `garnet_logstate_pure.h`, ABI v4 push field `RDNA4X_V4_PF_LOG_BUFFER_ADDR`), draining at completion into callbacks or `os_log_with_type` | Offline-verified via ASan/UBSan host and fuzz checks (`test-logstate.c`); rejects invalid descriptors and foreign-device `logState`; pending live macOS 26 hardware verification |

## Tier B capability matrix (`MTLTensor` and GFX1200 WMMA)

| ID | Feature | Public API / MSL 4.0 construct | Vulkan / Garnet implementation | Verification oracle & negative checks |
| --- | --- | --- | --- | --- |
| M4B01 | Tensor descriptor, sizing, and CPU slice access | `MTLTensorDescriptor`, `MTLTensorExtents`, `MTLTensor` (`tensorSizeAndAlignWithDescriptor:`, `newTensorWithDescriptor:error:`, `MTLBuffer newTensorWithDescriptor:offset:error:`, `replaceSliceOrigin:...`, `getBytes:...`) | `garnet_tensor_pure.h`, `RDNA4Tensor` (`garnet_mtl4_compiler.m`), 272-byte `rdna4_tensor_gpu_descriptor` | 0D..16D layout planning, padded 2D/3D slice round-trip, standalone + buffer + placement-heap views, `gpuResourceID` lookup, overflow/overlap/aliasing/misalignment rejection (`test-mtl4-tensor.c`, `test-metal4-arguments.m`) |
| M4B02 | Strided `metal_tensor` shader access | `tensor<device T, dextents<int, R>>` element reads (`R = 1..16`) | `src/tensor_access.rs` in the external `metal2vulkan` repository (`garnetxlate` library), lowering `@air.get_data_pointer_typed_global_tensor.s.i32.global` against 272-byte descriptor + buffer address registry v3 | 1D/2D/3D/4D strided read fixtures pass `spirv-val --target-env vulkan1.4`; ordinary buffer passed as tensor or escaping element pointer rejected (`garnetxlate` `tensor_access`) |
| M4B03 | Hardware 16x16x16 WMMA `matmul2d` (`FP16`, `BF16`, `INT8`, `UINT8`) | `mpp::tensor_ops::matmul2d<matmul2d_descriptor(16, 16, K), execution_simdgroups<1>>` | `src/tensor_matrix.rs` in the external `metal2vulkan` repository (`garnetxlate`) -> `SPV_KHR_cooperative_matrix` (`SPV_KHR_bfloat16` for BF16), Wave32 full-subgroup pipeline (`garnet_compute_pipelines.m`) | `spirv-val --target-env vulkan1.4` passes FP16, BF16, INT8, UINT8, dynamic `K=0`, and prime `K=17`; runtime rejects missing Wave32/tuple or aliased output backing; RX 9060 XT live runs passed `test-metal4-arguments --matrix` (256/256 for 16x16x16 and 437/437 for 19x23x17 FP16 with guards intact) and `test-metal4-gemm` (`BF16 58.06 TFLOPS`, `FP16 57.20 TFLOPS`, `INT8 106.61 TOPS`, `UINT8 105.22 TOPS`) |
| M4B04 | Cooperative tensor accumulation (`mode 1`) | `op.get_destination_cooperative_tensor()`, `ct.load()`, `op.run(a, b, ct)`, `ct.store()` | `src/tensor_matrix.rs` in the external `metal2vulkan` repository (`garnetxlate`) cooperative FP16 lowering (`OpCooperativeMatrixLoadKHR` -> `MulAddKHR` -> `StoreKHR`) | Captured FP16 cooperative fixture validates under `spirv-val --target-env vulkan1.4`; live RX 9060 XT execution queued |
| M4B05 | FP8 cooperative matrix readiness | `VK_EXT_shader_float8` (`Float8E4M3EXT`, `Float8E5M2EXT`) | Probed and enabled in `garnet_devcaps.h` / `garnet_backend.m`; validated via Vulkan SPIR-V WMMA harness (`src/garnet-fx/tests/test-wmma.c`) | Vulkan SPIR-V E4M3/E5M2 16x16x16 shaders pass `spirv-val`; MSL 4.0 FP8 AIR capture and lowering remain pending Apple Clang 21 FP8 header exposure and live hardware capture |
| M4B06 | Sub-byte 4-bit tensors (formerly `M4EX07`) | `MTLTensorDataTypeInt4`, `MTLTensorDataTypeUInt4` (`tensorSizeAndAlignWithDescriptor:`, `newTensorWithDescriptor:error:`, `MTLBuffer newTensorWithDescriptor:offset:error:`) | `garnet_tensor_pure.h`, `garnet_mtl4_compiler.m` (packed 2 nibbles per byte along dim 0, `element_bytes = 0` in the 272-byte GPU descriptor) | Offline-verified via ASan/UBSan host tests (`test-mtl4-tensor.c`) covering packed 4-bit layout sizing and rejection of rank-0 or odd dim-0 extents/strides; pending live macOS 26 hardware verification |
| M4B07 | Metal 4 machine learning pipeline and encoder (formerly `M4EX02`) | `MTL4MachineLearningPipelineDescriptor`, `MTL4MachineLearningPipelineState`, `MTL4MachineLearningCommandEncoder`, `MTLTensorUsageMachineLearning` | Fail-closed `.mtlpackage` manifest and tensor layout validation (`garnet_mtl4_ml_pure.h`) bridged to runtime-loaded `MPS`/`MPSGraph` (`garnet_mtl4_ml.m`) | Offline-verified (`test-mtl4-ml.c`, `test-metal4-ml.m`) covering manifest validation, dtype ABI checks, and encoder dispatch contracts; pending live macOS 26 hardware verification |

## Numeric limits and ABI contracts (`M4L01..M4L10`)

| Limit ID | Contract | Value / rule |
| --- | --- | --- |
| M4L01 | `MTL4ArgumentTable` maximum buffer bindings | `31` (`RDNA4MTL4_MAX_BUFFERS`) |
| M4L02 | `MTL4ArgumentTable` maximum texture bindings | `128` (`RDNA4MTL4_MAX_TEXTURES`) |
| M4L03 | `MTL4ArgumentTable` maximum sampler bindings | `16` (`RDNA4MTL4_MAX_SAMPLERS`) |
| M4L04 | Maximum tensor rank | `16` (`MTL_TENSOR_MAX_RANK == RDNA4_TENSOR_MAX_RANK`) |
| M4L05 | GPU tensor descriptor ABI | `272` bytes (`address` at `+0`, `extents[16]` at `+8`, `byte_strides[16]` at `+136`, `rank` at `+264`, `element_bytes` at `+268`, with `element_bytes = 0` encoding packed 4-bit nibbles for `Int4`/`UInt4`) |
| M4L06 | Timestamp counter heap entry size | `8` bytes (`sizeof(MTL4TimestampHeapEntry)`) |
| M4L07 | Matrix hardware tile and subgroup contract | `16x16x16` subgroup-scope non-saturating matrix tuple, `Wave32` (`requiredSubgroupSize = 32`, `REQUIRE_FULL_SUBGROUPS_BIT`) |
| M4L08 | Commit feedback timing window | Calibrated device-to-host conversion when `VK_KHR_calibrated_timestamps` returns a valid non-zero device tick within 2 ms deviation; otherwise GPU tick delta anchored to `[submitHostNs, retiredHostNs]` in `CLOCK_UPTIME_RAW` seconds, failing closed to `0` if GPU delta exceeds host window by > 2 ms |
| M4L09 | Cross-buffer fence wait timeout | `60,000` ms bounded wait on external pending `RDNA4FenceCheckpoint`; immediate failure on producer fault/discard or reverse-order same-batch cycle |
| M4L10 | Inherited Metal 2 and Metal 3 limits | All limits in [metal2-matrix.md](metal2-matrix.md) (`L01..L23`, `F01..F33`, `M01..M08`) and [metal3-matrix.md](metal3-matrix.md) (`ML01..ML14`) remain unchanged |

## Explicit exclusions (`M4EX01`, `M4EX03`, `M4EX05`, `M4EX06`)

Previously excluded items `M4EX02` (`MTL4MachineLearning*`), `M4EX04` (`MTLLogState`), and `M4EX07` (`Int4`/`UInt4` tensors) are now implemented as `M4B07`, `M4A13`, and `M4B06` above (offline-verified, pending live macOS 26 hardware verification).

| Exclusion ID | Excluded feature | Required Garnet behavior | Rationale |
| --- | --- | --- | --- |
| M4EX01 | `MTL4TileRenderPipelineDescriptor` and tile dispatch on `MTL4RenderCommandEncoder` (`tileWidth == 0`, `tileHeight == 0`) | Compiler returns `NSError`; render pass with tile/imageblock fields returns `nil` | Apple Silicon TBDR-only |
| M4EX03 | `MTL4Archive` foreign Apple binary slices | Foreign Apple slices passed to `newArchiveWithURL:error:` return `NSError` (Garnet native archives are supported) | Foreign Apple GPU binaries cannot execute on RDNA 4 |
| M4EX05 | `MTLGPUFamilyApple1..10` (`1001..1010`) | `supportsFamily:` always returns `NO` | Discrete AMD RDNA 4 IMR architecture |
| M4EX06 | `WindowServer` Metal 4 | `supportsFamily:(MTLGPUFamilyMetal4)` permanently returns `NO` for WindowServer | Protects compositor stability and Metal 2/3 baseline |

## Discrete-GPU WWDC25 sample selection criteria

When selecting unmodified Apple WWDC25 Metal 4 sample projects for live
acceptance on RX 9060 XT, only discrete-GPU IMR-compatible samples qualify.

In-scope samples cover Metal 4 command allocator, queue, and argument-table
render and compute pipelines, ray tracing over `MTL4AccelerationStructure*`,
`MTL4FX` upscaling samples, and `MTL4MachineLearningCommandEncoder` samples
routed through the `MPSGraph` bridge (pending live hardware verification).

Samples requiring `MTL4TileRenderPipelineDescriptor`, `MTLGPUFamilyApple7+`, or
memoryless tile-memory attachments (`M4EX01`, `M4EX05`) are excluded.

## Current verification status

| Scope | Verified offline (Linux / cross-build) | Live RX 9060 XT status |
| --- | --- | --- |
| Gate, devcaps, allocator, BDA map, barriers, argument tables, tensors (including `Int4`/`UInt4`), `MTLLogState`, `MTL4MachineLearning*`, batch fences, feedback window math | Linux ASan/UBSan (`src/garnet-metal/tests`) + Lavapipe/Vulkan 1.4 (`test-metal4-pool-vulkan.c`) | `--commands` and `--matrix` (FP16 16x16x16 and 19x23x17, default-on vs `GARNET_METAL4=0`) and `test-metal4-gemm` (`BF16 58.06 TFLOPS`, `FP16 57.20 TFLOPS`, `INT8 106.61 TOPS`, `UINT8 105.22 TOPS`) passed on RX 9060 XT (`0` faults/hangs); `MTLLogState`, `MTL4MachineLearning*`, `Int4`/`UInt4` `MTLTensor`, and live `MTL4FX` temporal denoised scalers remain pending live macOS 26 hardware verification |
| macOS 26 Mach-O compilation and link | Cross-compiled `GarnetMetal` bundle and `test-metal4-arguments` against macOS 26.5 SDK | Native macOS 26.x `GarnetMetal.bundle` builds verified on the baseline stack; live acceptance of `MTLLogState`, `MTL4MachineLearning*`, `Int4`/`UInt4` `MTLTensor`, live `MTL4FX` temporal denoised scalers, placement-sparse queue mappings, suspending/resuming render passes, and `MTL4Archive` remains pending on target hardware |
| AIR-to-SPIR-V tensor and WMMA lowering | `metal2vulkan` (`garnetxlate`) Rust suite + `spirv-val --target-env vulkan1.4` across strided 1D/2D/3D/4D reads and FP16/BF16/INT8/UINT8/cooperative matmul2d | Direct `matmul2d` WMMA verified live across FP16 (`57.20 TFLOPS`), BF16 (`58.06 TFLOPS`), INT8 (`106.61 TOPS`), and UINT8 (`105.22 TOPS`) via `test-metal4-gemm`; cooperative `mode 1`, 3D tensor live benchmarks, and WWDC25 sample acceptance remain queued |
