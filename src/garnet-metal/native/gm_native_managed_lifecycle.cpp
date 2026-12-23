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

bool native_managed_dualcopy_ready(bool is_windowserver, const char *env_override) {
    if (is_windowserver) {
        return false;
    }
    if (!env_override) {
        return false;
    }
    return (env_override[0] == '1' && env_override[1] == '\0');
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
           !vram_resident && !is_bda_pinned() && !streaming_demoted &&
           logical_length >= kManagedDualCopyMinBytes;
}

bool NativeManagedBufferState::attach_vram(uint64_t vram_va) {
    if (!dual_copy_enabled || vram_va == 0ull || is_bda_pinned() || vram_resident) {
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
    if (length == 0ull || offset >= logical_length) {
        return;
    }
    const uint64_t clamped_len = std::min<uint64_t>(length, logical_length - offset);
    const uint64_t end = offset + clamped_len;
    if (!has_cpu_dirty) {
        dirty_start = offset;
        dirty_end = end;
        has_cpu_dirty = true;
    } else {
        dirty_start = std::min<uint64_t>(dirty_start, offset);
        dirty_end = std::max<uint64_t>(dirty_end, end);
    }
    if (++consecutive_dirty_uploads >= kManagedStreamDirtyThreshold) {
        streaming_demoted = true;
    }
}

bool NativeManagedBufferState::consume_upload_span(uint64_t &out_offset, uint64_t &out_length) {
    out_offset = 0ull;
    out_length = 0ull;
    if (!vram_resident || !has_cpu_dirty || dirty_end <= dirty_start) {
        has_cpu_dirty = false;
        return false;
    }
    out_offset = dirty_start;
    out_length = dirty_end - dirty_start;
    has_cpu_dirty = false;
    dirty_start = 0ull;
    dirty_end = 0ull;
    return true;
}

void NativeManagedBufferState::restore_upload_span(uint64_t offset, uint64_t length) {
    if (length == 0ull || offset >= logical_length) {
        return;
    }
    const uint64_t clamped_len = std::min<uint64_t>(length, logical_length - offset);
    const uint64_t end = offset + clamped_len;
    if (!has_cpu_dirty) {
        dirty_start = offset;
        dirty_end = end;
        has_cpu_dirty = true;
    } else {
        dirty_start = std::min<uint64_t>(dirty_start, offset);
        dirty_end = std::max<uint64_t>(dirty_end, end);
    }
}

bool NativeManagedBufferState::record_gpu_read(bool has_vram_headroom) {
    if (consecutive_dirty_uploads > 0u) {
        consecutive_dirty_uploads = 0u;
    }
    ++gpu_read_count;
    return dual_copy_enabled && !vram_resident && !is_bda_pinned() && !streaming_demoted &&
           has_vram_headroom && logical_length >= kManagedDualCopyMinBytes &&
           gpu_read_count >= kManagedAdaptivePromoteReads;
}

void NativeManagedBufferState::mark_gpu_written() {
    gpu_written = true;
}

bool NativeManagedBufferState::consume_readback_needed() {
    if (!vram_resident || !gpu_written) {
        gpu_written = false;
        return false;
    }
    gpu_written = false;
    return true;
}

bool NativeManagedBufferState::should_demote_vram(uint32_t vram_used_pct,
                                                  bool in_demotion_wave) const {
    if (!vram_resident || is_bda_pinned()) {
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
    if (!vram_resident || is_bda_pinned()) {
        return false;
    }
    vram_resident = false;
    vram_gpu_va = 0ull;
    gpu_written = false;
    return true;
}

} // namespace gm::native
