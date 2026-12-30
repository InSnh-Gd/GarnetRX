# Compute Shaders, Compiler Heuristics, Submission, and Ray Tracing

## 1. Keep GFX12 VGPR-Resident VMEM Loops on Wave64

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `mesa` (`src/amd/common/ac_nir.c`, `src/amd/vulkan/radv_shader.c`)

### Context
Software BVH2 compute shaders (such as divergent path-tracing traversal kernels `trace_bvh` and `trace_bvh_shadow`) execute variable-depth loops with a dynamically indexed `stack[1][32]` private array and 72 VGPRs at `LDS = 0`.

### Decision
Keep GFX12 compute shaders whose dynamically indexed private stack remains in VGPRs (`LDS = 0`, no scratch) on **Wave64**. Restrict `GARNET_GFX12_CS_DIVERGENT_WAVE32` strictly to shaders whose stack is promoted to LDS or lowered to scratch (`ac_nir_cs_should_use_divergent_wave32()`, Mesa `c1591f39be7`).

### Alternatives Considered
- **Force Wave32 on all divergent stack loops (Mesa `d38f592a5a5`)**:
  - Rejected on hardware/ISA evidence: at 72 VGPRs and `LDS = 0`, GFX12 Wave64 sustains `10` waves/SIMD (`640` threads/SIMD), whereas Wave32 hits the 16-wave/SIMD hardware slot cap (`512` threads/SIMD, `-20%` thread occupancy) and doubles scalar, EXEC, and branch issue across the VGPR `v_cndmask_b32` mux tree.

### Consequences
- Preserves peak SIMD occupancy on VGPR-resident VMEM loops while keeping `GARNET_GFX12_CS_DIVERGENT_WAVE32=0/1` available for targeted testing.

---

## 2. Reject Speculative BVH Stack Spill / Split Passes Without Measured End-to-End Gain

- **Status**: Accepted (Full-stack VMEM scratch spill kept opt-in only; 60-VGPR hot-VGPR + SoA-LDS split rejected from default)
- **Date**: 2026-12-10
- **Repos**: `mesa` (`src/amd/common/ac_nir.c`, `src/amd/vulkan/radv_shader_compute.c`)

### Context
`trace_bvh` (`67` pre-sched / `72` final VGPRs) sits above the GFX12 Wave64 60-VGPR occupancy cliff (`640 -> 768` threads/SIMD, `+20%`).

### Decision
Do not ship stack-spill or stack-split lowering as a default optimization unless unconfounded multi-run live RX 9060 XT measurements demonstrate clear positive gain on both the target path-tracing workload and overall compute throughput.

### Alternatives Considered
- **Full private stack spill to VMEM scratch (`GARNET_GFX12_CS_VMEM_STACK_SCRATCH=1/2`)**:
  - Rejected as default: live RX 9060 XT software path-tracing throughput dropped ~27% (`~69k -> ~50k`) due to `s_waitcnt vmcnt(0)` stalls and L1/GL2 thrashing.
- **Full transposed SoA LDS stack (`GARNET_GFX12_CS_SOA_LDS_STACK=1`)**:
  - Rejected as default: live composite compute throughput regressed ~19% (`-23k`).
- **Hot-VGPR (24 slots) + cold SoA LDS overflow (8 slots) split (`GARNET_GFX12_CS_VMEM_STACK_SPLIT`)**:
  - Offline `gfx1200` ISA achieved `60` VGPRs (`768` rays/SIMD) and `-80` instructions with zero scratch on the two traversal kernels. However, clean multi-run live A/B on RX 9060 XT showed path-tracing wall time flat (`8.706s` vs `8.695s`) and path-tracing score unchanged (`~70k+`). Dropped under stop-loss discipline.

### Consequences
- Prevents adding compiler complexity with zero end-to-end throughput benefit. Future compute optimization efforts focus on untested levers (`GARNET_NATIVE_PM4` compute fast path, `metal2vulkan` 64-bit BDA/`s_load` scalarization, and finer compute buffer hazard tracking).

---

## 3. Default Full-BAR Eager Creation-Time Managed VRAM Promotion

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_managed_lifecycle.{h,c}`)

### Context
`MTLResourceStorageModeManaged` buffers larger than 64 KiB (`GM_MANAGED_MIN_BYTES`) can either be eagerly dual-allocated in `DEVICE_LOCAL` VRAM at `newBufferWithLength:` time or lazily promoted on first command encoding (`GARNET_MANAGED_ADAPTIVE=1`).

### Decision
Default `adaptive_enabled = false` (eager creation-time VRAM promotion within headroom) on Full-BAR non-WindowServer GPUs with sufficient VRAM headroom. Retain 85%/70% hysteresis idle shadow-demotion, retain lazy adaptive default on Small-BAR or low-headroom GPUs, and preserve `GARNET_MANAGED_ADAPTIVE=1/0` overrides.

### Alternatives Considered
- **Lazy adaptive promotion by default (`GARNET_MANAGED_ADAPTIVE=1`)**:
  - Rejected as Full-BAR default: live RX 9060 XT multi-workload compute A/B proved eager creation outperformed lazy adaptive by `+1,000–2,000` points across every subtest because lazy promotion moved `vkCreateBuffer`/`vkAllocateMemory`/`gem_va`/copy into timed loops and left render/blit read-only Managed buffers in GTT. `garnet_perf_bench` showed zero regression (`509.48 GB/s` compute, `339.01 GB/s` blit).

### Consequences
- Slightly higher initial VRAM footprint for unused large Managed allocations on Full-BAR GPUs, bounded by VRAM headroom checks and 85%/70% hysteresis idle demotion.

---

## 4. Keep Direct `'GRNT'` MES 12.1 UMQ Submission Over Kernel `IOAccelCommandQueue`

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/amd/mes_umq.cpp`, `src/garnet-metal/core/gm_timeline_sync.{h,c}`), `mesa` (`src/amd/darwin/`)

### Context
The stock macOS `IOAcceleratorFamily2` path routes all Metal submissions through `IOAccelCommandQueue::submit_command_buffers`, taking `IOGraphicsAccelerator2::acceleratorLock()` (acquiring `accel->_lock` and incrementing `lock_busy()`), iterating `IOAccelShared2::lookupResource`, and dispatching through `IOAccelEventMachineFast2`.

### Decision
Retain Garnet's direct `'GRNT'` MES 12.1 UMQ (`RDNA4N_SEL_UMQ_CREATE` + BAR2 Page >= 1 doorbell), per-session read-only seqno page (`0x80000001`), timeline syncobjs (`RDNA4N_SEL_SUBMIT_TIMELINE`), and RADV GFX12 L2 writeback/idle optimizations.

### Consequences
- Sustains `~3.9 µs` submit P50 and outperforms KCQ in live GPU compute suites (`-21` EOPs per run), while reserving `IOAcceleratorFamily2` integration strictly for subsystems where native macOS integration wins (surfaces, display pipes, `IOReport` statistics, OpenGL).

---

## 5. Hardware Ray Tracing (GFX12 BVH8 + RT-MLAS) Scope

