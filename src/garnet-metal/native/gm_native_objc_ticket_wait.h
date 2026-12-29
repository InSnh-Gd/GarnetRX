/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TICKET_WAIT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_TICKET_WAIT_H

#import "gm_native_objc_command_render_coalesce.h"
#include <string>
#include <vector>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

/* Waits for every ticket. `timeoutNS` limits the time without GPU progress; 0 only polls. */
inline NSError * _Nullable wait_gpu_tickets(
    GarnetDeviceCore &core, const std::vector<PendingGpuTicket> &tickets, uint64_t timeoutNS) {
    for (const auto &t : tickets) {
        std::string werr;
        if (t.engine == PendingGpuEngine::Gfx) {
            /* Release gfxMutex BEFORE waiting so pipelined render submissions never deadlock. */
            NativeGfxRunner *gfx = nullptr;
            {
                std::lock_guard<std::mutex> gLock(core.gfxMutex);
                gfx = core.gfxRunner.get();
            }
            if (!gfx) return make_native_objc_error(4, @"GFX runner unavailable while retiring GPU work");
            if ((t.seqno != 0ull && !gfx->wait_seqno(t.seqno, timeoutNS, werr)) ||
                (t.comp_seqno != 0ull && !gfx->wait_comp_seqno(t.comp_seqno, timeoutNS, werr)))
                return make_native_objc_error(
                    4, [NSString stringWithFormat:@"async GFX wait failed: %s", werr.c_str()]);
            continue;
        }
        if (!core.runner) return make_native_objc_error(4, @"runner unavailable while retiring GPU work");
        /* Never hold runnerMutex across GPU waits so pipelined submits cannot deadlock. */
        const bool isSdma = t.engine == PendingGpuEngine::Sdma;
        if (!(isSdma ? core.runner->wait_sdma_seqno(t.seqno, timeoutNS, werr)
                     : core.runner->wait_seqno(t.seqno, timeoutNS, werr)))
            return make_native_objc_error(
                4, [NSString stringWithFormat:@"async %s wait failed: %s", isSdma ? "SDMA" : "compute", werr.c_str()]);
    }
    return nil;
}

} // namespace gm::native::mtl

NS_ASSUME_NONNULL_END

#endif
