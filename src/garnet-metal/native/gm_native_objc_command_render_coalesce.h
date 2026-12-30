/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_command_render_coalesce.h - Command-buffer batch queue helpers,
 * consecutive render-pass coalescing scan, and single-IB group flush driver.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMMAND_RENDER_COALESCE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMMAND_RENDER_COALESCE_H

#import <QuartzCore/QuartzCore.h>
#import "gm_native_objc_log.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_sync.h"

#include "gm_native_gpu_wait.h"
#include "gm_native_blit_pure.h"
#include "gm_native_compute_pure.h"
#include "gm_native_gfx_pure.h"
#include "gm_native_gfx_runner.h"
#include "gm_nir_meta_compute.h"
#include "gm_native_submit_lag.h"
#include "gm_native_sync.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

/* Render encoders defer their prepared pass capability here before appending the
 * command-buffer render batch; the batch picks it up so consecutive compatible
 * passes can be coalesced into one multi-subpass GFX IB. */
@interface GarnetNativeCommandBuffer (RenderPassCoalesce)
- (void)gmStageRenderPassPrepareBlock:
    (const gm::native::render_detail::RenderPassPrepareBlock &)capability;
- (std::shared_ptr<gm::native::render_detail::RenderPassPrepareBlock>)
    gmTakeStagedRenderPassPrepareBlock;
- (void)gmSubmitInlineOnQueue:(GarnetNativeCommandQueue *)queue;
@end

NS_ASSUME_NONNULL_END

namespace gm::native::mtl {

inline uint64_t process_gpu_wait_limit_ns() {
    static const uint64_t limit = gpu_wait_limit_ns(is_current_process_window_server(),
                                                    std::getenv("GARNET_GPU_WAIT_TIMEOUT_MS"));
    return limit;
}

struct PendingAsyncCompletion {
    std::vector<gm::native::PendingGpuTicket> tickets;
    std::vector<GarnetNativeEvent *> kernelSignaledEvents;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> hostSignalEvents;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> hostSignalFences;
    std::vector<GarnetNativeTexture *> iosurfaceWriteSyncTextures;
    std::vector<GarnetNativeTexture *> repitchedWriteSyncTextures;
    std::vector<std::shared_ptr<gm::native::NativeTimelineEvent>> importedWaitTimelines;
    /* The submitted batches. Freeing them takes a while, so it waits until the thread that
     * committed has been told that they are scheduled. */
    std::shared_ptr<void> spentBatches;
    bool hasUnpublishedIoSurfaceWrite = false;
    uint64_t timeoutNS = process_gpu_wait_limit_ns();
    double firstSubmitTime = 0.0; /* CACurrentMediaTime(), 0 before the first submission */

    /* A command buffer can take several submissions. The GPU starts on it at the first one. */
    void addSubmitted(const gm::native::PendingGpuTicket &ticket) {
        if (firstSubmitTime == 0.0) firstSubmitTime = CACurrentMediaTime();
        tickets.push_back(ticket);
    }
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
    SampleTimestamp = 9,
    RenderPass = 10,
    AsyncWork = 11,
};

struct PendingDrawable {
    id drawable = nil;
    CFTimeInterval presentTime = 0.0;
    CFTimeInterval minimumDuration = 0.0;
};

struct ExecBatch {
    ExecBatchKind kind = ExecBatchKind::Compute;
    std::vector<ComputeDispatchItem> dispatches;
    std::vector<BlitCopyItem> copies;
    std::vector<BlitFillItem> fills;
    NSError * _Nullable (^externalBlock)(void) = nil;
    NSError * _Nullable (^renderBlock)(const RenderPassSubmitCtx &, RenderPassSubmitOut &) = nil;
    NSError * _Nullable (^asyncWorkBlock)(RenderPassSubmitOut &) = nil;
    /* Deferred capability for multi-subpass coalescing (nil => renderBlock only). */
    std::shared_ptr<gm::native::render_detail::RenderPassPrepareBlock> renderPrepare;
    bool renderHasTaskDraws = false;
    bool renderWritesIoAccelVram = false;
    GarnetNativeEvent *event = nil;
    GarnetNativeFence *fence = nil;
    GarnetNativeCounterSampleBuffer *counterBuffer = nil;
    NSUInteger sampleIndex = 0u;
    uint64_t tsDstGpuVA = 0ull;
    bool tsInvL2 = false;
    uint64_t syncValue = 0ull;
    uint64_t waitTimeoutMS = 0ull; /* 0: default bound */
    bool barrierAtEnd = false;    /* later work must see everything this batch wrote */
    bool onComputeRing = false;   /* AsyncWork that submits to the compute ring */
    std::vector<std::pair<GarnetNativeTexture *, bool>> surfaces; /* texture, written */
};

inline bool batches_write_iosurface(const std::vector<ExecBatch> &batches) {
    for (const auto &b : batches) {
        for (const auto &d : b.dispatches)
            for (GarnetNativeTexture *t : d.writtenTextures)
                if (t && [t gmHasIoSurface]) return true;
        for (const auto &s : b.surfaces)
            if (s.second && s.first && [s.first gmHasIoSurface]) return true;
    }
    return false;
}

inline bool batches_use_events(const std::vector<ExecBatch> &batches) {
    return std::any_of(batches.begin(), batches.end(), [](const ExecBatch &b) {
        return b.kind == ExecBatchKind::SignalEvent || b.kind == ExecBatchKind::WaitEvent ||
               b.kind == ExecBatchKind::SignalFence || b.kind == ExecBatchKind::WaitFence;
    });
}

inline constexpr uint64_t kDefaultSyncWaitTimeoutMS = 10000ull;

/* One IB holds this many regions; a dispatch with partial threadgroups can take eight. */
inline constexpr size_t kMaxRegionsPerComputeIb = 256u;

/* Caller holds core.runnerMutex. Lazily compiles and caches the built-in GFX12
 * vectorized 16B/lane buffer_copy (6 SGPRs) or buffer_fill (5 SGPRs) meta kernel. */
inline const gm::native::NativeCompiledKernel *ensure_meta_buffer_blit_kernel_locked(
    GarnetDeviceCore &core, bool isFill, std::string &outError) {
    if (!core.runner || !core.runner->radeon_info()) {
        outError = "compute runner unavailable for meta buffer blit";
        return nullptr;
    }
    bool &ready = isFill ? core.metaBufferFillReady : core.metaBufferCopyReady;
    gm::native::NativeCompiledKernel &cached = isFill ? core.metaBufferFill : core.metaBufferCopy;
    if (ready) {
        return &cached;
    }
    const enum radeon_family family = core.runner->radeon_info()->family;
    gm_meta_compile_options mopts{};
    mopts.record_asm = false;
    mopts.record_ir = false;
    gm_aco_compiled_shader compiled = isFill
        ? gm_meta_compile_buffer_fill(family, mopts)
        : gm_meta_compile_buffer_copy(family, mopts);
    if (!compiled.ok || compiled.code.empty()) {
        outError = compiled.error.empty()
                       ? (isFill ? "gm_meta_compile_buffer_fill failed"
                                 : "gm_meta_compile_buffer_copy failed")
                       : compiled.error;
        return nullptr;
    }
    const uint32_t expectedSgprs = isFill ? 5u : 6u;
    if ((compiled.num_user_sgprs != 0u && compiled.num_user_sgprs != expectedSgprs) ||
        compiled.config.scratch_bytes_per_wave != 0u || compiled.config.lds_size != 0u) {
        outError = "unexpected meta buffer blit kernel ABI";
        return nullptr;
    }
    gm::native::NativeShaderUploadDesc udesc;
    udesc.name = isFill ? "gm_meta_buffer_fill" : "gm_meta_buffer_copy";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.spilled_vgprs = compiled.config.spilled_vgprs;
    udesc.spilled_sgprs = compiled.config.spilled_sgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = 0u;
    udesc.scratch_bytes_per_wave = 0u;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = expectedSgprs;
    udesc.inline_buffer_mask = 0u;
    udesc.uses_tg_size_sgpr = false;
    udesc.uses_grid_tiles = false;
    if (!core.runner->upload_compiled_shader(udesc, cached, outError)) {
        return nullptr;
    }
    ready = true;
    return &cached;
}

/* Joins `items` to the compute batch before them, or starts one. */
inline void append_compute_items(std::vector<ExecBatch> &out,
                                 std::vector<ComputeDispatchItem> &&items) {
    size_t last = out.size();
    while (last && out[last - 1u].kind == ExecBatchKind::SignalFence) --last;
    if (!last || out[last - 1u].kind != ExecBatchKind::Compute) {
        out.emplace_back().kind = ExecBatchKind::Compute;
        last = out.size();
    }
    auto &to = out[last - 1u].dispatches;
    if (!items.empty() && !to.empty()) items.front().barrierBefore = true;
    std::move(items.begin(), items.end(), std::back_inserter(to));
}

inline ComputeDispatchItem blit_item(const NativeCompiledKernel &kernel, uint64_t size) {
    ComputeDispatchItem item;
    item.hasPrebuiltKernel = true;
    item.prebuiltKernel = kernel;
    item.exactWriteRanges = true;
    item.local[0] = 64u;
    item.groups[0] = gm_native_compute_blit_groups_x(size);
    return item;
}

/* Buffer copies/fills under the threshold stay inline on Compute UMQ; >= 1 MiB route to SDMA
 * only when the kext supports SDMA timeline DAG, otherwise stay on Compute UMQ so no
 * cross-engine CPU stall can occur. Then splits what does not fit into one IB. */
inline NSError *plan_compute_batches(GarnetDeviceCore &core, const QueueEngineState &state,
                                     std::vector<ExecBatch> &work) {
    (void)state;
    static const auto kEnvBlitCfg = gm_native_compute_blit_config_from_env(
        std::getenv("GARNET_NATIVE_COMPUTE_BLIT"),
        std::getenv("GARNET_NATIVE_COMPUTE_BLIT_MIN_BYTES"));
    auto cfg = kEnvBlitCfg;
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        cfg.sdma_supports_timeline_dag = core.runner && core.runner->has_sdma_timeline();
    }

