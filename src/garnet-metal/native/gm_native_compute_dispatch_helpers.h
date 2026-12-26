/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_DISPATCH_HELPERS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_DISPATCH_HELPERS_H

static inline bool gm_native_runner_emit_direct_slices(
    gm_native_compute_encoder_t *enc,
    const gm_native_compute_dispatch_t *dispatch,
    const NativeRegionDispatch &region,
    const gm_native_hazard_op_t *hazard_op) {
    const uint64_t count = gm_native_compute_direct_slice_count(dispatch->groups);
    for (uint64_t i = 0u; i < count; ++i) {
        gm_native_compute_direct_slice_t slice = {};
        if (!gm_native_compute_direct_slice_at(dispatch->groups, i, &slice)) return false;
        gm_native_compute_dispatch_t sliced = *dispatch;
        for (uint32_t a = 0u; a < 3u; ++a) sliced.groups[a] = slice.groups[a];
        uint32_t start[3] = {}, end[3] = {};
        bool has_start = false;
        for (uint32_t a = 0u; a < 3u; ++a) {
            if (region.start_wg[a] > UINT32_MAX - slice.start[a] ||
                region.start_wg[a] + slice.start[a] > UINT32_MAX - slice.groups[a])
                return false;
            start[a] = region.start_wg[a] + slice.start[a];
            end[a] = start[a] + slice.groups[a];
            has_start |= start[a] != 0u;
        }
        if (!gm_native_encoder_emit_dispatch_region(enc, &sliced,
                (i == 0u) ? hazard_op : nullptr, start, end, has_start)) return false;
    }
    return count != 0u;
}

NativeSubmitResult NativeComputeRunner::run_external_compute_ib(
    uint64_t child_ib_va,
    uint32_t child_ib_dwords,
    uint32_t max_scratch_bytes_per_wave,
    uint64_t timeout_ns,
    bool wait_for_completion) {
    NativeSubmitResult res;
#ifndef HAVE_AMDGPU_DARWIN
    (void)child_ib_va;
    (void)child_ib_dwords;
    (void)max_scratch_bytes_per_wave;
    (void)timeout_ns;
    (void)wait_for_completion;
    res.error = "run_external_compute_ib requires HAVE_AMDGPU_DARWIN";
    return res;
#else
    if (!initialized_) {
        res.error = "runner is not initialized";
        return res;
    }
    if (child_ib_va == 0ull || (child_ib_va & 3ull) != 0ull || child_ib_dwords == 0u) {
        res.error = "invalid external compute IB address/length";
        return res;
    }
    reclaim_retired_scratch_bos();
    reclaim_deferred_buffers();
    if (max_scratch_bytes_per_wave > 0u &&
        !ensure_scratch_bo(max_scratch_bytes_per_wave, timeout_ns, res.error)) {
        return res;
    }

    uint32_t ring_slot = 0u;
    if (!acquire_ib_ring_slot(false, timeout_ns, ring_slot)) {
        res.error = "compute IB ring exhausted for external IB";
        return res;
    }
    struct ExtSlotGuard {
        NativeInFlightRing *ring = nullptr;
        uint32_t slot = 0u;
        bool active = true;
        ~ExtSlotGuard() { if (active && ring) ring->abort(slot); }
    } slot_guard{&impl_->ib_ring, ring_slot, true};
    impl_->slot_kinds[ring_slot] = Impl::SlotKind::Compute;
    const uint64_t ib_slot_off = static_cast<uint64_t>(ring_slot) * kIbSlotBytes;
    auto *base_cpu = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(ib_bo_.cpu) + ib_slot_off);
    const uint64_t ib_slot_va = ib_bo_.gpu_va + ib_slot_off;
    constexpr uint32_t kPreSlotDw = 64u;

    gm_native_compute_ib_t pre_ib;
    if (!gm_native_ib_init(&pre_ib, base_cpu, kPreSlotDw) ||
        !gm_native_ib_emit_external_prologue(
            &pre_ib, (max_scratch_bytes_per_wave > 0u) ? scratch_bo_.gpu_va : 0ull,
            (max_scratch_bytes_per_wave > 0u) ? scratch_tmpring_size_ : 0u, border_color_bo_.gpu_va)) {
        res.error = "external IB preamble emit failed";
        return res;
    }

    gm_native_compute_ib_t post_ib;
    if (!gm_native_ib_init(&post_ib, base_cpu + kPreSlotDw, kPreSlotDw) ||
        !gm_native_ib_finalize(&post_ib)) {
        res.error = "external IB epilogue emit failed";
        return res;
    }

    cpu_full_fence();
    struct rdna4n_cs_ib cs_ibs[3] = {};
    cs_ibs[0].va_start = ib_slot_va;
    cs_ibs[0].ib_bytes = pre_ib.len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ibs[0].ip_type = AMDGPU_HW_IP_COMPUTE;
    cs_ibs[1].va_start = child_ib_va;
    cs_ibs[1].ib_bytes = child_ib_dwords * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ibs[1].ip_type = AMDGPU_HW_IP_COMPUTE;
    cs_ibs[2].va_start = ib_slot_va + static_cast<uint64_t>(kPreSlotDw) * sizeof(uint32_t);
    cs_ibs[2].ib_bytes = post_ib.len_dw * static_cast<uint32_t>(sizeof(uint32_t));
    cs_ibs[2].ip_type = AMDGPU_HW_IP_COMPUTE;

    struct acd_cs_plan plan = {};
    plan.ctx_id = impl_->ctx_id;
    plan.ibs = cs_ibs;
    plan.n_ibs = 3u;
    plan.ring_mask = (1u << ACD_RING_COMPUTE);

    struct rdna4n_cs_timeline_out submit_out = {};
    int r = ac_drm_darwin_submit_pm4_timeline(impl_->drm_dev, &plan,
                                              nullptr, 0u, nullptr, 0u,
                                              timeout_ns, &submit_out);
    if (r != 0) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "external IB submit failed: %d", r);
        res.error = msg;
        return res;
    }
    impl_->ib_ring.commit(ring_slot, submit_out.seqno);
    slot_guard.active = false;
    if (wait_for_completion) {
        if (!wait_seqno(submit_out.seqno, timeout_ns, res.error)) {
            impl_->ib_ring.quarantine(ring_slot);
            res.retirement_unconfirmed = true;
            return res;
        }
        reclaim_ib_ring_slots();
    }
    res.ok = true;
    res.used_umq = (submit_out.seqno & kAcdSeqRingUmq) != 0ull;
    res.seqno = submit_out.seqno;
    res.ib_dwords = pre_ib.len_dw + child_ib_dwords + post_ib.len_dw;
    res.host_barriers = pre_ib.host_barriers_emitted + post_ib.host_barriers_emitted;
    return res;
#endif
}

#endif