- **Status**: Accepted (`GARNET_RT_PIPELINE` and `garnet_rt_triangle_spv.h` retired & deleted `2026-12-19`)
- **Date**: 2026-12-10 (updated `2026-12-19`)
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_vk_device.c`, `garnet_compute_pipelines.m`, `garnet_rt_*.m`, `native/gm_native_rt_*.{h,cpp}`)

### Context
GFX12 provides hardware `image_bvh8_intersect_ray` / `image_bvh_dual_intersect_ray` and `VK_AMDX_multi_level_acceleration_structure` (RT-MLAS). The former opt-in `GARNET_RT_PIPELINE` (`VK_KHR_ray_tracing_pipeline` SBT workaround and embedded `garnet_rt_triangle_spv.h`) has been retired and deleted in favor of the pure-native GFX12 BVH8 + ACO indirect-call IFT/VFT planner (`gm_native_rt_ift.{h,cpp}`, Decision 12).

### Decision
- Keep GFX12 hardware BVH8 and `VK_AMDX_multi_level_acceleration_structure` enabled by default for non-WindowServer Metal ray tracing (`MTLAccelerationStructure` / `raytracing::intersector`).
- Legacy `GARNET_RT_PIPELINE` and `garnet_rt_triangle_spv.h` (plus `garnet_rt_sbt.h`, `garnet_rt_triangle_pipeline.h`, and `test-rt-sbt-vulkan.c`) are deleted; `gm_native_rt_ift.h`'s `native_rt_reject_legacy_sbt()` guard fails closed on any legacy SBT request. Standard `ray_query` and acceleration structure paths remain intact.
- Document explicitly that software compute BVH2 workloads do not invoke Metal acceleration structures and therefore gain zero direct benefit from RT-MLAS.

---

## 6. Use `metal2vulkan` `partial_threadgroups` for Ragged `dispatchThreads:` Instead of Hardware `PARTIAL_TG_EN`

- **Status**: Accepted (`GARNET_PARTIAL_TG=0` triage kill-switch, default-ON)
- **Date**: 2026-12-11
- **Repos**: `Garnet` (`src/garnet-metal/garnet_{xlate_v4.h,xlate_v4_bind.h,shaders.m,pipelines_internal.h,compute_pipelines.m,compute_blit_encoder.m}`), `metal2vulkan` (`crates/garnetxlate/`, `crates/metal2vulkan/src/lower/dispatch.rs`)

### Context
Calling `MTLComputeCommandEncoder::dispatchThreads:threadsPerThreadgroup:` with a dynamic non-multiple thread count (such as Cycles path-tracing wavefront compaction counts) previously split grids into up to 8 regions via `gm_decompose_compute_grid()` and specialized a separate `VkPipeline` per distinct remainder `local_xyz` via `rdna4V4PipelineForLocal:`. Each distinct remainder triggered a 17–26 s RADV `nir_opt_loop_unroll` recompile of large compute uber-shaders.

### Decision
- Route ragged `dispatchThreads:` through a lazily translated single `RDNA4X_V4_OPT_PARTIAL_THREADGROUPS` (`1u << 9`) compute pipeline variant backed by `metal2vulkan`'s `LoweringInputs::partial_threadgroups` and emit one `vkCmdDispatch` with `DispatchRegion` flagged `NONUNIFORM=1`:
  - Partition-oblivious kernels (`BindPlanV4::uses_grid_tiles == 1`) run at fixed Vulkan workgroup `[256, 1, 1]` and pass `gm_grid_tile(threads)` in `DispatchRegion`.
  - Partition-observing kernels (`uses_grid_tiles == 0`) run at the caller's nominal threadgroup size with predicated workgroup-barrier execution and active-lane ballot masking.
- Keep `dispatchThreadgroups:`, indirect dispatch, `GARNET_NATIVE_PM4`, and uniform `dispatchThreads:` (`threads % nom == 0`) on the zero-overhead plain SPIR-V pipeline.
- Fall back fail-closed to `gm_decompose_compute_grid()` if `GARNET_PARTIAL_TG=0` or if partial-threadgroup translation returns `GARNETX_RC_REFUSED`.

### Alternatives Considered
- **GFX12 Hardware `PARTIAL_TG_EN` / `USE_THREAD_DIMENSIONS` in RADV**:
  - Rejected on compiler/ISA/CP inspection of `mesa`: RADV ACO requires `uses_full_subgroups` when threadgroup dimensions are uniform/static (`radv_shader_info.c:1222`, `aco_insert_exec_mask.cpp:152`) and breaks `gl_LocalInvocationID` / `gl_NumWorkGroups` / `gl_WorkGroupSize` invariants on partial tails (`COMPUTE_NUM_THREAD_*` registers are also shadowed/clobbered across dispatches in `radv_cmd_buffer.c:15654` and `radv_cmd_buffer.h:798`, and GFX12 `PING_PONG_EN` / `INTERLEAVE_2D_EN` assumptions change).
- **Fixed Full-Workgroup Bounds Guard Without Barrier Predication**:
  - Unsafe for kernels using `threadgroup_barrier()` or subgroup reductions (`metal2vulkan`'s `partial_groups` handles both partition-oblivious and barrier-using partition-observing shaders cleanly).

### Consequences
- Eliminates remainder-tail `VkPipeline` explosion to at most one cached partial variant per PSO while preserving `gm_decompose_compute_grid()` as a fail-closed fallback rail.

---

## 7. Forward All Supported RADV GFX12 Hardware Extensions to `garnetxlate`

- **Status**: Accepted (`GARNET_M2V_HW_EXTS=0` triage kill-switch, default-ON)
- **Date**: 2026-12-11
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_vk_device.{h,c}`, `src/garnet-metal/garnet_xlate_v4.h`, `src/garnet-metal/garnet_shaders.m`), `metal2vulkan` (`crates/garnetxlate/src/device_profile.rs`)

### Context
RADV on GFX12 advertises hardware shader/graphics capabilities (`VK_KHR_shader_fma`, `VK_KHR_shader_maximal_reconvergence`, `VK_KHR_shader_subgroup_uniform_control_flow`, `VK_KHR_shader_subgroup_rotate`, `VK_KHR_workgroup_memory_explicit_layout`, `VK_KHR_shader_quad_control`, `VK_KHR_maintenance8`, `VK_EXT_shader_atomic_float`/`2` FP32 & FP16 atomics, `VK_KHR_compute_shader_derivatives`, `VK_EXT_shader_image_atomic_int64`, `VK_EXT_border_color_swizzle`, `VK_EXT_depth_clamp_control`, `VK_EXT_depth_clip_enable`, `VK_EXT_attachment_feedback_loop_layout`, `VK_EXT_shader_stencil_export`, `VK_EXT_provoking_vertex`, `shaderFloat64`, `storageInputOutput16`, `storagePushConstant8`/`16`) that were either unqueried in `gm_vk_device.c` or not forwarded into `GarnetxV4DeviceProfile::feature_flags`, forcing `metal2vulkan` onto slower software fallbacks or narrower reconvergence/precision assumptions.

### Decision
- Query and enable all remaining RADV GFX12 extensions/features in `gm_vk_device.c` with strict availability & dependency gating (e.g., `VK_KHR_shader_quad_control` gated on `shaderMaximalReconvergence`, `VK_EXT_border_color_swizzle` gated on `VK_EXT_custom_border_color`, `VK_EXT_shader_image_atomic_int64` gated on `shaderInt64`, FP16 atomics gated on `shaderFloat16`) and Khronos struct/sType `#ifndef` guards for SDK header portability.
- Forward bits `42..61` in `rdna4_v4_device_profile()` strictly from negotiated `RDNA4R.coreDev.feats.*` flags when `GARNET_M2V_HW_EXTS != 0`.
- `GarnetxV4DeviceProfile::profile_fingerprint` includes all 64 feature bits, isolating disk `spvcache` entries whenever `GARNET_M2V_HW_EXTS=0` is toggled.

### Consequences
- Enables native hardware lowering (FMA, FP16/FP32/I64 image atomics, explicit workgroup layout, quad control, maximal reconvergence, border color swizzle) with zero silent enabling on unsupported GPUs.

---

## 8. Cut Over `GarnetMetal` to Pure `gm2vrt_*` ABI v2 (`libgarnet_m2vrt.dylib`) and Purge `xlate`/`garnetx_*`