    const auto kernel = [&](bool fill, std::string &err) {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        return ensure_meta_buffer_blit_kernel_locked(core, fill, err);
    };
    const auto range = [](GarnetNativeBuffer *buf, uint64_t va, uint64_t size, uint32_t access) {
        /* A Managed buffer has two ranges; name the one that `va` is in. */
        const uint64_t start = buf ? [buf gmBaseGpuVA] : 0ull;
        const uint64_t base = buf && start <= va && va - start < buf.length ? start : va;
        return gm_native_bo_access_t{base, va - base, size, access};
    };
    std::vector<ExecBatch> out;
    out.reserve(work.size());
    for (auto &batch : work) {
        if (batch.kind == ExecBatchKind::Compute) {
            append_compute_items(out, std::move(batch.dispatches));
            continue;
        }
        const bool copy = batch.kind == ExecBatchKind::BlitCopy;
        if (!copy && batch.kind != ExecBatchKind::BlitFill) {
            out.push_back(std::move(batch));
            continue;
        }
        const size_t count = copy ? batch.copies.size() : batch.fills.size();
        const auto compute = [&](size_t i) {
            return copy ? batch.copies[i].sparse ||
                              gm_native_blit_use_compute_copy_managed(
                                  &cfg, batch.copies[i].srcVA, batch.copies[i].dstVA,
                                  batch.copies[i].size,
                                  batch.copies[i].managedCopy != ManagedCopyKind::None)
                        : batch.fills[i].sparse ||
                              gm_native_blit_use_compute_fill(&cfg, batch.fills[i].dstVA, batch.fills[i].size);
        };
        for (size_t first = 0u, end; first < count; first = end) {
            const bool dispatch = compute(first);
            for (end = first + 1u; end < count && compute(end) == dispatch;) ++end;
            if (!dispatch) {
                auto &rest = out.emplace_back();
                rest.kind = batch.kind;
                if (copy) rest.copies.assign(batch.copies.begin() + first, batch.copies.begin() + end);
                else rest.fills.assign(batch.fills.begin() + first, batch.fills.begin() + end);
                continue;
            }
            std::string err;
            const NativeCompiledKernel *k = kernel(!copy, err);
            if (!k) return make_native_objc_error(4, [NSString stringWithUTF8String:err.c_str()]);
            std::vector<ComputeDispatchItem> items;
            items.reserve(end - first);
            for (size_t i = first; i < end; ++i) {
                if (copy) {
                    const auto &c = batch.copies[i];
                    auto &item = items.emplace_back(blit_item(*k, c.size));
                    item.rawUserSgprs = 6u;
                    gm_native_compute_blit_pack_copy_sgprs(c.srcVA, c.dstVA, c.size, item.rawUserData);
                    item.bufferRanges = {range(c.srcBuf, c.srcVA, c.size, GM_NATIVE_HAZARD_ACCESS_READ),
                                         range(c.dstBuf, c.dstVA, c.size, GM_NATIVE_HAZARD_ACCESS_WRITE)};
                    item.managedCopy = c.managedCopy;
                    item.managedCopyLast = c.managedCopyLast;
                    item.managedBuf = c.managedCopy != ManagedCopyKind::None ? c.srcBuf : nil;
                    if (c.srcBuf) item.retainedBuffers.push_back(c.srcBuf);
                    if (c.dstBuf) item.retainedBuffers.push_back(c.dstBuf);
                } else {
                    const auto &f = batch.fills[i];
                    auto &item = items.emplace_back(blit_item(*k, f.size));
                    item.rawUserSgprs = 5u;
                    gm_native_compute_blit_pack_fill_sgprs(f.dstVA, f.size, f.value, item.rawUserData);
                    item.bufferRanges = {range(f.dstBuf, f.dstVA, f.size, GM_NATIVE_HAZARD_ACCESS_WRITE)};
                    if (f.dstBuf) item.retainedBuffers.push_back(f.dstBuf);
                }
            }
            append_compute_items(out, std::move(items));
        }
    }

    work.clear();
    bool sampled = false;
    for (auto &batch : out) {
        /* Timestamps are written by a compute IB, an empty one if there is none next to them. */
        const bool sample = batch.kind == ExecBatchKind::SampleTimestamp;
        if (sample && !batch.tsDstGpuVA) continue;
        if (sampled && !sample && batch.kind != ExecBatchKind::Compute)
            work.emplace_back().kind = ExecBatchKind::Compute;
        sampled = sample && (sampled || work.empty() || work.back().kind != ExecBatchKind::Compute);
        size_t regions = 0u, first = 0u;
        auto &items = batch.dispatches;
        const auto split = [&](size_t end) {
            auto &part = work.emplace_back();
            part.kind = ExecBatchKind::Compute;
            std::move(items.begin() + first, items.begin() + end, std::back_inserter(part.dispatches));
            first = end;
            regions = 0u;
        };
        for (size_t i = 0u; i < items.size(); ++i) {
            const size_t cost = items[i].useDispatchThreads || items[i].indirectThreads ? 8u : 1u;
            if (regions + cost > kMaxRegionsPerComputeIb) split(i);
            regions += cost;
        }
        if (first) split(items.size());
        else work.push_back(std::move(batch));
    }
    if (sampled) work.emplace_back().kind = ExecBatchKind::Compute;
    return nil;
}

