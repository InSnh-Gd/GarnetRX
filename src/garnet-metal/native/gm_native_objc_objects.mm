/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects.mm - Pure-native Objective-C++ Metal compute, buffer,
 * library, pipeline, queue, command-buffer, compute encoder, and blit encoder
 * implementations over NativeComputeRunner (MES 12.1 UMQ / SDMA 7.0) and
 * NativeMetal-AMD (MTLB/Bitcode/AIR -> NIR -> ACO).
 */
#import "gm_native_objc_objects.h"
#import <objc/message.h>
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_residency.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_vft.h"
#import "gm_native_objc_stencil.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_icb.h"

#include "gm_air_metadata.h"
#include "gm_air_mpp.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"
#include "gm_native_icb.h"
#include "gm_native_rt_cm_pure.h"

#include <algorithm>
#include <condition_variable>
#include <ctime>
#include <limits>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace gm::native::mtl {

inline constexpr uint64_t kStagingRingBytes = 1024ull * 1024ull;     /* 1 MiB shared setBytes: ring */
inline constexpr uint64_t kStagingRingMaxSliceBytes = 64ull * 1024ull;

GarnetDeviceCore::~GarnetDeviceCore() {
    if (stagingRingBO.gpu_va != 0ull && runner) {
        std::lock_guard<std::mutex> lock(runnerMutex);
        runner->free_buffer(stagingRingBO);
    }
    if (icbPsoTableBO.gpu_va != 0ull && runner) {
        std::lock_guard<std::mutex> lock(runnerMutex);
        runner->free_buffer(icbPsoTableBO);
    }
}

static bool ensure_staging_ring(GarnetDeviceCore &core) {
    /* Caller holds core.stagingMutex. */
    if (core.stagingRingBO.gpu_va != 0ull && core.stagingRingBO.cpu != nullptr) {
        return true;
    }
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (!core.runner || !core.runner->is_initialized()) {
            return false;
        }
        if (!core.runner->alloc_buffer(kStagingRingBytes, false, bo, err)) {
            return false;
        }
        if (!bo.cpu) {
            core.runner->free_buffer(bo);
            return false;
        }
    }
    core.stagingRingBO = bo;
    core.stagingRing.reset(bo.size, 256ull);
    return true;
}

static void retire_staging_gen_locked(GarnetDeviceCore &core, uint64_t gen) {
    /* Caller holds core.stagingMutex. Advances retired watermark contiguously. */
    if (gen == 0ull) {
        return;
    }
    auto it = std::find(core.pendingStagingGens.begin(), core.pendingStagingGens.end(), gen);
    if (it != core.pendingStagingGens.end()) {
        core.pendingStagingGens.erase(it);
    }
    uint64_t newWatermark = core.nextStagingGen > 0ull ? (core.nextStagingGen - 1ull) : 0ull;
    if (!core.pendingStagingGens.empty()) {
        uint64_t minPending = core.pendingStagingGens.front();
        for (uint64_t g : core.pendingStagingGens) {
            if (g < minPending) minPending = g;
        }
        newWatermark = (minPending > 0ull) ? (minPending - 1ull) : 0ull;
    }
    if (newWatermark > core.retiredStagingGen) {
        core.retiredStagingGen = newWatermark;
    }
    (void)core.stagingRing.reclaim(core.retiredStagingGen);
}

struct PendingGpuTicket {
    bool     isSdma = false;
    uint64_t seqno = 0ull;
};

struct PendingAsyncCompletion {
    std::vector<PendingGpuTicket> tickets;
    std::vector<GarnetNativeEvent *> kernelSignaledEvents;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> hostSignalEvents;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> hostSignalFences;
    uint64_t timeoutNS = 10000000000ull;
};

bool ensure_gfx_runner(GarnetDeviceCore &core, std::string &out_error) {
    if (core.gfxRunner && core.gfxRunner->is_initialized()) {
        return true;
    }
    if (!core.gfxRunner) {
        core.gfxRunner = std::make_unique<gm::native::NativeGfxRunner>();
    }
    if (!core.gfxRunner->init(out_error)) {
        core.gfxRunner.reset();
        return false;
    }
    return true;
}

NSError *make_native_objc_error(NSInteger code, NSString *detail) {
    /* Code 1 matches GMNativeMetalErrorUnsupported. */
    return [NSError errorWithDomain:GM_NATIVE_METAL_ERROR_DOMAIN_INTERNAL
                               code:code
                           userInfo:@{
                               NSLocalizedDescriptionKey : detail ?: @"native metal error",
                               @"GarnetNativeStatus" : (code == 1) ? @"UNSUPPORTED" : @"ERROR",
                           }];
}

static NSInteger status_to_err_code(MtlStatus st) {
    switch (st) {
    case MtlStatus::Unsupported:
        return 1; /* GMNativeMetalErrorUnsupported */
    case MtlStatus::InvalidArgument:
    case MtlStatus::OutOfBounds:
    case MtlStatus::Overlap:
        return 5; /* GMNativeMetalErrorInvalidArgument */
    case MtlStatus::InvalidState:
    default:
        return 4; /* GMNativeMetalErrorDispatchFailed */
    }
}

static MTLFunctionType air_stage_to_mtl_type(gm::air::AirStage stage) {
    switch (stage) {
    case gm::air::AirStage::Vertex:       return MTLFunctionTypeVertex;
    case gm::air::AirStage::Fragment:     return MTLFunctionTypeFragment;
    case gm::air::AirStage::Compute:      return MTLFunctionTypeKernel;
    case gm::air::AirStage::Visible:      return MTLFunctionTypeVisible;
    case gm::air::AirStage::Intersection: return MTLFunctionTypeIntersection;
    case gm::air::AirStage::Mesh:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Mesh);
    case gm::air::AirStage::Object:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Object);
    default:                              return MTLFunctionTypeKernel;
    }
}

static_assert(ComputeImageTable::numGroupsOffset == gm::air::kGmStageTableNumWorkgroupsBase);
static_assert(gm::air::kGmStageTableLocalSizeBase + 12u <=
              gm::native::kNativeIcbStageTableStrideBytes);
static_assert(gm::air::kGmStageTableTotalBytes <=
              gm::native::kNativeIcbStageTableStrideBytes);

static ComputeResources compute_resources(const gm::air::AirModule &mod,
                                          const gm::air::AirEntryPointMeta &entry) {
    using gm::air::AirArgKind;
    ComputeResources r;
    if (entry.stage != gm::air::AirStage::Compute) return r;
    std::vector<gm::air::GmAirTensorSlotInfo> tensors;
    if (!gm::air::classify_entry_tensor_slots(mod, entry, tensors, nullptr))
        r.unsupported = true;
    for (const auto &t : tensors) {
        const bool descriptor = t.kind == gm::air::GM_AIR_TENSOR_SLOT_GPU_DESCRIPTOR_272;
        if ((!descriptor && t.kind != gm::air::GM_AIR_TENSOR_SLOT_DATA_VA) ||
            !r.tensors.add(t.metal_index, t.rank, t.element_type, t.element_bytes, descriptor))
            r.unsupported = true;
    }
    for (const auto &arg : entry.inputs) {
        if (arg.unused) continue;
        if (arg.kind == AirArgKind::ArgumentBuffer) r.hasArgumentBuffer = true;
        for (const auto &field : arg.argbuf_fields) {
            if (field.kind == AirArgKind::Texture || field.kind == AirArgKind::Sampler ||
                field.kind == AirArgKind::Tensor)
                r.unsupported = true;
        }
        if (arg.kind != AirArgKind::Texture && arg.kind != AirArgKind::Sampler) continue;
        r.hasImages = true;
        const uint32_t slot = arg.location_index;
        if (!arg.has_location_index || arg.location_index_global_val_id != UINT32_MAX ||
            arg.array_length_global_val_id != UINT32_MAX || arg.fc_pred_global_val_id != UINT32_MAX ||
            arg.array_length != 1) {
            r.unsupported = true;
        } else if (arg.kind == AirArgKind::Texture) {
            if (slot >= kNativeComputeTexDescLimit || arg.tex_dim != 2 || arg.tex_array || arg.tex_depth)
                r.unsupported = true;
            else
                r.textureAccess[slot] |= arg.access ? arg.access : 1u;
        } else if (slot < kNativeComputeSampDescLimit) {
            r.samplerMask |= 1u << slot;
        } else {
            r.unsupported = true;
        }
    }
    r.hasInlineSamplers = !mod.inline_sampler_global_idx.empty();
    return r;
}

struct ComputeDispatchItem {
    GarnetNativeComputePipelineState *pipeline = nil;
    bool hasPrebuiltKernel = false;
    gm::native::NativeCompiledKernel prebuiltKernel;
    uint32_t local[3] = {1u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid[3] = {0u, 0u, 0u};
    bool useDispatchThreads = false;
    bool isNonUniform = false;
    std::vector<uint64_t> bufferVAs;
    std::vector<BindingRef> bindingRefs;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
    uint64_t imageTableVA = 0;
    std::vector<GarnetNativeTexture *> textures;
    std::vector<GarnetNativeSparseTexture *> sparseTextures;
    uint32_t dynamicLdsBytes = 0u;
};

struct ComputeIcbExecParams {
    uint64_t icb_va = 0ull;
    uint32_t max_commands = 0u;
    uint32_t allowed_mask = 0u;
    uint32_t flags = 0u;
    uint32_t parent_pso_id = 0u;
    uint32_t direct_location = 0u;
    uint32_t direct_length = 0u;
    uint64_t indirect_range_va = 0ull;
    std::vector<uint64_t> parent_vas;
};

static NSError *gmRunComputeIcbBlock(gm::native::mtl::GarnetDeviceCore &core,
                                     const ComputeIcbExecParams &p,
                                     bool *out_unconfirmed = nullptr) {
    using namespace gm::native;
    if (out_unconfirmed) *out_unconfirmed = false;
    std::unique_lock<std::mutex> runLock(core.runnerMutex);
    if (!core.runner || !core.runner->is_initialized()) {
        return gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
    }
    NativeComputeRunner &runner = *core.runner;
    const auto &prof = runner.gpu_profile();
    if (!core.icbExpandKernelReady) {
        std::string err;
        if (!runner.compile_meta_icb_expand_compute(core.icbExpandKernel, err)) {
            return gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"ICB expander compile failed: %s", err.c_str()]);
        }
        core.icbExpandKernelReady = true;
    }
    if (core.icbPsoTableBO.gpu_va == 0ull) {
        NativeBuffer bo{};
        std::string err;
        const uint64_t bytes =
            static_cast<uint64_t>(kNativeIcbMaxPsoCount) * sizeof(NativeIcbComputePsoMirror);
        if (!runner.alloc_buffer(bytes, false, bo, err) || !bo.cpu) {
            return gm::native::mtl::make_native_objc_error(4, @"ICB PSO mirror table alloc failed");
        }
        std::memset(bo.cpu, 0, static_cast<size_t>(bytes));
        core.icbPsoTableBO = bo;
    }

    const bool use_indirect = (p.flags & NATIVE_ICB_FLAG_USE_INDIRECT_RANGE) != 0u;
    const uint32_t output_slots = use_indirect ? p.max_commands : p.direct_length;
    if (output_slots == 0u) return nil;

    uint32_t cmds_per_ib = kNativeIcbDefaultMaxCmdsPerIb;
    while ((output_slots + cmds_per_ib - 1u) / cmds_per_ib > kNativeIcbMaxIbChunks) {
        cmds_per_ib *= 2u;
    }
    if (cmds_per_ib > output_slots) cmds_per_ib = output_slots;
    const uint32_t chunks = (output_slots + cmds_per_ib - 1u) / cmds_per_ib;
    const uint32_t chunk_cap_dw =
        cmds_per_ib * kNativeIcbComputeSlotPm4Dwords +
        (chunks > 1u ? kNativeIcbChainTailDwords : 0u);
    const uint64_t chunk_stride =
        (static_cast<uint64_t>(chunk_cap_dw) * 4ull + kNativeIcbIbChunkAlignBytes - 1ull) &
        ~(static_cast<uint64_t>(kNativeIcbIbChunkAlignBytes) - 1ull);
    const uint64_t need_ib_bytes = static_cast<uint64_t>(chunks) * chunk_stride;
    if (need_ib_bytes > kNativeIcbMaxTotalIbBytes) {
        return gm::native::mtl::make_native_objc_error(4, @"compute ICB expansion budget exceeded");
    }

    NativeBuffer out_ib_bo{}, stage_bo{}, params_bo{}, parent_bo{};
    auto freeAll = [&]() {
        if (parent_bo.gpu_va != 0ull) runner.free_buffer(parent_bo);
        if (params_bo.gpu_va != 0ull) runner.free_buffer(params_bo);
        if (stage_bo.gpu_va != 0ull) runner.free_buffer(stage_bo);
        if (out_ib_bo.gpu_va != 0ull) runner.free_buffer(out_ib_bo);
        parent_bo = {};
        params_bo = {};
        stage_bo = {};
        out_ib_bo = {};
    };
    auto deferAllUntil = [&](uint64_t seq) {
        if (parent_bo.gpu_va != 0ull) runner.defer_free_buffer(parent_bo, seq);
        if (params_bo.gpu_va != 0ull) runner.defer_free_buffer(params_bo, seq);
        if (stage_bo.gpu_va != 0ull) runner.defer_free_buffer(stage_bo, seq);
        if (out_ib_bo.gpu_va != 0ull) runner.defer_free_buffer(out_ib_bo, seq);
        parent_bo = {};
        params_bo = {};
        stage_bo = {};
        out_ib_bo = {};
        if (out_unconfirmed) *out_unconfirmed = true;
    };

    std::string err;
    if (!runner.alloc_exec_buffer(need_ib_bytes, false, out_ib_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB out IB alloc failed: %s", err.c_str()]);
    }
    const uint64_t stage_bytes =
        static_cast<uint64_t>(output_slots) * kNativeIcbStageTableStrideBytes;
    if (!runner.alloc_buffer(stage_bytes, false, stage_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB stage table alloc failed: %s", err.c_str()]);
    }
    if (stage_bo.cpu) {
        std::memset(stage_bo.cpu, 0, static_cast<size_t>(stage_bytes));
    }
    if (!runner.alloc_buffer(sizeof(NativeIcbRangeParams), false, params_bo, err)) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB params alloc failed: %s", err.c_str()]);
    }
    const bool inherit_bufs = (p.flags & NATIVE_ICB_FLAG_INHERIT_BUFFERS) != 0u;
    uint64_t parent_va = runner.zero_page_va();
    if (inherit_bufs) {
        if (!runner.alloc_buffer(kNativeIcbMaxBufferBindings * sizeof(uint64_t), false,
                                 parent_bo, err)) {
            freeAll();
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"ICB parent buffers alloc failed: %s", err.c_str()]);
        }
        uint64_t pvas[kNativeIcbMaxBufferBindings] = {};
        for (size_t i = 0; i < p.parent_vas.size() && i < kNativeIcbMaxBufferBindings; ++i) {
            pvas[i] = p.parent_vas[i];
        }
        std::memcpy(parent_bo.cpu, pvas, sizeof(pvas));
        parent_va = parent_bo.gpu_va;
    }

    const uint32_t pso_count = std::max(1u, core.icbPsoCount);
    NativeIcbExpandPlanRequest req{};
    req.flags = p.flags;
    req.direct_location = p.direct_location;
    req.direct_length = p.direct_length;
    req.max_commands = p.max_commands;
    req.max_commands_per_ib = cmds_per_ib;
    req.pso_table_count = pso_count;
    req.parent_pso_id = p.parent_pso_id;
    req.allowed_cmd_mask = p.allowed_mask;
    req.parent_buffer_count = inherit_bufs ? kNativeIcbMaxBufferBindings : 0u;
    req.icb_slots_va = p.icb_va;
    req.icb_slots_bytes =
        static_cast<uint64_t>(p.max_commands) * sizeof(NativeIcbComputeSlot);
    req.pso_table_va = core.icbPsoTableBO.gpu_va;
    req.pso_table_bytes =
        static_cast<uint64_t>(pso_count) * sizeof(NativeIcbComputePsoMirror);
    req.indirect_range_va = use_indirect ? p.indirect_range_va : 0ull;
    req.indirect_range_bytes = use_indirect ? sizeof(NativeIcbIndirectRange) : 0ull;
    req.out_ib_base_va = out_ib_bo.gpu_va;
    req.out_ib_budget_bytes = need_ib_bytes;
    req.out_stage_table_base_va = stage_bo.gpu_va;
    req.out_stage_table_bytes = stage_bytes;
    req.zero_page_va = runner.zero_page_va();
    req.zero_page_bytes = 4096ull;

    NativeIcbExpandDispatchPlan plan{};
    const auto pst = native_icb_plan_compute_expand(prof, req, plan);
    if (pst != NativeIcbStatus::Ok) {
        freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB expand plan failed: %s",
                                          native_icb_status_name(pst)]);
    }
    if (plan.is_noop || plan.output_slot_count == 0u) {
        freeAll();
        return nil;
    }

    std::memcpy(params_bo.cpu, &plan.params, sizeof(plan.params));
    std::atomic_thread_fence(std::memory_order_release);

    NativeDispatchSpec exp_d{};
    exp_d.kernel = &core.icbExpandKernel;
    exp_d.threads[0] = plan.threads[0];
    exp_d.threads[1] = plan.threads[1];
    exp_d.threads[2] = plan.threads[2];
    exp_d.groups[0] = plan.groups[0];
    exp_d.groups[1] = plan.groups[1];
    exp_d.groups[2] = plan.groups[2];
    exp_d.buffer_vas = {params_bo.gpu_va, parent_va};
    NativeSubmitOptions exp_opts;
    exp_opts.force_async_submit = true;
    uint64_t exp_seq = 0ull;
    NativeSubmitResult eres = runner.run_dispatches_async({exp_d}, exp_opts, exp_seq);
    const bool exp_submitted = eres.ok;
    runLock.unlock();
    if (eres.ok && exp_seq != 0ull) {
        std::string werr;
        if (!runner.wait_seqno(exp_seq, exp_opts.timeout_ns, werr)) {
            eres.ok = false;
            eres.error = werr;
        }
    } else if (eres.ok) {
        eres.ok = false;
        eres.error = "ICB expander missing completion ticket";
    }
    runLock.lock();
    if (!eres.ok) {
        const std::string e = eres.error;
        if (exp_submitted) deferAllUntil(exp_seq); else freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB expander dispatch failed: %s", e.c_str()]);
    }

    const uint32_t chunk0_slots =
        std::min<uint32_t>(plan.commands_per_ib, plan.output_slot_count);
    const uint32_t chunk0_dw =
        chunk0_slots * kNativeIcbComputeSlotPm4Dwords +
        (plan.ib_chunk_count > 1u ? kNativeIcbChainTailDwords : 0u);
    const uint32_t max_scratch = core.icbMaxScratchBytesPerWave;
    NativeSubmitResult xres = runner.run_external_compute_ib(
        out_ib_bo.gpu_va, chunk0_dw, max_scratch, 5000000000ull,
        /*wait_for_completion=*/false);
    const bool ext_submitted = xres.ok;
    runLock.unlock();
    if (xres.ok && xres.seqno != 0ull) {
        std::string werr;
        if (!runner.wait_seqno(xres.seqno, 5000000000ull, werr)) {
            xres.ok = false;
            xres.error = werr;
        }
    } else if (xres.ok) {
        xres.ok = false;
        xres.error = "ICB external IB missing completion ticket";
    }
    runLock.lock();
    if (!xres.ok) {
        const std::string e = xres.error;
        if (ext_submitted) deferAllUntil(xres.seqno); else freeAll();
        return gm::native::mtl::make_native_objc_error(
            4, [NSString stringWithFormat:@"ICB external IB execution failed: %s", e.c_str()]);
    }
    freeAll();
    return nil;
}