- **Status**: Accepted and Implemented (`0.3.0`; **Live-Verified on RX 9060 XT Navi 44**, `2026-12-18`, macOS 26.x BootKC, AMFI ON, FS-SIP `0x0003`; Navi 48 **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-17 (supersedes 2026-12-11 ABI v5 roadmap)
- **Repos**: `Garnet` (`src/garnet-metal/{garnet_m2vrt.h,garnet_m2vrt_loader.h,garnet_m2vrt_bind.h,core/gm_shader_cache.{h,c}}`, `tools/rdna4/{build-m2vrt.sh,m2vrt-guard.sh,train-pgo-m2vrt.sh,check-dep-abi.py,native/native-bundle-check.m}`), `metal2vulkan` (`crates/garnet-m2vrt/`)

### Context
During `0.2.x`, `GarnetMetal` relied on separate `garnetx_*` ABI v4/v5 dynamic loaders (`libgarnetxlate.dylib`) alongside the newer `gm2vrt_*` runtime API, leaving compatibility shims (`garnet_xlate.h`, `garnet_hotswap.h`), duplicate symbol namespaces, and dead legacy v1/v3 replay tests.

### Decision
1. **Unified Pure `gm2vrt_*` ABI v2 Contract (`GM2VRT_ABI_VERSION == 2u`)**:
   - Resolve all 94 runtime symbols (`garnet_m2vrt_loader.h`) and all 24 migrated shader/AIR/descriptor/RT/pipeline compiler symbols plus `gm2vrt_abi_version` and `gm2vrt_bytes_free` (`garnet_m2vrt_bind.h`) exclusively from `libgarnet_m2vrt.dylib`.
   - Verify `gm2vrt_abi_version() == 2u` across `garnet_m2vrt_loader.h`, `garnet_m2vrt_bind.h`, `check-dep-abi.py`, and `native-bundle-check.m`.
2. **Fail-Closed Retirement of `garnetx_*` and `libgarnetxlate.dylib`**:
   - Delete `garnet_xlate.h`, `garnet_hotswap.h`, legacy v1/v3 replay tests, and `test-cold-translator.c` / `test-cold-pipelines.m`; rename `core/gm_shader_xlate.{h,c}` -> `core/gm_shader_cache.{h,c}`, `garnet_xlate_{inflight,pool}.h` -> `garnet_shader_{inflight,pool}.h`, `build-xlate.sh` -> `build-m2vrt.sh`, `xlate-guard.sh` -> `m2vrt-guard.sh`, and `train-pgo-xlate.sh` -> `train-pgo-m2vrt.sh`.
   - Enforce zero exported `garnetx_*` symbols in `m2vrt-guard.sh` and `native-bundle-check.m`, zero `garnetx_*` references in `src/garnet-metal/`, and reject any bundled `libgarnetxlate.dylib` in `build-all.sh` / `native-bundle-check.m`.
   - Preserve upgrade-time cleanup of stale `/Library/GPUBundles/.../libgarnetxlate.dylib` in `SystemDiskInstaller.swift` and `install-native.sh` for users upgrading from `0.2.x`.

### Consequences
- Eliminates dual-ABI drift and legacy `garnetx_*` surface across `GarnetMetal`, build scripts, and CI while preserving all active Metal 3/4, RT, Mesh, Tile, MPS, WMMA, and WindowServer capabilities.

---

## 9. Do Not Rely on Bare-Metal GFX12 Mid-IB Graphics Queue Preemption (`PRE_ENA` / MES GFX Priority Bands)

- **Status**: Accepted
- **Date**: 2026-12-14
- **Repos**: `Garnet` (`src/garnet/src/amd/mes_umq.cpp`, `src/garnet/src/amd/cp_v12_0.cpp`, `src/garnet/src/amd/amdgpu_init.cpp`)

### Context
Long-running graphics IBs on the single GFX12 graphics pipe can delay interactive compositor submissions when both share the GFX engine. One recurring question is whether bare-metal GFX12 hardware can preempt an in-flight graphics IB mid-draw via MES graphics priority bands or `PRE_ENA` / MCBP (mid-command-buffer preemption) context-save/restore.

### Decision
- Do **not** build scheduling or WindowServer QoS guarantees around bare-metal GFX12 mid-IB graphics preemption or MES GFX priority-band preemption.
- On bare-metal GFX12 (non-SR-IOV), graphics queues share a single GFX pipe and MES only switches between graphics HQDs at safe IB/fence boundaries; MCBP (`PRE_ENA` / CSA-based mid-draw preemption) is not supported for arbitrary bare-metal graphics workloads.
- Maintain compositor responsiveness through Garnet's existing queue separation (direct MES 12.1 per-client UMQs for graphics plus dedicated asynchronous MEC compute queues so heavy compute never serializes behind graphics) and bounded per-submission work rather than chasing GFX hardware preemption bits.
- Keep `CP_STAT` teardown and idle checks MES-aware: halt MES before halting CP/MEC during S3/S5 teardown and mask `CP_STAT` bit 31 (`0x80000000`) when polling CP idle while MES is active (`rdna4pwr::cp_stat_is_idle()`).

### Consequences
- Eliminates speculative work on unsupported bare-metal GFX12 preemption bits and eliminates the 1.0 s `CP_STAT` teardown timeout caused by polling `CP_STAT == 0` while MES is still running.

---

## 10. Commit to Native Apple MLX + CoreML/MPS GFX12 WMMA (No Vulkan `llama.cpp` Detour) with `gm_hazard` / `gm_pretranslate` / `wmma_coalesce` Co-Design

- **Status**: Accepted (`0.3.0`; MLX WMMA, `gm_hazard`, `gm_pretranslate`, Metal 4 GEMM, built-in FSR 3.1.6, GFX12 native FP8 WMMA, and Zink OpenGL 4.6 **Live-Verified on RX 9060 XT Navi 44**, `2026-12-18`; Navi 48 remains **`UNTESTED / RELEASE-BLOCKING`**)
- **Date**: 2026-12-15 (updated 2026-12-18)
- **Repos**: `Garnet` (`src/garnet-metal/core/{gm_hazard,gm_pretranslate,gm_mlx_wmma}.{h,c}`, `src/garnet-metal/garnet_mps_wmma.{h,m}`, `src/garnet-metal/garnet_compute_blit_encoder.m`), `metal2vulkan` (`crates/metal2vulkan/src/lower/simd/wmma_coalesce.rs`, `crates/metal2vulkan/src/spirv/`, `crates/garnet-m2vrt/`)

### Context
Local LLM inference and machine-learning workloads on macOS primarily target Apple's native Metal frameworks (`MLX`, `CoreML`, `MPS`, and PyTorch MPS), which rely on Metal 3 `simdgroup_matrix` kernels, large multi-kernel `.metallib` archives, tight compute-to-compute dispatch chains, and non-multiple ragged `dispatchThreads:` tails (including FP16, BF16, and FP8 quantized matmuls). A recurring strategic question is whether to optimize MLX/MPS directly on Metal or divert engineering effort into a standalone Vulkan `llama.cpp` bypass.

### Decision
1. **Stay on the Native Apple MLX + CoreML/MPS Metal -> GFX12 Wave32 WMMA Path**:
   - Do **not** build or prioritize a separate Vulkan `llama.cpp` detour as a substitute for Metal compute. Accelerating native Metal benefits MLX, CoreML, MPS, and PyTorch MPS transparently through `GarnetMetal.bundle` without maintaining application-specific forks.
2. **Co-Design Four Coordinated Runtime & Compiler Layers (All Default-ON with Triage Kill-Switches)**:
   - **Per-CB Resource Hazard Tracking (`gm_hazard`)**: track per-buffer compute/transfer read/write hazards inside each command buffer so independent MLX/MPS dispatches avoid redundant full-pipeline barriers and unnecessary GFX12 L2 cache flushes (`GARNET_HAZARD_TRACK=0` kill-switch).
   - **Background Metallib Pre-Translation with Foreground Preemption (`gm_pretranslate`)**: translate functions from loaded `.metallib` archives asynchronously into disk `spvcache` on background workers while immediately preempting in favor of foreground PSO compilation (`GARNET_PRETRANSLATE=0` kill-switch), eliminating cold-start stalls across large MLX/MPS shader libraries.
   - **Full-BAR MLX VRAM Residency, Async SDMA Buffer-Texture Routing, and Extended MPS WMMA**: keep MLX buffers resident in Full-BAR `DEVICE_LOCAL` VRAM (preserving Small-BAR adaptive fallback), route eligible buffer-texture copies over async SDMA with strict last-row bounds validation, and extend native MPS WMMA coverage to NCHW Conv2D and FP16/BF16/FP8 GEMM.
   - **`metal2vulkan` `wmma_coalesce` Tail `partial_threadgroups` & Native GFX12 FP8 WMMA**:
     - Unblock barrier-free `partial_threadgroups && !predication.partial_groups` tail WMMA by running workgroup uniformity analysis inside `wmma_coalesce::plan()` (keeping `flat_grid`, divergent branches, and workgroup-barrier `predication.partial_groups` on the safe scalar `super::matrix` fallback), forcing non-Workgroup loads through bounds-checked `StagedLds`, forcing all stores through `UnpackToFragments`, and disabling workgroup-barrier capped-slot batching under `partial_threadgroups`.
     - Plumb `VkFeature::ShaderFloat8CooperativeMatrix` and `Type::Float8E4M3` / `Type::Float8E5M2` (`SPV_EXT_float8`, `Float8EXT`, `Float8CooperativeMatrixEXT`) and coalesce both native `Cell::Fp8` (`E4M3FN` / `E5M2`, strictly excluding IEEE-with-Inf `f8e4m3`) and `ConvertKind::FromFp8`-widened `f32` `2×2` K-paired MACs via XOR-paired 64-word per-simdgroup LDS staging (`OpGroupNonUniformShuffleXor` across all 32 lanes, even-lane guarded `u32` LDS stores, zero 8-bit SSBO requirements). Fall back cleanly to bit-exact `F16ToF32` WMMA (`FromFp8`) or scalar `super::matrix` (native `Cell::Fp8`) when `ShaderFloat8CooperativeMatrix` is absent (`GARNET_NO_SIMD_WMMA=1` kill-switch).

### Alternatives Considered
- **Separate Vulkan `llama.cpp` Bypass**:
  - Rejected: bypasses `GarnetMetal.bundle`, leaves native macOS MLX, CoreML, MPS, and PyTorch MPS unaccelerated, and fragments maintenance across a single inference binary instead of improving the platform driver.
- **Unconditionally Enable Direct 16×16 Loads/Stores Under `partial_threadgroups` or Capped-Slot Workgroup Barriers**:
  - Rejected: global edge tiles under `partial_threadgroups` are not guaranteed 16×16-aligned (risking OOB faults/corrupt writes), and capped-slot batching emits a `Workgroup` barrier that deadlocks when out-of-grid simdgroups return early at entry.

### Consequences
- Establishes a unified, zero-fork acceleration stack for native macOS ML frameworks on GFX12 Wave32 WMMA, with every optimization guarded by deterministic offline ASan+UBSan / `spirv-val` tests and explicit kill-switches.
- **Live RX 9060 XT Verification (`2026-12-16`, macOS 26.x, AMFI ON, FS-SIP `0x0003`, `Garnet,IRQFaults = 0`)**:
  - **Dual-track MLX Metal 3 GFX12 WMMA** (`GARNET_MLX_WMMA=1` default-ON outside WindowServer + `metal2vulkan` `1613af7d9` compiler `BlockMMA` unroll / `<64>-><2>-><64>` shuffle-bridge coalescing emitting `4× OpCooperativeMatrixMulAddKHR` on live `steel_gemm_fused` bitcode + `GarnetDevice::architecture` returning `amdgpu_gfx12` when `[MTLIOAccelDevice architecture].name` is `"Unknown"`):
    - `20× 2048³` `float16`: `93.13 ms` (`3.69 TFLOP/s` scalar) -> **`12.79 ms` (`26.86 TFLOP/s`, 7.3×)**, 2-step chained `max_err = 0.000012`.
    - `20× 2048³` `bfloat16`: `75.46 ms` (`4.55 TFLOP/s` scalar) -> **`10.56 ms` (`32.55 TFLOP/s`, 7.1×)**, 2-step chained `max_err = 0.000245`.
    - `20× 4096³` `float16`: **`72.66 ms` (`37.83 TFLOP/s`, ~10.3×)**, 2-step chained `max_err = 0.000016`.
    - `20× 4096³` `bfloat16`: **`71.75 ms` (`38.31 TFLOP/s`, ~8.5×)**, 2-step chained `max_err = 0.000575`.
    - `float32`: untouched exact FP32 (`62.59 ms` / `5.49 TFLOP/s`, `max_err = 0.000001`).
    - Unaligned (`643×517×389`) and `NN/NT/TN/TT` variants verified exact (`max_err <= 0.000365` FP16 / `<= 0.003906` BF16).
    - `GARNET_MLX_WMMA=0` kill-switch cleanly falls back to the `metal2vulkan` translated shader (`OpCooperativeMatrixMulAddKHR=4`).
  - **Live `0.3.0` RX 9060 XT Verification (`2026-12-18`, pure `libgarnet_m2vrt.dylib` + `gm_mlx_wmma` `RDNA4X_V4_PF_ZERO_ADDRESS` fix, BootKC, AMFI ON, FS-SIP `0x0003`, `IRQFaults = 0`)**:
    - **MLX Metal 3 GFX12 WMMA** (`[mlx-wmma]` on all 4 aligned/unaligned `steel_gemm_fused` FP16/BF16 variants): `20× 4096³` **FP16 `53.66 TFLOP/s`** (`51.22 ms`), **BF16 `70.47 TFLOP/s`** (`39.01 ms`), `512³` `max_err = 0.00047 / 0.00354`, unaligned `643×517×389` `max_err = 0.00045 / 0.00639`; `GARNET_MLX_WMMA=0` kill-switch cleanly falls back (`2.79 TFLOP/s` at `2048³`).
    - **Pure `gm2vrt_*` Suite**: `test-metal4-gemm` 100% `exact=PASS` (`f16 57.49 / bf16 57.36 TFLOP/s`, `u8 110.98 TOPS`), `test-metalfx-native` `PASS`, `test-metalfx-pathtracer` **4/4 `PASS`** (`native 0.378 ms`, `apple 0.400 ms`, built-in FSR 3.1.6 `fsr3-upscale 0.332 ms`, `fsr3-framegen 0.676 ms / 2957.7 effective fps`), `mps_bench` `PASS` (`10.10 TFLOP/s` FP16 matmul / `11.05 TFLOP/s` FP32 CNN), `test-opengl-productivity` `11/11 PASS`, `test-renderbox` `PASS`, `test-nocopy-readonly --reference` `PASS`.
    - **Interleaved Steady-State `garnet_perf_bench` A/B** (3× warmup + 3 interleaved rounds): default `GARNET_HAZARD_TRACK=1` (`draw_wall 9.56–9.69 ms`, `compute 483.8–493.4 GB/s`, `blit 326.2–328.6 GB/s`) matches `GARNET_HAZARD_TRACK=0` (`9.66–9.81 ms`, `488.5–496.6 GB/s`, `325.7–332.5 GB/s`) with zero regression; opt-in `GARNET_NATIVE_PM4=1` achieves draw/blit parity (`9.62–9.76 ms`, `325.4–328.9 GB/s`) with compute at `310.8–334.0 GB/s` (remaining gap tracked for PM4 compute optimization).
    - **Supplemental Live RX 9060 XT Verification (`2026-12-18`, `0.3.0` @ `499aa648`, BootKC `0.3.0d165`, AMFI ON, FS-SIP `0x0003`, `IRQFaults = 0`)**:
      - **GFX12 Native FP8 WMMA (`ShaderFloat8CooperativeMatrix`)**: Live RADV ICD advertises `VK_EXT_shader_float8` (`shaderFloat8=1`, `shaderFloat8CooperativeMatrix=1`, 4× `16×16×16` FP8 CoopMat modes); `garnet_fp8_gemm_e4m3_nn` and `garnet_fp8_gemm_e5m2_nn` (`64×64` tile, 128 threads/WG) execute native `Float8CooperativeMatrixEXT` on RX 9060 XT with `max_abs_err = 0` at `128³` (`GARNET_NO_FOLD_MATMUL2D=1` cleanly falls back to scalar).
      - **Zink OpenGL 4.6 (`GarnetZinkGLDriver.bundle`)**: Live offscreen EGL 1.5 + `OpenGL 4.6 (Core Profile) Mesa 27.0.0-devel` (`GLSL 4.60`, `zink Vulkan 1.4(AMD Radeon RX 9060 XT (RADV GFX1200))`), complete FBO (`0x8CD5`) clear & `glReadPixels` exact `(64, 128, 191, 255)`, `IRQFaults = 0`.
      - **App / CLI & Issue #20**: `GarnetCoreTests` **870/870 PASS** (`0 failed`), `garnetctl status` & `garnetctl display-options status` verified (`HDR refwhite = 203 nits` hardware bypass, `HDR brightness slider = AUTO`).
  - Navi 48 hardware verification (and live physical FairPlay/HDCP monitor encryption + Full SIP `0x0000` DMG sign-off) remain **`UNTESTED / RELEASE-BLOCKING`**.

---

---

## 11. Align Native GFX12 PM4 Compute Barriers, Preamble, and Descriptor Reuse with RADV (`0.3.0`)

- **Status**: Accepted (live RX 9060 XT verified)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`src/garnet-metal/pm4/gm_pm4_{gfx12_defs.h,compute.c}`, `src/garnet-metal/garnet_compute_blit_encoder.m`, `src/garnet-metal/tests/test_pm4_fastpath.c`)

