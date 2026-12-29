/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_managed_copy.h - Runs the copies between the CPU-side and VRAM-side
 * halves of a Managed buffer on the GPU, inside the command buffer that needs them.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MANAGED_COPY_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MANAGED_COPY_H

#ifndef __OBJC__
#error "gm_native_objc_managed_copy.h requires Objective-C++"
#endif

#import "gm_native_objc_command_render_coalesce.h"
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_render_encoder_internal.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

/* Puts taken ranges back when the command buffer fails before the copies reach the GPU. */
class ManagedCopyGuard {
public:
    ManagedCopyGuard() = default;
    ManagedCopyGuard(const ManagedCopyGuard &) = delete;
    ManagedCopyGuard &operator=(const ManagedCopyGuard &) = delete;
    ~ManagedCopyGuard() {
        for (const auto &e : open_) {
            if (e.second == ManagedCopyKind::Upload) [e.first gmAbandonManagedUpload];
            else [e.first gmMarkManagedGpuWritten];
        }
    }

    void opened(GarnetNativeBuffer *buf, ManagedCopyKind kind) { open_.emplace_back(buf, kind); }

    /* Some upload is for a buffer that other queues use too: the copies have to signal the timeline. */
    bool wantsSignal() const { return wantsSignal_; }
    void setWantsSignal() { wantsSignal_ = true; }
    void keep(std::shared_ptr<NativeTimelineEvent> timeline) { timelines_.push_back(std::move(timeline)); }

    /* `firstTlVal`: the queue's next timeline value before this batch was submitted. */
    void submitted(const ExecBatch &batch, GarnetNativeCommandQueue * _Nullable queue, uint64_t firstTlVal) {
        if (open_.empty()) return;
        const QueueEngineState state = queue ? [queue gmEngineStateSnapshot] : QueueEngineState{};
        const uint64_t signaled = std::max(state.last_compute_tl_val, state.last_sdma_tl_val);
        Published p{state, queue ? [queue gmQueueTimeline] : nullptr, signaled >= firstTlVal ? signaled : 0ull};
        for (const auto &d : batch.dispatches) close(d.managedBuf, d.managedCopy, p);
        for (const auto &c : batch.copies) close(c.srcBuf, c.managedCopy, p);
    }

private:
    struct Published {
        QueueEngineState state;
        std::shared_ptr<NativeTimelineEvent> timeline;
        uint64_t timelineValue = 0ull;
    };

    void close(GarnetNativeBuffer * _Nullable buf, ManagedCopyKind kind, const Published &p) {
        if (!buf || kind == ManagedCopyKind::None) return;
        const auto it = std::find_if(open_.begin(), open_.end(), [&](const auto &e) {
            return e.first == buf && e.second == kind;
        });
        if (it == open_.end()) return;
        if (kind == ManagedCopyKind::Upload)
            [buf gmPublishManagedUploadWithComputeSeq:p.state.last_compute_seq
                                              sdmaSeq:p.state.last_sdma_seq
                                             timeline:p.timeline
                                        timelineValue:p.timelineValue];
        open_.erase(it);
    }

    std::vector<std::pair<GarnetNativeBuffer *, ManagedCopyKind>> open_;
    std::vector<std::shared_ptr<NativeTimelineEvent>> timelines_; /* of waits handed to the GPU */
    bool wantsSignal_ = false;
};

inline GarnetNativeBuffer * _Nullable managed_buffer(id _Nullable obj) {
    if (!obj || ![obj isKindOfClass:[GarnetNativeBuffer class]]) return nil;
    GarnetNativeBuffer *buf = static_cast<GarnetNativeBuffer *>(obj);
    return [buf gmIsManagedDualCopy] ? buf : nil;
}

/* Calls fn(buffer, may_write) for the Managed buffers of a dispatch that `memo` does not cover yet.
 * Stops at the first error. */