struct BlitCopyItem {
    GarnetNativeBuffer *srcBuf = nil;
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t srcVA = 0ull;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
};

struct BlitFillItem {
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    uint8_t value = 0u;
};

enum class ExecBatchKind : uint8_t {
    Compute = 0,
    BlitCopy = 1,
    BlitFill = 2,
    External = 3,
    SignalEvent = 4,
    WaitEvent = 5,
    SignalFence = 6,
    WaitFence = 7,
    ComputeBarrier = 8,
    SampleTimestamp = 9,
};

struct PendingDrawable {
    id drawable = nil;
    CFTimeInterval presentTime = 0.0;
};

struct ExecBatch {
    ExecBatchKind kind = ExecBatchKind::Compute;
    std::vector<ComputeDispatchItem> dispatches;
    std::vector<std::vector<BindingRef>> dispatchBindings;
    std::vector<BlitCopyItem> copies;
    std::vector<BlitFillItem> fills;
    NSError * _Nullable (^externalBlock)(void) = nil;
    GarnetNativeEvent *event = nil;
    GarnetNativeFence *fence = nil;
    GarnetNativeCounterSampleBuffer *counterBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint64_t tsDstGpuVA = 0ull;
    bool tsInvL2 = false;
    uint64_t syncValue = 0ull;
};

inline constexpr uint64_t kDefaultSyncWaitTimeoutMS = 10000ull;

struct SlotBinding {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t tensorVA = 0ull;
    uint64_t offset = 0ull;
    uint64_t length = 0ull;
    bool isTransient = false;
    const uint8_t *cpuPtr = nullptr;
    std::vector<uint8_t> inlineBytes;
};

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * Internal command-buffer recording bridge (hidden, file-local categories)
 * ------------------------------------------------------------------------- */

@interface GarnetNativeCommandBuffer (InternalRecording)
- (void)gmAppendComputeBarrier;
- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item;
- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item;
- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item;
- (BOOL)gmIsEncoderActive:(id)encoder;
- (void)gmMarkRetirementUnconfirmed;
@end

@interface GarnetNativeComputeCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
- (void)gmExecuteComputeIcb:(id)icb
             indirectBuffer:(nullable id)indirectBuffer
             indirectOffset:(NSUInteger)offset
                      range:(NSRange)range
                 isIndirect:(BOOL)isIndirect;
@end

@interface GarnetNativeBlitCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples;
@end

/* -------------------------------------------------------------------------
 * GarnetNativeBuffer
 * ------------------------------------------------------------------------- */

static bool probe_host_range_readonly(const void *ptr,
                                      uint64_t length,
                                      bool &out_read_only,
                                      std::string &out_error) {
    out_read_only = false;
#if defined(__APPLE__)
    const mach_vm_address_t start = static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(ptr));
    if (start > std::numeric_limits<mach_vm_address_t>::max() - length) {
        out_error = "host_import address range overflow";
        return false;
    }
    const mach_vm_address_t end = start + length;
    mach_vm_address_t cur = start;
    bool any_missing_read = false;
    bool any_missing_write = false;
    while (cur < end) {
        mach_vm_address_t r_addr = cur;
        mach_vm_size_t r_size = 0;
        vm_region_basic_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj_name = MACH_PORT_NULL;
        const kern_return_t kr = mach_vm_region(
            mach_task_self(), &r_addr, &r_size, VM_REGION_BASIC_INFO_64,
            reinterpret_cast<vm_region_info_t>(&info), &count, &obj_name);
        if (obj_name != MACH_PORT_NULL) {
            mach_port_deallocate(mach_task_self(), obj_name);
        }
        if (kr != KERN_SUCCESS || r_size == 0 || r_addr > cur) {
            out_error = "host_import range contains unmapped memory";
            return false;
        }
        if ((info.protection & VM_PROT_READ) == 0) {
            any_missing_read = true;
        }
        if ((info.protection & VM_PROT_WRITE) == 0) {
            any_missing_write = true;
        }
        if (r_addr > std::numeric_limits<mach_vm_address_t>::max() - r_size) {
            break;
        }
        const mach_vm_address_t next = r_addr + r_size;
        if (next <= cur) {
            out_error = "host_import VM region walk did not advance";
            return false;
        }
        cur = next;
    }
    return gm::native::classify_host_vm_prot(
        any_missing_read, any_missing_write, out_read_only, out_error);
#else
    (void)ptr;
    (void)length;
    out_error = "UNSUPPORTED: host VM protection probing requires Darwin";
    return false;
#endif
}

@implementation GarnetNativeBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeHeap *_parentHeap;
    uint64_t _heapHandle;
    NSUInteger _heapOffset;
    gm::native::NativeBuffer _bo;
    NSUInteger _logicalLength;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLResourceOptions _options;
    BOOL _aliasable;
    void *_noCopyUserPtr;
    void (^_noCopyDeallocator)(void *, NSUInteger);
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               length:(NSUInteger)length
                                bytes:(nullable const void *)bytes
                              options:(MTLResourceOptions)options
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return nil;
    }

    const bool isFullBar = (core->barInfo.bar_class == gm::native::BarClass::FullBar);
    gm::native::mtl::BufferAllocDecision dec;
    std::string err;
    const auto st = gm::native::mtl::validate_buffer_alloc(
        static_cast<uint64_t>(length),
        static_cast<uint64_t>(options),
        core->maxWorkingSetBytes,
        isFullBar,
        dec,
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                gm::native::mtl::status_to_err_code(st),
                [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    if (bytes && dec.is_private) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newBufferWithBytes is invalid for MTLStorageModePrivate");
        }
        return nil;
    }

    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        const bool ok = dec.is_private
                            ? core->runner->alloc_private_buffer(length, _bo, err)
                            : core->runner->alloc_buffer(length, dec.prefer_vram, _bo, err);
        if (!ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"buffer alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }

    if (bytes && _bo.cpu) {
        std::memcpy(_bo.cpu, bytes, length);
    }

    _core = std::move(core);
    _device = device;
    _logicalLength = length;
    _storageMode = static_cast<MTLStorageMode>(dec.storage_mode);
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(dec.cache_mode);
    _options = options;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !core || subBO.gpu_va == 0ull || heapHandle == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid heap buffer init arguments");
        }
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _parentHeap = heap;
    _heapHandle = heapHandle;
    _heapOffset = offset;
    _bo = subBO;
    _logicalLength = length;
    _storageMode = heap.storageMode;
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
    _options = options;
    _aliasable = NO;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                          bytesNoCopy:(void *)pointer
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                          deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator
                                error:(NSError * _Nullable * _Nullable)error {
    std::string valErr;
    if (!gm::native::mtl::validate_nocopy_buffer_params(
            pointer, static_cast<uint64_t>(length),
            core ? core->maxWorkingSetBytes : 0ull, valErr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:valErr.c_str()]);
        }
        return nil;
    }
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (core && gm::native::native_host_import_ready(isWs, std::getenv("GARNET_NATIVE_HOST_IMPORT"))) {
        self = [super init];
        if (!self) {
            return nil;
        }
        std::string impErr;
        bool readOnly = false;
        if (!probe_host_range_readonly(pointer, static_cast<uint64_t>(length), readOnly, impErr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, impErr.empty() ? @"host_import VM protection check failed"
                                      : [NSString stringWithUTF8String:impErr.c_str()]);
            }
            return nil;
        }
        gm::native::NativeBuffer impBo{};
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (!core->runner || !core->runner->is_initialized() ||
                !core->runner->import_host_buffer(pointer, static_cast<uint64_t>(length),
                                                  readOnly, impBo, impErr)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        5, impErr.empty() ? @"host_import failed"
                                          : [NSString stringWithUTF8String:impErr.c_str()]);
                }
                return nil;
            }
        }
        _core = std::move(core);
        _device = device;
        _bo = impBo;
        _logicalLength = length;
        _storageMode = MTLStorageModeShared;
        _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
        _options = options;
        _aliasable = NO;
        _noCopyUserPtr = pointer;
        _noCopyDeallocator = deallocator ? [deallocator copy] : nil;
        {
            std::lock_guard<std::mutex> guard(_core->bufferMutex);
            _core->buffers[_bo.gpu_va].buffer = self;
        }
        return self;
    }
    self = [self initWithCore:std::move(core)
                       device:device
                       length:length
                        bytes:pointer
                      options:options
                        error:error];
    if (!self) {
        return nil;
    }
    _noCopyUserPtr = pointer;
    _noCopyDeallocator = deallocator ? [deallocator copy] : nil;
    return self;
}

- (void)gmRemoveAddress {
    if (_core && _bo.gpu_va && !_aliasable) {
        std::lock_guard<std::mutex> guard(_core->bufferMutex);
        _core->buffers.erase(_bo.gpu_va);
    }
}

- (void)dealloc {
    [self gmRemoveAddress];
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmReleaseAllocHandle:_heapHandle];
        _heapHandle = 0ull;
        _parentHeap = nil;
    } else if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
    if (_noCopyDeallocator) {
        _noCopyDeallocator(_noCopyUserPtr, _logicalLength);
        _noCopyDeallocator = nil;
    }
}

- (nullable id)heap {
    return _parentHeap;
}

- (NSUInteger)heapOffset {
    return _heapOffset;
}

- (NSUInteger)allocatedSize {
    return static_cast<NSUInteger>(_bo.size);
}

- (void)makeAliasable {
    [self gmRemoveAddress];
    _aliasable = YES;
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmMarkAllocAliasable:_heapHandle];
    }
}

- (BOOL)isAliasable {
    return _aliasable;
}

- (BOOL)doesAliasResource:(id)resource {
    if (!resource || !_parentHeap || _heapHandle == 0ull) return NO;
    if (![resource respondsToSelector:@selector(heap)] || [resource heap] != _parentHeap) return NO;
    if (![resource respondsToSelector:@selector(gmBaseGpuVA)] || ![resource respondsToSelector:@selector(allocatedSize)]) return NO;
    const uint64_t a0 = [self gmBaseGpuVA];
    const uint64_t a1 = a0 + static_cast<uint64_t>(self.allocatedSize);
    const uint64_t b0 = [resource gmBaseGpuVA];
    const uint64_t b1 = b0 + static_cast<uint64_t>([resource allocatedSize]);
    return (a0 < b1 && b0 < a1) ? YES : NO;
}

- (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([self doesAliasResource:resources[i]]) return YES;
    }
    return NO;
}

- (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if (![self doesAliasResource:resources[i]]) return NO;
    }
    return YES;
}

- (NSUInteger)length {
    return _logicalLength;
}

- (nullable void *)contents {
    return _bo.cpu;
}

- (uint64_t)gpuAddress {
    return _bo.gpu_va;
}

- (MTLStorageMode)storageMode {
    return _storageMode;
}

- (MTLCPUCacheMode)cpuCacheMode {
    return _cpuCacheMode;
}

- (MTLResourceOptions)resourceOptions {
    return _options;
}