/* Shared GL2 barrier decision + optional GARNET_NATIVE_GL2_TRACE=1 seqno-window trace. */
inline ComputeGl2BarrierDecision evaluate_compute_gl2_barriers_locked(
    const GarnetDeviceCore &core,
    bool managedNeedsGl2Inv,
    bool iosurfaceNeedsGl2Inv,
    bool hasCpuRead,
    bool hasCpuWrite,
    uint64_t curExtGen,
    uint64_t curCpuEpoch,
    ComputeGl2BarrierInput &outIn) {
    static const bool kStrictGl2 =
        native_strict_gl2_env_enabled(std::getenv("GARNET_NATIVE_STRICT_GL2"));
    static const bool kLazyStart =
        native_gl2_lazy_start_env(std::getenv("GARNET_NATIVE_LAZY_START_GL2"));
    static const bool kNoSkipStart =
        native_gl2_no_skip_start_env(std::getenv("GARNET_NATIVE_GL2_NO_SKIP_START"));
    static const bool kNoSkipEnd =
        native_gl2_no_skip_end_env(std::getenv("GARNET_NATIVE_GL2_NO_SKIP_END"));
    static const bool kIsWsGl2 = is_current_process_window_server();
    outIn = {};
    outIn.strict_gl2 = kStrictGl2;
    outIn.is_window_server = kIsWsGl2;
    outIn.allow_lazy_start = kLazyStart;
    outIn.no_skip_start = kNoSkipStart;
    outIn.no_skip_end = kNoSkipEnd;
    outIn.managed_needs_gl2_inv = managedNeedsGl2Inv;
    outIn.iosurface_needs_gl2_inv = iosurfaceNeedsGl2Inv;
    outIn.has_cpu_accessible_read = hasCpuRead;
    outIn.has_cpu_accessible_write = hasCpuWrite;
    outIn.external_dirty_gen = curExtGen;
    outIn.synced_external_gen = core.gl2SyncedExternalGen;
    outIn.cpu_wait_epoch = curCpuEpoch;
    outIn.synced_cpu_wait_epoch = core.gl2SyncedCpuWaitEpoch;
    return plan_compute_gl2_barriers(outIn);
}

inline void maybe_trace_compute_gl2_submit(
    uint64_t seq,
    const ComputeGl2BarrierInput &in,
    const ComputeGl2BarrierDecision &dec,
    size_t nDisp,
    const char * _Nullable firstFn) {
    static const bool kTrace = []() {
        const char *v = std::getenv("GARNET_NATIVE_GL2_TRACE");
        return v && v[0] == '1' && v[1] == '\0';
    }();
    if (!kTrace) return;
    const uint32_t seqLo = static_cast<uint32_t>(seq & 0xFFFFFFFFull);
    if (seqLo < 0x120u || seqLo > 0x1b0u) return;
    const int extDirty = (in.synced_external_gen < in.external_dirty_gen) ? 1 : 0;
    std::fprintf(stderr,
                 "[garnet-gl2] seq=0x%llx skip_start=%d skip_end=%d has_cpu_r=%d has_cpu_w=%d "
                 "ext_dirty=%d managed_inv=%d n_disp=%zu first_fn=%s\n",
                 static_cast<unsigned long long>(seq),
                 dec.skip_start_barrier ? 1 : 0,
                 dec.skip_end_host_barrier ? 1 : 0,
                 in.has_cpu_accessible_read ? 1 : 0,
                 in.has_cpu_accessible_write ? 1 : 0,
                 extDirty,
                 in.managed_needs_gl2_inv ? 1 : 0,
                 nDisp,
                 (firstFn && firstFn[0]) ? firstFn : "<unknown>");
}

inline void maybe_trace_compute_gl2_detail(
    uint64_t seq,
    const std::vector<ComputeDispatchItem> &dispatches,
    const std::vector<NativeCompiledKernel> &kernels,
    bool heapImages,
    bool untrackedImages) {
    static const bool kTrace = []() {
        const char *v = std::getenv("GARNET_NATIVE_GL2_TRACE");
        return v && v[0] == '1' && v[1] == '\0';
    }();
    if (!kTrace) return;
    const uint32_t seqLo = static_cast<uint32_t>(seq & 0xFFFFFFFFull);
    if (seqLo < 0x120u || seqLo > 0x1b0u) return;
    for (size_t i = 0u; i < dispatches.size(); ++i) {
        const auto &item = dispatches[i];
        const char *fn = (i < kernels.size() && !kernels[i].name.empty())
                             ? kernels[i].name.c_str()
                             : "<unknown>";
        std::fprintf(stderr,
                     "[garnet-gl2-detail] seq=0x%llx disp[%zu]=%s heap=%d untrack=%d "
                     "n_tex=%zu n_buf=%zu",
                     static_cast<unsigned long long>(seq), i, fn,
                     heapImages ? 1 : 0, untrackedImages ? 1 : 0,
                     item.textures.size(), item.retainedBuffers.size());
        for (size_t ti = 0u; ti < item.textures.size(); ++ti) {
            GarnetNativeTexture *tex = item.textures[ti];
            if (!tex) continue;
            const bool isW = (ti < item.textureWritten.size()) ? (item.textureWritten[ti] != 0u) : false;
            const auto &sl = [tex gmSurfaceLayout];
            std::fprintf(stderr, " tex[%zu](sm=%lu lin=%d dcc=%d w=%d)",
                         ti, static_cast<unsigned long>(tex.storageMode),
                         [tex gmIsLinear] ? 1 : 0,
                         (sl.valid && sl.gfx12_dcc_enabled) ? 1 : 0,
                         isW ? 1 : 0);
        }
        for (size_t bi = 0u; bi < item.retainedBuffers.size(); ++bi) {
            GarnetNativeBuffer *rb = item.retainedBuffers[bi];
            if (!rb) continue;
            /* Never call [rb gmBaseGpuVA] here: caller holds _core->runnerMutex. */
            std::fprintf(stderr, " buf[%zu](sm=%lu mvram=%d mdual=%d ro=%d len=%llu)",
                         bi, static_cast<unsigned long>(rb.storageMode),
                         [rb gmIsManagedVramResident] ? 1 : 0,
                         [rb gmIsManagedDualCopy] ? 1 : 0,
                         [rb gmIsReadOnly] ? 1 : 0,
                         static_cast<unsigned long long>(rb.length));
        }
        std::fprintf(stderr, "\n");
    }
}

/* GARNET_NATIVE_PROFILE={1,2,3} compute/commit/resource profiler. 3 adds the GPU time of each kernel. */
inline int native_profile_level() {
    static const int kLevel = []() -> int {
        const char *v = std::getenv("GARNET_NATIVE_PROFILE");
        if (!v || v[1] != '\0') return 0;
        return (v[0] >= '1' && v[0] <= '3') ? v[0] - '0' : 0;
    }();
    return kLevel;
}

inline bool native_profile_enabled() { return native_profile_level() > 0; }

