/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_runner.h - Pure-native macOS GFX12 compute and blit runtime
 * directly over Mesa 27 ac_darwin_* (Garnet.kext MES 12.1 UMQ) and
 * NativeMetal-AMD (AIR -> NIR -> ACO).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H

#include "gm_native_address_check.h"
#include "gm_native_ai_wmma.h"
#include "gm_native_kernel_bindings.h"
#include "gm_native_large_buffer.h"
#include "gm_native_blit_pure.h"
#include "gm_native_border_colors_pure.h"
#include "gm_native_compute_pure.h"
#include "gm_native_hazard.h"
#include "gm_native_mem.h"
#include "gm_native_rt_cm_pure.h"
#include "gm_native_sync.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct radeon_info;

namespace gm::native {

/* Runner resource sizing constants (tested offline). */
inline constexpr uint32_t kNativeComputeIbRingSlots   = 32u;
inline constexpr uint32_t kNativeMaxHazardAccesses    = 64u;

/* A zero SDMA timeline seqno is a deferred submit: never commit it as a retireable token. */
static inline bool gm_native_sdma_seqno_commit_safe(uint64_t seqno) {
    return seqno != 0ull;
}

/* Append bound texture BO accesses to a dispatch's hazard range list.
 * Returns false (fail-closed -> caller must use conservative barrier) if any
 * texture has a zero backing BO VA or total accesses exceed kNativeMaxHazardAccesses. */
static inline bool gm_native_append_texture_hazards(
    std::vector<gm_native_bo_access_t> &ranges,
    const std::vector<uint64_t> &buffer_vas,
    const std::vector<uint32_t> &buffer_access_flags,
    const std::vector<std::pair<uint64_t, bool>> &tex_bo_writes) {
    if (tex_bo_writes.empty())
        return true;
    if (ranges.empty() && !buffer_vas.empty()) {
        ranges.reserve(buffer_vas.size() + tex_bo_writes.size());
        for (size_t b = 0; b < buffer_vas.size(); ++b) {
            if (buffer_vas[b] == 0ull)
                continue;
            const uint32_t flags = (b < buffer_access_flags.size())
                                       ? buffer_access_flags[b]
                                       : (GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
            ranges.push_back({buffer_vas[b], 0ull, 0ull, flags});
        }
    }
    for (const auto &tw : tex_bo_writes) {
        if (tw.first == 0ull || ranges.size() >= kNativeMaxHazardAccesses)
            return false;
        const uint32_t flags = tw.second
                                   ? (GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE)
                                   : GM_NATIVE_HAZARD_ACCESS_READ;
        ranges.push_back({tw.first, 0ull, 0ull, flags});
    }
    return ranges.size() <= kNativeMaxHazardAccesses;
}

namespace hybrid {
struct TiledSdmaPacket;
struct LinearSdmaPacket;
}

struct NativeSparseVa {
    uint64_t gpu_va = 0;
    uint64_t size = 0;
};

struct NativeBuffer {
    uint64_t gpu_va = 0;
    uint64_t size = 0;
    void    *cpu = nullptr;
    uint32_t kms_handle = 0;
    void    *bo_opaque = nullptr;
    void    *va_opaque = nullptr;
    bool     is_vram = false;
    bool     is_host_import = false;
    bool     is_ioaccel_vram = false;
    bool     is_executable = false;
    bool     is_pool_eligible = false;
    bool     is_read_only = false;
    bool     has_gfx12_dcc = false;
    bool     is_client_resource = false; /* counted in currentAllocatedSize */
    bool     is_stale = false; /* recycled and not cleared; new memory comes cleared from the kernel */
    uint64_t owner_id = 0ull;
    uint64_t vm_flags = 0ull;
    uint64_t phys_align = 0ull; /* only kept for DCC memory */
    uint64_t mapped_va = 0ull;
    uint64_t mapped_size = 0ull;
};

/* Zeroes the first `bytes` of a recycled buffer, except for a range that is about to be written. */
inline void clear_stale_buffer(NativeBuffer &buf, uint64_t bytes, uint64_t skip_offset = 0ull,
                               uint64_t skip_bytes = 0ull) {
    auto *dst = static_cast<uint8_t *>(buf.cpu);
    std::memset(dst, 0, static_cast<size_t>(skip_offset));
    std::memset(dst + skip_offset + skip_bytes, 0, static_cast<size_t>(bytes - skip_offset - skip_bytes));
    if (buf.is_vram) flush_write_combined_store_fence();
    buf.is_stale = false;
}

inline bool native_buffer_is_recycle_eligible(const NativeBuffer &buf) {
    return buf.is_pool_eligible &&
           !buf.has_gfx12_dcc &&
           !buf.is_host_import &&
           !buf.is_ioaccel_vram &&
           !buf.is_executable &&
           !buf.is_read_only &&
           buf.gpu_va != 0ull &&
           buf.size >= kPageBytes &&
           buf.size <= kMaxRecycleBlockBytes &&
           is_power_of_two(buf.size);
}

struct NativeFuncConstBinding {
    uint32_t index = 0u;
    uint32_t type  = 0u;
    uint32_t size  = 0u;
    uint8_t  data[32] = {};
};

struct NativeMlxWmmaCompileDesc {
    uint8_t     dtype_tag       = 0u; /* 0=f16, 1=bf16, 2=i8, 3=u8, 4=fp8_e4m3, 5=fp8_e5m2, 6=fp32 */
    bool        trans_a         = false;
    bool        trans_b         = false;
    bool        aligned_64x64x32 = false;
    bool        tile_128x128    = false;
    bool        output_fp32     = false;
    bool        has_bias        = false;
    bool        apply_relu      = false;
    bool        accum_fp16      = false;
    bool        is_mps_conv2d   = false;
    bool        mps_split_bf16  = true;
    uint8_t     mps_conv_path   = 0u;
    uint8_t     mps_epilogue    = 0u;
    std::string name;
};

struct NativeCompiledKernel {
    std::string name;
    uint64_t    code_va = 0;
    uint32_t    code_size = 0;
    uint32_t    wave_size = 0;
    uint32_t    num_vgprs = 0;
    uint32_t    num_sgprs = 0;
    uint32_t    spilled_vgprs = 0;
    uint32_t    spilled_sgprs = 0;
    uint32_t    scratch_bytes_per_wave = 0;
    uint32_t    lds_bytes = 0;
    uint32_t    rsrc1 = 0;
    uint32_t    rsrc2 = 0;
    uint32_t    rsrc3 = 0;
    uint32_t    num_user_sgprs = 0;
    uint32_t    inline_buffer_mask = 0;
    bool        uses_simdgroup_32 = false;
    bool        uses_grid_tiles = false;
    bool        is_partial_variant = false;
    bool        folded_indirect_grid = false;
    std::shared_ptr<const NativeCompiledKernel> software_partial_variant;
    std::shared_ptr<const NativeKernelBindings> bindings; /* null for driver-internal kernels */
    NativeMpsConv2dProof mps_conv2d = {};
    std::string disasm;
};

struct NativeExternalLinkedTarget {
    std::vector<uint8_t> bitcode;
    std::string entry_name;
    std::string link_name; /* specializedName alias if distinct from entry_name */
    std::vector<NativeFuncConstBinding> func_constants;
};

struct NativeDispatchSpec {
    const NativeCompiledKernel *kernel = nullptr;
    const NativeCompiledKernel *partial_kernel = nullptr; /* Optional ragged variant */
    uint32_t threads[3] = {64u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid_size[3] = {0u, 0u, 0u};        /* 0 => threads[i] * groups[i] */
    bool     use_dispatch_threads = false;       /* Use ragged dispatchThreads planning */
    uint32_t dispatch_threads[3] = {0u, 0u, 0u}; /* Caller thread dimensions when enabled */
    bool     uses_grid_tiles = false;
    bool     ordered = false;                    /* Clear ORDER_MODE for cross-WG spin passes */
    bool     concurrent = false;                 /* Suppress automatic inter-dispatch hazards */
    bool     barrier_before = false;             /* Earlier dispatches of the IB finish first, tracked or not */
    bool     is_indirect = false;
    bool     fold_indirect_grid = false;
    const NativeCompiledKernel *folded_kernel = nullptr;
    /* GPU fold pre-pass output: [total_x, 1, 1] indirect args.  Zero means
     * the pre-pass was not wired and the submit must fail closed. */
    uint64_t folded_indirect_args_va = 0;
    uint64_t indirect_args_va = 0;
    uint64_t indirect_args_bo_id = 0;
    uint64_t indirect_args_offset = 0;
    uint64_t tier2_heap_va = 0;
    uint64_t custom_stage_table_va = 0;          /* Optional caller-populated Stage Table VA (e.g. 8 KiB FSR3 T#/S#) */
    uint32_t dynamic_lds_bytes = 0;              /* Optional dynamic threadgroup memory (LDS) bytes */
    bool     use_raw_user_data = false;          /* Meta shaders with direct user SGPR ABI (no stage table) */
    uint32_t raw_user_data[16] = {};
    uint32_t raw_num_user_sgprs = 0u;
    std::vector<uint64_t> buffer_vas;            /* [[buffer(0..N-1)]]; 0 => zero-page BO */
    std::vector<uint32_t> buffer_lengths;        /* optional lengths for buffer-size queries */
    std::vector<uint32_t> buffer_access_flags;   /* Empty => conservative READ|WRITE */
    std::vector<gm_native_bo_access_t> buffer_ranges; /* Optional range-accurate BO accesses */
    NativeAddressCheckInput address_check;       /* Labelled dispatches are checked before submission */
};

inline constexpr uint32_t kNativeConcurrentDispatchMarker = 0x80000000u;

/*
 * 16-entry fixed-storage LRU cache for compute stage tables inside an IB.
 * Zero heap allocations; catches A-B-A alternating kernel patterns.
 */
template <size_t kCapacity = 16u>
class ComputeStageTableLru {
public:
    struct Entry {
        bool     valid = false;
        uint64_t lru_stamp = 0ull;
        uint64_t slot_va = 0ull;
        uint64_t num_wg_va = 0ull;
        uint32_t grid[3] = {0u, 0u, 0u};
        uint32_t groups[3] = {0u, 0u, 0u};
        uint32_t local[3] = {0u, 0u, 0u};
        uint32_t num_buffers = 0u;
        uint64_t buffer_vas[GM_NATIVE_STAGE_TABLE_MAX_BUFFERS] = {};
    };

    void reset() {
        clock_ = 0ull;
        for (auto &e : entries_) {
            e.valid = false;
        }
    }

    bool lookup(const uint64_t *vas,
                uint32_t num_vas,
                const uint32_t g[3],
                const uint32_t wg[3],
                const uint32_t loc[3],
                uint64_t &out_slot_va,
                uint64_t &out_num_wg_va) {
        if (num_vas > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS || (num_vas > 0u && !vas)) {
            return false;
        }
        for (auto &e : entries_) {
            if (!e.valid || e.num_buffers != num_vas ||
                e.grid[0] != g[0] || e.grid[1] != g[1] || e.grid[2] != g[2] ||
                e.groups[0] != wg[0] || e.groups[1] != wg[1] || e.groups[2] != wg[2] ||
                e.local[0] != loc[0] || e.local[1] != loc[1] || e.local[2] != loc[2]) {
                continue;
            }
            bool match = true;
            for (uint32_t i = 0u; i < num_vas; ++i) {
                if (e.buffer_vas[i] != vas[i]) {
                    match = false;
                    break;
                }
            }
            if (match) {
                e.lru_stamp = ++clock_;
                out_slot_va = e.slot_va;
                out_num_wg_va = e.num_wg_va;
                return true;
            }
        }
        return false;
    }

    void insert(const uint64_t *vas,
                uint32_t num_vas,
                const uint32_t g[3],
                const uint32_t wg[3],
                const uint32_t loc[3],
                uint64_t slot_va,
                uint64_t num_wg_va) {
        if (num_vas > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS || (num_vas > 0u && !vas)) {
            return;
        }
        Entry *victim = &entries_[0];
        for (auto &e : entries_) {
            if (!e.valid) {
                victim = &e;
                break;
            }
            if (e.lru_stamp < victim->lru_stamp) {
                victim = &e;
            }
        }
        victim->valid = true;
        victim->lru_stamp = ++clock_;
        victim->slot_va = slot_va;
        victim->num_wg_va = num_wg_va;
        victim->grid[0] = g[0];
        victim->grid[1] = g[1];
        victim->grid[2] = g[2];
        victim->groups[0] = wg[0];
        victim->groups[1] = wg[1];
        victim->groups[2] = wg[2];
        victim->local[0] = loc[0];
        victim->local[1] = loc[1];
        victim->local[2] = loc[2];
        victim->num_buffers = num_vas;
        for (uint32_t i = 0u; i < num_vas; ++i) {
            victim->buffer_vas[i] = vas[i];
        }
    }

private:
    uint64_t clock_ = 0ull;
    Entry entries_[kCapacity] = {};
};

struct NativeShaderUploadDesc {
    std::string    name;
    const uint32_t *code = nullptr;
    size_t         code_dwords = 0u;
    uint32_t       exec_size_bytes = 0u;
    uint32_t       wave_size = 64u;
    uint32_t       num_vgprs = 1u;
    uint32_t       num_sgprs = 0u;
    uint32_t       num_shared_vgprs = 0u;
    uint32_t       spilled_vgprs = 0u;
    uint32_t       spilled_sgprs = 0u;
    uint32_t       float_mode = 0u;
    uint32_t       lds_bytes = 0u;
    uint32_t       scratch_bytes_per_wave = 0u;
    bool           wgp_mode = false;
    uint32_t       num_user_sgprs = 4u;
    uint32_t       inline_buffer_mask = 0u;
    bool           uses_tg_size_sgpr = false;
    bool           uses_simdgroup_32 = false;
    bool           uses_grid_tiles = false;
    std::shared_ptr<const NativeKernelBindings> bindings;
    std::string    disasm;
};

struct NativeTimestampWrite {
    uint32_t dispatch_index = 0u; /* 0 = before dispatch 0; k = after dispatch k-1; N = end of IB */
    uint64_t dst_gpu_va = 0ull;   /* 8-byte aligned canonical 48-bit GPU VA */
    bool     inv_l2 = false;      /* Optional GL2_INV in RELEASE_MEM */
    bool     wb_l2 = true;        /* GL2_WB; the profiler leaves it out so that it does not add work */
};

struct NativeSubmitOptions {
    uint64_t timeout_ns = 5000000000ull;
    int      hazard_track_override = -1; /* -1 => GARNET_HAZARD_TRACK env, 0 => off, 1 => on */
    int      partial_tg_override = -1;   /* -1 => GARNET_PARTIAL_TG env, 0 => decomp, 1 => variant */
    bool     skip_start_barrier = false; /* Skip initial host->GPU rinse for GPU-private loops */
    bool     skip_end_host_barrier = false; /* Use L0/CS flush instead of GL2_INV when no CPU readback */
    bool     force_sync_wait = false;    /* Force synchronous wait (overrides async default) */
    bool     force_async_submit = false; /* Never block in submission even if GARNET_NATIVE_SYNC_SUBMIT=1 */
    std::vector<NativeTimelineSubmitWait>   waits;
    std::vector<NativeTimelineSubmitSignal> signals;
    std::vector<NativeTimestampWrite>       timestamp_writes;
};

struct NativeSubmitResult {
    bool     ok = false;
    bool     used_umq = false;
    bool     is_sdma = false;
    int      sdma_errno = 0; /* raw SDMA submit errno on failure (Compute fallback gate) */
    bool     completed = false; /* already retired; there is no ticket to wait for */
    bool     retirement_unconfirmed = false; /* timed out; ring slot is quarantined */
    uint64_t seqno = 0;
    uint32_t ib_ring_slot = 0u;
    uint32_t ib_dwords = 0;
    uint32_t dispatches_emitted = 0;
    uint32_t l0_barriers = 0;
    uint32_t indirect_barriers = 0;
    uint32_t host_barriers = 0;
    uint32_t barriers_elided = 0;
    uint32_t set_sh_elisions = 0;
    uint32_t user_sgpr_elisions = 0;
    uint32_t stage_table_reuses = 0;
    uint32_t scratch_tmpring_size = 0;
    uint64_t scratch_va = 0;
    std::string error;
};

/* ---- Ragged dispatchThreads planning/emission helpers ---- */

/* Resolve a dispatchThreads plan for the native runner. If a partial-threadgroups
 * variant was requested but is unavailable, fail closed to exact grid
 * decomposition instead of over-launching the plain kernel. Partition-oblivious
 * kernels use NativeMetal-AMD's 1D linearization (wg_x * 256 + lid_x), so their
 * partial dispatch is a single-axis ceil(total_threads / 256) grid. */
static inline bool gm_native_runner_plan_dispatch_threads(
    const uint32_t threads[3],
    const uint32_t nom_local[3],
    bool uses_grid_tiles,
    bool partial_tg_enabled,
    bool has_partial_kernel,
    gm_native_dispatch_threads_plan_t *out) {
    /* Use a partial variant only when it is enabled and compiled.  Without one,
     * ragged dispatches must use exact decomposition rather than over-launching
     * the plain kernel (or failing before reaching that safe fallback). */
    const bool request_partial_variant = partial_tg_enabled && has_partial_kernel;
    if (!gm_native_plan_dispatch_threads(threads, nom_local, uses_grid_tiles,
                                         request_partial_variant, out)) {
        return false;
    }
    /* With the partial-threadgroups feature disabled there is no safe runtime
     * fallback unless a compiled partial kernel is available to select. */
    if (!partial_tg_enabled && !has_partial_kernel &&
        out->mode == GM_NATIVE_DT_DECOMPOSED)
        return false;
    if (out->mode == GM_NATIVE_DT_PARTIAL_VARIANT && out->uses_grid_tiles) {
        uint64_t total = threads[0];
        if (total > UINT64_MAX / threads[1])
            return false;
        total *= threads[1];
        if (total > UINT64_MAX / threads[2])
            return false;
        total *= threads[2];
        const uint64_t tile = GM_NATIVE_GRID_TILE_WORKGROUP_X;
        const uint64_t groups = total / tile + ((total % tile) != 0u ? 1u : 0u);
        if (groups == 0u || groups > UINT32_MAX)
            return false;
        gm_native_grid_region_t &r = out->decomp.regions[0];
        r.groups[0] = static_cast<uint32_t>(groups);
        r.groups[1] = 1u;
        r.groups[2] = 1u;
        r.local[0] = GM_NATIVE_GRID_TILE_WORKGROUP_X;
        r.local[1] = 1u;
        r.local[2] = 1u;
    }
    return true;
}

/* Fail-closed parity check between requested local_size and compiler-lowered workgroup_size
 * for partial_threadgroups variants so uses_grid_tiles can never disagree with the shader. */
static inline bool gm_native_validate_compiled_wg_size(
    bool partial_threadgroups,
    bool dynamic_workgroup_size,
    bool uses_grid_tiles,
    const uint32_t requested_local[3],
    const uint32_t lowered_local[3]) {
    if (!partial_threadgroups || dynamic_workgroup_size || !lowered_local || lowered_local[0] == 0u)
        return true;
    if (uses_grid_tiles) {
        return lowered_local[0] == GM_NATIVE_GRID_TILE_WORKGROUP_X &&
               lowered_local[1] == 1u && lowered_local[2] == 1u;
    }
    if (!requested_local || requested_local[0] == 0u || requested_local[1] == 0u || requested_local[2] == 0u)
        return true;
    return lowered_local[0] == requested_local[0] &&
           lowered_local[1] == requested_local[1] &&
           lowered_local[2] == requested_local[2];
}

struct NativeRegionDispatch {
    uint32_t start_wg[3] = {0u, 0u, 0u}; /* COMPUTE_START_X/Y/Z in nominal workgroups */
    uint32_t end_wg[3] = {0u, 0u, 0u};   /* DISPATCH_DIRECT X/Y/Z (end when start != 0) */
    bool     has_start = false;
};

/* Map a decomposition region's thread-space origin to GFX12 COMPUTE_START
 * workgroup coordinates. The plain kernel computes global_invocation_id with
 * its compiled nominal workgroup size, so origin must be an exact multiple of
 * nominal_local. */
static inline bool gm_native_plan_region_dispatch(const gm_native_grid_region_t &reg,
                                                  const uint32_t nominal_local[3],
                                                  NativeRegionDispatch &out) {
    if (!nominal_local)
        return false;
    out = {};
    bool has_start = false;
    for (uint32_t a = 0u; a < 3u; ++a) {
        if (nominal_local[a] == 0u || reg.local[a] == 0u || reg.groups[a] == 0u)
            return false;
        if ((reg.origin[a] % nominal_local[a]) != 0u)
            return false;
        const uint32_t start = reg.origin[a] / nominal_local[a];
        if (start > UINT32_MAX - reg.groups[a])
            return false;
        out.start_wg[a] = start;
        out.end_wg[a] = start + reg.groups[a];
        if (start != 0u)
            has_start = true;
    }
    out.has_start = has_start;
    return true;
}

/* Emit a direct compute dispatch for a decomposed region. Non-zero origins use
 * COMPUTE_START_X/Y/Z with FORCE_START_AT_000 cleared and end coordinates in
 * DISPATCH_DIRECT (the same encoding as gm_native_rt_bvh8 remainder groups).
 * Hardware PARTIAL_TG_EN is never emitted. */
static inline bool gm_native_encoder_emit_dispatch_region(
    gm_native_compute_encoder_t *enc,
    const gm_native_compute_dispatch_t *d,
    const gm_native_hazard_op_t *hazard_op,
    const uint32_t start_wg[3],
    const uint32_t end_wg[3],
    bool has_start) {
    if (!enc || !enc->ib || !gm_native_validate_dispatch_common(d, true))
        return false;
    if (!start_wg || !end_wg)
        return false;
    bool any_start = false;
    for (uint32_t a = 0u; a < 3u; ++a) {
        if (start_wg[a] != 0u)
            any_start = true;
        if (start_wg[a] > UINT32_MAX - d->groups[a])
            return false;
        if (end_wg[a] != start_wg[a] + d->groups[a])
            return false;
    }
    if (has_start != any_start)
        return false;
    if (!has_start)
        return gm_native_encoder_emit_dispatch(enc, d, hazard_op);

    if (enc->hazard && hazard_op) {
        const gm_native_hazard_action_t act =
            gm_native_hazard_evaluate_and_record(enc->hazard, hazard_op);
        if (!gm_native_encoder_emit_hazard_barrier(enc, act))
            return false;
    }
    /* 5-dw SET_SH_REG(COMPUTE_START_X/Y/Z) + 5-dw DISPATCH_DIRECT. */
    if (!gm_native_encoder_flush_state_and_reserve(enc, d, 10u))
        return false;
    gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B810_COMPUTE_START_X, start_wg, 3u);
    uint32_t initiator = gm_native_compute_initiator(d->wave_size, d->ordered);
    initiator &= ~GM_NATIVE_DISP_FORCE_START_AT_000;
    gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
    gm_native_ib_put(enc->ib, end_wg[0]);
    gm_native_ib_put(enc->ib, end_wg[1]);
    gm_native_ib_put(enc->ib, end_wg[2]);
    gm_native_ib_put(enc->ib, initiator);
    enc->ib->dispatches_emitted++;
    enc->direct_dispatches++;
    return true;
}

class NativeComputeRunner {
public:
    NativeComputeRunner();
    ~NativeComputeRunner();

    NativeComputeRunner(const NativeComputeRunner &) = delete;
    NativeComputeRunner &operator=(const NativeComputeRunner &) = delete;

    /* Initialize ac_darwin_* connection to Garnet.kext, query live ac_gpu_info,
     * and allocate code heap, IB, stage table, and global zero-page BOs. */
    bool init(std::string &out_error);
    void shutdown();

    const gm_native_gpu_profile_t &gpu_profile() const { return gpu_profile_; }
    const struct radeon_info *radeon_info() const;
    bool device_has_gfx12_dcc() const;
    const std::string &marketing_name() const { return marketing_name_; }
    uint64_t zero_page_va() const { return zero_page_bo_.gpu_va; }
    uint64_t border_color_va() const { return border_color_bo_.gpu_va; }
    /* Null before init. Samplers keep their entries, so the table may outlive the runner. */
    const std::shared_ptr<BorderColorTable> &border_colors() const { return border_colors_; }
    bool is_initialized() const { return initialized_; }

    /* Reserve the aligned layout without backing or PTEs. Keep the reservation
     * alive until all mappings and in-flight references have been retired. */
    std::shared_ptr<const NativeSparseVa> reserve_sparse_va(uint64_t size, std::string &out_error);

    /* Allocate a CPU-accessible GPU buffer (VRAM visible or GTT); mtype_uc bypasses GL2 for staging rings. */
    bool alloc_buffer(uint64_t size_bytes, bool prefer_vram, NativeBuffer &out_buf, std::string &out_error,
                      uint64_t owner_id = 1ull, bool mtype_uc = false);
    bool alloc_buffer_aligned(uint64_t size_bytes, bool prefer_vram, uint64_t alignment,
                              NativeBuffer &out_buf, std::string &out_error,
                              uint64_t owner_id = 1ull, bool mtype_uc = false);
    /* Allocate a CPU-accessible EXECUTABLE GPU buffer (MTYPE_UC) for GPU-written PM4 IBs (e.g. ICB). */
    bool alloc_exec_buffer(uint64_t size_bytes, bool prefer_vram, NativeBuffer &out_buf, std::string &out_error);
    /* Allocate a GPU-private VRAM buffer (no CPU mapping) matching MTLResourceStorageModePrivate. */
    bool alloc_private_buffer(uint64_t size_bytes, NativeBuffer &out_buf, std::string &out_error,
                              uint64_t owner_id = 1ull);
    bool alloc_private_buffer_aligned(uint64_t size_bytes, uint64_t alignment,
                                      NativeBuffer &out_buf, std::string &out_error,
                                      bool allow_dcc = false, uint64_t owner_id = 1ull);
    RecyclePoolStats recycle_pool_stats() const;
    void flush_recycle_pool();
    /* Zero-copy import of page-aligned user memory via ac_drm_create_bo_from_user_mem. */
    bool import_host_buffer(void *user_ptr, uint64_t size_bytes, bool read_only,
                            NativeBuffer &out_buf, std::string &out_error);
    /* Zero-copy import of an existing Garnet.kext shared-VRAM IOSurface handle.
     * Sets *out_handle_consumed = true once ownership was taken by Mesa (or -EEXIST). */
    bool import_ioaccel_vram_buffer(uint32_t kms_handle, uint64_t bo_size,
                                    uint64_t alignment, bool has_dcc,
                                    NativeBuffer &out_buf, std::string &out_error,
                                    bool *out_handle_consumed = nullptr);
    /* Release an unconsumed kernel BO handle on selector 59 error fallback paths. */
    void free_kext_bo_handle(uint32_t kms_handle);
    /* Retain an opaque device/kext session reference (caller holds runnerMutex) so
     * thread-safe selector-60 IOConnectCallMethod calls can run outside runnerMutex
     * without racing runner shutdown or device teardown. */
    std::shared_ptr<void> retain_kext_session() const;
    static bool call_kext_struct_detached(const std::shared_ptr<void> &session,
                                          uint32_t selector,
                                          const void *in_buf, size_t in_size,
                                          void *out_buf, size_t *io_out_size,
                                          std::string &out_error);
    /* Direct Darwin GarnetNativeClient struct call (selectors 59/60 ioaccel_res). */
    bool call_kext_struct(uint32_t selector,
                          const void *in_buf, size_t in_size,
                          void *out_buf, size_t *io_out_size,
                          std::string &out_error) {
        return call_kext_struct_detached(retain_kext_session(), selector,
                                         in_buf, in_size, out_buf, io_out_size, out_error);
    }
    /* Query global kernel free VRAM (rdna4n_info.vram_free_bytes via RDNA4N_SEL_QUERYINFO). */
    bool query_kernel_vram_free_bytes(uint64_t &out_free_bytes, std::string &out_error) {
        out_free_bytes = 0ull;
        uint8_t info_buf[kRdna4nInfoV2Bytes]{};
        size_t out_size = sizeof(info_buf);
        if (!call_kext_struct(kKextSelQueryInfo, nullptr, 0u, info_buf, &out_size, out_error)) {
            return false;
        }
        if (!parse_rdna4n_info_vram_free_bytes(info_buf, out_size, out_free_bytes)) {
            out_error = "rdna4n_info too short for vram_free_bytes";
            return false;
        }
        return true;
    }
    void free_buffer(NativeBuffer &buf);
    /* Retain a buffer until the GPU retirement ticket is proven (caller holds runnerMutex). */
    /* Moves a VRAM buffer to cached host memory. Its GPU address stays valid, its CPU address changes.
     * No GPU work may use the buffer. On failure the buffer is unchanged. */
    bool move_to_host_memory(NativeBuffer &buf, std::string &out_error);
    void defer_free_buffer(NativeBuffer &buf, uint64_t retire_seq);

    /* Upload a precompiled GFX12 ACO shader binary directly into the executable VRAM code heap. */
    bool upload_compiled_shader(const NativeShaderUploadDesc &desc,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Compile a Metal kernel directly from raw LLVM/AIR bitcode (wrapped or raw BC)
     * through NativeMetal-AMD (AIR -> NIR -> ACO) and upload ISA to the VRAM code heap. */
    bool compile_air_bitcode(const uint8_t *bc_data,
                             size_t bc_size,
                             const std::string &entry_name,
                             const uint32_t local_size[3],
                             NativeCompiledKernel &out_kernel,
                             std::string &out_error);

    bool compile_air_bitcode_ex(const uint8_t *bc_data,
                                size_t bc_size,
                                const std::string &entry_name,
                                const uint32_t local_size[3],
                                bool partial_threadgroups,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Compile a Metal kernel from LLVM/AIR bitcode with real specialized
     * MTLFunctionConstantValues forwarded into NmAirLoweringOptions::func_constants.
     * A large kernel compiles for many seconds. With `upload_mutex` (the lock that guards this
     * runner) the caller must not hold that lock: only the upload takes it, so other threads keep
     * compiling and submitting. Without it the caller holds the lock itself. */
    bool compile_air_bitcode_fc(const uint8_t *bc_data,
                                size_t bc_size,
                                const std::string &entry_name,
                                const uint32_t local_size[3],
                                bool partial_threadgroups,
                                const std::vector<NativeFuncConstBinding> &func_constants,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error,
                                bool dynamic_workgroup_size = false,
                                NativeShaderUploadDesc *out_upload_desc = nullptr,
                                std::vector<uint32_t> *out_code_dwords = nullptr,
                                const std::vector<std::string> *linked_function_names = nullptr,
                                const std::vector<NativeExternalLinkedTarget> *external_linked_targets = nullptr,
                                bool enable_rt_sidecar = false,
                                const std::unordered_map<std::string, std::vector<std::string>> *linked_function_groups = nullptr,
                                bool fold_indirect_grid = false,
                                bool build_partial_variant = true,
                                std::mutex *upload_mutex = nullptr);

    /* Compile a pure-native GFX12 Wave32 16x16x16 WMMA GEMM kernel directly from
     * NativeMetal-AMD gm_meta_build_mlx_gemm_wmma_nir (zero SPIR-V, zero m2v). */
    bool compile_mlx_gemm_wmma_kernel(const NativeMlxWmmaCompileDesc &desc,
                                      NativeCompiledKernel &out_kernel,
                                      std::string &out_error);

    /* Compile a Metal kernel directly from a .metallib (MTLB or universal FAT32) buffer. */
    bool compile_metallib(const uint8_t *mtlb_data,
                          size_t mtlb_size,
                          const std::string &entry_name,
                          const uint32_t local_size[3],
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Deserialize a build-time-baked GMNIRB1 NIR payload via Mesa nir_deserialize,
     * compile through ACO for GFX12, and upload ISA to the VRAM code heap (zero SPIR-V). */
    bool compile_serialized_nir(const uint8_t *nir_bytes,
                                size_t nir_size,
                                const std::string &name,
                                bool require_wave32,
                                NativeCompiledKernel &out_kernel,
                                std::string &out_error);

    /* Deserialize a baked FSR 3.1.6 GMNIRB1 payload, lower its descriptors through
     * gm_mesa_lower_fsr3_nir_for_gfx12(), compile through ACO for GFX12, and upload. */
    bool compile_fsr3_nir(const uint8_t *nir_bytes,
                          size_t nir_size,
                          const std::string &name,
                          uint32_t required_subgroup_size,
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Deserialize a baked BVH8 GMNIRB1 payload, apply push-constant/descriptor/IO
     * lowering matching GFX12 BVH8 ABI, enforce Wave64 when flagged, and upload. */
    bool compile_bvh8_nir(const uint8_t *nir_bytes,
                          size_t nir_size,
                          const std::string &name,
                          uint32_t entry_flags,
                          NativeCompiledKernel &out_kernel,
                          std::string &out_error);

    /* Execute a sequence of compute dispatches in a single IB using per-CB hazard
     * tracking, dirty-state elision, and Stage Binding Table slot reuse.
     * `run_dispatches` / `run_dispatches_ex` wait for completion (sync compat).
     * `submit_async` / `run_dispatches_async` return immediately with a hardware
     * timeline ticket unless GARNET_NATIVE_SYNC_SUBMIT=1 or opts.force_sync_wait. */
    NativeSubmitResult run_dispatches(const std::vector<NativeDispatchSpec> &dispatches,
                                      uint64_t timeout_ns = 5000000000ull);

    NativeSubmitResult run_dispatches_ex(const std::vector<NativeDispatchSpec> &dispatches,
                                         const NativeSubmitOptions &opts);

    NativeSubmitResult run_dispatches_async(const std::vector<NativeDispatchSpec> &dispatches,
                                            const NativeSubmitOptions &opts,
                                            uint64_t &out_seq);

    NativeSubmitResult submit_async(const std::vector<NativeDispatchSpec> &dispatches,
                                    const NativeSubmitOptions &opts,
                                    uint64_t &out_seq) {
        return run_dispatches_async(dispatches, opts, out_seq);
    }

    /* Wait for a previously submitted compute/UMQ or SDMA timeline ticket (thread-safe). */
    bool wait_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);
    bool wait_sdma_seqno(uint64_t seqno, uint64_t timeout_ns, std::string &out_error);

    /* Lock-free monotonic completed seqno queries ('GRTL' / RO seqno page if mapped). */
    uint64_t completed_seq() const;
    uint64_t completed_sdma_seq() const;
    bool is_seq_retired(uint64_t seqno) const;
    bool is_sdma_seq_retired(uint64_t seqno) const;
    /* Live kext/DRM capability: SDMA batches accept GPU timeline waits/signals. */
    bool has_sdma_timeline() const;
    bool has_timeline_ro_page() const;
    const NativeTimelineRoPage *timeline_ro_page() const;
    const NativeTimelineBackendOps &timeline_backend() const;
    uint32_t in_flight_slots() const;
    uint32_t ib_ring_capacity() const;

    /* Hardware GPU timestamp counter caps (requires ABI 1.16+ RDNA4N_CAP_TIMESTAMP
     * and clock_crystal_freq > 1 kHz; fails closed otherwise). */
    bool query_timestamp_caps(uint32_t &out_valid_bits, double &out_period_ns) const;

    /* One-shot hardware GPU timestamp read (SMUIO Golden TSC via selector 32).
     * Fails closed (returns false, out_gpu_ticks = 0) when unsupported or offline. */
    bool sample_gpu_timestamp(uint64_t &out_gpu_ticks, std::string &out_error) const;

    /* Submit a single GFX12 compute-ring RELEASE_MEM(TIMESTAMP) packet writing a
     * 64-bit hardware timestamp to dst_gpu_va (for empty passes, standalone, or blit). */
    NativeSubmitResult submit_timestamp_write_async(uint64_t dst_gpu_va,
                                                    bool inv_l2,
                                                    uint64_t timeout_ns,
                                                    uint64_t &out_seq);

    /* Execute a sequence of linear VRAM/GTT buffer copies via GFX12 SDMA v7.0
     * COPY_LINEAR (gm_native_sdma7_build_copy_linear) directly on ACD_RING_SDMA. */
    struct NativeSdmaCopySpec {
        uint64_t src_va = 0;
        uint64_t dst_va = 0;
        uint64_t byte_count = 0;
    };
    NativeSubmitResult run_sdma_copies(const std::vector<NativeSdmaCopySpec> &copies,
                                       uint64_t timeout_ns = 5000000000ull);
    NativeSubmitResult run_sdma_copies_async(const std::vector<NativeSdmaCopySpec> &copies,
                                             uint64_t timeout_ns,
                                             uint64_t &out_seq,
                                             const std::vector<NativeTimelineSubmitWait> &waits = {},
                                             const std::vector<NativeTimelineSubmitSignal> &signals = {});

    NativeSubmitResult run_sdma_tiled_sub_window(const hybrid::TiledSdmaPacket &plan,
                                                 uint64_t timeout_ns = 5000000000ull);
    NativeSubmitResult run_sdma_tiled_sub_window_async(const hybrid::TiledSdmaPacket &plan,
                                                       uint64_t timeout_ns,
                                                       uint64_t &out_seq);
    NativeSubmitResult run_sdma_linear_sub_window_async(const hybrid::LinearSdmaPacket &plan,
                                                        uint64_t timeout_ns,
                                                        uint64_t &out_seq);

    /* Execute GFX12 SDMA v7.0 CONSTANT_FILL (gm_native_sdma7_build_const_fill)
     * directly on ACD_RING_SDMA (e.g. initializing HiZ surfaces to 0xFFFF0000u). */
    struct NativeSdmaFillSpec {
        uint64_t dst_va = 0;
        uint64_t byte_count = 0;
        uint32_t u32_value = 0;
    };
    NativeSubmitResult run_sdma_const_fills(const std::vector<NativeSdmaFillSpec> &fills,
                                            uint64_t timeout_ns = 5000000000ull);
    NativeSubmitResult run_sdma_const_fills_async(const std::vector<NativeSdmaFillSpec> &fills,
                                                  uint64_t timeout_ns,
                                                  uint64_t &out_seq,
                                                  const std::vector<NativeTimelineSubmitWait> &waits = {},
                                                  const std::vector<NativeTimelineSubmitSignal> &signals = {});
    /* Execute 32-bit constant buffer fills via Compute meta_buffer_fill without leasing an
     * OS-wide SDMA user-ring slot (used for BO zeroing, HiZ init, and sparse page clears). */
    NativeSubmitResult run_compute_const_fills(const std::vector<NativeSdmaFillSpec> &fills,
                                               uint64_t timeout_ns = 5000000000ull);

    /* Compile NativeMetal-AMD Class A zero-SPIR-V nir_builder buffer_copy/buffer_fill meta shaders. */
    bool compile_meta_buffer_copy(NativeCompiledKernel &out_kernel, std::string &out_error);
    bool compile_meta_buffer_fill(NativeCompiledKernel &out_kernel, std::string &out_error);
    /* Compile NativeMetal-AMD Class A zero-SPIR-V compute ICB expander (icb_expand_compute). */
    bool compile_meta_icb_expand(bool draw, NativeCompiledKernel &out_kernel, std::string &out_error);
    NativeSubmitResult run_meta_buffer_copies(const NativeCompiledKernel &meta_copy_kernel,
                                              const std::vector<NativeSdmaCopySpec> &copies,
                                              const NativeSubmitOptions &opts);

    struct ImageCopy {
        uint32_t table[36] = {}; /* two SQ_IMG_RSRC, then gm_meta_image_copy_params */
        uint32_t groups[3] = {};
    };
    NativeSubmitResult run_meta_image_copy(const NativeCompiledKernel &kernel, const ImageCopy &copy);

    /* Submit a caller- or GPU-generated compute PM4 IB (e.g., GPU-expanded ICB chunk)
     * bracketed by HOST_VISIBLE start/end barriers and GFX12 compute preamble on UMQ. */
    NativeSubmitResult run_external_compute_ib(uint64_t child_ib_va,
                                               uint32_t child_ib_dwords,
                                               uint32_t max_scratch_bytes_per_wave = 0u,
                                               uint64_t timeout_ns = 5000000000ull,
                                               bool wait_for_completion = true);

private:
    NativeSubmitResult submit_meta_copies(const NativeCompiledKernel &kernel,
                                          const std::vector<NativeSdmaCopySpec> &copies,
                                          const ImageCopy *image, const NativeSubmitOptions &opts);
    NativeSubmitResult submit_sdma_copies(const std::vector<NativeSdmaCopySpec> &copies,
                                          const hybrid::TiledSdmaPacket *tiled,
                                          uint64_t timeout_ns, uint64_t *async_seq,
                                          const hybrid::LinearSdmaPacket *linear = nullptr,
                                          const std::vector<NativeTimelineSubmitWait> &waits = {},
                                          const std::vector<NativeTimelineSubmitSignal> &signals = {});
    NativeSubmitResult finish_deferred_submit(uint32_t ring_slot,
                                              const std::vector<NativeTimelineSubmitSignal> &signals,
                                              uint64_t timeout_ns, bool sdma);
    NativeSubmitResult submit_sdma_const_fills(const std::vector<NativeSdmaFillSpec> &fills,
                                               uint64_t timeout_ns,
                                               uint64_t *async_seq,
                                               const std::vector<NativeTimelineSubmitWait> &waits = {},
                                               const std::vector<NativeTimelineSubmitSignal> &signals = {});
    struct Impl;
    Impl *impl_ = nullptr;

    bool initialized_ = false;
    gm_native_gpu_profile_t gpu_profile_ = {};
    std::string marketing_name_;

    NativeCodeHeap code_heap_;

    NativeBuffer zero_page_bo_ = {};
    NativeBuffer border_color_bo_ = {};
    std::map<uint64_t, LargeBuffer> large_buffers_; /* by address; their NativeBuffer has no handle */
    std::shared_ptr<BorderColorTable> border_colors_;
    NativeBuffer ib_bo_ = {};
    NativeBuffer stage_table_bo_ = {};
    NativeLiveRanges live_ranges_;

    NativeBuffer scratch_bo_ = {};
    uint32_t     scratch_bytes_per_wave_ = 0;
    uint32_t     scratch_tmpring_size_ = 0;
    struct RetiredScratchBo {
        NativeBuffer buf = {};
        uint64_t     retire_seq = 0ull; /* 0 => no in-flight reference, safe to free */
    };
    std::vector<RetiredScratchBo> retired_scratch_bos_;
    struct DeferredBuffer {
        NativeBuffer buf = {};
        uint64_t     retire_seq = 0ull; /* 0 => unconfirmed; retained until shutdown */
    };
    std::vector<DeferredBuffer> deferred_buffers_;

    bool drain_queue_for_scratch(uint64_t timeout_ns, std::string &out_error);
    void reclaim_retired_scratch_bos();
    void reclaim_deferred_buffers();
    bool ensure_scratch_bo(uint32_t required_bytes_per_wave,
                           uint64_t timeout_ns,
                           std::string &out_error);
    uint64_t client_resource_bytes_ = 0ull;
    bool     code_icache_dirty_ = false;
    std::atomic<uint64_t> sdma_write_gen_{0ull};

public:
    /* What the application created. Rings, uploads and scratch are the driver's own business. */
    uint64_t client_resource_bytes() const { return client_resource_bytes_; }
    uint64_t sdma_write_gen() const { return sdma_write_gen_.load(std::memory_order_acquire); }
    void count_client_resource(NativeBuffer &buf) {
        if (!buf.is_client_resource) client_resource_bytes_ += buf.size;
        buf.is_client_resource = true;
    }

private:
    bool acquire_ib_ring_slot(bool for_sdma, uint64_t timeout_ns, uint32_t &out_slot);
    void reclaim_ib_ring_slots();
    const NativeCompiledKernel *ensure_internal_meta_copy(std::string &out_error);
    const NativeCompiledKernel *ensure_internal_meta_fill(std::string &out_error);
    NativeSubmitResult run_compute_buffer_copies(const std::vector<NativeSdmaCopySpec> &copies,
                                                 uint64_t timeout_ns,
                                                 uint64_t *async_seq,
                                                 const std::vector<NativeTimelineSubmitWait> &waits = {},
                                                 const std::vector<NativeTimelineSubmitSignal> &signals = {});
    NativeSubmitResult run_compute_buffer_fills(const std::vector<NativeSdmaFillSpec> &fills,
                                                uint64_t timeout_ns,
                                                uint64_t *async_seq,
                                                const std::vector<NativeTimelineSubmitWait> &waits = {},
                                                const std::vector<NativeTimelineSubmitSignal> &signals = {});
    bool alloc_internal_bo(uint64_t size_bytes,
                           uint32_t heap_domain,
                           uint64_t vm_flags,
                           uint64_t alignment,
                           bool cpu_map,
                           NativeBuffer &out_buf,
                           std::string &out_error,
                           uint64_t bo_create_flags = 0ull);
    void free_internal_bo(NativeBuffer &buf);
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_RUNNER_H */
