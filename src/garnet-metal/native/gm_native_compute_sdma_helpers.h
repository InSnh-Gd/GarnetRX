/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_sdma_helpers.h - SDMA v7.0 timeline submit wiring shared
 * by NativeComputeRunner's linear-copy and constant-fill submission paths.
 * Include only in Darwin builds after ac_darwin_drm.h / ac_linux_drm.h.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_SDMA_HELPERS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_SDMA_HELPERS_H

#include "gm_native_sync.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace gm::native {

/* Convert NativeTimelineSubmitWait/Signal deps to the wire rdna4n_timeline_dep layout. */
static inline bool gm_native_sdma_prepare_wire_deps(
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals,
    std::vector<rdna4n_timeline_dep> &out_waits,
    std::vector<rdna4n_timeline_dep> &out_signals,
    std::string &out_error) {
    out_waits.clear();
    out_signals.clear();
    std::vector<NativeTimelineDep> dep_waits;
    std::vector<NativeTimelineDep> dep_signals;
    if (!prepare_timeline_deps(waits, signals, dep_waits, dep_signals, nullptr, out_error))
        return false;
    out_waits.reserve(dep_waits.size());
    for (const auto &d : dep_waits)
        out_waits.push_back(rdna4n_timeline_dep{d.handle, d.flags, d.value});
    out_signals.reserve(dep_signals.size());
    for (const auto &d : dep_signals)
        out_signals.push_back(rdna4n_timeline_dep{d.handle, d.flags, d.value});
    return true;
}

/* Submit one SDMA IB with GPU timeline waits/signals through selector 54.
 * Returns 0 on success, or the negative errno to feed the Compute UMQ fallback. */
static inline int gm_native_sdma_submit_ib_timeline(
    ac_drm_device *dev,
    uint32_t ctx_id,
    uint64_t ib_va,
    uint32_t ib_dwords,
    const std::vector<NativeTimelineSubmitWait> &waits,
    const std::vector<NativeTimelineSubmitSignal> &signals,
    uint64_t timeout_ns,
    uint64_t &out_seq,
    std::string &out_error) {
    out_seq = 0ull;
    out_error.clear();
    if (!ac_drm_darwin_has_sdma_timeline(dev)) {
        out_error = "SDMA timeline submit failed: -ENOTSUP";
        return -ENOTSUP;
    }
    std::vector<rdna4n_timeline_dep> wire_waits;
    std::vector<rdna4n_timeline_dep> wire_signals;
    if (!gm_native_sdma_prepare_wire_deps(waits, signals, wire_waits, wire_signals, out_error)) {
        if (out_error.empty()) out_error = "SDMA timeline dependency prep failed";
        return -EINVAL;
    }
    struct rdna4n_cs_ib cs_ib = {};
    cs_ib.va_start = ib_va;
    cs_ib.ib_bytes = ib_dwords * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ib.ip_type = AMDGPU_HW_IP_DMA;
    cs_ib.flags = 0u;
    struct acd_cs_plan plan = {};
    plan.ctx_id = ctx_id;
    plan.ibs = &cs_ib;
    plan.n_ibs = 1u;
    plan.ring_mask = (1u << ACD_RING_SDMA);
    struct rdna4n_cs_timeline_out submit_out = {};
    const int r = ac_drm_darwin_submit_pm4_timeline(
        dev, &plan,
        wire_waits.empty() ? nullptr : wire_waits.data(), static_cast<uint32_t>(wire_waits.size()),
        wire_signals.empty() ? nullptr : wire_signals.data(), static_cast<uint32_t>(wire_signals.size()),
        timeout_ns, &submit_out);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "SDMA timeline submit failed: %d", r);
        out_error = msg;
        return r;
    }
    out_seq = submit_out.seqno;
    return 0;
}

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_SDMA_HELPERS_H */