struct NativeProfileState {
    struct KernelStats {
        uint64_t dispatches = 0ull;
        uint64_t total_groups = 0ull;
        uint32_t wave_size = 0u;
        uint32_t vgprs = 0u;
        uint32_t sgprs = 0u;
        uint32_t lds_bytes = 0u;
        uint32_t scratch_bytes = 0u;
        uint32_t code_dw = 0u;
        uint32_t max_tex = 0u;
        uint64_t partial_count = 0ull;
        uint64_t wmma_count = 0ull;
    };
    std::mutex mu;
    std::unordered_map<std::string, KernelStats> kernels;
    std::atomic<uint64_t> compute_cbs{0ull};
    std::atomic<uint64_t> compute_dispatches{0ull};
    std::atomic<uint64_t> hazard_override_zero_cbs{0ull};
    std::atomic<uint64_t> l0_barriers{0ull};
    std::atomic<uint64_t> host_barriers{0ull};
    std::atomic<uint64_t> barriers_elided{0ull};
    std::atomic<uint64_t> set_sh_elisions{0ull};
    std::atomic<uint64_t> inline_commits{0ull};
    std::atomic<uint64_t> async_commits{0ull};
    std::atomic<uint64_t> inline_retires{0ull};
    std::once_flag atexit_once;
    /* Level 3: GPU timestamps before the first and after each dispatch of a compute IB. */
    static constexpr uint32_t kTimeSlots = 4u << 20;
    struct TimedBatch { uint32_t firstSlot; std::vector<std::string> names; };
    NativeBuffer times = {};
    double timePeriodNs = 0.0;
    uint32_t timeSlots = 0u;
    std::vector<TimedBatch> timed;

    void print_gpu_times() {
        struct Row { double busy = 0.0, wait = 0.0, first = 0.0, last = 0.0, longest = 0.0; uint64_t n = 0u; };
        std::unordered_map<std::string, Row> rows;
        const auto *t = static_cast<const volatile uint64_t *>(times.cpu);
        if (!t) return;
        std::sort(timed.begin(), timed.end(),
                  [t](const TimedBatch &a, const TimedBatch &b) { return t[a.firstSlot] < t[b.firstSlot]; });
        uint64_t origin = 0ull, prev = 0ull;
        for (const auto &b : timed) {
            if (!origin) origin = prev = t[b.firstSlot];
            for (size_t i = 0u; i < b.names.size(); ++i) {
                const uint64_t from = t[b.firstSlot + i], to = t[b.firstSlot + i + 1u];
                if (!from || to < from) continue;
                /* Work of another queue can overlap; count each moment once. */
                const uint64_t start = std::max(from, prev);
                Row &r = rows[b.names[i]];
                const double ms = to > start ? static_cast<double>(to - start) * timePeriodNs / 1e6 : 0.0;
                if (!r.n++) r.first = static_cast<double>(from - origin) * timePeriodNs / 1e6;
                r.last = static_cast<double>(to - origin) * timePeriodNs / 1e6;
                r.busy += ms;
                r.longest = std::max(r.longest, ms);
                if (from > prev) r.wait += static_cast<double>(from - prev) * timePeriodNs / 1e6;
                prev = std::max(prev, to);
            }
        }
        std::vector<std::pair<std::string, Row>> sorted(rows.begin(), rows.end());
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto &a, const auto &b) { return a.second.busy > b.second.busy; });
        for (const auto &[name, r] : sorted)
            std::fprintf(stderr, "[garnet-prof-gpu] busy_ms=%.2f idle_before_ms=%.2f n=%llu avg_us=%.2f max_us=%.1f "
                         "first_ms=%.0f last_ms=%.0f fn=%s\n", r.busy, r.wait,
                         static_cast<unsigned long long>(r.n), r.busy * 1e3 / static_cast<double>(r.n),
                         r.longest * 1e3, r.first, r.last, name.c_str());
    }

    static NativeProfileState &instance() {
        static NativeProfileState *s = new NativeProfileState();
        return *s;
    }

    static void dump_atexit() {
        auto &s = instance();
        const int lvl = native_profile_level();
        std::fprintf(stderr,
                     "[garnet-prof] compute_cbs=%llu compute_dispatches=%llu hazard_override_zero_cbs=%llu "
                     "l0_barriers=%llu host_barriers=%llu barriers_elided=%llu set_sh_elisions=%llu "
                     "inline_commits=%llu async_commits=%llu inline_retires=%llu\n",
                     static_cast<unsigned long long>(s.compute_cbs.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.compute_dispatches.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.hazard_override_zero_cbs.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.l0_barriers.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.host_barriers.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.barriers_elided.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.set_sh_elisions.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.inline_commits.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.async_commits.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(s.inline_retires.load(std::memory_order_relaxed)));
        if (lvl >= 2) {
            const auto &rc = NativeResProfileCounters::instance();
            std::fprintf(stderr,
                         "[garnet-prof-res] tex_vram_tiled=%llu tex_vram_linear=%llu tex_gtt=%llu tex_dcc=%llu "
                         "buf_vram=%llu buf_gtt=%llu managed_up=%llu managed_rb=%llu tex_rep_comp=%llu "
                         "managed_gpu_up=%llu managed_gpu_rb=%llu queue_gpu_wait=%llu queue_cpu_wait=%llu\n",
                         static_cast<unsigned long long>(rc.tex_vram_tiled.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.tex_vram_linear.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.tex_gtt.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.tex_dcc.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.buf_vram.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.buf_gtt.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_sync_uploads.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_sync_readbacks.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.tex_replace_sync_compute.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_gpu_uploads.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_gpu_readbacks.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_queue_gpu_waits.load(std::memory_order_relaxed)),
                         static_cast<unsigned long long>(rc.managed_queue_cpu_waits.load(std::memory_order_relaxed)));
        }
        if (lvl >= 3) {
            std::lock_guard<std::mutex> lock(s.mu);
            s.print_gpu_times();
        }
        std::vector<std::pair<std::string, KernelStats>> rows;
        {
            std::lock_guard<std::mutex> lock(s.mu);
            rows.reserve(s.kernels.size());
            for (const auto &kv : s.kernels) rows.push_back(kv);
        }
        std::sort(rows.begin(), rows.end(), [lvl](const auto &a, const auto &b) {
            if (lvl >= 2) {
                if (a.second.total_groups != b.second.total_groups)
                    return a.second.total_groups > b.second.total_groups;
                return a.second.dispatches > b.second.dispatches;
            }
            if (a.second.dispatches != b.second.dispatches)
                return a.second.dispatches > b.second.dispatches;
            return a.second.total_groups > b.second.total_groups;
        });
        const size_t limit = (lvl >= 2) ? rows.size() : std::min<size_t>(rows.size(), 25u);
        for (size_t i = 0u; i < limit; ++i) {
            const auto &ks = rows[i].second;
            if (lvl >= 2) {
                std::fprintf(stderr,
                             "[garnet-prof] #%03zu disp=%llu groups=%llu wave=%u vgpr=%u sgpr=%u lds=%u "
                             "scratch=%u code_dw=%u tex=%u partial=%llu fn=%s\n",
                             i + 1u,
                             static_cast<unsigned long long>(ks.dispatches),
                             static_cast<unsigned long long>(ks.total_groups),
                             ks.wave_size, ks.vgprs, ks.sgprs, ks.lds_bytes, ks.scratch_bytes,
                             ks.code_dw, ks.max_tex,
                             static_cast<unsigned long long>(ks.partial_count),
                             rows[i].first.c_str());
            } else {
                std::fprintf(stderr,
                             "[garnet-prof] #%02zu disp=%llu groups=%llu wave=%u vgpr=%u lds=%u "
                             "scratch=%u partial=%llu wmma=%llu fn=%s\n",
                             i + 1u,
                             static_cast<unsigned long long>(ks.dispatches),
                             static_cast<unsigned long long>(ks.total_groups),
                             ks.wave_size, ks.vgprs, ks.lds_bytes, ks.scratch_bytes,
                             static_cast<unsigned long long>(ks.partial_count),
                             static_cast<unsigned long long>(ks.wmma_count),
                             rows[i].first.c_str());
            }
        }
    }

    void ensure_atexit() {
        std::call_once(atexit_once, []() { std::atexit(&NativeProfileState::dump_atexit); });
    }
};

