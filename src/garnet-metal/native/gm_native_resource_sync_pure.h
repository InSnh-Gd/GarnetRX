/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Darwin-free helpers for tracking GPU writers of resources that may be read
 * by a different Metal command queue.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_RESOURCE_SYNC_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_RESOURCE_SYNC_PURE_H

#include "gm_native_sync.h"

#include <algorithm>
#include <vector>

namespace gm::native::resource_sync {

inline bool ticket_has_work(const PendingGpuTicket &ticket) {
    return ticket.seqno != 0ull || ticket.comp_seqno != 0ull;
}

inline uint64_t ticket_ring_tag(uint64_t seqno) {
    return seqno & gm::native::kDeferredSeqRingTagMask;
}

inline bool ticket_component_tags_compatible(uint64_t old_seqno, uint64_t new_seqno) {
    /* Zero means that this submission has no ticket on the component's ring and
     * is compatible with whichever ring the other submission used. */
    return old_seqno == 0ull || new_seqno == 0ull ||
           ticket_ring_tag(old_seqno) == ticket_ring_tag(new_seqno);
}

/* A later ticket on one engine subsumes an earlier ticket only when both
 * submissions refer to the same tagged rings. Raw std::max is invalid here:
 * UMQ seqnos carry bit 59 while kernel-ring seqnos are untagged (or carry a
 * different ring tag), so the numerically larger ticket can be from an older
 * submission and silently drop the wait for the newer ring. */
inline void track_ticket(std::vector<PendingGpuTicket> &pending,
                         const PendingGpuTicket &ticket) {
    if (!ticket_has_work(ticket)) return;
    for (auto &old : pending) {
        if (old.engine != ticket.engine) continue;
        if (!ticket_component_tags_compatible(old.seqno, ticket.seqno) ||
            !ticket_component_tags_compatible(old.comp_seqno, ticket.comp_seqno)) {
            continue;
        }
        old.seqno = std::max(old.seqno, ticket.seqno);
        old.comp_seqno = std::max(old.comp_seqno, ticket.comp_seqno);
        return;
    }
    pending.push_back(ticket);
}

inline std::vector<PendingGpuTicket> take_tickets(std::vector<PendingGpuTicket> &pending) {
    std::vector<PendingGpuTicket> out;
    out.swap(pending);
    return out;
}

/* Core Animation records layer mutations in a thread-local transaction. A
 * Managed texture readback is a synchronization boundary, so flush that
 * transaction before submitting the cross-queue wait; otherwise CARenderer
 * can legitimately have no render command buffer to wait for yet. */
inline bool needs_core_animation_flush(bool texture, bool managed) {
    return texture && managed;
}

} // namespace gm::native::resource_sync

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_RESOURCE_SYNC_PURE_H */