- (void)didModifyRange:(NSRange)range {
    std::string err;
    const auto st = gm::native::mtl::validate_did_modify_range(
        static_cast<uint64_t>(_logicalLength),
        static_cast<gm::native::mtl::MtlStorageMode>(_storageMode),
        static_cast<uint64_t>(range.location),
        static_cast<uint64_t>(range.length),
        err);
    if (st == gm::native::mtl::MtlStatus::Ok && _bo.cpu) {
        /* Ensure CPU stores to MTYPE_NC buffer are ordered before subsequent GPU submit. */
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
}

- (uint64_t)gmBaseGpuVA {
    return _bo.gpu_va;
}

- (BOOL)gmIsPrivate {
    return (_storageMode == MTLStorageModePrivate);
}

- (nullable id)newTextureWithDescriptor:(id)descriptor
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow {
    if (!_core || _aliasable) {
        return nil;
    }
    gm::native::NativeBuffer viewBO = _bo;
    viewBO.size = static_cast<uint64_t>(_logicalLength);
    return [[GarnetNativeTexture alloc] initWithBuffer:self
                                                  core:_core
                                                device:self.device
                                            descriptor:descriptor
                                                    bo:viewBO
                                                offset:offset
                                           bytesPerRow:bytesPerRow
                                                 error:nil];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeFunction
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeFunction {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSString *_name;
    NSString *_entryName;
    MTLFunctionType _functionType;
    NSData *_bitcodeData;
    uint32_t _reqdWG[3];
    uint32_t _maxTotalThreadsPerTG;
    BOOL _requiresSimdgroup32;
    std::vector<gm::native::NativeFuncConstBinding> _funcConstants;
    uint64_t _funcConstantsHash;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                        name:(NSString *)name
                   entryName:(NSString *)entryName
                functionType:(MTLFunctionType)functionType
                 bitcodeData:(NSData *)bitcodeData
                 reqdWGSize0:(uint32_t)wg0
                 reqdWGSize1:(uint32_t)wg1
                 reqdWGSize2:(uint32_t)wg2
        maxTotalThreadsPerTG:(uint32_t)maxTG
         requiresSimdgroup32:(BOOL)reqSimd32 {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _name = [name copy];
    _entryName = [entryName copy];
    _functionType = functionType;
    _bitcodeData = [bitcodeData copy];
    _reqdWG[0] = wg0;
    _reqdWG[1] = wg1;
    _reqdWG[2] = wg2;
    _maxTotalThreadsPerTG = maxTG;
    _requiresSimdgroup32 = reqSimd32;
    return self;
}

- (NSString *)name {
    return _name;
}

- (MTLFunctionType)functionType {
    return _functionType;
}

- (NSData *)gmBitcodeData {
    return _bitcodeData;
}

- (NSString *)gmEntryName {
    return _entryName;
}

- (void)gmCopyReqdWGSize:(uint32_t *)outWG {
    outWG[0] = _reqdWG[0];
    outWG[1] = _reqdWG[1];
    outWG[2] = _reqdWG[2];
}

- (uint32_t)gmMaxTotalThreadsPerTG {
    return _maxTotalThreadsPerTG;
}

- (BOOL)gmRequiresSimdgroup32 {
    return _requiresSimdgroup32;
}

- (void)gmSetFuncConstants:(const std::vector<gm::native::NativeFuncConstBinding> &)fcs
                      hash:(uint64_t)fcHash {
    _funcConstants = fcs;
    _funcConstantsHash = fcHash;
}

- (const std::vector<gm::native::NativeFuncConstBinding> &)gmFuncConstants {
    return _funcConstants;
}

- (uint64_t)gmFuncConstantsHash {
    return _funcConstantsHash;
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeLibrary
 * ------------------------------------------------------------------------- */

static gm::native::mtl::Mtl4MatmulGrid mpp_grid(const gm::air::AirModule &mod,
                                                const gm::air::AirEntryPointMeta &ep) {
    gm::air::MppMatmul plan;
    if (!gm::air::match_mpp_matmul(mod, ep, plan)) return {};
    return {plan.tile_m, plan.tile_n, plan.simdgroups, plan.dtype_tag, plan.output_fp32};
}

@implementation GarnetNativeLibrary {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSData *_backingData;
    NSInteger _libraryType;
    NSString *_installName;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_exactFunctions;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_aliasFunctions;
    NSMutableArray<NSString *> *_functionNames;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 data:(NSData *)data
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!data || data.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"library data is empty");
        }
        return nil;
    }

    _core = core;
    _device = device;
    _exactFunctions = [NSMutableDictionary dictionary];
    _aliasFunctions = [NSMutableDictionary dictionary];
    _functionNames = [NSMutableArray array];

    NSData *backing = [data copy];
    _backingData = backing;
    _libraryType = 0; /* MTLLibraryTypeExecutable */
    const auto *bytes = static_cast<const uint8_t *>(backing.bytes);
    const size_t size = static_cast<size_t>(backing.length);
    const auto kind = gm::native::mtl::classify_library_data(bytes, size);

    if (kind == gm::native::mtl::LibraryContainerKind::Invalid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"unrecognized library container (expected MTLB, FAT32, or LLVM AIR bitcode)");
        }
        return nil;
    }

    auto registerFunc = [&](GarnetNativeFunction *fn, const std::string &rawName) {
        NSString *nsRaw = [NSString stringWithUTF8String:rawName.c_str()];
        if (nsRaw && !_exactFunctions[nsRaw]) {
            _exactFunctions[nsRaw] = fn;
            [_functionNames addObject:nsRaw];
        }
        const std::string base = gm::air::extract_itanium_base_name(rawName);
        if (!base.empty() && base != rawName) {
            NSString *nsBase = [NSString stringWithUTF8String:base.c_str()];
            if (nsBase && !_aliasFunctions[nsBase]) {
                _aliasFunctions[nsBase] = fn;
            }
        }
    };

    if (kind == gm::native::mtl::LibraryContainerKind::Metallib ||
        kind == gm::native::mtl::LibraryContainerKind::FatMetallib) {
        gm::air::MtlbArchive archive;
        std::string err;
        if (!gm::air::parse_mtlb(bytes, size, true, archive, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"parse_mtlb failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &entry : archive.functions) {
            if (!entry.has_bitcode || !entry.bitcode_ptr || entry.bitcode_size == 0u) {
                continue;
            }
            NSData *bcCopy = [NSData dataWithBytes:entry.bitcode_ptr length:entry.bitcode_size];
            uint32_t wg[3] = {0u, 0u, 0u};
            uint32_t maxTG = 0u;
            BOOL reqSimd32 = NO;
            gm::native::mtl::Mtl4MatmulGrid grid{};
            gm::native::mtl::ComputeResources resources;
            MTLFunctionType fnType =
                static_cast<MTLFunctionType>(gm::native::mtl::map_mtlb_function_type(entry.type));

            const uint8_t *rawBc = nullptr;
            size_t rawSize = 0u;
            std::string airErr;
            if (gm::air::unwrap_bitcode(entry.bitcode_ptr, entry.bitcode_size, rawBc, rawSize, airErr)) {
                gm::air::AirModule mod;
                if (gm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) &&
                    gm::air::parse_air_metadata(mod, airErr)) {
                    const std::string base = gm::air::extract_itanium_base_name(entry.name);
                    for (const auto &ep : mod.entries) {
                        if (ep.func_name == entry.name ||
                            (!base.empty() && gm::air::extract_itanium_base_name(ep.func_name) == base)) {
                            if (ep.func_name == entry.name) grid = mpp_grid(mod, ep);
                            resources = gm::native::mtl::compute_resources(mod, ep);
                            wg[0] = ep.reqd_workgroup_size[0];
                            wg[1] = ep.reqd_workgroup_size[1];
                            wg[2] = ep.reqd_workgroup_size[2];
                            maxTG = ep.max_total_threads_per_threadgroup;
                            reqSimd32 = ep.requires_simdgroup_32 ? YES : NO;
                            if (fnType == 0) {
                                fnType = gm::native::mtl::air_stage_to_mtl_type(ep.stage);
                            }
                            break;
                        }
                    }
                }
            }

            NSString *nsName = [NSString stringWithUTF8String:entry.name.c_str()];
            if (!nsName) {
                continue;
            }
            GarnetNativeFunction *fn =
                [[GarnetNativeFunction alloc] initWithCore:core
                                                    device:device
                                                      name:nsName
                                                 entryName:nsName
                                              functionType:fnType
                                               bitcodeData:bcCopy
                                               reqdWGSize0:wg[0]
                                               reqdWGSize1:wg[1]
                                               reqdWGSize2:wg[2]
                                      maxTotalThreadsPerTG:maxTG
                                       requiresSimdgroup32:reqSimd32];
            fn.gmComputeResources = resources;
            fn.gmMatmulGrid = grid;
            registerFunc(fn, entry.name);
        }
    } else {
        const uint8_t *rawBc = nullptr;
        size_t rawSize = 0u;
        std::string err;
        if (!gm::air::unwrap_bitcode(bytes, size, rawBc, rawSize, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"unwrap_bitcode failed: %s", err.c_str()]);
            }
            return nil;
        }
        gm::air::AirModule mod;
        if (!gm::air::parse_air_bitcode(rawBc, rawSize, mod, err) ||
            !gm::air::parse_air_metadata(mod, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"AIR parse failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &ep : mod.entries) {
            NSString *nsEntry = [NSString stringWithUTF8String:ep.func_name.c_str()];
            if (!nsEntry) {
                continue;
            }
            GarnetNativeFunction *fn =
                [[GarnetNativeFunction alloc] initWithCore:core
                                                    device:device
                                                      name:nsEntry
                                                 entryName:nsEntry
                                              functionType:gm::native::mtl::air_stage_to_mtl_type(ep.stage)
                                               bitcodeData:backing
                                               reqdWGSize0:ep.reqd_workgroup_size[0]
                                               reqdWGSize1:ep.reqd_workgroup_size[1]
                                               reqdWGSize2:ep.reqd_workgroup_size[2]
                                      maxTotalThreadsPerTG:ep.max_total_threads_per_threadgroup
                                       requiresSimdgroup32:ep.requires_simdgroup_32 ? YES : NO];
            fn.gmComputeResources = gm::native::mtl::compute_resources(mod, ep);
            fn.gmMatmulGrid = mpp_grid(mod, ep);
            registerFunc(fn, ep.func_name);
        }
    }

    if (_functionNames.count == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"library contains no AIR functions with bitcode");
        }
        return nil;
    }
    return self;
}

- (NSArray<NSString *> *)functionNames {
    return [_functionNames copy];
}

- (nullable id)newFunctionWithName:(NSString *)functionName {
    if (!functionName || functionName.length == 0) {
        return nil;
    }
    GarnetNativeFunction *fn = _exactFunctions[functionName];
    if (!fn) {
        fn = _aliasFunctions[functionName];
    }
    return fn;
}

- (NSData *)gmBitcodeData { return _backingData ?: [NSData data]; }
- (NSInteger)gmLibraryType { return _libraryType; }
- (nullable NSString *)gmInstallName { return _installName; }
- (void)gmSetLibraryType:(NSInteger)type { _libraryType = type; }
- (void)gmSetInstallName:(nullable NSString *)installName { _installName = [installName copy]; }

@end

/* -------------------------------------------------------------------------
 * GarnetNativeComputePipelineState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeComputePipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeFunction *_function;
    NSArray<GarnetNativeFunction *> *_linkedFunctions;
    std::vector<std::string> _linkedFunctionNames;
    std::vector<gm::native::NativeExternalLinkedTarget> _externalLinkedTargets;
    gm::native::NativeCompiledKernel _defaultKernel;
    std::mutex _cacheMutex;
    std::unordered_map<gm::native::mtl::PipelineVariantKey,
                       gm::native::NativeCompiledKernel,
                       gm::native::mtl::PipelineVariantKeyHash> _variants;
    std::unordered_map<std::string, gm::native::NativeCompiledKernel> _wmmaVariants;
    NSUInteger _maxTotalThreads;
    NSUInteger _threadExecutionWidth;
    NSUInteger _staticTGMemLen;
    BOOL _supportIcb;
    uint32_t _defaultLocal[3];
    uint32_t _icbPsoId;
    uint64_t _icbMirrorVA;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
supportIndirectCommandBuffers:NO
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
      supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
              linkedFunctions:nil
supportIndirectCommandBuffers:supportIcb
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core)
                       device:device
                     function:function
              linkedFunctions:linkedFunctions
        externalLinkedTargets:nullptr
supportIndirectCommandBuffers:supportIcb
                        error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                      linkedFunctions:(nullable NSArray<id> *)linkedFunctions
              externalLinkedTargets:(const std::vector<gm::native::NativeExternalLinkedTarget> * _Nullable)externalTargets
        supportIndirectCommandBuffers:(BOOL)supportIcb
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !function || ![function isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction must be a valid GarnetNativeFunction");
        }
        return nil;
    }
    if (function.functionType != MTLFunctionTypeKernel) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction is not a compute kernel");
        }
        return nil;
    }

    std::vector<std::string> pubNames;
    NSMutableArray<GarnetNativeFunction *> *validatedLinked = [NSMutableArray array];
    NSData *entryBC = [function gmBitcodeData];
    for (id lfObj in linkedFunctions) {
        if (![lfObj isKindOfClass:[GarnetNativeFunction class]] ||
            [(GarnetNativeFunction *)lfObj device] != device) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"linked function must belong to this GarnetDevice");
            }
            return nil;
        }
        auto *lfn = static_cast<GarnetNativeFunction *>(lfObj);
        NSData *lbc = [lfn gmBitcodeData];
        if (!entryBC || !lbc || ![lbc isEqualToData:entryBC]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    1, @"UNSUPPORTED: cross-library linkedFunctions require same MTLLibrary");
            }
            return nil;
        }
        NSString *ename = [lfn gmEntryName];
        if (!ename || ename.length == 0) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(5, @"linked function missing entry name");
            }
            return nil;
        }
        pubNames.emplace_back(ename.UTF8String);
        [validatedLinked addObject:lfn];
    }
    std::string lerr;
    if (!pubNames.empty() &&
        !gm::native::vft::collect_linked_function_names(pubNames, {}, _linkedFunctionNames, lerr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @(lerr.c_str()));
        }
        return nil;
    }
    _linkedFunctions = [validatedLinked copy];
    if (externalTargets) {
        _externalLinkedTargets = *externalTargets;
    }

    _core = std::move(core);
    _device = device;
    _function = function;
    _supportIcb = supportIcb ? YES : NO;
    _icbPsoId = UINT32_MAX;
    _icbMirrorVA = 0ull;

    uint32_t reqd[3] = {0u, 0u, 0u};
    uint32_t defLocal[3] = {64u, 1u, 1u};
    [function gmCopyReqdWGSize:reqd];
    gm::native::mtl::choose_default_local_size(reqd, defLocal);
    _defaultLocal[0] = defLocal[0];
    _defaultLocal[1] = defLocal[1];
    _defaultLocal[2] = defLocal[2];

    if (![self gmGetKernelForLocalSize:defLocal
                               partial:NO
                             outKernel:_defaultKernel
                                 error:error]) {
        return nil;
    }

    const uint32_t fnMaxTG = [function gmMaxTotalThreadsPerTG];
    _maxTotalThreads = (fnMaxTG > 0u && fnMaxTG <= gm::native::mtl::kMaxThreadsPerTG)
                           ? fnMaxTG
                           : gm::native::mtl::kMaxThreadsPerTG;
    _threadExecutionWidth = _defaultKernel.wave_size ? _defaultKernel.wave_size : 64u;
    _staticTGMemLen = _defaultKernel.lds_bytes;
    _label = [function.name copy];
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
        supportIndirectCommandBuffers:(BOOL)supportIcb
                       archivePayload:(const gm::native::ba::ArchiveComputePayload &)payload
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !function || ![function isKindOfClass:[GarnetNativeFunction class]] ||
        function.functionType != MTLFunctionTypeKernel || payload.code_dwords.empty()) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid compute archive payload or function");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _function = function;
    _supportIcb = supportIcb ? YES : NO;
    _icbPsoId = UINT32_MAX;
    _icbMirrorVA = 0ull;
    _defaultLocal[0] = payload.local_size[0] ? payload.local_size[0] : 64u;
    _defaultLocal[1] = payload.local_size[1] ? payload.local_size[1] : 1u;
    _defaultLocal[2] = payload.local_size[2] ? payload.local_size[2] : 1u;

    gm::native::NativeShaderUploadDesc up{};
    up.name = payload.entry_name.empty() ? std::string(function.name.UTF8String ?: "") : payload.entry_name;
    up.code = payload.code_dwords.data();
    up.code_dwords = payload.code_dwords.size();
    up.exec_size_bytes = payload.exec_size_bytes;
    up.wave_size = payload.wave_size ? payload.wave_size : 64u;
    up.num_vgprs = std::max<uint32_t>(payload.shader_config.num_vgprs, 1u);
    up.num_sgprs = payload.shader_config.num_sgprs;
    up.num_shared_vgprs = payload.shader_config.num_shared_vgprs;
    up.spilled_vgprs = payload.shader_config.spilled_vgprs;
    up.spilled_sgprs = payload.shader_config.spilled_sgprs;
    up.float_mode = payload.shader_config.float_mode;
    up.lds_bytes = payload.shader_config.lds_size;
    up.scratch_bytes_per_wave = payload.shader_config.scratch_bytes_per_wave;
    up.wgp_mode = (payload.shader_config.flags & 1u) != 0u;
    up.num_user_sgprs = payload.num_user_sgprs ? payload.num_user_sgprs : 4u;
    up.inline_buffer_mask = payload.inline_buffer_mask;
    up.uses_tg_size_sgpr = (payload.flags & 1u) != 0u;
    up.uses_simdgroup_32 = (payload.flags & 2u) != 0u;
    up.uses_grid_tiles = (payload.flags & 4u) != 0u;

    std::string uerr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        if (!_core->runner->upload_compiled_shader(up, _defaultKernel, uerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"archive compute ISA upload failed: %s", uerr.c_str()]);
            }
            return nil;
        }
    }
    const gm::native::mtl::PipelineVariantKey defKey{
        _defaultLocal[0], _defaultLocal[1], _defaultLocal[2], (payload.flags & 16u) != 0u,
    };
    _variants.emplace(defKey, _defaultKernel);

    const uint32_t fnMaxTG = [function gmMaxTotalThreadsPerTG];
    _maxTotalThreads = (fnMaxTG > 0u && fnMaxTG <= gm::native::mtl::kMaxThreadsPerTG)
                           ? fnMaxTG
                           : gm::native::mtl::kMaxThreadsPerTG;
    _threadExecutionWidth = _defaultKernel.wave_size ? _defaultKernel.wave_size : 64u;
    _staticTGMemLen = _defaultKernel.lds_bytes;
    _label = [function.name copy];
    return self;
}

- (uint64_t)gmEnsureIcbMirrorGpuVA {
    if (!_supportIcb || !_core) return 0ull;
    if (!_function) return 0ull;
    const auto &resources = _function.gmComputeResources;
    if (!resources.icbStageTableSupported()) {
        /* ICB stage table publishes only 448 bytes per 512-byte slot: buffer VAs,
         * grid/workgroup counts, and runtime local size. Images, samplers, tensors,
         * argument buffers, and buffer-length queries (+512) are rejected fail-closed. */
        return 0ull;
    }
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    if (_icbMirrorVA != 0ull) return _icbMirrorVA;
    if (!_core->runner || !_core->runner->is_initialized()) return 0ull;
    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
    if (_core->icbPsoTableBO.gpu_va == 0ull) {
        gm::native::NativeBuffer bo{};
        std::string err;
        const uint64_t bytes = static_cast<uint64_t>(gm::native::kNativeIcbMaxPsoCount) *
                               sizeof(gm::native::NativeIcbComputePsoMirror);
        if (!_core->runner->alloc_buffer(bytes, false, bo, err) || !bo.cpu) return 0ull;
        std::memset(bo.cpu, 0, static_cast<size_t>(bytes));
        _core->icbPsoTableBO = bo;
    }
    NSData *bc = [_function gmBitcodeData];
    NSString *entry = [_function gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) return 0ull;
    gm::native::NativeCompiledKernel icbKernel;
    std::string icbErr;
    const auto &fcs = [_function gmFuncConstants];
    if (!_core->runner->compile_air_bitcode_fc(
            static_cast<const uint8_t *>(bc.bytes),
            static_cast<size_t>(bc.length),
            std::string(entry.UTF8String),
            nullptr, false, fcs, icbKernel, icbErr,
            /*dynamic_workgroup_size=*/true)) {
        return 0ull;
    }
    if (_core->icbPsoCount >= gm::native::kNativeIcbMaxPsoCount) return 0ull;
    const uint32_t id = _core->icbPsoCount++;
    gm::native::NativeIcbComputePsoMirror mirror{};
    mirror.code_va = icbKernel.code_va;
    mirror.rsrc1 = icbKernel.rsrc1;
    mirror.rsrc2 = icbKernel.rsrc2;
    mirror.rsrc3 = icbKernel.rsrc3;
    mirror.compute_resource_limits = 0u; /* Derived dynamically per slot by expander. */
    mirror.wave_size = icbKernel.wave_size ? icbKernel.wave_size : 64u;
    mirror.num_user_sgprs =
        icbKernel.num_user_sgprs ? icbKernel.num_user_sgprs : 4u;
    const uint32_t static_lds_blocks = (icbKernel.rsrc2 >> 15u) & 0x1FFu;
    if (static_lds_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS) return 0ull;
    mirror.inline_buffer_mask = icbKernel.inline_buffer_mask;
    mirror.max_lds_bytes = (GM_NATIVE_GFX12_MAX_LDS_BLOCKS - static_lds_blocks) * 512u;
    mirror.default_threads[0] = _defaultLocal[0] ? _defaultLocal[0] : 64u;
    mirror.default_threads[1] = _defaultLocal[1] ? _defaultLocal[1] : 1u;
    mirror.default_threads[2] = _defaultLocal[2] ? _defaultLocal[2] : 1u;
    mirror.flags = gm::native::NATIVE_ICB_PSO_FLAG_VALID;
    mirror.elf_e_flags = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    mirror.reserved0 = id;
    auto *dst = static_cast<uint8_t *>(_core->icbPsoTableBO.cpu) +
                static_cast<uint64_t>(id) * sizeof(mirror);
    std::memcpy(dst, &mirror, sizeof(mirror));
    std::atomic_thread_fence(std::memory_order_release);
    _icbPsoId = id;
    _icbMirrorVA = _core->icbPsoTableBO.gpu_va +
                   static_cast<uint64_t>(id) * sizeof(mirror);
    if (icbKernel.scratch_bytes_per_wave > _core->icbMaxScratchBytesPerWave) {
        _core->icbMaxScratchBytesPerWave = icbKernel.scratch_bytes_per_wave;
    }
    return _icbMirrorVA;
}

