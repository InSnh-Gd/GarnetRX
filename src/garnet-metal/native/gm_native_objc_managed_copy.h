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
            if (e.kind == ManagedCopyKind::Upload) [e.buf gmAbandonManagedUpload];
            else if (e.rangeCount > 0u) [e.buf gmRestoreManagedReadbackRanges:e.ranges.data() count:e.rangeCount];
            else [e.buf gmMarkManagedGpuWritten];
        }
    }

    void opened(GarnetNativeBuffer *buf, ManagedCopyKind kind) {
        OpenEntry entry{};
        entry.buf = buf;
        entry.kind = kind;
        open_.push_back(entry);
    }

    void openedReadback(GarnetNativeBuffer *buf,
                        const NativeManagedBufferState::DirtyRange *ranges,
                        uint32_t count) {
        OpenEntry entry{};
        entry.buf = buf;
        entry.kind = ManagedCopyKind::Readback;
        entry.rangeCount = std::min<uint32_t>(count, kManagedMaxDirtyRanges);
        for (uint32_t i = 0u; i < entry.rangeCount; ++i) entry.ranges[i] = ranges[i];
        open_.push_back(entry);
        const void *key = (__bridge const void *)buf;
        for (auto &p : pendingReadbacks_) {
            if (p.first == key) {
                ++p.second;
                return;
            }
        }
        pendingReadbacks_.emplace_back(key, 1u);
    }

    bool hasPendingReadback(GarnetNativeBuffer * _Nullable buf) const {
        if (!buf) return false;
        const void *key = (__bridge const void *)buf;
        for (const auto &p : pendingReadbacks_)
            if (p.first == key) return p.second > 0u;
        return false;
    }

    void consumePendingReadback(GarnetNativeBuffer * _Nullable buf) {
        if (!buf) return;
        const void *key = (__bridge const void *)buf;
        for (auto &p : pendingReadbacks_) {
            if (p.first == key && p.second > 0u) {
                --p.second;
                return;
            }
        }
    }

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
        for (const auto &d : batch.dispatches)
            if (d.managedCopyLast) close(d.managedBuf, d.managedCopy, p);
        for (const auto &c : batch.copies)
            if (c.managedCopyLast) close(c.srcBuf, c.managedCopy, p);
    }

private:
    struct Published {
        QueueEngineState state;
        std::shared_ptr<NativeTimelineEvent> timeline;
        uint64_t timelineValue = 0ull;
    };

    struct OpenEntry {
        GarnetNativeBuffer *buf = nil;
        ManagedCopyKind kind = ManagedCopyKind::None;
        std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> ranges = {};
        uint32_t rangeCount = 0u;
    };

    void close(GarnetNativeBuffer * _Nullable buf, ManagedCopyKind kind, const Published &p) {
        if (!buf || kind == ManagedCopyKind::None) return;
        const auto it = std::find_if(open_.begin(), open_.end(), [&](const OpenEntry &e) {
            return e.buf == buf && e.kind == kind;
        });
        if (it == open_.end()) return;
        if (kind == ManagedCopyKind::Upload)
            [buf gmPublishManagedUploadWithComputeSeq:p.state.last_compute_seq
                                              sdmaSeq:p.state.last_sdma_seq
                                             timeline:p.timeline
                                        timelineValue:p.timelineValue];
        open_.erase(it);
    }

    std::vector<OpenEntry> open_;
    std::vector<std::pair<const void *, uint32_t>> pendingReadbacks_;
    std::vector<std::shared_ptr<NativeTimelineEvent>> timelines_; /* of waits handed to the GPU */
    bool wantsSignal_ = false;
};

inline GarnetNativeBuffer * _Nullable managed_buffer(id _Nullable obj) {
    if (!obj || ![obj isKindOfClass:[GarnetNativeBuffer class]]) return nil;
    GarnetNativeBuffer *buf = static_cast<GarnetNativeBuffer *>(obj);
    return [buf gmIsManagedDualCopy] ? buf : nil;
}

/* Extract exact GPU-written ranges for a Managed buffer in a compute dispatch.
 * Returns false (fail closed -> full buffer) unless the kernel cannot write
 * through pointers/heaps and every matching WRITE range is strictly bounded
 * within [0, logical_length). */