### Context
Interleaved steady-state `garnet_perf_bench` A/B runs on RX 9060 XT showed `GARNET_NATIVE_PM4=1` compute lagging RADV (`310.8–334.0 GB/s` vs `483.8–493.4 GB/s`) despite executing the identical RADV-compiled ACO binary (`code_va`). Root-cause inspection against Mesa GFX12 (`radv_gfx12_barrier_opt.h`, `ac_barrier.c`, `radv_queue.c`) isolated three runtime causes:
1. Intra-CB compute WAW barriers emitted full GL2 writeback + invalidation (`0x1C380`, `COHER_SIZE_HI=0x00FFFFFF`), evicting the 4 MiB working set out of L2 to GDDR6 99 times per run.
2. Native PM4 compute ignored `_set0Dirty`, reallocating Set-0 descriptor slices and ACO exports on every dispatch (defeating `COMPUTE_USER_DATA` dirty elision and causing GLK scalar misses).
3. Fresh KCQ preambles omitted `COMPUTE_DISPATCH_INTERLEAVE (0xB8BC) = 64`.

### Decision
- Narrow intra-CB shader-to-shader `GM_GCR_CNTL_COMPUTE_BUFFER` / `TEXTURE` barriers to GFX12 L0-only (`GLV_INV | GLK_INV`, `0x180`, `COHER_SIZE_HI=0xFF`, using GFX12 unified coherent GL2), add explicit `GM_PM4_BARRIER_INDIRECT` (`GL2_WB | GLV_INV | GLK_INV`, `0x18180`) for CP system-scope indirect dispatch arguments, and retain `GM_PM4_BARRIER_DEVICE` (`0x1C3F1`) for host/external visibility.
- Cache per-encoder PM4 ACO export, Set-0 descriptor slice VA, and push-constant/grid slices across unchanged dispatches (steady-state dispatch emits 15 dwords total).
- Program `COMPUTE_DISPATCH_INTERLEAVE = 64` in the compute preamble while keeping hardware `PARTIAL_TG_EN` strictly disabled (Decision 6).