- (uint32_t)gmIcbPsoId {
    return _icbPsoId;
}

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error {
    const gm::native::mtl::PipelineVariantKey key{
        localSize[0], localSize[1], localSize[2], partial ? true : false,
    };

    /* Lock order: _cacheMutex -> _core->runnerMutex. */
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _variants.find(key);
    if (it != _variants.end()) {
        outKernel = it->second;
        return YES;
    }

    NSData *bc = [_function gmBitcodeData];
    NSString *entry = [_function gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(3, @"function missing AIR bitcode");
        }
        return NO;
    }

    gm::native::NativeCompiledKernel compiled;
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        const uint32_t ls[3] = {localSize[0], localSize[1], localSize[2]};
        const auto &fcs = [_function gmFuncConstants];
        const bool isWs = gm::native::mtl::is_current_process_window_server();
        const bool rtSidecar =
            gm::native::rt::native_rt_curves_ready(isWs, std::getenv("GARNET_RT_CURVES"), true) ||
            gm::native::rt::native_rt_motion_ready(isWs, std::getenv("GARNET_RT_MOTION"), true);
        if (!_core->runner->compile_air_bitcode_fc(
                static_cast<const uint8_t *>(bc.bytes),
                static_cast<size_t>(bc.length),
                std::string(entry.UTF8String),
                ls,
                partial ? true : false,
                fcs,
                compiled,
                err,
                false,
                nullptr,
                nullptr,
                _linkedFunctionNames.empty() ? nullptr : &_linkedFunctionNames,
                _externalLinkedTargets.empty() ? nullptr : &_externalLinkedTargets,
                rtSidecar)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"AIR->NIR->ACO compile failed: %s", err.c_str()]);
            }
            return NO;
        }
    }

    _variants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (BOOL)gmGetMlxWmmaKernelWithDesc:(const gm::native::NativeMlxWmmaCompileDesc &)desc
                         outKernel:(gm::native::NativeCompiledKernel &)outKernel
                             error:(NSError * _Nullable * _Nullable)error {
    std::string key = desc.name + "|" + std::to_string(desc.dtype_tag) +
                      (desc.trans_a ? "T" : "N") + (desc.trans_b ? "T" : "N") +
                      (desc.aligned_64x64x32 ? "A" : "G") + (desc.tile_128x128 ? "W" : "S") +
                      (desc.output_fp32 ? "F32" : "F16");
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _wmmaVariants.find(key);
    if (it != _wmmaVariants.end()) {
        outKernel = it->second;
        return YES;
    }

    gm::native::NativeCompiledKernel compiled;
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->compile_mlx_gemm_wmma_kernel(desc, compiled, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"MLX WMMA compile failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    _wmmaVariants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (GarnetNativeFunction *)gmFunction {
    return _function;
}

- (nullable id)functionHandleWithFunction:(id)function {
    if (![function isKindOfClass:[GarnetNativeFunction class]]) {
        return nil;
    }
    auto *fn = static_cast<GarnetNativeFunction *>(function);
    NSString *wantEntry = [fn gmEntryName];
    if (!wantEntry || wantEntry.length == 0) {
        return nil;
    }
    const std::string want(wantEntry.UTF8String);
    for (uint32_t i = 0u; i < static_cast<uint32_t>(_linkedFunctionNames.size()); ++i) {
        if (_linkedFunctionNames[i] == want) {
            return [[GarnetNativeFunctionHandle alloc] initWithDevice:_device
                                                                 name:fn.name ?: wantEntry
                                                         functionType:fn.functionType
                                                          targetIndex:i
                                                           ownerToken:(__bridge const void *)self];
        }
    }
    return nil;
}

- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(functionCount)]) {
        return nil;
    }
    const NSUInteger cnt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
        descriptor, @selector(functionCount));
    return [[GarnetNativeVisibleFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(_linkedFunctionNames.size())
          ownerToken:(__bridge const void *)self
               error:nil];
}

- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(functionCount)]) {
        return nil;
    }
    const NSUInteger cnt = ((NSUInteger (*)(id, SEL))objc_msgSend)(
        descriptor, @selector(functionCount));
    return [[GarnetNativeIntersectionFunctionTable alloc]
        initWithCore:_core
              device:_device
       functionCount:cnt
         targetCount:static_cast<uint32_t>(_linkedFunctionNames.size())
          ownerToken:(__bridge const void *)self
               error:nil];
}

- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch {
    outMatch = {};
    if (!_function) return NO;
    std::string fnName = [_function gmEntryName].UTF8String ?: "";
    const std::string base = gm::air::extract_itanium_base_name(fnName);
    if (!base.empty()) fnName = base;

    gm::native::NativeWmmaFcFlags fcFlags{};
    const auto &fcs = [_function gmFuncConstants];
    if (!fcs.empty()) {
        fcFlags.has_explicit_fcs = true;
        for (const auto &fc : fcs) {
            bool bval = false;
            if (fc.size > 0u) bval = (fc.data[0] != 0u);
            if (fc.index == 10u) fcFlags.has_batch = bval;
            if (fc.index == 100u) fcFlags.use_out_source = bval;
            if (fc.index == 110u) fcFlags.do_axpby = bval;
        }
    }
    /* Slot mask is verified dynamically against encoder bindings during dispatch. */
    gm::native::NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    return gm::native::native_ai_wmma_match_mlx(fnName, fcFlags, slots, outMatch) ? YES : NO;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return _maxTotalThreads;
}

- (NSUInteger)threadExecutionWidth {
    return _threadExecutionWidth;
}

- (NSUInteger)staticThreadgroupMemoryLength {
    return _staticTGMemLen;
}

- (BOOL)supportIndirectCommandBuffers {
    return _supportIcb;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeCommandQueue
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    dispatch_queue_t _execQueue;
    NSUInteger _maxCount;
    std::mutex _seqMutex;
    uint64_t _lastComputeSeq;
    uint64_t _lastSdmaSeq;
    gm::native::CommitAndHoldBatcher _holdBatcher;
    std::unordered_map<uint64_t, GarnetNativeCommandBuffer *> _heldCBs;
    uint64_t _nextHoldCbId;
    dispatch_source_t _holdTimer;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
       maxCommandBufferCount:(NSUInteger)maxCount {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _maxCount = maxCount;
    _lastComputeSeq = 0ull;
    _lastSdmaSeq = 0ull;
    _nextHoldCbId = 1ull;
    _holdTimer = nil;
    _residencySets = [NSMutableSet set];
    _execQueue = dispatch_queue_create("org.garnet.metal.native.queue", DISPATCH_QUEUE_SERIAL);
    return self;
}

- (void)gmFlushHeldLocked {
    if (_holdTimer) {
        dispatch_source_cancel(_holdTimer);
        _holdTimer = nil;
    }
    const std::vector<uint64_t> ids = _holdBatcher.flush_all();
    if (ids.empty()) {
        return;
    }
    dispatch_queue_t execQ = _execQueue;
    for (uint64_t id : ids) {
        auto it = _heldCBs.find(id);
        if (it != _heldCBs.end()) {
            GarnetNativeCommandBuffer *cb = it->second;
            _heldCBs.erase(it);
            [cb gmSetHoldId:0ull];
            if (execQ) {
                [cb gmEnqueueOnExecQueue:execQ];
            }
        }
    }
    _heldCBs.clear();
}

- (void)dealloc {
    /* Pass _execQueue directly under _seqMutex so ARC never resurrects dying self. */
    std::lock_guard<std::mutex> lock(_seqMutex);
    [self gmFlushHeldLocked];
}

- (BOOL)gmTryHoldCommandBuffer:(GarnetNativeCommandBuffer *)cb
                         input:(const gm::native::CommitAndHoldInput &)input {
    if (!cb) {
        return NO;
    }
    const uint64_t nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    std::lock_guard<std::mutex> lock(_seqMutex);
    const uint64_t cbId = _nextHoldCbId++;
    if (!_holdBatcher.try_hold(cbId, input, nowNs)) {
        return NO;
    }
    _heldCBs[cbId] = cb;
    [cb gmSetHoldId:cbId];
    if (!_holdTimer) {
        dispatch_source_t timer =
            dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _execQueue);
        if (timer) {
            __weak GarnetNativeCommandQueue *weakSelf = self;
            dispatch_source_set_timer(
                timer,
                dispatch_time(DISPATCH_TIME_NOW,
                              static_cast<int64_t>(gm::native::kHeldCbFlushTimeoutNs)),
                DISPATCH_TIME_FOREVER,
                0ull);
            dispatch_source_set_event_handler(timer, ^{
                GarnetNativeCommandQueue *strongQ = weakSelf;
                if (strongQ) {
                    [strongQ gmFlushHeldCommandBuffers];
                }
            });
            _holdTimer = timer;
            dispatch_resume(timer);
        }
    }
    return YES;
}

- (void)gmFlushHeldCommandBuffers {
    [self gmFlushAndEnqueueImmediate:nil];
}

- (void)gmFlushAndEnqueueImmediate:(nullable GarnetNativeCommandBuffer *)cb {
    /* Hold _seqMutex across flush + enqueue (lock order: _seqMutex -> _stateMutex;
     * dispatch_async to serial _execQueue is non-blocking) so concurrent commits
     * can never interleave ahead of flushed held CBs. */
    std::lock_guard<std::mutex> lock(_seqMutex);
    [self gmFlushHeldLocked];
    if (cb && _execQueue) {
        [cb gmEnqueueOnExecQueue:_execQueue];
    }
}

- (void)gmFlushHeldIfContains:(uint64_t)cbId {
    if (cbId != 0ull &&
        gm::native::commit_and_hold_should_flush_on_query(_holdBatcher.is_held(cbId))) {
        [self gmFlushHeldCommandBuffers];
    }
}

- (nullable id)commandBuffer {
    if (!_core) {
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    return [[GarnetNativeCommandBuffer alloc] initWithCore:_core device:dev queue:self];
}

- (nullable id)commandBufferWithUnretainedReferences {
    /* Retain safely under ARC to avoid dangling GPU references. */
    return [self commandBuffer];
}

- (dispatch_queue_t)gmExecQueue {
    return _execQueue;
}

- (uint64_t)gmLastComputeSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastComputeSeq;
}

- (void)gmSetLastComputeSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastComputeSeq = seq;
}

- (uint64_t)gmLastSdmaSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastSdmaSeq;
}

- (void)gmSetLastSdmaSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastSdmaSeq = seq;
}

- (void)addResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, true);
}

- (void)addResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, true);
}

- (void)removeResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, false);
}

- (void)removeResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, false);
}

- (NSArray<GarnetNativeResidencySet *> *)gmResidencySetsSnapshot {
    @synchronized (_residencySets) {
        return _residencySets.allObjects;
    }
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeCommandBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _stateMutex;
    std::condition_variable _stateCV;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSError *_encodeError;
    BOOL _committed;
    uint64_t _holdCbId;
    BOOL _retirementUnconfirmed;
    BOOL _scheduled;
    BOOL _completed;
    __weak id _activeEncoder;
    std::vector<gm::native::mtl::ExecBatch> _batches;
    std::vector<gm::native::mtl::PendingDrawable> _pendingDrawables;
    std::vector<gm::native::NativeBuffer> _transientBuffers;
    std::vector<uint64_t> _transientSliceTickets;
    uint64_t _stagingSubmitGen;
    std::vector<id> _inFlightRetainedObjects;
    std::vector<void (^)(id)> _completedHandlers;
    uint32_t _wmmaDispatchCount;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                       queue:(GarnetNativeCommandQueue *)queue {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _commandQueue = queue;
    _status = MTLCommandBufferStatusNotEnqueued;
    _stagingSubmitGen = 0ull;
    return self;
}

- (void)dealloc {
    [self gmReleaseTransientBuffers];
}

- (void)gmReleaseTransientBuffers {
    std::vector<gm::native::NativeBuffer> toFree;
    std::vector<uint64_t> sliceTickets;
    uint64_t stagingGen = 0ull;
    std::vector<id> retained;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        toFree.swap(_transientBuffers);
        sliceTickets.swap(_transientSliceTickets);
        stagingGen = _stagingSubmitGen;
        _stagingSubmitGen = 0ull;
        retained.swap(_inFlightRetainedObjects);
    }
    if (_core && (stagingGen != 0ull || !sliceTickets.empty())) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (stagingGen != 0ull) {
            gm::native::mtl::retire_staging_gen_locked(*_core, stagingGen);
        } else {
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.cancel_uncommitted(tid);
            }
            (void)_core->stagingRing.reclaim(_core->retiredStagingGen);
        }
    }
    if (!toFree.empty() && _core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            for (auto &bo : toFree) {
                _core->runner->free_buffer(bo);
            }
        }
    }
    /* Drop retained ObjC resource/BO/drawable/event references only after GPU completion. */
    retained.clear();
}

- (void)gmSetHoldId:(uint64_t)cbId {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _holdCbId = cbId;
}

- (void)gmFlushIfHeld {
    uint64_t holdId = 0ull;
    GarnetNativeCommandQueue *queue = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        holdId = _holdCbId;
    }
    if (holdId != 0ull) {
        queue = self.commandQueue;
        if (queue) {
            [queue gmFlushHeldIfContains:holdId];
        }
    }
}

- (MTLCommandBufferStatus)status {
    [self gmFlushIfHeld];
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _status;
}

- (nullable NSError *)error {
    [self gmFlushIfHeld];
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _error;
}

- (void)enqueue {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (nullable id)computeCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeComputeCommandEncoder *enc =
        [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)computeCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    NSError *sampleErr = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            descriptor, dev, startSamples, endSamples, &sampleErr)) {
        [self gmRecordEncodeError:sampleErr ?: gm::native::mtl::make_native_objc_error(
            5, @"invalid compute pass sampleBufferAttachments")];
        return nil;
    }
    GarnetNativeComputeCommandEncoder *enc =
        [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to allocate compute command encoder")];
        return nil;
    }
    [enc gmSetEndSampleTimestamps:std::move(endSamples)];
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
        }
        return nil;
    }
    for (const auto &s : startSamples) {
        [self gmAppendSampleTimestampLocked:s.sampleBuffer
                                sampleIndex:s.sampleIndex
                                   dstGpuVA:s.dstGpuVA
                                      invL2:NO];
    }
    _activeEncoder = enc;
    return enc;
}

- (nullable id)blitCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeBlitCommandEncoder *enc =
        [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)blitCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    std::vector<gm::native::mtl::PassSampleRequest> startSamples;
    std::vector<gm::native::mtl::PassSampleRequest> endSamples;
    NSError *sampleErr = nil;
    if (!gm::native::mtl::extract_pass_sample_attachments(
            descriptor, dev, startSamples, endSamples, &sampleErr)) {
        [self gmRecordEncodeError:sampleErr ?: gm::native::mtl::make_native_objc_error(
            5, @"invalid blit pass sampleBufferAttachments")];
        return nil;
    }
    GarnetNativeBlitCommandEncoder *enc =
        [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to allocate blit command encoder")];
        return nil;
    }
    [enc gmSetEndSampleTimestamps:std::move(endSamples)];
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
        }
        return nil;
    }
    for (const auto &s : startSamples) {
        [self gmAppendSampleTimestampLocked:s.sampleBuffer
                                sampleIndex:s.sampleIndex
                                   dstGpuVA:s.dstGpuVA
                                      invL2:NO];
    }
    _activeEncoder = enc;
    return enc;
}

- (nullable id)renderCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed || _activeEncoder != nil) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
            return nil;
        }
        dev = self.device;
        if (!dev) {
            return nil;
        }
    }
    NSError *encErr = nil;
    GarnetNativeRenderCommandEncoder *enc =
        [[GarnetNativeRenderCommandEncoder alloc] initWithCommandBuffer:self
                                                                 device:dev
                                                             descriptor:descriptor
                                                                  error:&encErr];
    if (!enc) {
        [self gmRecordEncodeError:encErr ?: gm::native::mtl::make_native_objc_error(
            5, @"failed to create render command encoder")];
        return nil;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    _activeEncoder = enc;
    return enc;
}

- (nullable id)accelerationStructureCommandEncoder {
    GarnetDevice *dev = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed || _activeEncoder != nil) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
            return nil;
        }
        dev = self.device;
        if (!dev) {
            return nil;
        }
    }
    GarnetNativeAccelerationStructureCommandEncoder *enc =
        [[GarnetNativeAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:self
                                                                                device:dev];
    if (!enc) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"failed to create acceleration structure command encoder")];
        return nil;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    _activeEncoder = enc;
    return enc;
}

- (void)presentDrawable:(id)drawable {
    [self presentDrawable:drawable atTime:0.0];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) {
        return;
    }
    [self gmFlushIfHeld];
    [self gmAppendPendingDrawable:drawable atTime:presentationTime];
}