template <typename Fn>
inline NSError * _Nullable for_each_managed_buffer(const ComputeDispatchItem &d, ManagedUseMemo &memo, Fn &&fn) {
    using Use = ManagedUseMemo::Use;
    for (GarnetNativeBuffer *buf : d.retainedBuffers) {
        if (!buf) continue;
        const void *key = (__bridge const void *)buf;
        const Use seen = memo.seen(key);
        if (seen == Use::Write || seen == Use::Unmanaged) continue;
        if (seen == Use::None && !managed_buffer(buf)) {
            memo.record(key, Use::Unmanaged);
            continue;
        }
        const bool mayWrite = compute_dispatch_buffer_may_write(d, buf);
        if (seen == Use::Read && !mayWrite) continue;
        if (NSError *e = fn(buf, mayWrite)) return e;
        memo.record(key, mayWrite ? Use::Write : Use::Read);
    }
    for (size_t i = 0u; i < d.textures.size(); ++i) {
        GarnetNativeTexture *tex = d.textures[i];
        GarnetNativeBuffer *parent = tex ? managed_buffer(([tex gmRootTexture] ?: tex).buffer) : nil;
        if (!parent) continue;
        if (NSError *e = fn(parent, i < d.textureWritten.size() ? d.textureWritten[i] != 0u : true)) return e;
    }
    return nil;
}

/* Uploads what is still pending, marks GPU writes and consumes the readbacks of one batch, in order. */
inline NSError * _Nullable sync_managed_buffers_for_batch(
    const std::vector<id> &retainList, size_t &retainListSynced, const ExecBatch &b,
    bool consumeGl2Inv, ManagedCopyGuard &guard, bool &outNeedsGl2Inv) {
    const auto sync = [&](GarnetNativeBuffer *buf, bool mayWrite) {
        return sync_managed_dual_copy_buf(buf, mayWrite, consumeGl2Inv, outNeedsGl2Inv);
    };
    const auto readback = [&](GarnetNativeBuffer *buf) {
        if ([buf gmConsumeManagedReadback]) guard.opened(buf, ManagedCopyKind::Readback);
    };
    for (size_t i = retainListSynced; i < retainList.size(); ++i) {
        if (GarnetNativeBuffer *buf = managed_buffer(retainList[i]))
            if (NSError *e = sync(buf, true)) return e;
    }
    if (consumeGl2Inv) retainListSynced = retainList.size();
    ManagedUseMemo memo;
    for (const auto &d : b.dispatches) {
        if (d.managedCopy == ManagedCopyKind::Readback) {
            readback(d.managedBuf);
            memo.clear();
        }
        if (d.managedCopy != ManagedCopyKind::None) continue;
        if (NSError *e = for_each_managed_buffer(d, memo, sync)) return e;
    }
    for (const auto &c : b.copies) {
        if (c.managedCopy == ManagedCopyKind::Readback) readback(c.srcBuf);
        if (c.managedCopy != ManagedCopyKind::None) continue;
        if (NSError *e = sync(c.srcBuf, false)) return e;
        if (NSError *e = sync(c.dstBuf, true)) return e;
    }
    for (const auto &f : b.fills) {
        if (NSError *e = sync(f.dstBuf, true)) return e;
    }
    return nil;
}

/* Turns the Managed copies of a command buffer into ordinary blit copies before batches are planned:
 * uploads go in front of the first batch that uses the buffer, readbacks stay where
 * synchronizeResource: recorded them. The planner then joins both to the compute work around them. */