### Consequences
- **Live RX 9060 XT Verification (`2026-12-18`, BootKC, AMFI ON, FS-SIP `0x0003`, 6× warmup + 7 interleaved rounds, `Garnet,IRQFaults = 0`)**:
  - `GARNET_NATIVE_PM4=1` (`BLIT=1`, `GFX3D=1`): compute median **`469.57 GB/s`** vs RADV **`474.83 GB/s`** (**`0.9889×`** parity, up ~45% from `310.8–334.0 GB/s`), blit median **`280.61 GB/s`** vs **`280.70 GB/s`** (`0.9997×`), draw median **`10.44 ms`** vs **`11.59 ms`** (~10% faster than RADV).
  - Offline ASan+UBSan: `test_pm4_fastpath` `1598/1598`, `test_pm4_blit` `536/536`, `test_pm4_gfx3d` `140/140`.

---

## 12. Pure-Native `AIR -> NIR -> ACO -> GFX12 PM4` Compiler Stack (Zero `metal2vulkan`, Zero Runtime SPIR-V, Zero Vulkan)

- **Status**: Accepted (compiler toolchain bring-up in progress; live RX 9060 XT execution and WindowServer soak remain **`UNTESTED / RELEASE-BLOCKING`** until verified on hardware)
- **Date**: 2026-12-18
- **Repos**: `Garnet` (`deps/deps.lock`, `tools/rdna4/build-nir-aco.sh`, `third-party/THIRD-PARTY-LICENSES.txt`), `MarklarLabs/NativeMetal-AMD` (`air/compiler/`, `amd/compiler/`, `amd/tests/`, `amd/docs/`), `mesa` (`src/amd/common/nir/ac_nir_{lower_cooperative_matrix,wave_policy}.c`, `src/amd/common/nir/ac_nir.h`, `src/amd/compiler/`)

### Context
With `0.3.0` proving native GFX12 PM4 compute/blit/draw parity against RADV (`Decision 11`), retaining both a Metal-to-SPIR-V translator (`libgarnet_m2vrt.dylib`) and an embedded Vulkan driver (`libvulkan_radeon.dylib`) inside `GarnetMetal.bundle` duplicates command encoding, virtual-address management, surface tiling (`ac_surface`/`addrlib`), shader reflection, and Mesa runtime memory while keeping an unnecessary SPIR-V translation hop between Apple AIR bitcode and Mesa NIR/ACO.

### Decision
1. **Pure-Native Metal Architecture on `cutting-edge` (`AIR -> NIR -> ACO -> GFX12 PM4`)**:
   - Compile Metal AIR directly to Mesa NIR via a standalone zero-`libLLVM` frontend (`air/compiler/`) and Mesa NIR/ACO bridge maintained in the dedicated `MarklarLabs/NativeMetal-AMD` repository (`amd/compiler/`, adapted under `BSD-2-Clause-Patent` from `UniXNU/NativeMetal` and pinned via `NATIVEMETAL_AMD_REPO` / `NATIVEMETAL_AMD_COMMIT` in `deps/deps.lock`), then lower/compile through Mesa 27 `libnir` + `libamd_common` + `libaco` directly into GFX12 ISA and native PM4 command streams over `ac_darwin_{drm,kext,umq,sync}` + `amdgpu_vamgr` + `ac_surface`/`addrlib` + `ac_descriptors`.
   - Keep `Garnet` itself lean (no duplicated `NativeMetal-AMD` compiler source tree inside `src/garnet-metal/`), and keep `GarnetMetal.bundle` free of `metal2vulkan`, `libvtn`, SPIR-V translation, and Vulkan runtime calls/fallbacks.
   - Retain RADV (`libvulkan_radeon.dylib`) strictly as an independent native Vulkan ICD and `GarnetZinkGLDriver` (OpenGL 4.6) backend, completely decoupled from Metal execution.
2. **Two-Class Zero-Runtime-SPIR-V Built-In Shaders**:
   - **Class A (Small utilities & dynamic generators)**: ICB expansion (replacing runtime SPIR-V emission), Metal 4 indirect helpers, argument-summary kernels, RT instance transpose, and blit/clear/copy/MSAA-resolve (`ac_nir_meta_*`) are constructed directly as NIR via Mesa `nir_builder` C code (zero SPIR-V even at build time).
   - **Class B (Large third-party shaders)**: AMD FSR 3.1.6 HLSL, `libgarnetfx` MLFG/denoise, Mesa GFX12 BVH8 kernels (`encode*`/`update`/`leaf`/`morton_sort_{32,64}`/`pair_triangles`/`id_prefix_sum`/`ploc`/`lbvh`/`hploc`), `mlx_gemm_wmma`, `mps_conv2d_wmma`, and RT curves/motion shaders are compiled offline at build time and stored via `nir_serialize` with explicit specialization permutation manifests and compiler ABI version headers. At runtime, `GarnetMetal` only runs `nir_deserialize -> native ABI lowering -> aco_compile_shader` (zero runtime `libvtn` / SPIR-V magic).
   - Enforce a 3-piece zero-SPIR-V CI gate on linked compiler/driver binaries: (a) linker map (`-Wl,-Map` / `-Wl,-map`) confirms 0 objects from `src/compiler/spirv/`, (b) binary byte scan confirms 0 occurrences of SPIR-V magic `0x07230203` (little- and big-endian), and (c) Meson dependency graph inspection confirms no `idep_vtn` dependency.
3. **Dual-Track Native MLX / MPS GFX12 WMMA**:
   - Preserve both the native AIR-reflection recognizer + Class B `nir_serialize` replacement kernels (defending the `53.66 / 70.47 TFLOP/s` FP16/BF16 peak with `GARNET_MLX_WMMA=0` kill-switch) and the NIR `wmma_coalesce` compiler path (targeting the `37.83 / 38.31 TFLOP/s` baseline via hoisted `ac_nir_lower_cooperative_matrix`, with `GARNET_NO_SIMD_WMMA=1` kill-switch).
   - Hoist cooperative matrix lowering (`ac_nir_lower_cooperative_matrix`, `ac_nir_opt_cooperative_matrix`) and compute/subgroup wave-size policy (`ac_nir_swmmac_required_wave_size`, `ac_nir_cs_is_subgroup_invariant`, `ac_nir_choose_subgroup_size`) into Mesa `src/amd/common/nir/` so RADV and `GarnetMetal` share a single upstreamable implementation (enforcing Metal `simdgroup=32` when subgroup ops or cooperative matrices are used while preserving GFX12 default Wave64 and `GARNET_GFX12_CS_DIVERGENT_WAVE32` / `GARNET_GFX12_CS_PRIVATE_STACK_OPT`).
4. **Static Linking into `GarnetMetal` Main Binary (`-fvisibility=hidden`)**:
   - Statically link `libnir.a`, `libaco.a`, `libamd_common.a`, `libamdgpu_addrlib.a`, `libcompiler.a`, `libmesa_util*.a`, `libblake3.a`, and the C++20 AIR frontend directly into the `GarnetMetal` main binary with `-fvisibility=hidden` and an explicit export allowlist, adding no new `.dylib` and requiring no changes to `Garnet.kext` mmap allowlists or BootKC.
5. **Dual Release/Debug Mesa Validation Build & ABI Lock**:
   - `tools/rdna4/build-nir-aco.sh` builds both a **Release ABI** (`-Dbuildtype=release`) and a **Full-Stack Debug** (`-Dbuildtype=debug`, without `NDEBUG` so `nir_validate_shader` executes real IR validation rather than compiling to a no-op) static compiler library set from the same Mesa commit (`-Dllvm=disabled`, zero `libvtn`).
   - Auto-generate `garnet_mesa_abi_flags.h` from Mesa's `compile_commands.json` capturing the exact `-D` preprocessor macro set (`HAVE_FUNC_ATTRIBUTE_PACKED=1`, `UTIL_ARCH_LITTLE_ENDIAN=1`, etc.), and enforce C++20 (`-std=gnu++20`) `static_assert` layout/offset checks across `nir_instr_type`, `nir_instr`, `nir_def`, `nir_intrinsic_instr`, `nir_alu_instr`, `nir_shader`, and `glsl_type` in `gm_mesa_aco_bridge.{h,cpp}`. All NIR/ACO validation gates run against the Debug build with `ACO_DEBUG=validateir,validatera`.

### Consequences
- Eliminates the Vulkan/SPIR-V translation layer, duplicate memory/VA/surface management, and `libvtn` footprint from `GarnetMetal` while preserving RADV cleanly for standalone Vulkan and OpenGL 4.6 (Zink).
- Guarantees bit-exact C/C++20 struct ABI compatibility with Mesa 27 NIR/ACO headers and eliminates false-green `NDEBUG` validation passes.

