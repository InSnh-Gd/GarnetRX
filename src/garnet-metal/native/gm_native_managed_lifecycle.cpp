/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_managed_lifecycle.cpp - Pure-native MTLStorageModeManaged dual-copy
 * lifecycle state machine implementation.
 */
#include "gm_native_managed_lifecycle.h"

#include <algorithm>

namespace gm::native {

namespace {

void insert_dirty_range_into(std::array<NativeManagedBufferState::DirtyRange, kManagedMaxDirtyRanges> &ranges,
                             uint32_t &range_count,
                             uint64_t logical_length,
                             uint64_t offset,
                             uint64_t length) {
    if (length == 0ull || offset >= logical_length)
        return;
    const uint64_t clamped_len = std::min<uint64_t>(length, logical_length - offset);
    uint64_t end = offset + clamped_len;
    NativeManagedBufferState::DirtyRange pending[kManagedMaxDirtyRanges + 1u] = {};
    uint32_t count = 0u;
    bool inserted = false;
    const uint32_t existing = std::min<uint32_t>(range_count, kManagedMaxDirtyRanges);
    for (uint32_t i = 0u; i < existing; ++i) {
        const auto current = ranges[i];
        const uint64_t current_end = current.offset + current.length;
        if (!inserted && end < current.offset) {
            pending[count++] = {offset, end - offset};
            inserted = true;
        }
        if (inserted || current_end < offset) {
            pending[count++] = current;
        } else {
            offset = std::min(offset, current.offset);
            end = std::max(end, current_end);
        }
    }
    if (!inserted)
        pending[count++] = {offset, end - offset};

    while (count > kManagedMaxDirtyRanges) {
        uint32_t nearest = 0u;
        uint64_t nearest_gap = UINT64_MAX;
        for (uint32_t i = 0u; i + 1u < count; ++i) {
            const uint64_t left_end = pending[i].offset + pending[i].length;
            const uint64_t gap = pending[i + 1u].offset - left_end;
            if (gap < nearest_gap) {
                nearest = i;
                nearest_gap = gap;
            }
        }
        const uint64_t merged_end = pending[nearest + 1u].offset + pending[nearest + 1u].length;
        pending[nearest].length = merged_end - pending[nearest].offset;
        for (uint32_t i = nearest + 1u; i + 1u < count; ++i)
            pending[i] = pending[i + 1u];
        --count;
    }
    for (uint32_t i = 0u; i < count; ++i)
        ranges[i] = pending[i];
    range_count = count;
}

void insert_dirty_range(NativeManagedBufferState &state, uint64_t offset, uint64_t length) {
    insert_dirty_range_into(state.dirty_ranges, state.dirty_range_count,
                            state.logical_length, offset, length);
    state.has_cpu_dirty = state.dirty_range_count != 0u;
}

} // namespace

bool native_managed_dualcopy_ready(bool is_windowserver, const char *env_override) {
    if (is_windowserver) {
        return false;
    }
    return !(env_override != nullptr && env_override[0] == '0' && env_override[1] == '\0');
}

void NativeManagedBufferState::init(uint64_t length_bytes,
                                    uint64_t shadow_va,
                                    bool is_full_bar,
                                    bool enable_dual_copy) {
    *this = {};
    logical_length = length_bytes;
    shadow_gpu_va = shadow_va;
    full_bar = is_full_bar;
    dual_copy_enabled = enable_dual_copy && (length_bytes >= kManagedDualCopyMinBytes) &&
                        (shadow_va != 0ull);
}

bool NativeManagedBufferState::wants_eager_vram_promotion(bool has_vram_headroom) const {
    return dual_copy_enabled && full_bar && has_vram_headroom &&
           !vram_resident && !is_bda_pinned() && !gpu_va_bound && !streaming_demoted &&
           logical_length >= kManagedDualCopyMinBytes;
}

bool NativeManagedBufferState::attach_vram(uint64_t vram_va) {
    if (!dual_copy_enabled || vram_va == 0ull || is_bda_pinned() || gpu_va_bound || vram_resident) {
        return false;
    }
    vram_gpu_va = vram_va;
    vram_resident = true;
    return true;
}

void NativeManagedBufferState::pin_bda(BdaPinSite site) {
    bda_pin_mask |= bda_pin_bit(site);
}

void NativeManagedBufferState::record_cpu_dirty_range(uint64_t offset, uint64_t length) {
    if (length == 0ull || offset >= logical_length)
        return;
    insert_dirty_range(*this, offset, length);
    if (++consecutive_dirty_uploads >= kManagedStreamDirtyThreshold) {
        streaming_demoted = true;
    }
}

bool NativeManagedBufferState::consume_upload_ranges(DirtyRange *out_ranges,
                                                     uint32_t out_capacity,
                                                     uint32_t &out_count) {
    out_count = 0u;
    if (!vram_resident || !has_cpu_dirty || !out_ranges || out_capacity == 0u ||
        dirty_range_count > out_capacity) {
        return false;
    }
    out_count = std::min(dirty_range_count, out_capacity);
    for (uint32_t i = 0u; i < out_count; ++i)
        out_ranges[i] = dirty_ranges[i];
    has_cpu_dirty = false;
    dirty_range_count = 0u;
    return out_count != 0u;
}

void NativeManagedBufferState::restore_upload_ranges(const DirtyRange *ranges, uint32_t range_count) {
    if (!ranges)
        return;
    for (uint32_t i = 0u; i < range_count; ++i)
        insert_dirty_range(*this, ranges[i].offset, ranges[i].length);
}

bool NativeManagedBufferState::begin_async_upload(const void *owner, DirtyRange *out_ranges,
                                                  uint32_t out_capacity, uint32_t &out_count) {
    out_count = 0u;
    if (!owner || async_range_count != 0u || has_foreign_async_upload(owner))
        return false;
    if (!consume_upload_ranges(out_ranges, out_capacity, out_count))
        return false;
    async_owner = owner;
    async_range_count = out_count;
    for (uint32_t i = 0u; i < out_count; ++i)
        async_ranges[i] = out_ranges[i];
    return true;
}

bool NativeManagedBufferState::note_queue(const void *owner) {
    multi_queue = multi_queue || (last_queue && owner && last_queue != owner);
    if (owner) last_queue = owner;
    return multi_queue;
}

void NativeManagedBufferState::publish_async_upload(uint64_t compute_seq, uint64_t sdma_seq,
                                                    uint64_t timeline_value) {
    async_range_count = 0u;
    async_timeline_value = timeline_value;
    async_compute_seq = std::max(async_compute_seq, compute_seq);
    async_sdma_seq = std::max(async_sdma_seq, sdma_seq);
}

void NativeManagedBufferState::abandon_async_upload() {
    restore_upload_ranges(async_ranges.data(), async_range_count);
    async_range_count = 0u;
    if (async_compute_seq == 0ull && async_sdma_seq == 0ull)
        async_owner = nullptr;
}

NativeManagedBufferState::AsyncUploadWait
NativeManagedBufferState::order_async_upload(const void *owner) {
    AsyncUploadWait wait{};
    if (!has_foreign_async_upload(owner))
        return wait;
    restore_upload_ranges(async_ranges.data(), async_range_count);
    wait.repeated = async_range_count != 0u;
    wait.compute_seq = async_compute_seq;
    wait.sdma_seq = async_sdma_seq;
    wait.needed = wait.compute_seq != 0ull || wait.sdma_seq != 0ull;
    wait.timeline_value = async_timeline_value;
    return wait;
}

void NativeManagedBufferState::finish_async_upload(const AsyncUploadWait &waited) {
    if (async_range_count != 0u || async_compute_seq != waited.compute_seq ||
        async_sdma_seq != waited.sdma_seq)
        return; /* a newer upload started meanwhile */
    async_owner = nullptr;
    async_compute_seq = 0ull;
    async_sdma_seq = 0ull;
    async_timeline_value = 0ull;
}

bool NativeManagedBufferState::record_gpu_read(bool has_vram_headroom) {
    if (consecutive_dirty_uploads > 0u) {
        consecutive_dirty_uploads = 0u;
    }
    ++gpu_read_count;
    return dual_copy_enabled && !vram_resident && !is_bda_pinned() && !gpu_va_bound && !streaming_demoted &&
           has_vram_headroom && logical_length >= kManagedDualCopyMinBytes &&
           gpu_read_count >= kManagedAdaptivePromoteReads;
}

void NativeManagedBufferState::insert_range(
    std::array<DirtyRange, kManagedMaxDirtyRanges> &ranges,
    uint32_t &range_count,
    uint64_t logical_length,
    uint64_t offset,
    uint64_t length) {
    insert_dirty_range_into(ranges, range_count, logical_length, offset, length);
}

void NativeManagedBufferState::record_gpu_dirty_range(uint64_t offset, uint64_t length) {
    if (length == 0ull || logical_length == 0ull)
        return;
    gpu_written = true;
    if (gpu_dirty_full)
        return;
    if (offset >= logical_length || length > logical_length - offset ||
        (offset == 0ull && length == logical_length)) {
        gpu_dirty_full = true;
        gpu_dirty_range_count = 0u;
        return;
    }
    insert_dirty_range_into(gpu_dirty_ranges, gpu_dirty_range_count, logical_length, offset, length);
    if (gpu_dirty_range_count == 1u &&
        gpu_dirty_ranges[0].offset == 0ull &&
        gpu_dirty_ranges[0].length == logical_length) {
        gpu_dirty_full = true;
        gpu_dirty_range_count = 0u;
    }
}

void NativeManagedBufferState::mark_gpu_written() {
    gpu_written = true;
    gpu_dirty_full = true;
    gpu_dirty_range_count = 0u;
}

bool NativeManagedBufferState::consume_readback_needed() {
    const bool needed = vram_resident && gpu_written;
    gpu_written = false;
    gpu_dirty_full = false;
    gpu_dirty_range_count = 0u;
    return needed;
}

bool NativeManagedBufferState::consume_readback_ranges(DirtyRange *out_ranges,
                                                       uint32_t out_capacity,
                                                       uint32_t &out_count) {
    out_count = 0u;
    if (!vram_resident || !gpu_written || logical_length == 0ull) {
        gpu_written = false;
        gpu_dirty_full = false;
        gpu_dirty_range_count = 0u;
        return false;
    }
    if (!out_ranges || out_capacity == 0u)
        return false;
    if (gpu_dirty_full || gpu_dirty_range_count == 0u || gpu_dirty_range_count > out_capacity) {
        out_ranges[0] = {0ull, logical_length};
        out_count = 1u;
    } else {
        for (uint32_t i = 0u; i < gpu_dirty_range_count; ++i)
            out_ranges[i] = gpu_dirty_ranges[i];
        out_count = gpu_dirty_range_count;
    }
    gpu_written = false;
    gpu_dirty_full = false;
    gpu_dirty_range_count = 0u;
    return out_count != 0u;
}

void NativeManagedBufferState::restore_readback_ranges(const DirtyRange *ranges, uint32_t range_count) {
    if (!ranges || range_count == 0u)
        return;
    if (range_count > kManagedMaxDirtyRanges) {
        mark_gpu_written();
        return;
    }
    for (uint32_t i = 0u; i < range_count; ++i)
        record_gpu_dirty_range(ranges[i].offset, ranges[i].length);
}

bool NativeManagedBufferState::plan_readback_ranges(bool force_full,
                                                    const DirtyRange *extra_ranges,
                                                    uint32_t extra_count,
                                                    DirtyRange *out_ranges,
                                                    uint32_t out_capacity,
                                                    uint32_t &out_count) const {
    out_count = 0u;
    if (!vram_resident || logical_length == 0ull || !out_ranges || out_capacity == 0u)
        return false;
    const bool has_extra = (extra_ranges != nullptr && extra_count > 0u);
    if (!force_full && !gpu_written && !has_extra)
        return false;
    if (force_full || gpu_dirty_full || (gpu_written && gpu_dirty_range_count == 0u)) {
        out_ranges[0] = {0ull, logical_length};
        out_count = 1u;
        return true;
    }
    std::array<DirtyRange, kManagedMaxDirtyRanges> merged = {};
    uint32_t count = 0u;
    if (gpu_written) {
        count = std::min<uint32_t>(gpu_dirty_range_count, kManagedMaxDirtyRanges);
        for (uint32_t i = 0u; i < count; ++i)
            merged[i] = gpu_dirty_ranges[i];
    }
    if (has_extra) {
        for (uint32_t i = 0u; i < extra_count; ++i) {
            const uint64_t off = extra_ranges[i].offset;
            const uint64_t len = extra_ranges[i].length;
            if (len == 0ull) continue;
            if (off >= logical_length || len > logical_length - off ||
                (off == 0ull && len == logical_length)) {
                out_ranges[0] = {0ull, logical_length};
                out_count = 1u;
                return true;
            }
            insert_dirty_range_into(merged, count, logical_length, off, len);
        }
    }
    if (count == 0u)
        return false;
    if (count > out_capacity) {
        out_ranges[0] = {0ull, logical_length};
        out_count = 1u;
        return true;
    }
    for (uint32_t i = 0u; i < count; ++i)
        out_ranges[i] = merged[i];
    out_count = count;
    return true;
}

bool NativeManagedBufferState::take_readback_ranges(bool force_full,
                                                    const DirtyRange *extra_ranges,
                                                    uint32_t extra_count,
                                                    DirtyRange *out_ranges,
                                                    uint32_t out_capacity,
                                                    uint32_t &out_count,
                                                    bool keep_records) {
    if (!plan_readback_ranges(force_full, extra_ranges, extra_count,
                              out_ranges, out_capacity, out_count)) {
        return false;
    }
    if (keep_records)
        return true;
    gpu_written = false;
    gpu_dirty_full = false;
    gpu_dirty_range_count = 0u;
    return true;
}

bool NativeManagedBufferState::should_demote_vram(uint32_t vram_used_pct,
                                                  bool in_demotion_wave) const {
    /* A pending GPU writer owns the Private copy until readback/retirement. */
    if (!vram_resident || is_bda_pinned() || gpu_va_bound || gpu_written) {
        return false;
    }
    if (streaming_demoted) {
        return true;
    }
    if (in_demotion_wave) {
        return vram_used_pct > kManagedVramDemoteLowPct;
    }
    return vram_used_pct >= kManagedVramDemoteHighPct;
}

bool NativeManagedBufferState::demote_vram() {
    /* Never discard the only up-to-date copy while a GPU write is pending. */
    if (!vram_resident || is_bda_pinned() || gpu_va_bound || gpu_written) {
        return false;
    }
    vram_resident = false;
    vram_gpu_va = 0ull;
    gpu_written = false;
    gpu_dirty_full = false;
    gpu_dirty_range_count = 0u;
    return true;
}

} // namespace gm::native