inline bool extract_compute_dispatch_write_ranges(
    const ComputeDispatchItem &d,
    GarnetNativeBuffer *buf,
    std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> &outRanges,
    uint32_t &outCount) {
    outCount = 0u;
    if (!buf || d.bufferRanges.empty()) return false;
    const uint64_t logicalLen = static_cast<uint64_t>(buf.length);
    if (logicalLen == 0ull) return false;
    bool safeKernel = false;
    if (d.hasPrebuiltKernel) {
        safeKernel = d.exactWriteRanges;
    } else if (d.pipeline) {
        const auto &bindings = [d.pipeline gmBindings];
        safeKernel = (bindings != nullptr && !bindings->writes_pointers && !bindings->uses_heap);
    }
    if (!safeKernel) return false;
    const uint64_t activeVA = [buf gmBaseGpuVA];
    if (activeVA == 0ull) return false;
    bool matchedWrite = false;
    for (const auto &r : d.bufferRanges) {
        if (r.bo_id != activeVA || (r.flags & GM_NATIVE_HAZARD_ACCESS_WRITE) == 0u) continue;
        matchedWrite = true;
        if (r.size == 0ull || r.offset >= logicalLen || r.size > logicalLen - r.offset)
            return false;
        if (r.offset == 0ull && r.size == logicalLen)
            return false;
        NativeManagedBufferState::insert_range(outRanges, outCount, logicalLen, r.offset, r.size);
    }
    if (!matchedWrite || outCount == 0u) return false;
    if (outCount == 1u && outRanges[0].offset == 0ull && outRanges[0].length == logicalLen)
        return false;
    return true;
}

inline bool extract_blit_write_range(GarnetNativeBuffer * _Nullable buf,
                                     uint64_t dstVA,
                                     uint64_t size,
                                     uint64_t &outOffset,
                                     uint64_t &outLength) {
    if (!buf || size == 0ull) return false;
    const uint64_t activeVA = [buf gmBaseGpuVA];
    const uint64_t logicalLen = static_cast<uint64_t>(buf.length);
    if (activeVA == 0ull || logicalLen == 0ull || dstVA < activeVA) return false;
    const uint64_t off = dstVA - activeVA;
    if (off >= logicalLen || size > logicalLen - off) return false;
    outOffset = off;
    outLength = size;
    return true;
}

/* Calls fn(buffer, may_write, ranges, range_count) for the Managed buffers of a dispatch
 * that `memo` does not cover yet. Partial-range writes keep `memo` at Read so a later
 * dispatch writing a different subrange of the same buffer is not skipped. */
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
        std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> exact = {};
        uint32_t exactCount = 0u;
        const bool hasExact = mayWrite && extract_compute_dispatch_write_ranges(d, buf, exact, exactCount);
        if (NSError *e = fn(buf, mayWrite, hasExact ? exact.data() : nullptr, hasExact ? exactCount : 0u))
            return e;
        memo.record(key, (mayWrite && !hasExact) ? Use::Write : Use::Read);
    }
    for (size_t i = 0u; i < d.textures.size(); ++i) {
        GarnetNativeTexture *tex = d.textures[i];
        GarnetNativeBuffer *parent = tex ? managed_buffer(([tex gmRootTexture] ?: tex).buffer) : nil;
        if (!parent) continue;
        const bool mayWrite = i < d.textureWritten.size() ? d.textureWritten[i] != 0u : true;
        if (NSError *e = fn(parent, mayWrite, nullptr, 0u)) return e;
        if (mayWrite) memo.record((__bridge const void *)parent, Use::Write);
    }
    return nil;
}

/* Uploads what is still pending, marks GPU writes (with exact dirty ranges when known)
 * and consumes the readbacks of one batch, in order. */