inline NSError * _Nullable resolve_managed_copies(
    GarnetDeviceCore &core, GarnetNativeCommandQueue * _Nullable queue, uint64_t timeoutNS,
    const std::vector<id> &retainList, ManagedCopyGuard &guard,
    std::vector<NativeTimelineSubmitWait> * _Nullable gpuWaits, std::vector<ExecBatch> &work) {
    if (core.managedDualCopyCount.load(std::memory_order_relaxed) == 0u) return nil;
    const void *owner = (__bridge const void *)queue;
    std::vector<GarnetNativeBuffer *> written;
    bool unknownWrites = false; /* an earlier batch does not say what it writes */
    std::vector<BlitCopyItem> uploads;
    const auto use = [&](GarnetNativeBuffer *buf, bool mayWrite) -> NSError * {
        if (!managed_buffer(buf)) return nil;
        /* Another queue can take the upload at any moment. Whether it did is known only from the same
         * look at the buffer that found nothing left to take, so order behind it after that. */
        for (;;) {
            BOOL foreign = NO;
            bool shared = false;
            if ([buf gmTakeManagedUploadForOwner:owner copies:&uploads foreign:&foreign shared:&shared]) {
                guard.opened(buf, ManagedCopyKind::Upload);
                if (shared) guard.setWantsSignal();
            }
            if (!foreign) break;
            NSError *err = nil;
            BOOL repeated = NO;
            ManagedUploadGpuWait gpuWait;
            if (![buf gmOrderManagedUploadForOwner:owner repeated:&repeated gpuWait:(gpuWaits ? &gpuWait : nullptr)
                                         timeoutNS:timeoutNS error:&err]) return err;
            if (gpuWait.timeline) {
                /* The first submission waits for it; the queue orders everything after that. */
                const auto it = std::find_if(gpuWaits->begin(), gpuWaits->end(), [&](const auto &w) {
                    return w.event == gpuWait.timeline.get();
                });
                if (it == gpuWaits->end()) gpuWaits->push_back({gpuWait.timeline.get(), gpuWait.value, 0u});
                else it->value = std::max(it->value, gpuWait.value);
                guard.keep(std::move(gpuWait.timeline));
                if (!gpuWait.takeOver) break;
                continue;
            }
            if (repeated) break; /* the ranges are dirty again, and the blocking path copies them */
        }
        if (mayWrite && ![buf gmIsReadOnly]) written.push_back(buf);
        return nil;
    };
    /* Reached through pointers, so the first batch may already use them and every shader may write them. */
    bool retainedSeen = false;
    const auto useRetained = [&]() -> NSError * {
        if (std::exchange(retainedSeen, true)) return nil;
        for (id obj : retainList)
            if (GarnetNativeBuffer *buf = managed_buffer(obj))
                if (NSError *e = use(buf, true)) return e;
        return nil;
    };

    std::vector<ExecBatch> out;
    out.reserve(work.size() + 1u);
    size_t renderRun = SIZE_MAX; /* start of the current run of render passes in `out` */
    for (auto &batch : work) {
        uploads.clear();
        if (batch.kind == ExecBatchKind::RenderPass) {
            if (renderRun == SIZE_MAX) renderRun = out.size();
            if (NSError *e = useRetained()) return e;
            const auto &snap = batch.renderPrepare ? batch.renderPrepare->encoder : nullptr;
            if (snap && snap->pools) {
                if (NSError *e = render_detail::for_each_render_managed_buffer(
                        *snap->pools, snap->colors, snap->depthTex, snap->stencilTex, use)) return e;
            } else {
                unknownWrites = true;
            }
        } else {
            renderRun = SIZE_MAX;
            if (!batch.dispatches.empty() || !batch.copies.empty() || !batch.fills.empty() ||
                batch.kind == ExecBatchKind::AsyncWork)
                if (NSError *e = useRetained()) return e;
            ManagedUseMemo memo;
            for (const auto &d : batch.dispatches)
                if (NSError *e = for_each_managed_buffer(d, memo, use)) return e;
            for (const auto &f : batch.fills)
                if (NSError *e = use(f.dstBuf, true)) return e;
            std::vector<BlitCopyItem> kept;
            kept.reserve(batch.copies.size());
            for (auto &c : batch.copies) {
                if (c.managedCopy != ManagedCopyKind::Readback) {
                    if (NSError *e = use(c.srcBuf, false)) return e;
                    if (NSError *e = use(c.dstBuf, true)) return e;
                    kept.push_back(std::move(c));
                    continue;
                }
                GarnetNativeBuffer *buf = c.srcBuf;
                if (NSError *e = use(buf, false)) return e;
                const auto it = std::find(written.begin(), written.end(), buf);
                if ([buf gmResolveManagedReadback:&c force:(unknownWrites || it != written.end())])
                    kept.push_back(std::move(c));
                written.erase(std::remove(written.begin(), written.end(), buf), written.end());
            }
            batch.copies = std::move(kept);
            if (batch.kind == ExecBatchKind::External || batch.kind == ExecBatchKind::AsyncWork)
                unknownWrites = true;
        }
        if (!uploads.empty()) {
            ExecBatch up;
            up.kind = ExecBatchKind::BlitCopy;
            up.copies = std::move(uploads);
            uploads = {};
            if (renderRun != SIZE_MAX) {
                /* In front of the whole run, so that the passes still share one IB. */
                out.insert(out.begin() + static_cast<std::ptrdiff_t>(renderRun), std::move(up));
                ++renderRun;
            } else {
                out.push_back(std::move(up));
            }
        }
        out.push_back(std::move(batch));
    }
    work = std::move(out);
    return nil;
}

} // namespace gm::native::mtl

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_MANAGED_COPY_H */