- (void)encodeSignalEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeSignalEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeSignalEvent called on committed command buffer"
                              : @"encodeSignalEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeWaitForEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeWaitForEvent called on committed command buffer"
                              : @"encodeWaitForEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSignalFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendWaitFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSampleTimestampLocked:(id)sampleBuffer
                          sampleIndex:(NSUInteger)sampleIndex
                             dstGpuVA:(uint64_t)dstGpuVA
                                invL2:(BOOL)invL2 {
    /* Caller holds _stateMutex. */
    if (_committed || !sampleBuffer ||
        ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        dstGpuVA == 0ull) {
        return;
    }
    _inFlightRetainedObjects.push_back(sampleBuffer);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SampleTimestamp;
    batch.counterBuffer = static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    batch.sampleIndex = sampleIndex;
    batch.tsDstGpuVA = dstGpuVA;
    batch.tsInvL2 = (invL2 ? true : false);
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSampleTimestamp:(id)sampleBuffer
                    sampleIndex:(NSUInteger)sampleIndex
                       dstGpuVA:(uint64_t)dstGpuVA
                          invL2:(BOOL)invL2 {
    std::lock_guard<std::mutex> lock(_stateMutex);
    [self gmAppendSampleTimestampLocked:sampleBuffer
                            sampleIndex:sampleIndex
                               dstGpuVA:dstGpuVA
                                  invL2:invL2];
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block {
    if (!block) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::External;
    batch.externalBlock = [block copy];
    _batches.push_back(std::move(batch));
}

- (void)gmAppendPendingDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _pendingDrawables.push_back({drawable, presentationTime});
}

- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                           error:(NSError * _Nullable * _Nullable)error {
    outVA = 0ull;
    if (!bytes || length == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"setBytes staging requires non-empty bytes");
        }
        return NO;
    }
    if (!_core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return NO;
    }

    /* Fast-path: sub-allocate a 256B-aligned slice from the bounded staging ring,
     * reclaimed strictly after this CB's retire_seq completes on GPU. */
    if (length <= gm::native::mtl::kStagingRingMaxSliceBytes) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (gm::native::mtl::ensure_staging_ring(*_core)) {
            gm::native::NativeStagingRing::Slice slice{};
            if (_core->stagingRing.try_alloc(length, _core->retiredStagingGen, slice)) {
                auto *dst = static_cast<uint8_t *>(_core->stagingRingBO.cpu) + slice.offset;
                std::memcpy(dst, bytes, static_cast<size_t>(length));
                __atomic_thread_fence(__ATOMIC_RELEASE);
                outVA = _core->stagingRingBO.gpu_va + slice.offset;
                std::lock_guard<std::mutex> lock(_stateMutex);
                _transientSliceTickets.push_back(slice.ticket_id);
                return YES;
            }
        }
    }

    /* Overflow fallback: standalone BO retained until gmFinishWithError: after GPU completion. */
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->alloc_buffer(length, false, bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"setBytes staging alloc failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    if (!bo.cpu) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(bo);
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"setBytes staging buffer not mapped");
        }
        return NO;
    }
    std::memcpy(bo.cpu, bytes, static_cast<size_t>(length));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    outVA = bo.gpu_va;

    std::lock_guard<std::mutex> lock(_stateMutex);
    _transientBuffers.push_back(bo);
    return YES;
}

- (BOOL)gmRetainResidencySnapshot:(NSArray *)snapshot {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed) return NO;
    _inFlightRetainedObjects.push_back(snapshot);
    return YES;
}

- (void)gmRecordEncodeError:(NSError *)error {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_encodeError) {
        _encodeError = error;
    }
}

- (void)gmRetainInFlight:(id)obj {
    if (!obj) return;
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_committed) {
        _inFlightRetainedObjects.push_back(obj);
    }
}

- (void)gmAppendComputeBarrier {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute) return;
    _batches.emplace_back().kind = gm::native::mtl::ExecBatchKind::ComputeBarrier;
}

- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    const bool split =
        _batches.empty() ||
        _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute ||
        gm::native::mtl::batch_has_same_bo_diff_offset(_batches.back().dispatchBindings,
                                                       item.bindingRefs);
    if (split) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::Compute;
        _batches.push_back(std::move(batch));
    }
    auto &batch = _batches.back();
    batch.dispatchBindings.push_back(item.bindingRefs);
    batch.dispatches.push_back(std::move(item));
}

- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitCopy) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitCopy;
        _batches.push_back(std::move(batch));
    }
    _batches.back().copies.push_back(std::move(item));
}

- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitFill) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitFill;
        _batches.push_back(std::move(batch));
    }
    _batches.back().fills.push_back(std::move(item));
}

- (BOOL)gmIsEncoderActive:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return (_activeEncoder == encoder);
}

- (void)gmEndActiveEncoder:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_activeEncoder == encoder) {
        _activeEncoder = nil;
    }
}

- (void)gmAppendPrebuiltKernelDispatch:(const gm::native::NativeCompiledKernel &)kernel
                                 local:(const uint32_t *)local
                                groups:(const uint32_t *)groups
                             bufferVAs:(const std::vector<uint64_t> &)bufferVAs
                           bindingRefs:(const std::vector<gm::native::mtl::BindingRef> &)refs
                       retainedBuffers:(const std::vector<GarnetNativeBuffer *> &)retained
                              usedWmma:(BOOL)usedWmma {
    gm::native::mtl::ComputeDispatchItem item;
    item.hasPrebuiltKernel = true;
    item.prebuiltKernel = kernel;
    item.local[0] = local[0];
    item.local[1] = local[1];
    item.local[2] = local[2];
    item.groups[0] = groups[0];
    item.groups[1] = groups[1];
    item.groups[2] = groups[2];
    item.bufferVAs = bufferVAs;
    item.bindingRefs = refs;
    item.retainedBuffers = retained;
    if (usedWmma) {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _wmmaDispatchCount += 1u;
    }
    [self gmAppendComputeDispatch:std::move(item)];
}

- (uint32_t)gmWmmaDispatchCount {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _wmmaDispatchCount;
}

- (void)gmMarkRetirementUnconfirmed {
    _retirementUnconfirmed = YES;
}

- (void)gmFinishWithError:(nullable NSError *)err {
    std::vector<void (^)(id)> handlers;
    std::vector<gm::native::mtl::PendingDrawable> drawables;
    std::vector<gm::native::mtl::ExecBatch> leftover;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _error = err;
        _status = err ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
        _scheduled = YES;
        leftover.swap(_batches);
        drawables.swap(_pendingDrawables);
    }

    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (const auto &b : leftover) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent && b.event) {
                [b.event gmPoisonWithReason:reason];
            } else if (b.kind == gm::native::mtl::ExecBatchKind::SignalFence && b.fence) {
                [b.fence gmPoisonWithReason:reason];
            }
        }
    }

    /* Present drawables (including IOSurface sync + presentedHandlers) strictly AFTER
     * GPU completion and BEFORE releasing retained resources or waking waitUntilCompleted
     * so callers see synced IOSurface bytes and presented state (M5 render invariant). */
    if (!err) {
        for (const auto &pd : drawables) {
            if (!pd.drawable) continue;
            if ([pd.drawable isKindOfClass:[GarnetNativeDrawable class]]) {
                GarnetNativeDrawable *gd = static_cast<GarnetNativeDrawable *>(pd.drawable);
                [gd gmCompletePresentAtTime:(pd.presentTime > 0.0) ? pd.presentTime : CACurrentMediaTime()];
            } else if ([pd.drawable respondsToSelector:@selector(present)]) {
                [pd.drawable present];
            }
        }
    }

    /* Release transient BOs, staging ring slices, and retained ObjC resources only
     * strictly AFTER GPU completion and drawable presentation. */
    if (_retirementUnconfirmed) {
        // Completion was not proven. Keep this command's BOs, images, and
        // staging generation alive instead of returning live addresses for reuse.
        (void)CFBridgingRetain(self);
    } else {
        [self gmReleaseTransientBuffers];
    }

    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        handlers.swap(_completedHandlers);
    }
    for (auto &fn : handlers) {
        if (fn) {
            fn(self);
        }
    }

    std::vector<void (^)(id)> lateHandlers;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _completed = YES;
        lateHandlers.swap(_completedHandlers);
    }
    _stateCV.notify_all();

    for (auto &fn : lateHandlers) {
        if (fn) {
            fn(self);
        }
    }
}

- (NSError * _Nullable)gmWaitTickets:(const std::vector<gm::native::mtl::PendingGpuTicket> &)tickets
                           timeoutNS:(uint64_t)timeoutNS {
    if (tickets.empty()) return nil;
    if (!_core || !_core->runner) {
        _retirementUnconfirmed = YES;
        return gm::native::mtl::make_native_objc_error(4, @"runner unavailable while retiring GPU work");
    }
    for (const auto &t : tickets) {
        std::string werr;
        /* Never hold _core->runnerMutex across GPU waits so pipelined submits cannot deadlock. */
        const bool ok = t.isSdma ? _core->runner->wait_sdma_seqno(t.seqno, timeoutNS, werr)
                                 : _core->runner->wait_seqno(t.seqno, timeoutNS, werr);
        if (!ok) {
            _retirementUnconfirmed = YES;
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"async %s wait failed: %s",
                                              t.isSdma ? "SDMA" : "compute", werr.c_str()]);
        }
    }
    return nil;
}

- (void)gmFinalizeCompletionSignals:(const gm::native::mtl::PendingAsyncCompletion &)pending
                              error:(nullable NSError *)err {
    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        return;
    }
    for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
        if (ev) [ev gmSyncFromKernelTimelineLive:YES];
    }
    for (const auto &p : pending.hostSignalEvents) {
        if (p.first) (void)[p.first gmSignalValue:p.second error:nil];
    }
    for (const auto &p : pending.hostSignalFences) {
        if (p.first) [p.first gmMarkCompletedGeneration:p.second];
    }
}