inline NSError * _Nullable sync_managed_buffers_for_batch(
    const std::vector<id> &retainList, size_t retainListCount, size_t &retainListSynced,
    const ExecBatch &b, bool consumeGl2Inv, ManagedCopyGuard &guard, bool &outNeedsGl2Inv) {
    const auto sync = [&](GarnetNativeBuffer * _Nullable buf, bool mayWrite,
                          const NativeManagedBufferState::DirtyRange * _Nullable ranges,
                          uint32_t rangeCount) -> NSError * {
        if (!buf || ![buf gmIsManagedDualCopy]) return nil;
        /* A later same-CB Readback already took and merged this write (with ManagedCopyGuard
         * restoring it on submit failure); skipping re-dirty avoids stale residue without
         * touching concurrent writes from other queues. */
        if (mayWrite && guard.hasPendingReadback(buf)) {
            return sync_managed_dual_copy_buf(buf, false, consumeGl2Inv, outNeedsGl2Inv);
        }
        if (mayWrite && ranges && rangeCount > 0u) {
            if (NSError *e = sync_managed_dual_copy_buf(buf, false, consumeGl2Inv, outNeedsGl2Inv))
                return e;
            if (![buf gmIsReadOnly]) {
                for (uint32_t i = 0u; i < rangeCount; ++i)
                    [buf gmRecordManagedGpuDirtyOffset:ranges[i].offset length:ranges[i].length];
            }
            return nil;
        }
        return sync_managed_dual_copy_buf(buf, mayWrite, consumeGl2Inv, outNeedsGl2Inv);
    };
    const auto syncFull = [&](GarnetNativeBuffer * _Nullable buf, bool mayWrite) {
        return sync(buf, mayWrite, nullptr, 0u);
    };
    /* Only scan pre-submit retained resources (pointer/BDA/useResource:); ARC
     * retention appended by earlier batches during submission was already synced.
     * Keep pointer-chased resources conservative (do not suppress marking). */
    const size_t retainedEnd = std::min(retainListCount, retainList.size());
    for (size_t i = retainListSynced; i < retainedEnd; ++i) {
        if (GarnetNativeBuffer *buf = managed_buffer(retainList[i]))
            if (NSError *e = sync_managed_dual_copy_buf(buf, true, consumeGl2Inv, outNeedsGl2Inv))
                return e;
    }
    if (consumeGl2Inv) retainListSynced = retainedEnd;
    ManagedUseMemo memo;
    for (const auto &d : b.dispatches) {
        if (d.managedCopy == ManagedCopyKind::Readback) {
            if (d.managedCopyLast) guard.consumePendingReadback(d.managedBuf);
            memo.clear();
        }
        if (d.managedCopy != ManagedCopyKind::None) continue;
        if (NSError *e = for_each_managed_buffer(d, memo, sync)) return e;
    }
    for (const auto &c : b.copies) {
        if (c.managedCopy == ManagedCopyKind::Readback && c.managedCopyLast)
            guard.consumePendingReadback(c.srcBuf);
        if (c.managedCopy != ManagedCopyKind::None) continue;
        if (NSError *e = syncFull(c.srcBuf, false)) return e;
        if (GarnetNativeBuffer *dst = managed_buffer(c.dstBuf)) {
            uint64_t off = 0ull, len = 0ull;
            if (extract_blit_write_range(dst, c.dstVA, c.size, off, len)) {
                const NativeManagedBufferState::DirtyRange rng{off, len};
                if (NSError *e = sync(dst, true, &rng, 1u)) return e;
            } else {
                if (NSError *e = syncFull(dst, true)) return e;
            }
        }
    }
    for (const auto &f : b.fills) {
        if (GarnetNativeBuffer *dst = managed_buffer(f.dstBuf)) {
            uint64_t off = 0ull, len = 0ull;
            if (extract_blit_write_range(dst, f.dstVA, f.size, off, len)) {
                const NativeManagedBufferState::DirtyRange rng{off, len};
                if (NSError *e = sync(dst, true, &rng, 1u)) return e;
            } else {
                if (NSError *e = syncFull(dst, true)) return e;
            }
        }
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
    struct PendingWrite {
        GarnetNativeBuffer *buf = nil;
        bool full = false;
        std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> ranges = {};
        uint32_t count = 0u;
    };
    std::vector<PendingWrite> written;
    bool unknownWrites = false; /* an earlier batch does not say what it writes */
    std::vector<BlitCopyItem> uploads;
    const auto recordWrite = [&](GarnetNativeBuffer *buf,
                                 const NativeManagedBufferState::DirtyRange * _Nullable ranges,
                                 uint32_t rangeCount) {
        if ([buf gmIsReadOnly]) return;
        const uint64_t logicalLen = static_cast<uint64_t>(buf.length);
        auto it = std::find_if(written.begin(), written.end(),
                               [&](const PendingWrite &pw) { return pw.buf == buf; });
        if (it == written.end()) {
            written.push_back({buf, false, {}, 0u});
            it = std::prev(written.end());
        }
        if (it->full) return;
        if (!ranges || rangeCount == 0u || logicalLen == 0ull) {
            it->full = true;
            it->count = 0u;
            return;
        }
        for (uint32_t i = 0u; i < rangeCount; ++i) {
            const uint64_t off = ranges[i].offset;
            const uint64_t len = ranges[i].length;
            if (len == 0ull) continue;
            if (off >= logicalLen || len > logicalLen - off || (off == 0ull && len == logicalLen)) {
                it->full = true;
                it->count = 0u;
                return;
            }
            NativeManagedBufferState::insert_range(it->ranges, it->count, logicalLen, off, len);
        }
        if (it->count == 1u && it->ranges[0].offset == 0ull && it->ranges[0].length == logicalLen) {
            it->full = true;
            it->count = 0u;
        }
    };
    const auto use = [&](GarnetNativeBuffer * _Nullable buf, bool mayWrite,
                         const NativeManagedBufferState::DirtyRange * _Nullable ranges,
                         uint32_t rangeCount) -> NSError * {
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
        if (mayWrite) recordWrite(buf, ranges, rangeCount);
        return nil;
    };
    const auto useFull = [&](GarnetNativeBuffer * _Nullable buf, bool mayWrite) -> NSError * {
        return use(buf, mayWrite, nullptr, 0u);
    };
    /* Reached through pointers, so the first batch may already use them and every shader may write them. */
    bool retainedSeen = false;
    const auto useRetained = [&]() -> NSError * {
        if (std::exchange(retainedSeen, true)) return nil;
        for (id obj : retainList)
            if (GarnetNativeBuffer *buf = managed_buffer(obj))
                if (NSError *e = useFull(buf, true)) return e;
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
                        *snap->pools, snap->colors, snap->depthTex, snap->stencilTex, useFull)) return e;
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
            for (const auto &f : batch.fills) {
                if (GarnetNativeBuffer *dst = managed_buffer(f.dstBuf)) {
                    uint64_t off = 0ull, len = 0ull;
                    if (extract_blit_write_range(dst, f.dstVA, f.size, off, len)) {
                        const NativeManagedBufferState::DirtyRange rng{off, len};
                        if (NSError *e = use(dst, true, &rng, 1u)) return e;
                    } else {
                        if (NSError *e = useFull(dst, true)) return e;
                    }
                }
            }
            std::vector<BlitCopyItem> kept;
            kept.reserve(batch.copies.size());
            for (auto &c : batch.copies) {
                if (c.managedCopy != ManagedCopyKind::Readback) {
                    if (NSError *e = useFull(c.srcBuf, false)) return e;
                    if (GarnetNativeBuffer *dst = managed_buffer(c.dstBuf)) {
                        uint64_t off = 0ull, len = 0ull;
                        if (extract_blit_write_range(dst, c.dstVA, c.size, off, len)) {
                            const NativeManagedBufferState::DirtyRange rng{off, len};
                            if (NSError *e = use(dst, true, &rng, 1u)) return e;
                        } else {
                            if (NSError *e = useFull(dst, true)) return e;
                        }
                    }
                    kept.push_back(std::move(c));
                    continue;
                }
                GarnetNativeBuffer *buf = c.srcBuf;
                if (NSError *e = useFull(buf, false)) return e;
                const auto it = std::find_if(written.begin(), written.end(),
                                             [&](const PendingWrite &pw) { return pw.buf == buf; });
                const bool forceFull = unknownWrites || (it != written.end() && it->full);
                const NativeManagedBufferState::DirtyRange *extraPtr =
                    (!forceFull && it != written.end() && it->count > 0u) ? it->ranges.data() : nullptr;
                const uint32_t extraCnt = extraPtr ? it->count : 0u;
                std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> taken = {};
                uint32_t takenCnt = 0u;
                if ([buf gmTakeManagedReadbackInto:&kept forceFull:(forceFull ? YES : NO)
                                       keepRecords:(unknownWrites ? YES : NO)
                                       extraRanges:extraPtr extraCount:extraCnt
                                         outRanges:taken.data() outCount:&takenCnt] &&
                    takenCnt > 0u) {
                    guard.openedReadback(buf, taken.data(), takenCnt);
                }
                if (it != written.end()) written.erase(it);
            }
            batch.copies = std::move(kept);
            /* Cross-queue waits may synchronize writes from another queue not yet recorded
             * in this buffer's dirty list; fail closed to full-buffer readback after them. That
             * readback runs only when the wait is over, so it must not clear the dirty list now. */
            if (batch.kind == ExecBatchKind::External || batch.kind == ExecBatchKind::AsyncWork ||
                batch.kind == ExecBatchKind::WaitEvent || batch.kind == ExecBatchKind::WaitFence)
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