---

## 13. ICB Compute Dynamic Workgroup Size, Tail Guard, and Chain Tail Class

- **Status**: The tested runtime paths are implemented and passed on physical RX 9060 XT: Darwin Release bundle/zero-SPIR-V audit, Compute ICB, MSL 3 bfloat/atomics, and barycentric/pull-model render/readback. Full release remains blocked on validating the native NIR bakers and rebaking/checking an ABI-v2 GMNIRB1 asset. Render ICB and unpopulated descriptor classes remain fail-closed; Apple's MSL compiler rejects extended i64 atomic declarations; physical HDR color has no visual sign-off.
- **Decision**:
  1. ICB compute PSO mirrors compile a dynamic-workgroup-size kernel (`workgroup_size_variable = true`, default local size not baked). The GPU expander auto-fills runtime local sizes `[x,y,z]` into the Stage Binding Table at byte offset `432` (three u32s) alongside grid dimensions at `+400` and workgroup counts at `+416`; the existing 512-byte per-slot stride is retained across ICB expander and compute runner. Static mirror LDS blocks plus dynamic threadgroup-memory blocks are enforced together against the 128-block / 64 KiB GFX12 ceiling (reject/NOP, never clamped), and kind-1 grid*tg axes must not overflow 32 bits.
  2. ACO lowers remaining `load_workgroup_size` queries (including those synthesized for `global_invocation_id`) to scalar stage-table loads and applies a forced partition-observing software tail guard (`gid < grid_dims`) that masks out-of-range global/UBO/shared-memory loads and stores, atomics, and subgroup ballot/vote/reduce/scan operations while keeping barriers uniform. Observing tail-guard compiles fail closed on unsupported cross-lane subgroup ops (shuffle/rotate/quad/read/elect/subgroup-size queries, `vote_feq`/`vote_ieq`, and subgroup masks) and on non-entry functions containing guarded ops. Hardware `PARTIAL_TG_EN` remains `0`.
  3. Multi-chunk compute IB chain tails keep the GFX-class `INDIRECT_BUFFER` packet (`0xC0023F00`, bit 1 clear), matching the compute ring/UMQ builders and PM4 validator; the compute-class header is rejected by the validator.
  4. GMNIRB1 wire ABI is bumped (`kGmnirb1Gfx12StageTableAbiVer = 2`, `StageTableBytes = 448`) and locks grid `400`, tier-2 count `412`, num-workgroups `416`, runtime local size `432`, and total `448` in the hash and all three bakers; every load verifies the stored hash against the commit-derived wire ABI hash even when the caller passes `expected=0`, so previously baked bundles fail closed until rebaked.
  5. Compute-ICB stage-table support is restricted to buffer VAs (slots 0..30), grid/workgroup counts, and runtime local size. PSOs requiring images, samplers, inline samplers, tensors, or argument buffers are rejected at ICB mirror registration, and the dynamic-WG compiler fails closed before descriptor lowering on buffer-length queries (`get_ssbo_size`) or image/texture/Tier-1 descriptor intrinsics because ICB slots are 512-byte strided with only 448 bytes populated (`+512` lengths, `+1024` T#/V#, `+5120` S#, `+6144` Tier-1 descriptors are not populated). Render-encoder ICB execution remains rejected until a render ICB path exists.
- **Rationale**: A fixed default-size (Wave64/full-subgroups) mirror violated the runtime `threadsPerThreadgroup` contract, miscomputed grid/group strides, and left exact-grid `ConcurrentDispatchThreads` tail lanes unmasked. Dynamic WG plus the software guard preserves partition-oblivious and barrier-observing kernels under runtime threadgroup sizes; masking shared/UBO traffic and rejecting unsupported subgroup/descriptor kernels keeps the boundary fail closed.
- **Evidence**: Offline NIR/ACO and CPU-expander tests in NativeMetal-AMD `amd/tests/test_compute_m1_features.cpp` and GarnetMetal `src/garnet-metal/tests/test_native_m4a_icb.cpp` passed. On physical RX 9060 XT / macOS 26.7.2, `test-metal3-compute-icb` passed CPU- and GPU-encoded pipelines, barriers, threadgroup memory, copy/inherit/ranges, and negative boundaries with `cpu_readback=0`; `test-metal3-bary-pull` passed render/readback (`lsb_verified=1`); `test-metal3-msl3-atomics` passed float atomics, u64 min/max, bfloat, texture atomics, and SIMD shuffle/fill. The bfloat run exposed RTZ vs MSL round-to-nearest-even drift; explicit AIR bfloat RNE now passes the exact midpoint. Darwin Release linking and `verify-native-zero-spv.py` passed. Extended i64 stdlib atomics were skipped because Apple's MSL compiler rejects those declarations. The system-installed m2v bundle was not replaced.
- **Retirement criteria**: The tested RX 9060 XT path is no longer release-blocking. Keep the software tail guard and runtime ICB mirror contract until broader shader/resource classes have real coverage. Add render ICB, images/samplers/argument buffers, and MSAA>1 arbitrary-sample interpolation only with their required ABI paths and regression oracles; keep extended i64 atomic forms unsupported while the platform MSL compiler rejects their declarations. Do not enable hardware `PARTIAL_TG_EN` without behavioral evidence.

---

## 14. Fold Over-Range Compute ICB Slots in the Expander Instead of Recording Extra Dispatches

- **Status**: Accepted (offline and RX 9060 XT verified)
- **Date**: 2026-12-23
- **Repos**: `Garnet` (`src/garnet-metal/{garnet_icb_abi.h,garnet_icb_execute.m,garnet_compute_pipelines.m}`)

### Context
GFX12 workgroup IDs Y and Z are 16-bit. Direct dispatches are split and indirect dispatches are folded, but a GPU-written compute ICB, or any compute ICB run with an indirect range, takes its counts from GPU data inside the v4 expander. Compute ICBs only take that route: a pipeline prepared for v4 slots is refused by the device-generated-commands path, and the older compute expander is not reached.

### Decision
- The expander folds a slot with Y or Z above 65535 into `(x * y * z, 1, 1)` and stores Metal's counts and the local size in the slot meta. Every other slot keeps its own counts and a zero fold word.
- The kernel lowering adds one uniform branch at entry that recovers the three position builtins from the X index. The recorded packets are the same for every slot.
- A product of 2^32 or more keeps the encoded counts and still wraps. So does a kernel that uses one of the three builtins other than by loading it whole; pipeline creation logs that.

### Alternatives Considered
- **The conditional over-range dispatch used for indirect dispatches**: it guards a single following dispatch, so it would add packets for every slot and pipeline pair, in range or not.
- **A second, folded pipeline per bucket**: doubles the indirect dispatches of every ICB, most of them empty.
- **The translator's `folded_groups` variant for every ICB kernel**: makes in-range slots pay for the divisions, and its `GlobalInvocationId` does not match the active-thread guard.

### Consequences
- In-range slots: identical dispatch arguments, dispatch count and binds. The expander does a few more ALU operations, one load for each slot and pipeline pair and one store per slot; each ICB kernel gains one load and branch, and its first run after the update recompiles.
- `GARNET_INDIRECT_FOLD=0` lowers kernels exactly as before and never folds.

## 15. Split Direct and Fold Indirect Dispatches Above the 16-Bit Workgroup ID

- **Status**: Accepted (measured on RX 9060 XT)
- **Date**: 2026-12-23
- **Repos**: `Garnet` (`src/garnet-metal/core/gm_dispatch_split.h`, `src/garnet-metal/garnet_compute_blit_encoder.m`), `mesa` (`radv_darwin_cmd_{begin,end}_dispatch_overflow_v1`), `metal2vulkan` (`folded_groups` variant)

### Context
Metal has no per-axis threadgroup limit, while RADV reports 65535 for Y and Z. A larger count wrapped: the first threadgroups ran again and the rest never ran. The counts of an indirect dispatch are GPU data, so the encoder cannot split them.

### Decision
- Record a direct dispatch as in-limit pieces that carry their first threadgroup and the whole Metal grid. `GARNET_DISPATCH_SPLIT=0` disables it.
- Record an indirect dispatch twice, as a folded span and as the plain dispatch, and let the command processor run exactly one of them. The folded kernel recovers Metal's position from the X index. `GARNET_INDIRECT_FOLD=0` disables it, and so does a RADV without the two entry points.
- Fail a prebuilt kernel that takes no region instead of letting it wrap.

### Alternatives Considered
- **Reading the counts back on the CPU**: needs a GPU round trip inside the encoder.
- **Always running the folded kernel**: every in-range dispatch would pay for the divisions.

### Consequences
- An in-range indirect dispatch costs at most 2 us more GPU time on average.
- Encoding one takes about 1.9 us of CPU time, 1.25 us more than with `GARNET_INDIRECT_FOLD=0`. It was 3.5 us when every bind wrote the Set-0 descriptors again. The folded and the plain kernel declare the same bindings, so the encoder keeps the written slice until a binding changes and binds it for both.
- The probe covers direct, indirect, ICB, fixed-size and randomized grids.

### Rejected in the Same Work
- **Finishing empty command buffers on the committing thread**: the saving did not reach the 30% threshold set for it, so the change was reverted.

## 16. Pure-Native `MPSMatrixMultiplication` Fast Path and Compute Occupancy Measurements

- **Status**: Accepted (measured on RX 9060 XT)
- **Date**: 2026-12-29
- **Repos**: `Garnet` (`src/garnet-metal/native/{gm_native_ai_wmma.{h,cpp},gm_native_objc_encoders.mm,gm_native_compute_runner.cpp}`), `NativeMetal-AMD` (`amd/compiler/{gm_nir_meta_compute.h,meta_compute/gm_nir_meta_ai_fx.cpp,aco_bridge/gm_mesa_aco_compile.cpp}`)

### Context
Live profiling of `MPSMatrixMultiplication` on pure-native `GarnetMetal` showed that Apple's generic `MatrixMultiplyNN` kernel (`4.57 TFLOP/s` FP32, `7.58 TFLOP/s` FP16 at `2048³`) lagged the hardware throughput envelope, while `MPSNDArray` convolution uber-shaders declared oversized `[32][32]...` private arrays specialized via function constants that prematurely spilled to scratch when `nir_lower_vars_to_scratch` ran with a `64 B` threshold before phi-web collapsing and recursive unrolling.

Live macOS 26.x probing established the exact `MPSMatrixMultiplication` buffer ABI: `slot 0 = B` (right matrix), `slot 1 = A` (left matrix), `slot 2 = C`, `slot 3 = D`, and `slot 4 = 36 B` parameter struct `{uint32 N, M, K, ldb_bytes, lda_bytes, ldc_bytes, ldd_bytes; float alpha, beta}` (reversed `B/A` and `N`-before-`M` compared with MLX).

### Decision
- Add an exact IEEE-754 FP32 `128×128` double-buffered (`BK=8`, `8×8`/thread, `16,896 B` LDS, CU-mode `wgp=0`, `wave=64`, `0` scratch, serpentine Group-M=4 MALL swizzle) plus bounds-checked `64×64` general SGEMM meta shader (`GM_WMMA_DTYPE_FP32 = 6`) alongside GFX12 FP16/BF16 WMMA across all `NN`/`NT`/`TN`/`TT` layouts.
- Match and plan `MPSMatrixMultiplication` dispatches across both `dispatchThreadgroups:` and `dispatchThreads:`, failing closed on `alpha != 1 || beta != 0 || grid.z > 1`, aliasing, out-of-bounds spans, or misaligned byte strides. Keep `GARNET_MPS_WMMA=0` as an explicit kill-switch and disable the fast path in `WindowServer`.
- Run full deref/algebraic/phi-web collapsing and recursive private-array loop unrolling before `nir_lower_vars_to_scratch(..., 256)` in `NativeMetal-AMD`, and limit forced Wave32 lowering to shaders whose post-specialization reachable NIR actually executes 32-lane simdgroup operations.

### Rejected / Disproven Hypotheses (Do Not Re-Test)
- **Forcing `GARNET_CS_WAVE_SIZE=32` on generic FP32 `MatrixMultiplyNN`**: regressed throughput on RX 9060 XT from `4.47` to `3.12 TFLOP/s`; Wave64 remains optimal for FP32 SGEMM.
- **Assuming `GARNET_SHARED_VRAM` was disabled**: tiered Shared-to-VRAM placement (`>= 64 KiB`, non-`WindowServer`, Full-BAR) was already active by default (`=0` dropped FP32 from `4.59` to `1.25 TFLOP/s`).
- **Suspecting compute PM4 register divergence**: live audit confirmed `COMPUTE_PGM_RSRC1/2/3`, `COMPUTE_RESOURCE_LIMITS`, `COMPUTE_DISPATCH_INTERLEAVE=64`, and `COMPUTE_DISPATCH_INITIATOR` already matched RADV.

### Consequences
- Measured on RX 9060 XT (`20× 2048³`): FP32 `MPSMatrixMultiplication` rose from `4.57` to **`9.51 TFLOP/s`** (`max_err=0.000000`), FP16 from `7.58` to **`54.62 TFLOP/s`** (`max_err=0.000028`), and FP32 CNN reached **`12.94 TFLOP/s`** (`max_err=0.000043`), with 13/13 multi-layout exactness cases and `GARNET_MPS_WMMA=0` fallback passing cleanly.

---

## 17. Pure-Native Compute Barrier Policy, Post-NIR Hazard Narrowing, Interleave, and NHWC Conv2D WMMA Defaults

- **Status**: Accepted (measured on RX 9060 XT)
- **Date**: 2026-12-29
- **Repos**: `Garnet` (`src/garnet-metal/native/{gm_native_compute_pure.h,gm_native_kernel_bindings.h,gm_native_mtl_state.h,gm_native_compute_runner.{h,cpp},gm_native_objc_encoders.mm,gm_native_objc_command.mm,gm_native_objc_command_render_coalesce.h,gm_native_objc_objects.mm}`), `NativeMetal-AMD` (`amd/compiler/{gm_mesa_aco_bridge.h,aco_bridge/gm_mesa_aco_{compile,descriptors}.cpp,meta_compute/gm_nir_meta_ai_fx.cpp}`)

### Context
Live RX 9060 XT compute profiling identified four runtime synchronization and dispatch levers on the pure-native `AIR -> NIR -> ACO -> GFX12 PM4` path: redundant IB-end `GL2_WB` barriers on zero-dependency UMQ compute submits, false `hazard_track_override = 0` fallbacks on non-image stage-table dispatches, `COMPUTE_DISPATCH_INTERLEAVE` tuning, and lazy IB-start `GL2_INV` elision (`GARNET_NATIVE_LAZY_START_GL2=1`), alongside accuracy/throughput trade-offs for pure-native NHWC Conv2D WMMA.

### Decision
1. **Elide Redundant UMQ IB-End `GL2_WB` on Zero-Dependency Compute Submits**:
   - Mesa's compute UMQ ring (`ac_darwin_umq.h`, `ACD_PM4_RM_DW1`) already emits `RELEASE_MEM(CS_DONE | GL2_WB | SEQ_FORWARD | CACHE_POLICY_BYPASS)` immediately after every UMQ compute IB.
   - Pad compute IBs to 8-dword alignment (`gm_native_ib_pad_only`) without an extra IB-end `CS_PARTIAL_FLUSH + ACQUIRE_MEM(GL2_WB)` when `gm_native_umq_skip_ib_end_barrier(last_compute_used_umq, has_tl_deps, env)` is true, automatically restoring IB-end `GL2_WB` whenever a kernel-ring fallback occurs (`last_compute_used_umq == false`), timeline waits/signals are present, or `GARNET_NATIVE_IB_END_BARRIER=1` is set.
2. **Keep `allow_lazy_start = false` Default for IB-Start `GL2_INV`**:
   - Retain IB-start `GL2_INV` by default (`GARNET_NATIVE_LAZY_START_GL2=1` opt-in for triage only) and keep centralized SDMA write tracking (`NativeComputeRunner::sdma_write_gen_` folded into `curExtGen` alongside `gl2ExternalDirtyGen` on `mdual` SDMA uploads and VRAM promotions) plus `L0_COHERENT` drain in `gm_native_ib_start_barrier_kind` when `skip_start_barrier` is requested.
3. **Keep `COMPUTE_DISPATCH_INTERLEAVE = 64` Default**:
   - Retain `64` as the default (`GARNET_COMPUTE_INTERLEAVE={64,128,256,512}` override available for measurement).
4. **Narrow Compute Hazards Exclusively via Post-NIR, Post-DCE `NativeKernelBindings` Masks**:
   - Keep `item.retainedBuffers` and `item.bindingRefs` unconditional for every bound slot (`0.._maxBoundSlotPlusOne`). Never filter `retainedBuffers`, `bindingRefs`, or `bufferRanges` using pre-specialization `ComputeResources` metadata.
   - Use post-NIR, post-DCE fail-closed `NativeKernelBindings::{live_buffer_mask,written_buffer_mask}` (default `0x7FFFFFFFu`) strictly to narrow `item.bufferRanges` and classify non-written slots as `GM_NATIVE_HAZARD_ACCESS_READ`.
   - Gate `untrackedImages = true` (`hazard_track_override = 0`) on `!kernels[i].bindings || !kernels[i].bindings->images.empty()` so non-image `imageTableVA` kernels (`uses_buffer_lengths`, `threadgroup_offsets`, `stage_input`, `imageblock_stride`, `uses_logging`) keep full L0 hazard elision, and avoid re-injecting dead `buffer_vas` in `gm_native_append_texture_hazards` when `item.bindingRefs` already populated `bufferRanges`.
5. **NHWC Conv2D WMMA Defaults (`oc >= 16` Floor & 3-Term Split vs Opt-In 1-Pass BF16)**:
   - Keep the `oc >= 16` channel floor (`oc = 8` utilizes only `12.5%` of the 64-column N-tile and is slower than scalar FP32 fallback) and default `GARNET_MPS_WMMA=1` to the 3-term zero-mean RNA+trunc BF16 split (`max_err <= 4.3e-5`), with `GARNET_MPS_WMMA=2` available as an opt-in 1-pass BF16 mode for higher throughput when pure BF16 precision is acceptable.

### Rejected / Disproven Hypotheses (Do Not Re-Test)
- **Enabling `GARNET_NATIVE_LAZY_START_GL2=1` (`allow_lazy_start = true`) by default**:
  - Disproven on live RX 9060 XT: skipping IB-start `GL2_INV` reproducibly hangs MEC (`r=0 busy=1`) on managed dual-copy (`mdual=1`) compute batches even with `L0_COHERENT` (`CS_PARTIAL_FLUSH + L0_INV`) drain and centralized `sdma_write_gen_` + `gl2ExternalDirtyGen` tracking.
- **Increasing `COMPUTE_DISPATCH_INTERLEAVE` from `64` to `256`**:
  - Disproven on live RX 9060 XT: `256` measured measurably slower than `64` in full compute suite A/B runs.
- **Filtering bound compute slots using pre-specialization `ComputeResources` masks**:
  - Rejected: pre-specialization masks omit slots referenced only after specialization/pointer-chasing and caused silent buffer retention/hazard loss.

### Consequences
- Measured live on RX 9060 XT: UMQ IB-end barrier elision reduced `host_barriers` by **`-39.9%`** (`29,058 -> 17,470`), the `untrackedImages` fix eliminated **`100%`** of false `hazard_track_override = 0` command buffers (`244 -> 0`), and pure-native NHWC Conv2D WMMA sustained **`12.69–12.98 TFLOP/s`** CNN FP32 (`max_err = 4.3e-5`) with zero faults (`IRQFaults = 0`).

## 18. Own Threadgroup Size for Kernels That Cannot See It

- **Status**: Accepted, measured on RX 9060 XT
- **Date**: 2026-12-30
- **Repos**: `Garnet` (`gm_native_threadgroup_shape.h`, `gm_native_objc_encoders.mm`), `NativeMetal-AMD` (`gm_mesa_aco_target_partial.cpp`)

### Context
Many image kernels only read their position in the grid, so their result does not depend on the threadgroup size. Programs still pick sizes such as 256x4 or 1024x1, some of them after timing a few candidates. On linear buffers the size changed the run time by 10 to 40 %.

### Decision
- The compiler reports `partition_oblivious` for a kernel that uses no threadgroup memory, barrier, subgroup operation, or ID that depends on the size.
- Such a kernel runs as 64x1 threadgroups on 2D and 3D grids. Pipelines and encoders keep reporting the size that the program chose.
- 1D grids, `[[stage_in]]`, imageblocks, threadgroup offsets, and dynamic threadgroup memory keep the caller's size.
- `GARNET_THREADGROUP_SHAPE=0` keeps the caller's size and `WxH` tries another one.

One run per setting, average dispatch time:

| Kernel type | Caller's size | 64x1 | 128x1 |
|---|---|---|---|
| Vertical convolution, buffers | 359 us | 276 us | 272 us |
| Grayscale blur, buffers | 465 us | 408 us | 409 us |
| Separable filter, textures | 749 us | 468 us | 475 us |
| Transpose, buffers | 22.6 us | 27.1 us | 27.5 us |
| Small pixel conversion, textures | 26.9 us | 34.9 us | 38.7 us |

### Trade-offs
- Transposes and a few small texture kernels prefer square groups and lose 20 to 30 %, which is 5 to 8 us per dispatch here.
- 64x1 and 128x1 perform the same overall. 64x1 is one full wave and leaves fewer threads idle on narrow grids.

### Rejected
- **8x8 for every kernel**: blurs on buffers ran two to three times slower.

## Change Log
- `2026-12-10`: Initial functional-domain consolidation from live RX 9060 XT measurements and Mesa/Garnet commits (`d38f592a5a5`, `c1591f39be7`, `1f78b9703f3`, `af0cdaa246a`, `baf78041`).
- `2026-12-11`: Added Decisions 6–8 covering `partial_threadgroups` vs HW `PARTIAL_TG_EN`, RADV GFX12 hardware extension forwarding (`bits 42..61`), and the ABI v5 bridge -> `0.3.0` `metal2vulkan-runtime` migration roadmap.
- `2026-12-14`: Added Decision 9 documenting GFX12 bare-metal graphics queue non-preemption and MES-before-CP teardown / `CP_STAT` bit-31 idle masking.
- `2026-12-15`: Added Decision 10 documenting the native Apple MLX + CoreML/MPS GFX12 WMMA strategy (rejecting a Vulkan `llama.cpp` detour) and the `gm_hazard` / `gm_pretranslate` / `wmma_coalesce` tail `partial_threadgroups` + native FP8 co-design.
- `2026-12-16`: Recorded live RX 9060 XT MLX Metal 3 GFX12 WMMA benchmark results (`37.83 TFLOP/s` FP16 / `38.31 TFLOP/s` BF16 at `4096³`, `architecture = amdgpu_gfx12`, `0` faults) and MLX 0.32+ suffix + BDA push-slot matching fix.
- `2026-12-17`: Updated Decision 8 for the completed pure `gm2vrt_*` ABI v2 (`GM2VRT_ABI_VERSION == 2u`) cutover and full `xlate`/`garnetx_*` purge (`feat/v030-purge-xlate`).
- `2026-12-18`: Recorded live `0.3.0` RX 9060 XT verification for pure `libgarnet_m2vrt.dylib`, MLX `ZERO_ADDRESS` WMMA recovery (`53.66/70.47 TFLOP/s`), built-in FSR 3.1.6 PathTracer 4/4 modes, and interleaved steady-state `GARNET_HAZARD_TRACK` / `GARNET_NATIVE_PM4` A/B benchmarks; corrected `GARNET_HAZARD_TRACK=0` flag name.
- `2026-12-18`: Added Decision 11 recording the GFX12 L2-preserving native PM4 compute barrier, Set-0 slice reuse, and `COMPUTE_DISPATCH_INTERLEAVE=64` fix with live RX 9060 XT interleaved A/B parity (`0.9889×` compute, `0.9997×` blit, `10.44 ms` vs `11.59 ms` draw).
- `2026-12-18`: Added Decision 12 establishing the pure-native `AIR -> NIR -> ACO -> GFX12 PM4` compiler architecture (zero `metal2vulkan`, zero runtime SPIR-V/`libvtn`, zero Vulkan in `GarnetMetal`), 2-class built-in shader delivery, dual-track MLX/MPS WMMA, static linking with `-fvisibility=hidden`, and dual Release/Debug Mesa validation builds with ABI macro/layout lock.
- `2026-12-22`: Recorded RX 9060 XT live validation of the tested Compute ICB, bfloat/atomic/SIMD MSL3, and barycentric/pull-model paths. The live bfloat tie exposed Mesa Vulkan `f2bf` truncation; AIR uses explicit RNE now. System m2v bundle remains untouched; render ICB and unsupported descriptor/MSAA/i64 cases remain gated or fail-closed.
- `2026-12-23`: Added Decision 14 on folding over-range compute ICB slots in the v4 expander.
- `2026-12-23`: Added Decision 15 on direct and indirect dispatches above the 16-bit workgroup ID, and recorded the RX 9060 XT run of Decision 14.
- `2026-12-29`: Added Decision 16 recording the pure-native `MPSMatrixMultiplication` FP32 SGEMM / GFX12 WMMA fast path (`9.51` FP32 / `54.62` FP16 / `12.94` CNN FP32 TFLOP/s on RX 9060 XT), pre-scratch private-array unrolling, and disproven Wave32 / Shared-VRAM / PM4 hypotheses.
- `2026-12-29`: Added Decision 17 recording UMQ IB-end `GL2_WB` elision (`-39.9%` host barriers), `GARNET_NATIVE_LAZY_START_GL2=0` & `GARNET_COMPUTE_INTERLEAVE=64` hardware verdicts, post-NIR `NativeKernelBindings` hazard narrowing, non-image `imageTableVA` hazard fix (`244 -> 0` false overrides), and NHWC Conv2D WMMA defaults.
- `2026-12-30`: Added Decision 18 on 64x1 threadgroups for kernels whose result does not depend on the threadgroup size.