- (NSError * _Nullable)gmSubmitBatches:(gm::native::mtl::PendingAsyncCompletion &)outPending {
    outPending = {};
    std::vector<gm::native::mtl::ExecBatch> work;
    // The submit queue is the sole writer until completion polling starts.
    // A later batch can fail after an earlier batch has already reached the GPU.
    auto &retainList = _inFlightRetainedObjects;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        work.swap(_batches);
        for (const auto &pd : _pendingDrawables) {
            if (pd.drawable) {
                retainList.push_back(pd.drawable);
            }
        }
    }

    GarnetNativeCommandQueue *queue = self.commandQueue;
    gm::native::NativeTimelineBackendOps tlOps{};
    const gm::native::NativeTimelineRoPage *tlRoPage = nullptr;
    bool hasKernelTimelineDag = false;
    if (_core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            tlOps = _core->runner->timeline_backend();
            tlRoPage = _core->runner->timeline_ro_page();
            hasKernelTimelineDag = (tlOps.create != nullptr && tlOps.submit_timeline != nullptr);
        }
    }

    std::vector<gm::native::NativeTimelineSubmitWait> pendingKernelWaits;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> pendingHostWaits;
    struct PendingSampleMarker {
        GarnetNativeCounterSampleBuffer *csb = nil;
        NSUInteger sampleIndex = 0u;
        uint64_t dstGpuVA = 0ull;
        bool invL2 = false;
    };
    std::vector<PendingSampleMarker> pendingBeforeCompute;

    auto retainObj = [&](id obj) {
        if (obj) {
            retainList.push_back(obj);
        }
    };

    auto recordTicket = [&](bool sdma, uint64_t seq, gm::native::NativeSubmitResult &result) {
        // A synchronous wait can fail after submission has returned a ticket.
        if (seq) {
            outPending.tickets.push_back({sdma, seq});
        } else if (result.ok) {
            _retirementUnconfirmed = YES;
            result.ok = false;
            result.error = "missing GPU retirement ticket";
        }
    };

    auto poisonAllRemaining = [&](size_t idx, NSError *err) {
        NSString *reason = err.localizedDescription ?: @"prior batch failed";
        for (GarnetNativeEvent *ev : outPending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        [self gmPoisonRemainingSignalsIn:work afterIndex:idx error:err];
    };

    auto flushPendingHostWaits = [&]() -> NSError * {
        for (const auto &pw : pendingHostWaits) {
            if (!pw.first) continue;
            NSError *waitErr = nil;
            const auto wr = [pw.first gmWaitForValue:pw.second
                                           timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                               error:&waitErr];
            if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                return waitErr ?: gm::native::mtl::make_native_objc_error(4, @"event wait failed");
            }
        }
        pendingHostWaits.clear();
        return nil;
    };

    auto flushPendingTicketsNow = [&]() -> NSError * {
        if (outPending.tickets.empty()) {
            return nil;
        }
        NSError *werr = [self gmWaitTickets:outPending.tickets timeoutNS:outPending.timeoutNS];
        if (!werr) {
            [self gmFinalizeCompletionSignals:outPending error:nil];
        }
        outPending.tickets.clear();
        outPending.kernelSignaledEvents.clear();
        outPending.hostSignalEvents.clear();
        outPending.hostSignalFences.clear();
        return werr;
    };

    auto flushKernelWaitsForNonTimelineEngine = [&]() -> NSError * {
        for (const auto &kw : pendingKernelWaits) {
            if (!kw.event) continue;
            const auto ws = kw.event->wait(kw.value, outPending.timeoutNS, nullptr);
            if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"timeline wait before non-timeline op failed (%u)",
                                                  static_cast<unsigned>(ws)]);
            }
        }
        pendingKernelWaits.clear();
        return nil;
    };

    for (size_t batchIdx = 0; batchIdx < work.size(); ++batchIdx) {
        const auto &batch = work[batchIdx];
        if (batch.kind == gm::native::mtl::ExecBatchKind::WaitEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (hasKernelTimelineDag &&
                    [batch.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                    gm::native::NativeTimelineEvent *ke = [batch.event gmKernelTimelineEvent];
                    if (ke) {
                        pendingKernelWaits.push_back({ke, batch.syncValue, 0u});
                        continue;
                    }
                }
                pendingHostWaits.push_back({batch.event, batch.syncValue});
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::SignalEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (outPending.tickets.empty()) {
                    if (NSError *he = flushPendingHostWaits()) {
                        poisonAllRemaining(batchIdx, he);
                        return he;
                    }
                    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                        poisonAllRemaining(batchIdx, ke);
                        return ke;
                    }
                    NSError *sigErr = nil;
                    if (![batch.event gmSignalValue:batch.syncValue error:&sigErr]) {
                        NSError *ret = sigErr ?: gm::native::mtl::make_native_objc_error(4, @"signal event failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                } else {
                    outPending.hostSignalEvents.push_back({batch.event, batch.syncValue});
                }
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::Compute) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            /* Preserve same-queue SDMA -> Compute ordering without blocking unrelated queues. */
            if (queue) {
                const uint64_t prevSdma = [queue gmLastSdmaSeq];
                if (prevSdma != 0ull) {
                    std::string serr;
                    if (!_core->runner->wait_sdma_seqno(prevSdma, outPending.timeoutNS, serr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA->Compute barrier failed: %s", serr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastSdmaSeq:0ull];
                }
            }

            std::vector<gm::native::NativeCompiledKernel> kernels;
            std::vector<gm::native::NativeCompiledKernel> partialKernels;
            std::vector<uint8_t> hasPartial(batch.dispatches.size(), 0u);
            kernels.resize(batch.dispatches.size());
            partialKernels.resize(batch.dispatches.size());
            bool anyPartial = false;
            std::vector<GarnetNativeSparseTexture *> sparseTextures;

            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                retainObj(item.pipeline);
                for (GarnetNativeBuffer *rb : item.retainedBuffers) {
                    retainObj(rb);
                }
                for (GarnetNativeTexture *tex : item.textures) {
                    if ([tex isAliasable] || [tex.parentTexture isAliasable]) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(5, @"compute texture became aliasable");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    retainObj(tex);
                }
                for (auto tex : item.sparseTextures) {
                    sparseTextures.push_back(tex);
                    retainObj(tex);
                }
                if (item.hasPrebuiltKernel) {
                    kernels[i] = item.prebuiltKernel;
                    continue;
                }
                NSError *compErr = nil;
                if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                    partial:NO
                                                  outKernel:kernels[i]
                                                      error:&compErr]) {
                    NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(3, @"pipeline compile failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (item.useDispatchThreads && item.isNonUniform) {
                    if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                        partial:YES
                                                      outKernel:partialKernels[i]
                                                          error:&compErr]) {
                        NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(
                            3, @"partial threadgroup variant compile failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    hasPartial[i] = 1u;
                    anyPartial = true;
                }
            }

            std::vector<gm::native::NativeDispatchSpec> specs;
            specs.reserve(batch.dispatches.size());
            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                gm::native::NativeDispatchSpec spec;
                spec.kernel = &kernels[i];
                spec.partial_kernel = hasPartial[i] ? &partialKernels[i] : nullptr;
                spec.threads[0] = item.local[0];
                spec.threads[1] = item.local[1];
                spec.threads[2] = item.local[2];
                spec.groups[0] = item.groups[0];
                spec.groups[1] = item.groups[1];
                spec.groups[2] = item.groups[2];
                spec.use_dispatch_threads = item.useDispatchThreads;
                spec.dispatch_threads[0] = item.grid[0];
                spec.dispatch_threads[1] = item.grid[1];
                spec.dispatch_threads[2] = item.grid[2];
                spec.custom_stage_table_va = item.imageTableVA;
                spec.dynamic_lds_bytes = item.dynamicLdsBytes;
                spec.buffer_vas = item.bufferVAs;
                spec.buffer_access_flags.assign(
                    item.bufferVAs.size(),
                    GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
                specs.push_back(std::move(spec));
            }

            gm::native::NativeSubmitOptions opts;
            opts.partial_tg_override = anyPartial ? 1 : -1;
            // The runner tracks buffer VAs only. Preserve RAW/WAW ordering for
            // image views with the conservative per-dispatch cache barrier.
            if (std::any_of(specs.begin(), specs.end(), [](const auto &d) { return d.custom_stage_table_va != 0; }))
                opts.hazard_track_override = 0;
            opts.waits.swap(pendingKernelWaits);

            /* Fuse immediately preceding and trailing SampleTimestamp batches into this
             * compute IB so start/end timestamps bracket dispatches with zero extra submit. */
            struct FusedSample {
                GarnetNativeCounterSampleBuffer *csb = nil;
                NSUInteger sampleIndex = 0u;
                uint32_t dispatchIndex = 0u;
                uint64_t dstGpuVA = 0ull;
                bool invL2 = false;
            };
            std::vector<FusedSample> fusedSamples;
            for (const auto &m : pendingBeforeCompute) {
                fusedSamples.push_back({m.csb, m.sampleIndex, 0u, m.dstGpuVA, m.invL2});
            }
            pendingBeforeCompute.clear();
            while (batchIdx + 1u < work.size() &&
                   work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
                const auto &tsB = work[batchIdx + 1u];
                if (tsB.counterBuffer && tsB.tsDstGpuVA != 0ull) {
                    fusedSamples.push_back({tsB.counterBuffer, tsB.sampleIndex,
                                            static_cast<uint32_t>(specs.size()),
                                            tsB.tsDstGpuVA, tsB.tsInvL2});
                }
                ++batchIdx;
            }
            for (const auto &fs : fusedSamples) {
                retainObj(fs.csb);
                /* Reset sentinel outside runnerMutex to avoid deadlock when waiting on prior slot. */
                NSError *prepErr = nil;
                if (![fs.csb gmPrepareSlotForSample:fs.sampleIndex
                                          timeoutNS:outPending.timeoutNS
                                              error:&prepErr]) {
                    NSError *ret = prepErr ?: gm::native::mtl::make_native_objc_error(
                        4, @"failed to prepare timestamp slot");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                opts.timestamp_writes.push_back({fs.dispatchIndex, fs.dstGpuVA, fs.invL2});
            }

            /* Fuse immediately following kernel-timeline SignalEvents onto RDNA4_SEL_SUBMIT_TIMELINE. */
            if (hasKernelTimelineDag) {
                while (batchIdx + 1u < work.size() &&
                       work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SignalEvent &&
                       opts.signals.size() < gm::native::kTimelineMaxDeps) {
                    const auto &sigB = work[batchIdx + 1u];
                    if (sigB.event &&
                        [sigB.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                        gm::native::NativeTimelineEvent *ke = [sigB.event gmKernelTimelineEvent];
                        if (ke) {
                            retainObj(sigB.event);
                            opts.signals.push_back({ke, sigB.syncValue, 0u});
                            outPending.kernelSignaledEvents.push_back(sigB.event);
                            ++batchIdx;
                            continue;
                        }
                    }
                    break;
                }
            }

            gm::native::NativeSubmitResult res;
            uint64_t seq = 0ull;
            auto submit = [&]() {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                return _core->runner->run_dispatches_async(specs, opts, seq);
            };
            res = sparseTextures.empty() ? submit() :
                gm::native::mtl::submit_sparse_images(sparseTextures, submit, seq);
            recordTicket(false, seq, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            for (const auto &fs : fusedSamples) {
                [fs.csb gmMarkSlotSampled:fs.sampleIndex retireSeq:seq];
            }
            if (queue) {
                [queue gmSetLastComputeSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitCopy) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            /* Preserve same-queue Compute -> SDMA ordering. */
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

            std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
            for (const auto &c : batch.copies) {
                retainObj(c.srcBuf);
                retainObj(c.dstBuf);
                uint64_t rem = c.size;
                uint64_t sVA = c.srcVA;
                uint64_t dVA = c.dstVA;
                while (rem > 0ull) {
                    const uint64_t chunk = std::min<uint64_t>(rem, GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES);
                    sdmaOps.push_back({sVA, dVA, chunk});
                    sVA += chunk;
                    dVA += chunk;
                    rem -= chunk;
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch) {
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                        sdmaOps.clear();
                    }
                }
            }
            if (!sdmaOps.empty()) {
                uint64_t seq = 0ull;
                gm::native::NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                }
                recordTicket(true, seq, res);
                if (!res.ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (queue) [queue gmSetLastSdmaSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitFill) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

            for (const auto &f : batch.fills) {
                retainObj(f.dstBuf);
                const uint64_t patBytes = gm::native::mtl::choose_fill_pattern_bytes(f.size);
                gm::native::NativeBuffer patBO = {};
                std::string err;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    if (!_core->runner->alloc_buffer(patBytes, false, patBO, err)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"fillBuffer pattern alloc failed: %s",
                                                          err.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                }
                if (!patBO.cpu) {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    _core->runner->free_buffer(patBO);
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, @"fillBuffer pattern buffer not CPU-mapped");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                std::memset(patBO.cpu, f.value, static_cast<size_t>(patBytes));
                __atomic_thread_fence(__ATOMIC_RELEASE);

                /* Retain pattern BO until gmFinishWithError: strictly AFTER GPU completion. */
                {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _transientBuffers.push_back(patBO);
                }

                std::vector<gm::native::mtl::SdmaCopyChunk> chunks;
                const auto pst = gm::native::mtl::plan_fill_chunks(
                    f.dstVA, patBO.gpu_va, f.size, patBytes, chunks, err);
                if (pst != gm::native::mtl::MtlStatus::Ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        gm::native::mtl::status_to_err_code(pst),
                        [NSString stringWithUTF8String:err.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }

                std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
                for (size_t i = 0; i < chunks.size(); ++i) {
                    sdmaOps.push_back({chunks[i].src_va, chunks[i].dst_va, chunks[i].byte_count});
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch ||
                        i + 1u == chunks.size()) {
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        sdmaOps.clear();
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA fill copy failed: %s",
                                                              res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                    }
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::External ||
                   batch.kind == gm::native::mtl::ExecBatchKind::ComputeBarrier) {
            // End the IB, drain its tickets and start the next IB with full cache invalidation.
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (NSError *te = flushPendingTicketsNow()) {
                poisonAllRemaining(batchIdx, te);
                return te;
            }
            if (batch.externalBlock) {
                NSError *extErr = batch.externalBlock();
                if (extErr) {
                    poisonAllRemaining(batchIdx, extErr);
                    return extErr;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
            if (batch.fence) {
                retainObj(batch.fence);
                if (outPending.tickets.empty()) {
                    [batch.fence gmMarkCompletedGeneration:batch.syncValue];
                } else {
                    outPending.hostSignalFences.push_back({batch.fence, batch.syncValue});
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
            if (batch.fence) {
                retainObj(batch.fence);
                if (NSError *te = flushPendingTicketsNow()) {
                    poisonAllRemaining(batchIdx, te);
                    return te;
                }
                NSError *waitErr = nil;
                const auto wr = [batch.fence gmWaitForGeneration:batch.syncValue
                                                       timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                                           error:&waitErr];
                if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                    NSError *ret = waitErr ?: gm::native::mtl::make_native_objc_error(4, @"fence wait failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
            if (!batch.counterBuffer || batch.tsDstGpuVA == 0ull) {
                continue;
            }
            retainObj(batch.counterBuffer);
            /* Fuse contiguous SampleTimestamp batches into an immediately following Compute batch. */
            size_t look = batchIdx;
            while (look < work.size() &&
                   work[look].kind == gm::native::mtl::ExecBatchKind::SampleTimestamp) {
                ++look;
            }
            if (look < work.size() &&
                work[look].kind == gm::native::mtl::ExecBatchKind::Compute) {
                pendingBeforeCompute.push_back({batch.counterBuffer, batch.sampleIndex,
                                                batch.tsDstGpuVA, batch.tsInvL2});
                continue;
            }
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                const uint64_t prevSdma = [queue gmLastSdmaSeq];
                if (prevSdma != 0ull) {
                    std::string serr;
                    if (!_core->runner->wait_sdma_seqno(prevSdma, outPending.timeoutNS, serr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA->Timestamp barrier failed: %s", serr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastSdmaSeq:0ull];
                }
            }
            NSError *prepErr = nil;
            if (![batch.counterBuffer gmPrepareSlotForSample:batch.sampleIndex
                                                   timeoutNS:outPending.timeoutNS
                                                       error:&prepErr]) {
                NSError *ret = prepErr ?: gm::native::mtl::make_native_objc_error(
                    4, @"failed to prepare timestamp slot");
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            uint64_t seq = 0ull;
            gm::native::NativeSubmitResult res;
            {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                res = _core->runner->submit_timestamp_write_async(
                    batch.tsDstGpuVA, batch.tsInvL2, outPending.timeoutNS, seq);
            }
            recordTicket(false, seq, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"timestamp RELEASE_MEM failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            [batch.counterBuffer gmMarkSlotSampled:batch.sampleIndex retireSeq:seq];
            if (queue) {
                [queue gmSetLastComputeSeq:seq];
            }
        }
    }

    if (NSError *he = flushPendingHostWaits()) {
        poisonAllRemaining(work.size(), he);
        return he;
    }
    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
        poisonAllRemaining(work.size(), ke);
        return ke;
    }

    return nil;
}

- (void)gmPoisonRemainingSignalsIn:(const std::vector<gm::native::mtl::ExecBatch> &)work
                        afterIndex:(size_t)idx
                             error:(NSError *)err {
    NSString *reason = err.localizedDescription ?: @"prior batch failed";
    for (size_t j = idx; j < work.size(); ++j) {
        if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalEvent && work[j].event) {
            [work[j].event gmPoisonWithReason:reason];
        } else if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalFence && work[j].fence) {
            [work[j].fence gmPoisonWithReason:reason];
        }
    }
}

- (void)commit {
    NSError *immediateErr = nil;
    GarnetNativeCommandQueue *queue = self.commandQueue;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed) {
            return;
        }
        _committed = YES;
        if (_activeEncoder != nil) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commit called while a command encoder is still active");
        } else if (_encodeError) {
            immediateErr = _encodeError;
        } else if (!queue) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commandQueue released before commit");
        } else {
            _status = MTLCommandBufferStatusCommitted;
        }
    }

    if (immediateErr) {
        [self gmFinishWithError:immediateErr];
        return;
    }

    /* Retain committed residency-set snapshots until GPU retirement; fail on aliasable entries. */
    {
        NSMutableArray<GarnetNativeResidencySet *> *allSets = [NSMutableArray array];
        NSArray<GarnetNativeResidencySet *> *qSets = [queue gmResidencySetsSnapshot];
        if (qSets.count) [allSets addObjectsFromArray:qSets];
        if (_residencySets) {
            @synchronized (_residencySets) {
                if (_residencySets.count) [allSets addObjectsFromArray:_residencySets.allObjects];
            }
        }
        std::vector<id> extraRetain;
        for (GarnetNativeResidencySet *rs in allSets) {
            NSArray *snap = [rs gmSnapshot];
            if (!snap) {
                [self gmFinishWithError:gm::native::mtl::make_native_objc_error(
                    5, @"residency set contains aliasable allocation at commit")];
                return;
            }
            for (id obj in snap) {
                extraRetain.push_back(obj);
                if ([obj isKindOfClass:GarnetNativeHeap.class]) {
                    for (id child in [(GarnetNativeHeap *)obj gmLiveChildren]) {
                        extraRetain.push_back(child);
                    }
                }
            }
        }
        if (!extraRetain.empty()) {
            std::lock_guard<std::mutex> lock(_stateMutex);
            _inFlightRetainedObjects.insert(_inFlightRetainedObjects.end(),
                                             extraRetain.begin(), extraRetain.end());
        }
    }

    /* Bind any staged setBytes: ring slices to a monotonic retirement generation before submit. */
    if (_core) {
        std::vector<uint64_t> sliceTickets;
        {
            std::lock_guard<std::mutex> lock(_stateMutex);
            sliceTickets = _transientSliceTickets;
        }
        if (!sliceTickets.empty()) {
            std::lock_guard<std::mutex> sLock(_core->stagingMutex);
            const uint64_t gen = _core->nextStagingGen++;
            _core->pendingStagingGens.push_back(gen);
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.mark_submitted(tid, gen);
            }
            std::lock_guard<std::mutex> lock(_stateMutex);
            _stagingSubmitGen = gen;
        }
    }

    gm::native::CommitAndHoldInput holdIn{};
    const char *holdEnv = std::getenv("GARNET_NATIVE_COMMIT_HOLD");
    holdIn.env_hold_allowed = (holdEnv != nullptr && holdEnv[0] == '1' && holdEnv[1] == '\0');
    holdIn.has_queue = (queue != nil);
    holdIn.is_metal4 = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        holdIn.has_present_drawables = !_pendingDrawables.empty();
        /* GarnetNativeCommandBuffer does not currently implement addScheduledHandler:. */
        holdIn.has_scheduled_handlers = false;
        holdIn.has_completed_handlers = !_completedHandlers.empty();
        holdIn.already_held = (_holdCbId != 0ull);
        for (const auto &b : _batches) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent ||
                b.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_signals = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::WaitEvent ||
                       b.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
                holdIn.has_event_segments = true;
                holdIn.has_pending_waits = true;
            } else if (b.kind == gm::native::mtl::ExecBatchKind::External) {
                /* Conservatively avoid deferring render/IOSurface/RT external batches. */
                holdIn.has_ios_writes = true;
            }
        }
    }
    if (gm::native::commit_and_hold_can_defer(holdIn) &&
        [queue gmTryHoldCommandBuffer:self input:holdIn]) {
        return;
    }
    [queue gmFlushAndEnqueueImmediate:self];
}

- (void)gmEnqueueOnExecQueue:(dispatch_queue_t)execQueue {
    GarnetNativeCommandBuffer *strongSelf = self;
    dispatch_async(execQueue, ^{
        gm::native::mtl::PendingAsyncCompletion pending;
        NSError *submitErr = [strongSelf gmSubmitBatches:pending];
        if (submitErr) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinishWithError:waitErr ?: submitErr];
            return;
        }

        /* Mark Scheduled strictly once submitted to UMQ/timeline (before GPU completion). */
        {
            std::lock_guard<std::mutex> lock(strongSelf->_stateMutex);
            strongSelf->_scheduled = YES;
            strongSelf->_status = MTLCommandBufferStatusScheduled;
        }
        strongSelf->_stateCV.notify_all();

        const bool forceSync = gm::native::native_sync_submit_enabled();
        if (pending.tickets.empty() || forceSync) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
            return;
        }

        /* Decouple GPU completion polling off _execQueue so subsequent commits pipeline freely. */
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
        });
    });
}

- (void)waitUntilScheduled {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _scheduled || _completed; });
}

- (void)waitUntilCompleted {
    [self gmFlushIfHeld];
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _completed; });
}

- (void)addCompletedHandler:(void (^)(id commandBuffer))block {
    if (!block) {
        return;
    }
    [self gmFlushIfHeld];
    void (^copyBlock)(id) = [block copy];
    bool alreadyDone = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_completed) {
            alreadyDone = true;
        } else {
            _completedHandlers.push_back(copyBlock);
        }
    }
    if (alreadyDone) {
        copyBlock(self);
    }
}

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    NSMutableSet<GarnetNativeResidencySet *> *sets = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (!_residencySets) _residencySets = [NSMutableSet set];
        sets = _residencySets;
    }
    gmChangeResidencySets(sets, self.device, residencySets, count, true);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeComputeCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeComputeCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    GarnetNativeComputePipelineState *_pipeline;
    gm::native::mtl::SlotBinding _slots[gm::native::mtl::kMaxBufferBindings];
    id _textures[gm::native::kNativeComputeTexDescLimit];
    GarnetNativeSamplerState *_samplers[gm::native::kNativeComputeSampDescLimit];
    uint32_t _maxBoundSlotPlusOne;
    int32_t _rtSidecarOwnerSlot;
    uint32_t _tgMemLengths[12];
    uint32_t _dynamicTgBytes;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _cmdBuf = cmdBuf;
    _device = device;
    _maxBoundSlotPlusOne = 0u;
    _rtSidecarOwnerSlot = -1;
    std::memset(_tgMemLengths, 0, sizeof(_tgMemLengths));
    _dynamicTgBytes = 0u;
    _ended = NO;
    return self;
}

- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples {
    _endSampleTimestamps = std::move(endSamples);
}

- (void)setComputePipelineState:(id)pipelineState {
    if (_ended) {
        return;
    }
    if (![pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]] ||
        [(GarnetNativeComputePipelineState *)pipelineState device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setComputePipelineState requires GarnetNativeComputePipelineState")];
        return;
    }
    _pipeline = static_cast<GarnetNativeComputePipelineState *>(pipelineState);
}

- (void)setTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::kNativeComputeTexDescLimit ||
        (texture && ((![texture isKindOfClass:GarnetNativeTexture.class] &&
                      ![texture isKindOfClass:GarnetNativeSparseTexture.class]) ||
                     [(id)texture device] != _device))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute texture or index")];
        return;
    }
    _textures[index] = texture;
}

- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    if (_ended) return;
    if ((!textures && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::kNativeComputeTexDescLimit)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute texture range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::kNativeComputeSampDescLimit ||
        (sampler && (![sampler isKindOfClass:GarnetNativeSamplerState.class] ||
                     [(GarnetNativeSamplerState *)sampler device] != _device))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute sampler or index")];
        return;
    }
    _samplers[index] = sampler;
}