inline void profile_record_compute_batch(
    const std::vector<ComputeDispatchItem> &dispatches,
    const std::vector<NativeCompiledKernel> &kernels,
    const std::vector<uint8_t> &hasPartial,
    bool hazardOverrideZero,
    const NativeSubmitResult &res) {
    if (!native_profile_enabled()) return;
    auto &s = NativeProfileState::instance();
    s.ensure_atexit();
    s.compute_cbs.fetch_add(1ull, std::memory_order_relaxed);
    s.compute_dispatches.fetch_add(dispatches.size(), std::memory_order_relaxed);
    if (hazardOverrideZero) s.hazard_override_zero_cbs.fetch_add(1ull, std::memory_order_relaxed);
    s.l0_barriers.fetch_add(res.l0_barriers, std::memory_order_relaxed);
    s.host_barriers.fetch_add(res.host_barriers, std::memory_order_relaxed);
    s.barriers_elided.fetch_add(res.barriers_elided, std::memory_order_relaxed);
    s.set_sh_elisions.fetch_add(res.set_sh_elisions, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(s.mu);
    for (size_t i = 0u; i < dispatches.size() && i < kernels.size(); ++i) {
        const auto &item = dispatches[i];
        const auto &k = kernels[i];
        const std::string key = k.name.empty() ? std::string("<unnamed>") : k.name;
        auto &st = s.kernels[key];
        st.dispatches += 1ull;
        const uint64_t g = static_cast<uint64_t>(std::max(1u, item.groups[0])) *
                           static_cast<uint64_t>(std::max(1u, item.groups[1])) *
                           static_cast<uint64_t>(std::max(1u, item.groups[2]));
        st.total_groups += g;
        st.wave_size = k.wave_size;
        st.vgprs = k.num_vgprs;
        st.sgprs = k.num_sgprs;
        st.lds_bytes = k.lds_bytes;
        st.scratch_bytes = k.scratch_bytes_per_wave;
        st.code_dw = static_cast<uint32_t>(k.code_size / 4u);
        const uint32_t nt = static_cast<uint32_t>(item.textures.size());
        if (nt > st.max_tex) st.max_tex = nt;
        if (i < hasPartial.size() && hasPartial[i]) st.partial_count += 1ull;
        if (key.find("wmma") != std::string::npos || key.find("WMMA") != std::string::npos)
            st.wmma_count += 1ull;
    }
}

/* Caller holds runnerMutex. */
inline void profile_add_gpu_times(NativeComputeRunner &runner, const std::vector<NativeCompiledKernel> &kernels,
                                  size_t dispatchCount, NativeSubmitOptions &opts) {
    if (native_profile_level() < 3 || !dispatchCount) return;
    auto &s = NativeProfileState::instance();
    std::lock_guard<std::mutex> lock(s.mu);
    if (!s.times.cpu) {
        uint32_t bits = 0u;
        std::string err;
        if (!runner.query_timestamp_caps(bits, s.timePeriodNs) ||
            !runner.alloc_buffer(NativeProfileState::kTimeSlots * 8ull, false, s.times, err) || !s.times.cpu)
            return;
        std::memset(s.times.cpu, 0, NativeProfileState::kTimeSlots * 8ull);
    }
    if (s.timeSlots + dispatchCount + 1u > NativeProfileState::kTimeSlots) return;
    NativeProfileState::TimedBatch batch{s.timeSlots, {}};
    for (size_t i = 0u; i <= dispatchCount; ++i) {
        opts.timestamp_writes.push_back(
            {static_cast<uint32_t>(i), s.times.gpu_va + (s.timeSlots + i) * 8ull, false, false});
        if (i < dispatchCount) batch.names.push_back(i < kernels.size() ? kernels[i].name : "<split>");
    }
    s.timeSlots += static_cast<uint32_t>(dispatchCount + 1u);
    s.timed.push_back(std::move(batch));
}

inline void profile_note_commit(bool isInline) {
    if (!native_profile_enabled()) return;
    auto &s = NativeProfileState::instance();
    s.ensure_atexit();
    if (isInline) s.inline_commits.fetch_add(1ull, std::memory_order_relaxed);
    else s.async_commits.fetch_add(1ull, std::memory_order_relaxed);
}

inline void profile_note_inline_retire() {
    if (!native_profile_enabled()) return;
    auto &s = NativeProfileState::instance();
    s.ensure_atexit();
    s.inline_retires.fetch_add(1ull, std::memory_order_relaxed);
}

inline bool compute_dispatch_buffer_may_write(const ComputeDispatchItem &d,
                                              GarnetNativeBuffer * _Nullable mbuf) {
    if (!mbuf) return true;
    return native_compute_buffer_may_write(
        [mbuf gmBaseGpuVA], static_cast<uint64_t>(mbuf.length),
        d.bufferVAs.empty() ? nullptr : d.bufferVAs.data(), d.bufferVAs.size(),
        d.bufferAccessFlags.empty() ? nullptr : d.bufferAccessFlags.data(), d.bufferAccessFlags.size(),
        d.bufferRanges.empty() ? nullptr : d.bufferRanges.data(), d.bufferRanges.size());
}

/* Shared Compute UMQ fast-path submitter for >= 64 KiB BlitCopy and BlitFill runs. */
struct ComputeBlitRunEnv {
    GarnetDeviceCore *core = nullptr;
    GarnetNativeCommandQueue * _Nullable queue = nil;
    const std::vector<ExecBatch> *work = nullptr;
    size_t batchIdx = 0u;
    bool hasKernelTimelineDag = false;
    NativeTimelineEvent * _Nullable queueTl = nullptr;
    std::vector<NativeTimelineSubmitWait> *pendingKernelWaits = nullptr;
    uint64_t timeoutNS = process_gpu_wait_limit_ns();
    uint64_t remainingWaitNS = process_gpu_wait_limit_ns();
    bool managedNeedsGl2Inv = false;
    std::function<NSError * _Nullable(const CrossEngineOrderPlan &, const char *)> waitCrossEngineCpu;
    std::function<void(PendingGpuEngine, uint64_t, uint64_t, NativeSubmitResult &)> recordTicket;
    bool signalForOtherQueues = false;
};

inline NSError * _Nullable submit_compute_blit_run(
    const ComputeBlitRunEnv &env,
    bool isFill,
    const gm_native_blit_op_span_t *spans,
    const uint8_t * _Nullable fillValues,
    size_t totalCount,
    bool hasCpuRead,
    bool hasCpuWrite,
    bool commitSignal) {
    if (!env.core || !spans || totalCount == 0u) return nil;
    GarnetDeviceCore *core = env.core;
    GarnetNativeCommandQueue *queue = env.queue;
    const char *label = isFill ? "BlitFillCompute" : "BlitCopyCompute";

    for (size_t chunkStart = 0u; chunkStart < totalCount; chunkStart += kMaxRegionsPerComputeIb) {
        const size_t chunkEnd = std::min(totalCount, chunkStart + kMaxRegionsPerComputeIb);
        const size_t count = chunkEnd - chunkStart;
        const bool isFinalChunk = (chunkEnd == totalCount);

        std::vector<NativeTimelineSubmitWait> computeKernelWaits;
        if (env.pendingKernelWaits && !env.pendingKernelWaits->empty()) {
            auto waitPlan = plan_compute_kernel_waits(
                *env.pendingKernelWaits, env.hasKernelTimelineDag, kTimelineMaxDeps);
            if (!waitPlan.ok) {
                return make_native_objc_error(
                    4, waitPlan.error.empty()
                           ? @"invalid compute blit timeline wait"
                           : [NSString stringWithUTF8String:waitPlan.error.c_str()]);
            }
            if (waitPlan.needs_cpu_flush) {
                for (const auto &kw : waitPlan.cpu_fallback_waits) {
                    if (!kw.event) continue;
                    if (kw.event->wait(kw.value, env.remainingWaitNS, nullptr) !=
                        TimelineWaitStatus::Satisfied) {
                        return make_native_objc_error(4, @"compute blit timeline wait fallback failed");
                    }
                }
            }
            computeKernelWaits = std::move(waitPlan.gpu_submit_waits);
            env.pendingKernelWaits->clear();
        }

        CrossEngineOrderPlan computeOrder{};
        bool sdmaTimeline = false;
        if (queue) {
            {
                std::lock_guard<std::mutex> lock(core->runnerMutex);
                sdmaTimeline = core->runner && core->runner->has_sdma_timeline();
            }
            CrossEngineCaps caps{};
            caps.has_kernel_timeline_dag = (env.hasKernelTimelineDag && env.queueTl != nullptr);
            caps.sdma_supports_timeline_dag = sdmaTimeline;
            caps.target_supports_timeline = true;
            computeOrder = plan_cross_engine_order(
                PendingGpuEngine::Compute, [queue gmEngineStateSnapshot], caps);
            if (env.waitCrossEngineCpu) {
                if (NSError *oe = env.waitCrossEngineCpu(computeOrder, label)) return oe;
            }
            if (computeOrder.gpu_timeline_wait_val != 0ull && env.queueTl) {
                if (computeKernelWaits.size() < kTimelineMaxDeps) {
                    computeKernelWaits.push_back({env.queueTl, computeOrder.gpu_timeline_wait_val, 0u});
                } else if (env.queueTl->wait(computeOrder.gpu_timeline_wait_val,
                                             env.remainingWaitNS, nullptr) !=
                           TimelineWaitStatus::Satisfied) {
                    return make_native_objc_error(
                        4, @"cross-engine compute blit timeline wait fallback failed");
                }
            }
        }

        NativeSubmitOptions copts{};
        copts.timeout_ns = env.timeoutNS;
        copts.waits = std::move(computeKernelWaits);
        uint64_t computeTlSig = 0ull;
        if (commitSignal && isFinalChunk && queue && env.queueTl &&
            computeOrder.emit_gpu_timeline_signal &&
            copts.signals.size() < kTimelineMaxDeps) {
            const auto qSnap = [queue gmEngineStateSnapshot];
            bool needQueueTlSig = env.signalForOtherQueues ||
                (qSnap.last_gfx_seq != 0ull || qSnap.last_gfx_tl_val != 0ull);
            if (env.work) {
                for (size_t k = env.batchIdx + 1u; !needQueueTlSig && k < env.work->size(); ++k) {
                    const auto kind = (*env.work)[k].kind;
                    if (kind == ExecBatchKind::RenderPass ||
                        (sdmaTimeline && (kind == ExecBatchKind::BlitCopy ||
                                          kind == ExecBatchKind::BlitFill))) {
                        needQueueTlSig = true;
                    }
                }
            }
            if (needQueueTlSig) {
                computeTlSig = [queue gmAllocQueueTimelineVal];
                copts.signals.push_back({env.queueTl, computeTlSig, 0u});
            }
        }

        std::unique_ptr<bool[]> barriers(new bool[count]());
        gm_native_blit_plan_parallel_barriers(spans + chunkStart, count, barriers.get());

        static const bool kEnvSyncSubmit = []() {
            const char *v = std::getenv("GARNET_NATIVE_SYNC_SUBMIT");
            return v && v[0] == '1';
        }();
        if (kEnvSyncSubmit) {
            copts.force_async_submit = true;
        }

        std::string kerr;
        uint64_t cseq = 0ull;
        NativeSubmitResult cres;
        {
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            const auto *k = ensure_meta_buffer_blit_kernel_locked(*core, isFill, kerr);
            if (!k) {
                return make_native_objc_error(
                    4, [NSString stringWithFormat:@"Compute blit kernel unavailable: %s", kerr.c_str()]);
            }
            std::vector<NativeDispatchSpec> specs;
            specs.reserve(count);
            for (size_t i = 0u; i < count; ++i) {
                const auto &s = spans[chunkStart + i];
                NativeDispatchSpec sp{};
                sp.kernel = k;
                sp.threads[0] = 64u;
                sp.groups[0] = gm_native_compute_blit_groups_x(s.byte_count);
                sp.use_raw_user_data = true;
                sp.concurrent = true;
                sp.barrier_before = barriers[i];
                if (isFill) {
                    sp.raw_num_user_sgprs = 5u;
                    const uint8_t fv = fillValues ? fillValues[chunkStart + i] : 0u;
                    gm_native_compute_blit_pack_fill_sgprs(s.dst_va, s.byte_count, fv, sp.raw_user_data);
                } else {
                    sp.raw_num_user_sgprs = 6u;
                    gm_native_compute_blit_pack_copy_sgprs(s.src_va, s.dst_va, s.byte_count, sp.raw_user_data);
                }
                specs.push_back(std::move(sp));
            }
            const uint64_t curExtGen =
                core->gl2ExternalDirtyGen.load(std::memory_order_acquire) + core->runner->sdma_write_gen();
            const uint64_t curCpuEpoch = core->gl2CpuWaitEpoch.load(std::memory_order_acquire);
            ComputeGl2BarrierInput gl2In{};
            const auto gl2Dec = evaluate_compute_gl2_barriers_locked(
                *core, env.managedNeedsGl2Inv, false, hasCpuRead, hasCpuWrite,
                curExtGen, curCpuEpoch, gl2In);
            copts.skip_start_barrier = gl2Dec.skip_start_barrier;
            copts.skip_end_host_barrier = gl2Dec.skip_end_host_barrier;
            cres = core->runner->run_dispatches_async(specs, copts, cseq);
            maybe_trace_compute_gl2_submit(cseq, gl2In, gl2Dec, specs.size(),
                                           isFill ? "gm_meta_buffer_fill" : "gm_meta_buffer_copy");
            if (cres.ok && !copts.skip_start_barrier) {
                core->gl2SyncedExternalGen = curExtGen;
                core->gl2SyncedCpuWaitEpoch = curCpuEpoch;
            }
        }
        if (cres.ok && kEnvSyncSubmit && cseq != 0ull) {
            std::string werr;
            if (!core->runner->wait_seqno(cseq, copts.timeout_ns, werr)) {
                cres.ok = false;
                cres.error = werr.empty() ? "wait_seqno failed" : werr;
            }
        }
        if (env.recordTicket) {
            env.recordTicket(PendingGpuEngine::Compute, cseq, 0ull, cres);
        }
        if (!cres.ok) {
            return make_native_objc_error(
                4, [NSString stringWithFormat:@"Compute blit failed: %s", cres.error.c_str()]);
        }
        if (queue) {
            [queue gmSetLastComputeSeq:cseq tlVal:computeTlSig];
        }
    }
    return nil;
}

/* Everything the render-pass flush needs from the enclosing command-buffer submit loop. */
struct RenderPassGroupEnv {
    GarnetDeviceCore *core = nullptr;
    GarnetNativeCommandQueue * _Nullable queue = nil;
    std::vector<id> *retainList = nullptr;
    std::mutex *stateMutex = nullptr;
    std::vector<void (^)(BOOL)> *postRetireCallbacks = nullptr;
    BOOL *retirementUnconfirmed = nullptr;
    const NativeTimelineBackendOps *tlOps = nullptr;
    const NativeTimelineRoPage * _Nullable tlRoPage = nullptr;
    bool hasKernelTimelineDag = false;
    NativeTimelineEvent * _Nullable queueTl = nullptr;
    std::vector<NativeTimelineSubmitWait> *pendingKernelWaits = nullptr;
    bool isWs = false;
    bool asyncRender = false;
    std::function<NSError * _Nullable(void)> flushPendingHostWaits;
    std::function<NSError * _Nullable(void)> flushKernelWaitsForNonTimelineEngine;
    std::function<NSError * _Nullable(void)> flushPendingTicketsNow;
    std::function<NSError * _Nullable(const CrossEngineOrderPlan &, const char *)> waitCrossEngineCpu;
    std::function<void(size_t, NSError *)> poisonAllRemaining;
    std::function<void(GarnetNativeTexture *, bool)> syncIoSurfaceAlias;
};

/* GARNET_NO_RENDER_COALESCE=1 kill-switch. */
inline bool render_coalesce_env_kill_switch() {
    return gm_native_render_coalesce_env_disabled(
        std::getenv("GARNET_NO_RENDER_COALESCE"));
}

/* Mirrors one deferred render pass into the pure host-testable decision input. */
inline gm_native_render_coalesce_pass_info_t render_coalesce_pass_info(
    const gm::native::render_detail::RenderPassPrepareBlock &capability,
    bool barrierAtEnd) {
    gm_native_render_coalesce_pass_info_t info = {};
    const auto &meta = capability.meta;
    info.is_render_pass = true;
    info.eligible = meta.can_coalesce();
    info.has_mid_pass_fences = meta.hasMidPassFences;
    info.has_fence_boundary = meta.hasFenceBoundary || barrierAtEnd;
    info.cross_wrapper_alias_hazard = false;
    info.resource_hazard = false;
    info.has_task_draws = meta.hasTaskDraws;
    info.writes_ioaccel_vram = meta.writesIoAccelVram;
    info.draw_count = meta.drawCount;
    info.subpass_count_estimate =
        meta.subpassCountEstimate ? meta.subpassCountEstimate : 1u;
    return info;
}

/* Executes one RenderPass batch, or a coalesced group of consecutive compatible
 * RenderPass batches as a single multi-subpass GFX IB. Returns the number of
 * batches consumed, or 0 with *outError set (and remaining batches poisoned). */
template <typename BatchVec, typename PendingOut, typename IsRenderPassFn>
size_t flush_render_pass_batches(const RenderPassGroupEnv &env,
                                 BatchVec &work,
                                 size_t batchIdx,
                                 PendingOut &outPending,
                                 IsRenderPassFn &&isRenderPass,
                                 bool managedNeedsGl2Inv,
                                 NSError * _Nullable * _Nullable outError) {
    using namespace gm::native::render_detail;
    if (outError) *outError = nil;
    auto &batch = work[batchIdx];
    auto fail = [&](NSError *err) -> size_t {
        if (env.poisonAllRemaining) env.poisonAllRemaining(batchIdx, err);
        if (outError) *outError = err;
        return 0u;
    };

    if (NSError *he = env.flushPendingHostWaits()) {
        return fail(he);
    }
    GarnetNativeCommandQueue *queue = env.queue;
    GarnetDeviceCore *core = env.core;
    const bool asyncRender = env.asyncRender;

    /* Scan ahead across consecutive compatible RenderPass batches. */
    const bool killSwitch = render_coalesce_env_kill_switch();
    const gm_native_render_coalesce_caps_t caps =
        gm_native_render_coalesce_default_caps(!killSwitch);
    size_t endIdx = batchIdx + 1u;
    bool groupable = !killSwitch && batch.renderPrepare &&
                     batch.renderPrepare->meta.can_coalesce() &&
                     !batch.barrierAtEnd;
    bool groupHasTaskDraws = batch.renderHasTaskDraws;
    bool groupWritesIoAccelVram = batch.renderWritesIoAccelVram;
    if (groupable) {
        gm_native_render_coalesce_group_state_t groupState = {};
        const auto firstInfo =
            render_coalesce_pass_info(*batch.renderPrepare, false);
        const auto firstDecision =
            gm_native_render_coalesce_decide(&groupState, &firstInfo, &caps);
        if (firstDecision == GM_NATIVE_RENDER_COALESCE_START ||
            firstDecision == GM_NATIVE_RENDER_COALESCE_APPEND) {
            gm_native_render_coalesce_accept(&groupState, &firstInfo);
            while (endIdx < work.size()) {
                if (!isRenderPass(endIdx)) break;
                if (work[endIdx - 1u].barrierAtEnd) break;
                if (!work[endIdx].renderPrepare) break;
                auto nextInfo = render_coalesce_pass_info(
                    *work[endIdx].renderPrepare, work[endIdx].barrierAtEnd);
                for (size_t k = batchIdx; k < endIdx; ++k) {
                    if (work[k].renderPrepare &&
                        work[k].renderPrepare->meta.must_split_before(work[endIdx].renderPrepare->meta)) {
                        nextInfo.resource_hazard = true;
                        break;
                    }
                }
                const auto decision =
                    gm_native_render_coalesce_decide(&groupState, &nextInfo, &caps);
                if (decision != GM_NATIVE_RENDER_COALESCE_APPEND) break;
                gm_native_render_coalesce_accept(&groupState, &nextInfo);
                groupHasTaskDraws = groupHasTaskDraws || work[endIdx].renderHasTaskDraws;
                groupWritesIoAccelVram =
                    groupWritesIoAccelVram || work[endIdx].renderWritesIoAccelVram;
                ++endIdx;
            }
        } else {
            groupable = false;
        }
    }
    const size_t groupSize = endIdx - batchIdx;
    const bool useCoalescedGroup = groupable && groupSize > 1u;

    gm::native::mtl::RenderPassSubmitCtx rctx{};
    rctx.allow_async_render = asyncRender;
    rctx.managed_needs_gl2_inv = managedNeedsGl2Inv;

    gm::native::CrossEngineOrderPlan gfxOrder{};
    uint64_t gfxTlSig = 0ull;
    auto &pendingKernelWaits = *env.pendingKernelWaits;
    if (queue) {
        gm::native::CrossEngineCaps engineCaps{};
        engineCaps.has_kernel_timeline_dag =
            (asyncRender && env.hasKernelTimelineDag && env.queueTl != nullptr);
        engineCaps.sdma_supports_timeline_dag = false;
        /* Mesa chains ACE->link_dep->GFX serially whenever gang timeline deps are
         * non-empty, which can deadlock the bounded 1024-entry task ring. Keep
         * Task+Mesh gang passes on CPU-drained cross-engine waits + concurrent
         * empty-dep gang submit until concurrent kernel gang timelines exist. */
        engineCaps.target_supports_timeline = asyncRender && !groupHasTaskDraws;
        gfxOrder = gm::native::plan_cross_engine_order(
            gm::native::PendingGpuEngine::Gfx,
            [queue gmEngineStateSnapshot], engineCaps);
        if (NSError *oe = env.waitCrossEngineCpu(gfxOrder, "RenderPass")) {
            return fail(oe);
        }
        if (!asyncRender) {
            /* Preserve strict sync boundary when GARNET_NATIVE_ASYNC_RENDER is off. */
            if (NSError *ke = env.flushKernelWaitsForNonTimelineEngine()) {
                return fail(ke);
            }
            if (NSError *te = env.flushPendingTicketsNow()) {
                return fail(te);
            }
        } else {
            if (engineCaps.target_supports_timeline && !pendingKernelWaits.empty()) {
                auto waitPlan = gm::native::plan_compute_kernel_waits(
                    pendingKernelWaits, engineCaps.has_kernel_timeline_dag,
                    gm::native::kTimelineMaxDeps);
                if (!waitPlan.ok) {
                    NSError *perr = gm::native::mtl::make_native_objc_error(
                        4, waitPlan.error.empty()
                               ? @"invalid render timeline wait"
                               : [NSString stringWithUTF8String:waitPlan.error.c_str()]);
                    return fail(perr);
                }
                if (waitPlan.needs_cpu_flush) {
                    for (const auto &kw : waitPlan.cpu_fallback_waits) {
                        if (!kw.event) continue;
                        if (kw.event->wait(kw.value, outPending.timeoutNS, nullptr) !=
                            gm::native::TimelineWaitStatus::Satisfied) {
                            NSError *kerr = gm::native::mtl::make_native_objc_error(
                                4, @"render timeline wait fallback failed");
                            return fail(kerr);
                        }
                    }
                }
                rctx.timeline_waits = std::move(waitPlan.gpu_submit_waits);
                pendingKernelWaits.clear();
            } else if (!pendingKernelWaits.empty()) {
                if (NSError *ke = env.flushKernelWaitsForNonTimelineEngine()) {
                    return fail(ke);
                }
            }
            if (gfxOrder.gpu_timeline_wait_val != 0ull && env.queueTl) {
                if (rctx.timeline_waits.size() < gm::native::kTimelineMaxDeps) {
                    rctx.timeline_waits.push_back(
                        {env.queueTl, gfxOrder.gpu_timeline_wait_val, 0u});
                } else if (env.queueTl->wait(gfxOrder.gpu_timeline_wait_val,
                                             outPending.timeoutNS, nullptr) !=
                           gm::native::TimelineWaitStatus::Satisfied) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, @"cross-engine GFX timeline wait fallback failed");
                    return fail(ret);
                }
            }
            if (env.queueTl && gfxOrder.emit_gpu_timeline_signal &&
                rctx.timeline_signals.size() < gm::native::kTimelineMaxDeps) {
                /* Keep pure-GFX queues on Same-VMID UMQ; only emit queueTl signal when
                 * Compute is active on this queue or follows later in this command buffer. */
                const auto qSnap = [queue gmEngineStateSnapshot];
                bool needQueueTlSig = groupWritesIoAccelVram ||
                    (qSnap.last_compute_seq != 0ull ||
                     qSnap.last_compute_tl_val != 0ull);
                for (size_t k = endIdx; !needQueueTlSig && k < work.size(); ++k) {
                    if (work[k].kind == ExecBatchKind::Compute ||
                        work[k].kind == ExecBatchKind::BlitCopy ||
                        work[k].kind == ExecBatchKind::BlitFill) {
                        needQueueTlSig = true;
                    }
                }
                if (needQueueTlSig) {
                    gfxTlSig = [queue gmAllocQueueTimelineVal];
                    rctx.timeline_signals.push_back({env.queueTl, gfxTlSig, 0u});
                }
            }
        }
    } else {
        if (NSError *ke = env.flushKernelWaitsForNonTimelineEngine()) {
            return fail(ke);
        }
        if (NSError *te = env.flushPendingTicketsNow()) {
            return fail(te);
        }
    }

    rctx.on_iosurface_use = env.syncIoSurfaceAlias;
    const bool allowRenderGpuWait = asyncRender && !groupHasTaskDraws;
    rctx.on_iosurface_fence = [&](uint64_t tok, uint64_t val,
                                  std::vector<gm::native::NativeTimelineSubmitWait> &waits) {
        gm::native::mtl::attach_external_iosurface_fence_wait(
            core, *env.tlOps, env.tlRoPage, env.hasKernelTimelineDag,
            outPending.timeoutNS, tok, val, allowRenderGpuWait,
            outPending.importedWaitTimelines, waits);
    };
    if (gfxTlSig != 0ull && env.queueTl != nullptr) {
        rctx.publish_syncobj_handle = env.queueTl->kernel_handle();
        rctx.publish_fence_value = gfxTlSig;
    }

    gm::native::mtl::RenderPassSubmitOut rout{};
    NSError *rerr = nil;
    if (useCoalescedGroup) {
        RenderPassCoalesceGroup group;
        group.sharedCtx = rctx;
        std::vector<RenderPassCoalesceBlock *> blocks;
        blocks.reserve(groupSize);
        for (size_t k = batchIdx; k < endIdx; ++k) {
            RenderPassCoalesceBlock &b = group.add_block(*work[k].renderPrepare);
            blocks.push_back(&b);
        }
        for (RenderPassCoalesceBlock *b : blocks) {
            NSError *e = b->capability.prepare
                             ? b->capability.prepare(*b)
                             : render_coalesce_prepare_block(group, *b);
            if (e) {
                rerr = e;
                break;
            }
        }
        if (rerr) {
            render_coalesce_abandon(group, nullptr);
        } else if (!group.core) {
            rerr = gm::native::mtl::make_native_objc_error(
                2, @"render coalesce group has no device core");
            render_coalesce_abandon(group, nullptr);
        } else {
            gm::native::NativeGfxRenderPassSpec batchSpec;
            {
                std::lock_guard<std::mutex> lock(group.core->gfxMutex);
                for (RenderPassCoalesceBlock *b : blocks) {
                    NSError *e = b->capability.append
                                     ? b->capability.append(*b, batchSpec)
                                     : render_coalesce_append_block(group, *b, batchSpec);
                    if (e) {
                        rerr = e;
                        break;
                    }
                }
                if (!rerr) {
                    batchSpec.required_scratch_bytes_per_wave =
                        group.requiredScratchBytesPerWave;
                    batchSpec.required_task_scratch_bytes_per_wave =
                        group.requiredTaskScratchBytesPerWave;
                    rerr = render_coalesce_submit_group(group, batchSpec);
                }
                if (rerr) {
                    render_coalesce_abandon_locked(group, &batchSpec);
                }
            }
            if (!rerr) rout = std::move(group.submitOut);
        }
        group.clear();
    } else if (batch.renderBlock) {
        rerr = batch.renderBlock(rctx, rout);
    }

    if (rout.has_unpublished_iosurface_write) {
        outPending.hasUnpublishedIoSurfaceWrite = true;
    }
    if (!rout.retained_objects.empty()) {
        env.retainList->insert(env.retainList->end(),
                               rout.retained_objects.begin(),
                               rout.retained_objects.end());
    }
    if (rout.retirement_unconfirmed) {
        std::lock_guard<std::mutex> lock(*env.stateMutex);
        *env.retirementUnconfirmed = YES;
    }
    if (rout.post_retire_block) {
        std::lock_guard<std::mutex> lock(*env.stateMutex);
        env.postRetireCallbacks->push_back([rout.post_retire_block copy]);
    }
    if (rout.ticket.seqno != 0ull || rout.ticket.comp_seqno != 0ull) {
        outPending.addSubmitted(rout.ticket);
        if (queue) {
            [queue gmSetLastGfxSeq:rout.ticket.seqno
                           compSeq:rout.ticket.comp_seqno
                             tlVal:(rout.signal_committed ? gfxTlSig : 0ull)];
        }
    }
    if (rerr) {
        return fail(rerr);
    }
    return groupSize;
}

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMMAND_RENDER_COALESCE_H */