- (void)setSamplerStates:(const id __unsafe_unretained *)samplers withRange:(NSRange)range {
    if (_ended) return;
    if ((!samplers && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::kNativeComputeSampDescLimit)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute sampler range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    if (_ended) return;
    if (!scope || (scope & ~(MTLBarrierScopeBuffers | MTLBarrierScopeTextures))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute barrier scope")];
        return;
    }
    [_cmdBuf gmAppendComputeBarrier];
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    if (index >= gm::native::mtl::kMaxBufferBindings ||
        (buffer && (![buffer isKindOfClass:[GarnetNativeBuffer class]] ||
                    [(GarnetNativeBuffer *)buffer device] != _device || [(GarnetNativeBuffer *)buffer isAliasable]))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid buffer, device or binding index")];
        return;
    }
    if (index == gm::native::rt::kNativeRtSidecarSlot && _rtSidecarOwnerSlot >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_buffer_binding(
        static_cast<uint32_t>(index),
        gbuf == nil,
        gbuf ? [gbuf gmBaseGpuVA] : 0ull,
        gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull,
        static_cast<uint64_t>(offset),
        effVA,
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    auto &slot = _slots[index];
    slot.buffer = gbuf;
    slot.baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    slot.effectiveVA = effVA;
    slot.tensorVA = 0;
    slot.offset = static_cast<uint64_t>(offset);
    slot.length = gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull;
    slot.isTransient = false;
    slot.inlineBytes.clear();
    slot.cpuPtr = (gbuf && [gbuf contents])
                      ? (static_cast<const uint8_t *>([gbuf contents]) + offset)
                      : nullptr;
    if (index + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(index + 1u);
    }
}

- (BOOL)gmBindTensor:(const gm::native::NativeTensorGpuDescriptor &)desc
            dataType:(NSInteger)type
             atIndex:(NSUInteger)index {
    using namespace gm::native::mtl;
    const auto tensors = [_pipeline gmFunction].gmComputeResources.tensors;
    uint32_t airType = 0, bytes = 0;
    if (_ended || index >= _maxBoundSlotPlusOne || !_slots[index].buffer ||
        _slots[index].effectiveVA != desc.address ||
        !mtl_data_type_to_air_fc(type, airType, bytes) || bytes != desc.element_bytes ||
        !tensors.matches(index, airType & 0xffu, desc)) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"invalid tensor backing, rank or type")];
        return NO;
    }

    // Keep the backing range in the slot for hazard tracking and retain it until retirement.
    // Only the address visible to the kernel changes for descriptor consumers.
    uint64_t address = desc.address;
    if (tensors.descriptorMask & (1u << index)) {
        NSError *error = nil;
        if (![_cmdBuf gmAllocateTransientBytes:&desc length:sizeof(desc) outGpuVA:address error:&error]) {
            [_cmdBuf gmRecordEncodeError:error ?: make_native_objc_error(4, @"tensor upload failed")];
            return NO;
        }
    }
    _slots[index].tensorVA = address;
    return YES;
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBufferOffset index exceeds 31")];
        return;
    }
    if (_slots[index].isTransient || !_slots[index].buffer) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBufferOffset called with no buffer bound at index")];
        return;
    }
    [self setBuffer:_slots[index].buffer offset:offset atIndex:index];
}

- (void)setAccelerationStructure:(nullable id)accelerationStructure
                   atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) {
        return;
    }
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setAccelerationStructure index exceeds max buffer bindings")];
        return;
    }
    if (accelerationStructure != nil &&
        (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
         [(GarnetNativeAccelerationStructure *)accelerationStructure device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure or device")];
        return;
    }
    GarnetNativeAccelerationStructure *as =
        static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::rt::native_rt_bind_accel_slot(
            as ? [as gmBaseGpuVA] : 0ull,
            as ? static_cast<uint64_t>(as.size) : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure address, size, or slot")];
        return;
    }

    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.isTransient = false;
    slot.inlineBytes.clear();
    slot.cpuPtr = nullptr;
    constexpr uint32_t kScSlot = gm::native::rt::kNativeRtSidecarSlot;
    const uint64_t sidecarVA = as ? [as gmSidecarGpuVA] : 0ull;
    if (sidecarVA != 0ull && bufferIndex == kScSlot) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"acceleration structure with sidecar cannot bind directly at slot 30")];
        return;
    }
    if (as) {
        [_cmdBuf gmRetainInFlight:as];
    }
    if (_rtSidecarOwnerSlot == static_cast<int32_t>(bufferIndex) && sidecarVA == 0ull) {
        auto &sc = _slots[kScSlot];
        sc.buffer = nil;
        sc.baseVA = 0ull;
        sc.effectiveVA = 0ull;
        sc.tensorVA = 0ull;
        sc.offset = 0ull;
        sc.length = 0ull;
        sc.isTransient = false;
        sc.inlineBytes.clear();
        sc.cpuPtr = nullptr;
        _rtSidecarOwnerSlot = -1;
    } else if (sidecarVA != 0ull) {
        if (_rtSidecarOwnerSlot < 0 && _slots[kScSlot].effectiveVA != 0ull) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 conflicts with existing buffer binding")];
            return;
        }
        if (_rtSidecarOwnerSlot >= 0 && _rtSidecarOwnerSlot != static_cast<int32_t>(bufferIndex) &&
            _slots[kScSlot].effectiveVA != sidecarVA) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 is already owned by another acceleration structure")];
            return;
        }
        auto &sc = _slots[kScSlot];
        sc.buffer = nil;
        sc.baseVA = sidecarVA;
        sc.effectiveVA = sidecarVA;
        sc.tensorVA = 0ull;
        sc.offset = 0ull;
        sc.length = static_cast<uint64_t>([as gmSidecarSize]);
        sc.isTransient = false;
        sc.inlineBytes.clear();
        sc.cpuPtr = nullptr;
        _rtSidecarOwnerSlot = static_cast<int32_t>(bufferIndex);
        if (kScSlot + 1u > _maxBoundSlotPlusOne) {
            _maxBoundSlotPlusOne = kScSlot + 1u;
        }
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setVisibleFunctionTable:(nullable id)visibleFunctionTable
                  atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) {
        return;
    }
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVisibleFunctionTable index exceeds max buffer bindings")];
        return;
    }
    if (visibleFunctionTable != nil &&
        (![visibleFunctionTable isKindOfClass:[GarnetNativeVisibleFunctionTable class]] ||
         [(GarnetNativeVisibleFunctionTable *)visibleFunctionTable device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table or device")];
        return;
    }
    auto *vft = static_cast<GarnetNativeVisibleFunctionTable *>(visibleFunctionTable);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            vft ? [vft gmBaseGpuVA] : 0ull,
            vft ? [vft gmByteSize] : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table VA, size, or slot")];
        return;
    }
    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.isTransient = false;
    slot.inlineBytes.clear();
    slot.cpuPtr = nullptr;
    if (vft) {
        [_cmdBuf gmRetainInFlight:vft];
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)visibleFunctionTables
                 withBufferRange:(NSRange)range {
    if (_ended || !visibleFunctionTables) {
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVisibleFunctionTable:visibleFunctionTables[i]
                        atBufferIndex:(range.location + i)];
    }
}

- (void)setIntersectionFunctionTable:(nullable id)intersectionFunctionTable
                       atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) return;
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setIntersectionFunctionTable index exceeds max buffer bindings")];
        return;
    }
    if (intersectionFunctionTable != nil &&
        (![intersectionFunctionTable isKindOfClass:[GarnetNativeIntersectionFunctionTable class]] ||
         [(GarnetNativeIntersectionFunctionTable *)intersectionFunctionTable device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table or device")];
        return;
    }
    auto *ift = static_cast<GarnetNativeIntersectionFunctionTable *>(intersectionFunctionTable);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            ift ? [ift gmBaseGpuVA] : 0ull,
            ift ? [ift gmByteSize] : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table VA, size, or slot")];
        return;
    }
    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.isTransient = false;
    slot.inlineBytes.clear();
    slot.cpuPtr = nullptr;
    if (ift) {
        [_cmdBuf gmRetainInFlight:ift];
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)intersectionFunctionTables
                      withBufferRange:(NSRange)range {
    if (_ended || !intersectionFunctionTables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setIntersectionFunctionTable:intersectionFunctionTables[i]
                             atBufferIndex:(range.location + i)];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    std::string err;
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid setBytes index")];
        return;
    }
    if (index == gm::native::rt::kNativeRtSidecarSlot && _rtSidecarOwnerSlot >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index),
        bytes != nullptr,
        static_cast<uint64_t>(length),
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    uint64_t gpuVA = 0ull;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes
                                    length:static_cast<uint64_t>(length)
                                  outGpuVA:gpuVA
                                     error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"setBytes transient upload failed")];
        return;
    }

    auto &slot = _slots[index];
    slot.buffer = nil;
    slot.baseVA = gpuVA;
    slot.effectiveVA = gpuVA;
    slot.tensorVA = 0;
    slot.offset = 0ull;
    slot.length = static_cast<uint64_t>(length);
    slot.isTransient = true;
    slot.inlineBytes.assign(static_cast<const uint8_t *>(bytes),
                            static_cast<const uint8_t *>(bytes) + length);
    slot.cpuPtr = slot.inlineBytes.data();
    if (index + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(index + 1u);
    }
}

- (NSError *)gmSnapshotImages:(gm::native::mtl::ComputeDispatchItem &)item {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    const auto resources = [_pipeline gmFunction].gmComputeResources;
    if (resources.unsupported)
        return make_native_objc_error(1, @"unsupported compute resource layout");
    if (!resources.hasImages) return nil;

    auto core = [_cmdBuf gmCore];
    mtl::ComputeImageTable table;
    if (!core || !core->runner ||
        !table.init(item.bufferVAs.data(), _maxBoundSlotPlusOne, core->runner->zero_page_va(),
                    item.local, item.groups, item.grid))
        return make_native_objc_error(5, @"invalid image dispatch table");
    for (size_t i = 0; i < _maxBoundSlotPlusOne; ++i)
        table.setLength(i, (resources.tensors.descriptorMask & (1u << i))
                               ? sizeof(NativeTensorGpuDescriptor) : _slots[i].length - _slots[i].offset);

    NSError *error = nil;
    for (size_t i = 0; i < kNativeComputeTexDescLimit; ++i) {
        const uint8_t access = resources.textureAccess[i];
        if (!access) continue;
        id texObject = _textures[i];
        const NSUInteger required = ((access & 1) ? MTLTextureUsageShaderRead : 0) |
                                    ((access & 2) ? MTLTextureUsageShaderWrite : 0);
        if ([texObject isKindOfClass:GarnetNativeSparseTexture.class]) {
            GarnetNativeSparseTexture *sparse = static_cast<GarnetNativeSparseTexture *>(texObject);
            uint32_t desc[8];
            if ((sparse.usage && (sparse.usage & required) != required) ||
                ![sparse gmBuildSqImgRsrc:desc error:&error] ||
                !write_texture_descriptor(table.bytes, sizeof(table.bytes), i, desc))
                return error ?: make_native_objc_error(5, @"invalid sparse compute texture");
            item.sparseTextures.push_back(sparse);
            continue;
        }
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(texObject);
        if (!tex || tex.textureType != MTLTextureType2D || tex.sampleCount != 1 || tex.framebufferOnly ||
            tex.iosurface || [tex isAliasable] || [tex.parentTexture isAliasable] ||
            (tex.usage && (tex.usage & required) != required) ||
            ((access & 2) && ([tex gmValidatedDesc].is_depth || [tex gmValidatedDesc].is_stencil)))
            return make_native_objc_error(5, [NSString stringWithFormat:@"missing or incompatible texture %zu", i]);
        uint32_t desc[8];
        if (![tex gmBuildSqImgRsrc:desc error:&error] ||
            !write_texture_descriptor(table.bytes, sizeof(table.bytes), i, desc))
            return error ?: make_native_objc_error(4, @"invalid compute texture descriptor");
        item.textures.push_back(tex);
    }
    for (size_t i = 0; i < kNativeComputeSampDescLimit; ++i) {
        if (!(resources.samplerMask & (1u << i))) continue;
        if (!_samplers[i]) return make_native_objc_error(5, @"missing compute sampler");
        uint32_t desc[4];
        [_samplers[i] gmCopySqImgSamp:desc];
        if (!write_sampler_descriptor(table.bytes, sizeof(table.bytes), i, desc))
            return make_native_objc_error(4, @"invalid compute sampler descriptor");
    }
    if (resources.hasInlineSamplers) {
        gm::native::NativeSamplerDesc desc;
        uint32_t words[4] = {};
        std::string samplerError;
        if (!core->surfaceCtx.build_sampler_descriptor(desc, words, samplerError))
            return make_native_objc_error(4, [NSString stringWithUTF8String:samplerError.c_str()]);
        constexpr size_t inlineOffset = kNativeComputeSampDescBase +
            (gm::air::kGmInlineSamplerSlotBase - gm::air::kGmSamplerSlotBase) * kNativeComputeSampDescStride;
        std::memcpy(table.bytes + inlineOffset, words, sizeof(words));
    }
    if (![_cmdBuf gmAllocateTransientBytes:table.bytes length:sizeof(table.bytes)
                                  outGpuVA:item.imageTableVA error:&error])
        return error ?: make_native_objc_error(4, @"image table allocation failed");
    return nil;
}

- (void)gmSnapshotAndAppendItem:(gm::native::mtl::ComputeDispatchItem &)item {
    item.pipeline = _pipeline;
    item.dynamicLdsBytes = _dynamicTgBytes;
    item.bufferVAs.resize(_maxBoundSlotPlusOne, 0ull);
    item.bindingRefs.reserve(_maxBoundSlotPlusOne);
    uint32_t tensorMask = 0;
    for (uint32_t i = 0u; i < _maxBoundSlotPlusOne; ++i) {
        const uint64_t tensor = _slots[i].tensorVA;
        if (tensor) tensorMask |= 1u << i;
        item.bufferVAs[i] = tensor ? tensor : _slots[i].effectiveVA;
        if (_slots[i].baseVA != 0ull) {
            item.bindingRefs.push_back(
                {_slots[i].baseVA, _slots[i].offset, _slots[i].length});
        }
        if (_slots[i].buffer) {
            item.retainedBuffers.push_back(_slots[i].buffer);
        }
    }
    if (tensorMask != [_pipeline gmFunction].gmComputeResources.tensors.mask) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"missing or stale tensor binding")];
        return;
    }
    if (NSError *error = [self gmSnapshotImages:item]) {
        [_cmdBuf gmRecordEncodeError:error];
        return;
    }
    [_cmdBuf gmAppendComputeDispatch:std::move(item)];
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) {
        return;
    }
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreadgroups called without compute pipeline state")];
        return;
    }

    /* MLX Metal 3 WMMA fast-path (default ON outside WindowServer; GARNET_MLX_WMMA=0 disables). */
    if (![_pipeline gmFunction].gmComputeResources.tensors.mask &&
        gm::native::native_ai_wmma_enabled(gm::native::mtl::is_current_process_window_server(),
                                           std::getenv("GARNET_MLX_WMMA"))) {
        gm::native::NativeWmmaKernelMatch match;
        if ([_pipeline gmMatchesMlxWmma:match]) {
            uint32_t boundMask = 0u;
            for (uint32_t i = 0u; i < _maxBoundSlotPlusOne && i < 31u; ++i) {
                if (_slots[i].effectiveVA != 0ull) boundMask |= (1u << i);
            }
            constexpr uint32_t kMlxMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
            if ((boundMask & kMlxMask) == kMlxMask &&
                _slots[4].cpuPtr && _slots[4].length >= sizeof(gm::native::NativeMlxGemmParams)) {
                auto core = [_cmdBuf gmCore];
                gm_native_gpu_profile_t prof{};
                if (core) {
                    std::lock_guard<std::mutex> rl(core->runnerMutex);
                    if (core->runner && core->runner->is_initialized()) {
                        prof = core->runner->gpu_profile();
                    }
                }
                gm::native::NativeWmmaDispatchInput win{};
                win.params_ptr = _slots[4].cpuPtr;
                win.params_len = static_cast<size_t>(_slots[4].length);
                win.orig_grid_x = static_cast<uint32_t>(threadgroupsPerGrid.width);
                win.orig_grid_y = static_cast<uint32_t>(threadgroupsPerGrid.height);
                win.orig_grid_z = static_cast<uint32_t>(threadgroupsPerGrid.depth);
                win.a_va = _slots[0].baseVA;
                win.a_off = _slots[0].offset;
                win.a_len = _slots[0].length;
                win.b_va = _slots[1].baseVA;
                win.b_off = _slots[1].offset;
                win.b_len = _slots[1].length;
                win.d_va = _slots[3].baseVA;
                win.d_off = _slots[3].offset;
                win.d_len = _slots[3].length;
                win.d_aliases_a_or_b = (_slots[3].baseVA == _slots[0].baseVA) ||
                                       (_slots[3].baseVA == _slots[1].baseVA);

                gm::native::NativeWmmaDispatchPlan plan;
                if (gm::native::native_ai_wmma_plan_dispatch(match, prof, win, plan)) {
                    uint8_t dtTag = gm::native::mtl::wmma_dtype_to_meta_enum(match.dtype);
                    gm::native::NativeMlxWmmaCompileDesc desc{};
                    desc.dtype_tag = dtTag;
                    desc.trans_a = match.trans_a;
                    desc.trans_b = match.trans_b;
                    desc.aligned_64x64x32 = plan.aligned_64x64x32;
                    desc.tile_128x128 = plan.tile_128x128;
                    desc.output_fp32 = match.output_fp32;
                    desc.has_bias = false;
                    desc.apply_relu = false;
                    desc.accum_fp16 = false;
                    desc.name = plan.bundle_entry_name;

                    gm::native::NativeCompiledKernel wmmaKernel;
                    NSError *wErr = nil;
                    uint64_t pushVA = 0ull;
                    if (dtTag != 0xFFu &&
                        [_pipeline gmGetMlxWmmaKernelWithDesc:desc outKernel:wmmaKernel error:&wErr] &&
                        [_cmdBuf gmAllocateTransientBytes:&plan.push
                                                   length:sizeof(plan.push)
                                                 outGpuVA:pushVA
                                                    error:&wErr]) {
                        std::vector<uint64_t> vas = {
                            plan.a_effective_va,
                            plan.b_effective_va,
                            plan.d_effective_va,
                            pushVA,
                        };
                        std::vector<gm::native::mtl::BindingRef> refs = {
                            {_slots[0].baseVA, _slots[0].offset, _slots[0].length},
                            {_slots[1].baseVA, _slots[1].offset, _slots[1].length},
                            {_slots[3].baseVA, _slots[3].offset, _slots[3].length},
                            {pushVA, 0ull, sizeof(plan.push)},
                        };
                        std::vector<GarnetNativeBuffer *> ret;
                        if (_slots[0].buffer) ret.push_back(_slots[0].buffer);
                        if (_slots[1].buffer) ret.push_back(_slots[1].buffer);
                        if (_slots[3].buffer) ret.push_back(_slots[3].buffer);
                        [_cmdBuf gmAppendPrebuiltKernelDispatch:wmmaKernel
                                                          local:plan.threads
                                                         groups:plan.groups
                                                      bufferVAs:vas
                                                    bindingRefs:refs
                                                retainedBuffers:ret
                                                       usedWmma:YES];
                        return;
                    }
                }
            }
        }
    }

    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threadgroups(
        threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(threadsPerThreadgroup.width);
    item.local[1] = static_cast<uint32_t>(threadsPerThreadgroup.height);
    item.local[2] = static_cast<uint32_t>(threadsPerThreadgroup.depth);
    item.groups[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    item.groups[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    item.groups[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    item.useDispatchThreads = false;
    item.isNonUniform = false;
    [self gmSnapshotAndAppendItem:item];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) {
        return;
    }
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreads called without compute pipeline state")];
        return;
    }

    bool nonUniform = false;
    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threads(
        threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), nonUniform, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(threadsPerThreadgroup.width);
    item.local[1] = static_cast<uint32_t>(threadsPerThreadgroup.height);
    item.local[2] = static_cast<uint32_t>(threadsPerThreadgroup.depth);
    item.grid[0] = static_cast<uint32_t>(threadsPerGrid.width);
    item.grid[1] = static_cast<uint32_t>(threadsPerGrid.height);
    item.grid[2] = static_cast<uint32_t>(threadsPerGrid.depth);
    item.groups[0] = static_cast<uint32_t>((threadsPerGrid.width + item.local[0] - 1ull) / item.local[0]);
    item.groups[1] = static_cast<uint32_t>((threadsPerGrid.height + item.local[1] - 1ull) / item.local[1]);
    item.groups[2] = static_cast<uint32_t>((threadsPerGrid.depth + item.local[2] - 1ull) / item.local[2]);
    item.useDispatchThreads = true;
    item.isNonUniform = nonUniform;
    [self gmSnapshotAndAppendItem:item];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) return;
    uint32_t total = 0u;
    if (!gm_native_validate_tgmem_set_static(_tgMemLengths, index, length,
                                             static_cast<uint64_t>(_pipeline.staticThreadgroupMemoryLength), &total)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid threadgroup memory length/index or aggregate exceeds GFX12 LDS limit")];
        return;
    }
    _tgMemLengths[index] = static_cast<uint32_t>(length);
    _dynamicTgBytes = total;
}

- (void)useResource:(nullable id)resource usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (usage == 0u || (usage & ~(MTLResourceUsageRead | MTLResourceUsageWrite)) != 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid useResource usage")];
        return;
    }
    if (!resource) return;
    bool ok = false;
    if ([resource isKindOfClass:[GarnetNativeBuffer class]]) {
        ok = [(GarnetNativeBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeTexture class]]) {
        ok = [(GarnetNativeTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeSparseTexture class]]) {
        ok = [(GarnetNativeSparseTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]) {
        ok = [(GarnetNativeIndirectCommandBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        ok = [(GarnetNativeAccelerationStructure *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeVisibleFunctionTable class]]) {
        ok = [(GarnetNativeVisibleFunctionTable *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeIntersectionFunctionTable class]]) {
        ok = [(GarnetNativeIntersectionFunctionTable *)resource device] == _device;
    }
    if (!ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResource requires a compatible device resource")];
        return;
    }
    [_cmdBuf gmRetainInFlight:resource];
}

- (void)useResources:(const id __unsafe_unretained *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (count > 0u && !resources) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResources NULL array")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage];
    }
}

- (void)gmExecuteComputeIcb:(id)icbObj
             indirectBuffer:(nullable id)indirectBuffer
             indirectOffset:(NSUInteger)offset
                      range:(NSRange)range
                 isIndirect:(BOOL)isIndirect {
    using namespace gm::native;
    using namespace gm::native::mtl;
    if (_ended) return;
    if (!icbObj || ![icbObj isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"executeCommandsInBuffer requires a valid GarnetNativeIndirectCommandBuffer")];
        return;
    }
    GarnetNativeIndirectCommandBuffer *icb =
        static_cast<GarnetNativeIndirectCommandBuffer *>(icbObj);
    if (icb.device != _device) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"compute ICB belongs to a different device")];
        return;
    }
    const uint32_t ctypes = [icb gmCommandTypes];
    if ((ctypes & NATIVE_ICB_CMD_MASK_COMPUTE) == 0u ||
        (ctypes & NATIVE_ICB_CMD_MASK_RENDER) != 0u) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"compute encoder cannot execute a render indirect command buffer")];
        return;
    }
    if (NSError *de = [icb gmDeferredError]) {
        [_cmdBuf gmRecordEncodeError:de];
        return;
    }
    const uint32_t maxCmds = [icb gmMaxCommandCount];
    uint32_t directLoc = 0u;
    uint32_t directLen = 0u;
    uint64_t indRangeVa = 0ull;
    uint32_t flags = 0u;
    if (isIndirect) {
        if (!indirectBuffer ||
            ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"executeCommandsInBuffer indirect buffer must be a buffer")];
            return;
        }
        GarnetNativeBuffer *ib = static_cast<GarnetNativeBuffer *>(indirectBuffer);
        if (ib.device != _device || offset > ib.length ||
            sizeof(NativeIcbIndirectRange) > ib.length - offset) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"invalid ICB indirect range buffer offset")];
            return;
        }
        flags |= NATIVE_ICB_FLAG_USE_INDIRECT_RANGE;
        indRangeVa = [ib gmBaseGpuVA] + static_cast<uint64_t>(offset);
        [_cmdBuf gmRetainInFlight:ib];
    } else {
        if (range.location > maxCmds || range.length > maxCmds - range.location) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"compute ICB execution range out of bounds")];
            return;
        }
        directLoc = static_cast<uint32_t>(range.location);
        directLen = static_cast<uint32_t>(range.length);
        if (directLen == 0u) return;
        /* Validate CPU-encoded Shared ICB slots only; Private ICB storage is never read on CPU. */
        if ([icb gmCpuSlotAtIndex:directLoc] != nullptr) {
            auto cpuSlotCore = [_cmdBuf gmCore];
            for (uint32_t i = 0u; i < directLen; ++i) {
                void *sp = [icb gmCpuSlotAtIndex:directLoc + i];
                if (!sp) break;
                const auto &slot = *static_cast<const NativeIcbComputeSlot *>(sp);
                uint32_t slotMaxLds = GM_NATIVE_GFX12_MAX_LDS_BYTES;
                if ((slot.flags & NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                    slot.pso_id < kNativeIcbMaxPsoCount && cpuSlotCore) {
                    std::lock_guard<std::mutex> runLock(cpuSlotCore->runnerMutex);
                    if (cpuSlotCore->icbPsoTableBO.gpu_va != 0ull &&
                        cpuSlotCore->icbPsoTableBO.cpu &&
                        slot.pso_id < cpuSlotCore->icbPsoCount) {
                        const auto *pso = static_cast<const NativeIcbComputePsoMirror *>(
                                              cpuSlotCore->icbPsoTableBO.cpu) +
                                          slot.pso_id;
                        const uint32_t static_blocks = (pso->rsrc2 >> 15u) & 0x1FFu;
                        const uint32_t remaining =
                            static_blocks >= GM_NATIVE_GFX12_MAX_LDS_BLOCKS
                                ? 0u
                                : (GM_NATIVE_GFX12_MAX_LDS_BLOCKS - static_blocks) * 512u;
                        slotMaxLds = std::min<uint32_t>(slotMaxLds, pso->max_lds_bytes);
                        slotMaxLds = std::min<uint32_t>(slotMaxLds, remaining);
                    }
                }
                uint32_t reason = 0u;
                const auto vst = native_icb_validate_cpu_compute_slot(
                    slot, [icb gmMaxKernelBufferBindCount], slotMaxLds, &reason);
                if (vst != NativeIcbStatus::Ok) {
                    NSString *detail = @"invalid compute ICB command slot";
                    if (reason == 1u) detail = @"compute ICB slot references invalid pipeline or command";
                    else if (reason == 2u) detail = @"compute ICB slot has unsupported command kind";
                    else if (reason == 3u || reason == 4u) detail = @"compute ICB threadgroup size invalid";
                    else if (reason == 5u) detail = @"compute ICB threadgroup memory length not 16-byte aligned";
                    else if (reason == 6u) detail = @"compute ICB threadgroup memory exceeds LDS limit";
                    else if (reason == 7u) detail = @"compute ICB buffer binding exceeds descriptor limit";
                    [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, detail)];
                    return;
                }
            }
        }
    }

    uint32_t parentPsoId = 0u;
    if ([icb gmInheritPipelineState]) {
        if (!_pipeline) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"inheritPipelineState requires parent compute pipeline state")];
            return;
        }
        const uint64_t mirrorVA = [_pipeline gmEnsureIcbMirrorGpuVA];
        const uint32_t pid = [_pipeline gmIcbPsoId];
        if (mirrorVA == 0ull || pid == UINT32_MAX) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"parent compute pipeline does not support indirect command buffers")];
            return;
        }
        parentPsoId = pid;
        flags |= NATIVE_ICB_FLAG_INHERIT_PIPELINE;
    }
    auto params = std::make_shared<ComputeIcbExecParams>();
    params->icb_va = [icb gmGpuAddress];
    params->max_commands = maxCmds;
    params->allowed_mask = ctypes & NATIVE_ICB_CMD_MASK_COMPUTE;
    params->flags = flags;
    params->parent_pso_id = parentPsoId;
    params->direct_location = directLoc;
    params->direct_length = directLen;
    params->indirect_range_va = indRangeVa;
    params->parent_vas.assign(kNativeIcbMaxBufferBindings, 0ull);
    if ([icb gmInheritBuffers]) {
        params->flags |= NATIVE_ICB_FLAG_INHERIT_BUFFERS;
        for (uint32_t i = 0u; i < kNativeIcbMaxBufferBindings && i < _maxBoundSlotPlusOne; ++i) {
            params->parent_vas[i] =
                _slots[i].tensorVA ? _slots[i].tensorVA : _slots[i].effectiveVA;
            if (_slots[i].buffer) [_cmdBuf gmRetainInFlight:_slots[i].buffer];
        }
    }
    [_cmdBuf gmRetainInFlight:icb];
    auto core = [_cmdBuf gmCore];
    auto coreCopy = core;
    __weak GarnetNativeCommandBuffer *weakCb = _cmdBuf;
    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        bool unconfirmed = false;
        NSError *err = gmRunComputeIcbBlock(*coreCopy, *params, &unconfirmed);
        if (unconfirmed) {
            GarnetNativeCommandBuffer *cb = weakCb;
            if (cb) [cb gmMarkRetirementUnconfirmed];
        }
        return err;
    }];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer withRange:(NSRange)range {
    [self gmExecuteComputeIcb:indirectCommandBuffer
               indirectBuffer:nil
               indirectOffset:0u
                        range:range
                   isIndirect:NO];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer
                 indirectBuffer:(id)indirectBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    [self gmExecuteComputeIcb:indirectCommandBuffer
               indirectBuffer:indirectBuffer
               indirectOffset:indirectBufferOffset
                        range:NSMakeRange(0u, 0u)
                   isIndirect:YES];
}

- (void)updateFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    [_cmdBuf gmAppendSignalFence:gf generation:gen];
}

- (void)waitForFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) {
        return;
    }
    if (!sampleBuffer || ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"sampleCountersInBuffer requires a valid GarnetNativeCounterSampleBuffer")];
        return;
    }
    GarnetNativeCounterSampleBuffer *csb =
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    uint64_t dstVA = 0ull;
    NSError *err = nil;
    if (![csb gmValidateSampleIndex:sampleIndex outGpuVA:dstVA error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            5, @"sampleCountersInBuffer sampleIndex out of bounds")];
        return;
    }
    [_cmdBuf gmAppendSampleTimestamp:csb
                         sampleIndex:sampleIndex
                            dstGpuVA:dstVA
                               invL2:barrier];
}

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    auto endSamples = std::move(_endSampleTimestamps);
    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    [_cmdBuf gmEndActiveEncoder:self];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeBlitCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeBlitCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    BOOL _ended;
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _cmdBuf = cmdBuf;
    _device = device;
    _ended = NO;
    return self;
}

- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples {
    _endSampleTimestamps = std::move(endSamples);
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    if (_ended) {
        return;
    }
    if (![sourceBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        ![destinationBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"copyFromBuffer requires valid GarnetNativeBuffer operands")];
        return;
    }
    auto *src = static_cast<GarnetNativeBuffer *>(sourceBuffer);
    auto *dst = static_cast<GarnetNativeBuffer *>(destinationBuffer);
    gm::native::mtl::BufferCopyValidation v;
    std::string err;
    const auto st = gm::native::mtl::validate_buf_copy(
        [src gmBaseGpuVA], static_cast<uint64_t>(src.length), static_cast<uint64_t>(sourceOffset),
        [dst gmBaseGpuVA], static_cast<uint64_t>(dst.length), static_cast<uint64_t>(destinationOffset),
        static_cast<uint64_t>(size), v, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) {
        return;
    }
    gm::native::mtl::BlitCopyItem item;
    item.srcBuf = src;
    item.dstBuf = dst;
    item.srcVA = v.src_va;
    item.dstVA = v.dst_va;
    item.size = v.size;
    [_cmdBuf gmAppendBlitCopy:std::move(item)];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin {
    [self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow
        sourceBytesPerImage:sourceBytesPerImage sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin
        options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options {
    if (_ended) return;
    if (options || gm::native::mtl::has_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_stencil_buffer_copy(
            _cmdBuf, true, sourceBuffer, sourceOffset, sourceBytesPerRow, sourceBytesPerImage,
            destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize, options);
        return;
    }
    gm::native::mtl::record_blit_buf_to_tex(
        _cmdBuf, sourceBuffer, sourceOffset, sourceBytesPerRow, sourceBytesPerImage,
        sourceSize, destinationTexture, destinationSlice, destinationLevel, destinationOrigin);
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage {
    [self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toBuffer:destinationBuffer destinationOffset:destinationOffset
        destinationBytesPerRow:destinationBytesPerRow destinationBytesPerImage:destinationBytesPerImage
        options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options {
    if (_ended) return;
    if (options || gm::native::mtl::has_stencil_aspect(sourceTexture)) {
        gm::native::mtl::record_stencil_buffer_copy(
            _cmdBuf, false, destinationBuffer, destinationOffset, destinationBytesPerRow, destinationBytesPerImage,
            sourceTexture, sourceSlice, sourceLevel, sourceOrigin, sourceSize, options);
        return;
    }
    gm::native::mtl::record_blit_tex_to_buf(
        _cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
        sourceSize, destinationBuffer, destinationOffset, destinationBytesPerRow,
        destinationBytesPerImage);
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    if (_ended) return;
    if (gm::native::mtl::has_stencil_aspect(sourceTexture) ||
        gm::native::mtl::has_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_stencil_texture_copy(_cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
            destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize);
        return;
    }
    gm::native::mtl::record_blit_tex_to_tex(
        _cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
        sourceSize, destinationTexture, destinationSlice, destinationLevel, destinationOrigin);
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended) {
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"fillBuffer requires valid GarnetNativeBuffer operand")];
        return;
    }
    auto *dst = static_cast<GarnetNativeBuffer *>(buffer);
    gm::native::mtl::BufferFillValidation v;
    std::string err;
    const auto st = gm::native::mtl::validate_buf_fill(
        [dst gmBaseGpuVA],
        static_cast<uint64_t>(dst.length),
        static_cast<uint64_t>(range.location),
        static_cast<uint64_t>(range.length),
        v, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) {
        return;
    }
    gm::native::mtl::BlitFillItem item;
    item.dstBuf = dst;
    item.dstVA = v.dst_va;
    item.size = v.size;
    item.value = value;
    [_cmdBuf gmAppendBlitFill:std::move(item)];
}

- (void)updateFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    [_cmdBuf gmAppendSignalFence:gf generation:gen];
}

- (void)waitForFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) {
        return;
    }
    if (!sampleBuffer || ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"blit sampleCountersInBuffer requires a valid GarnetNativeCounterSampleBuffer")];
        return;
    }
    GarnetNativeCounterSampleBuffer *csb =
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    uint64_t dstVA = 0ull;
    NSError *err = nil;
    if (![csb gmValidateSampleIndex:sampleIndex outGpuVA:dstVA error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            5, @"blit sampleCountersInBuffer sampleIndex out of bounds")];
        return;
    }
    [_cmdBuf gmAppendSampleTimestamp:csb
                         sampleIndex:sampleIndex
                            dstGpuVA:dstVA
                               invL2:barrier];
}

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    auto endSamples = std::move(_endSampleTimestamps);
    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    [_cmdBuf gmEndActiveEncoder:self];
}

@end
