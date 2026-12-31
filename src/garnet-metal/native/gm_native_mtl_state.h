/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl_state.h - Pure C++ validation, bounds checking, fill chunking,
 * dispatch-batch aliasing detection, and state helpers for the pure-native
 * Objective-C++ GarnetMetal.bundle compute/buffer/library/blit shell.
 *
 * Intentionally free of Objective-C, Darwin, and Mesa headers so every
 * validation path is exhaustively unit-tested on Linux under ASan+UBSan.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MTL_STATE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MTL_STATE_H

#include "gm_native_blit_pure.h"
#include "gm_native_compute_pure.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(__APPLE__)
#include <stdlib.h>
#endif

namespace gm::native::mtl {

inline constexpr uint32_t kMaxBufferBindings      = GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; /* 31 */
inline constexpr uint32_t kMaxSetBytesLength      = 4096u;
inline constexpr uint32_t kMaxThreadsPerTG        = 1024u;
inline constexpr uint32_t kMaxThreadgroupAxis     = 1024u;
inline constexpr uint32_t kFillMinPatternBytes    = 4096u;
inline constexpr uint32_t kFillMaxPatternBytes    = 256u * 1024u;
inline constexpr uint32_t kMaxSdmaCopiesPerBatch  = 4096u;

/* Mirrors Apple MTLStorageMode values. */
enum class MtlStorageMode : uint64_t {
    Shared     = 0ull,
    Managed    = 1ull,
    Private    = 2ull,
    Memoryless = 3ull,
};

/* Mirrors Apple MTLCPUCacheMode values. */
enum class MtlCpuCacheMode : uint64_t {
    DefaultCache  = 0ull,
    WriteCombined = 1ull,
};

/* Mirrors Apple MTLCommandBufferStatus values. */
enum class MtlCmdBufStatus : uint64_t {
    NotEnqueued = 0ull,
    Enqueued    = 1ull,
    Committed   = 2ull,
    Scheduled   = 3ull,
    Completed   = 4ull,
    Error       = 5ull,
};

/* Mirrors Apple MTLFunctionType values. */
enum class MtlFunctionType : uint64_t {
    Vertex       = 1ull,
    Fragment     = 2ull,
    Kernel       = 3ull,
    Visible      = 5ull,
    Intersection = 6ull,
    Mesh         = 7ull,
    Object       = 8ull,
};

enum class MtlStatus : int {
    Ok              = 0,
    InvalidArgument = 1,
    OutOfBounds     = 2,
    Overlap         = 3,
    Unsupported     = 4,
    InvalidState    = 5,
};

enum class LibraryContainerKind : uint8_t {
    Invalid           = 0,
    Metallib          = 1, /* "MTLB" */
    FatMetallib       = 2, /* 0xCAFEBABE universal Metal library */
    LlvmWrapper       = 3, /* 0x0B17C0DE 20-byte bitcode wrapper */
    RawBitcode        = 4, /* "BC\xC0\xDE" raw LLVM bitstream */
    SerializedLibrary = 5, /* Serialized v1 library container (e.g. OpenCL-on-Metal) */
};

struct SerializedLibraryEntry {
    std::string name;
    uint64_t    bitcode_offset = 0ull;
    uint64_t    bitcode_size   = 0ull;
    uint8_t     mtlb_type      = 2u; /* Default Kernel */
};

struct BufferAllocDecision {
    MtlStorageMode  storage_mode = MtlStorageMode::Shared;
    MtlCpuCacheMode cache_mode   = MtlCpuCacheMode::DefaultCache;
    bool            prefer_vram  = false;
    bool            is_private   = false;
};

struct BufferCopyValidation {
    bool     is_noop  = false;
    uint64_t src_va   = 0ull;
    uint64_t dst_va   = 0ull;
    uint64_t size     = 0ull;
};

struct BufferFillValidation {
    bool     is_noop = false;
    uint64_t dst_va  = 0ull;
    uint64_t size    = 0ull;
};

struct SdmaCopyChunk {
    uint64_t src_va     = 0ull;
    uint64_t dst_va     = 0ull;
    uint64_t byte_count = 0ull;
};

struct BindingRef {
    uint64_t bo_id  = 0ull; /* Underlying buffer base GPU VA (0 = unbound/nil) */
    uint64_t offset = 0ull;
    uint64_t length = 0ull;
};

struct PipelineVariantKey {
    uint32_t tg_x       = 0u;
    uint32_t tg_y       = 0u;
    uint32_t tg_z       = 0u;
    bool     partial_tg = false;
    bool     folded_indirect_grid = false;

    bool operator==(const PipelineVariantKey &o) const {
        return tg_x == o.tg_x && tg_y == o.tg_y && tg_z == o.tg_z &&
               partial_tg == o.partial_tg && folded_indirect_grid == o.folded_indirect_grid;
    }
};

struct PipelineVariantKeyHash {
    size_t operator()(const PipelineVariantKey &k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.tg_x) * 0x9E3779B97F4A7C15ull;
        h ^= static_cast<uint64_t>(k.tg_y) * 0xBF58476D1CE4E5B9ull;
        h ^= static_cast<uint64_t>(k.tg_z) * 0x94D049BB133111EBull;
        h ^= k.partial_tg ? 0xD6E8FEB86659FD93ull : 0ull;
        h ^= k.folded_indirect_grid ? 0xA24BAED4963EE407ull : 0ull;
        h ^= (h >> 30);
        h *= 0xBF58476D1CE4E5B9ull;
        h ^= (h >> 27);
        return static_cast<size_t>(h);
    }
};

/* Bounded dispatch-time workgroup_size specialization policy (default-ON;
 * triage kill-switch GARNET_NATIVE_WG_SPECIALIZE=0). */
inline constexpr size_t kMaxWgSpecializedVariants = 32u;

inline bool native_wg_specialize_enabled(const char *env_val) {
    return !(env_val != nullptr && env_val[0] == '0' && env_val[1] == '\0');
}

enum class WgSpecializeAction : uint8_t {
    UseExactVariant    = 0u, /* Compile/cache specialized (tg_x, tg_y, tg_z) variant */
    UseDynamicFallback = 1u, /* Use single dynamic_workgroup_size=true fallback kernel */
};

inline WgSpecializeAction plan_wg_specialize_action(
    bool env_enabled,
    bool has_fixed_reqd_wg,
    bool is_partial,
    bool is_default_local,
    size_t cached_variant_count,
    size_t max_variants = kMaxWgSpecializedVariants) {
    if (has_fixed_reqd_wg || is_partial || is_default_local) {
        return WgSpecializeAction::UseExactVariant;
    }
    if (!env_enabled || cached_variant_count >= max_variants) {
        return WgSpecializeAction::UseDynamicFallback;
    }
    return WgSpecializeAction::UseExactVariant;
}

/* Classify a newLibraryWithData: payload without touching the bitcode parser. */
LibraryContainerKind classify_library_data(const uint8_t *data, size_t size);

/* Parse a serialized v1 library container (emitted by MTLCompilerService for OpenCL C). */
bool parse_serialized_library_v1(const uint8_t *data,
                                 size_t size,
                                 std::vector<SerializedLibraryEntry> &out_entries,
                                 std::string &out_error);

/* Explicit subsystem readiness flags driving honest family and feature-set queries. */
struct NativeCapabilityMatrix {
    bool compute_ready     = false; /* Compute queue, buffer, library, pipeline, blit */
    bool render_ready      = false; /* Render pipelines/encoder, textures, samplers, DS, drawable */
    bool tiled_blit_ready  = false; /* Private tiled texture<->buffer/texture blit + resolve */
    bool sparse_heap_ready = false; /* Heaps + placement/aliasing + sparse PRT textures */
    bool mesh_tess_ready   = false; /* Object/Mesh/Tessellation live wiring */
    bool rt_ready          = false; /* Hardware ray tracing BLAS/TLAS/IFT live wiring */
    bool fx_ready          = false; /* MetalFX / FSR 3.1.6 live verification */
    bool wmma_ready        = false; /* Metal 4 WMMA / tensor / counter heap conformance */
    bool metal4_disabled   = false; /* The user turned Metal 4 off (GARNET_METAL4=0) */
    bool is_window_server  = false; /* WindowServer isolation (Metal 4 & cap override refused) */
};

inline bool is_current_process_window_server() {
#if defined(__APPLE__)
    const char *prog = getprogname();
    return prog != nullptr && std::strcmp(prog, "WindowServer") == 0;
#else
    return false;
#endif
}

/* Default conservative matrix used by parameterless capability queries.
 * All unverified/incomplete subsystems stay honestly false (fail-closed NO). */
inline NativeCapabilityMatrix default_native_capability_matrix() {
    NativeCapabilityMatrix m;
    m.is_window_server = is_current_process_window_server();
    return m;
}

/* Diagnostic-only probe switch: GARNET_NATIVE_CAP_OVERRIDE=1 (default OFF; ignored
 * in WindowServer) lets isolated real-app gap-probing observe which unimplemented
 * selectors apps actually call. Never flips default-OFF capabilities on. */
inline bool native_cap_override_enabled(bool is_window_server, const char *cap_override_env) {
    if (is_window_server) {
        return false;
    }
    return cap_override_env != nullptr &&
           cap_override_env[0] == '1' &&
           cap_override_env[1] == '\0';
}

/* Single authoritative family decision shared by supports_gpu_family(),
 * supports_gpu_family_m5_apps(), supportsFamily:, supportsMetal3, and supportsMac2.
 * Unknown enums ALWAYS return false even under override. So do Apple1..10 (1001..1010), except
 * Apple3 in WindowServer: Core Animation asks it whether to wait for the GPU every 128 surface switches.
 * Metal4 (5002) ALWAYS returns false in WindowServer even under override. */
inline bool eval_supports_gpu_family(int64_t mtl_gpu_family,
                                     const NativeCapabilityMatrix &caps,
                                     const char *cap_override_env = nullptr) {
    if (mtl_gpu_family >= 1001 && mtl_gpu_family <= 1010) {
        return mtl_gpu_family == 1003 && caps.is_window_server;
    }

    const bool known_mac_common =
        (mtl_gpu_family >= 2001 && mtl_gpu_family <= 2002) || /* Mac1..2 */
        (mtl_gpu_family >= 3001 && mtl_gpu_family <= 3003) || /* Common1..3 */
        (mtl_gpu_family >= 4001 && mtl_gpu_family <= 4002);   /* MacCatalyst1..2 */
    const bool is_metal3 = (mtl_gpu_family == 5001);
    const bool is_metal4 = (mtl_gpu_family == 5002);
    if (!known_mac_common && !is_metal3 && !is_metal4) {
        return false;
    }
    if (is_metal4 && (caps.is_window_server || caps.metal4_disabled)) {
        return false;
    }
    if (native_cap_override_enabled(caps.is_window_server, cap_override_env)) {
        return true;
    }

    /* Mac/Common/Metal 2/3 are the baseline command contract. Optional sparse,
     * mesh, ray-tracing, FX, and WMMA subsystems do not hide those families. */
    const bool core_ready = caps.compute_ready &&
                            caps.render_ready &&
                            caps.tiled_blit_ready;
    if (known_mac_common) {
        return core_ready;
    }
    if (is_metal3) {
        return core_ready;
    }
    /* The native MTL4 queue/allocator/buffer contract is part of the core
     * shell; optional FX, WMMA, ray-tracing, and mesh readiness is independent. */
    return core_ready;
}

/* Honest capability check for MTLDevice supportsFamily:, backed by
 * eval_supports_gpu_family() and default_native_capability_matrix(). */
bool supports_gpu_family(int64_t mtl_gpu_family);

/* Map MtlbFunctionEntry::type (0..8) to Apple MTLFunctionType (0 if unknown). */
MtlFunctionType map_mtlb_function_type(uint8_t mtlb_type);

/* Minimum size for promoting non-WS Shared(DefaultCache) allocations to Full-BAR VRAM.
 * Optional GARNET_SHARED_VRAM_MIN_KB env override (1..65536 KiB) supports live A/B tuning. */
inline constexpr uint64_t kSharedVramMinBytes = 65536ull;

inline uint64_t shared_vram_min_bytes_from_env(const char *env_val) {
    if (!env_val || env_val[0] == '\0') return kSharedVramMinBytes;
    uint64_t kb = 0ull;
    for (const char *p = env_val; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kSharedVramMinBytes;
        kb = kb * 10ull + static_cast<uint64_t>(*p - '0');
        if (kb > 65536ull) return kSharedVramMinBytes;
    }
    return (kb >= 1ull) ? (kb * 1024ull) : kSharedVramMinBytes;
}

inline const char *current_process_name() {
#if defined(__APPLE__)
    return getprogname();
#else
    return nullptr;
#endif
}

/* Env gate matching 0.3.x: default ON; GARNET_SHARED_VRAM=0 or GARNET_MLX_VRAM_RESIDENCY=0 disables.
 * Off in the system's video encoder service: Apple's encoder takes the CPU pointers when it creates its
 * buffers and then reads the statistics of every frame through them. GARNET_SHARED_VRAM=1 forces it on. */
inline bool shared_vram_env_enabled(const char *shared_vram_env, const char *mlx_vram_env,
                                    const char *process_name = current_process_name()) {
    if (process_name && std::strcmp(process_name, "VTEncoderXPCService") == 0 &&
        !(shared_vram_env && shared_vram_env[0] == '1' && shared_vram_env[1] == '\0'))
        return false;
    if (shared_vram_env && shared_vram_env[0] == '0' && shared_vram_env[1] == '\0')
        return false;
    if (mlx_vram_env && mlx_vram_env[0] == '0' && mlx_vram_env[1] == '\0')
        return false;
    return true;
}

/* Tiered Full-BAR placement for Shared(DefaultCache) resources:
 * - WindowServer, Small-BAR, < min_bytes buffers, and kill-switch overrides stay in HOST_CACHED GTT
 *   to avoid Issue #21 WC BAR0 CPU readback cliffs.
 * - Non-WS >= min_bytes Shared(DefaultCache) resources on Full-BAR prefer CPU-visible VRAM (with GTT
 *   fallback on VRAM exhaustion) so MPS/MLX/compute workloads hit GDDR6 + MALL instead of PCIe GTT. */
inline bool shared_default_prefers_vram(uint64_t size_bytes,
                                        bool is_full_bar,
                                        bool is_ws,
                                        bool allow_shared_vram,
                                        uint64_t min_bytes = 0ull) {
    const uint64_t threshold = (min_bytes > 0ull)
                                   ? min_bytes
                                   : shared_vram_min_bytes_from_env(std::getenv("GARNET_SHARED_VRAM_MIN_KB"));
    return is_full_bar && !is_ws && allow_shared_vram && size_bytes >= threshold;
}

/* Kill-switch forcing conservative per-CB GL2_INV / GL2_WB barriers on compute IBs. */
inline bool native_strict_gl2_env_enabled(const char *env_val) {
    return env_val != nullptr && env_val[0] == '1' && env_val[1] == '\0';
}

struct ComputeGl2BarrierInput {
    bool     strict_gl2              = false;
    bool     is_window_server        = false;
    bool     allow_lazy_start        = false; /* Opt-in via GARNET_NATIVE_LAZY_START_GL2=1 */
    bool     no_skip_start           = false;
    bool     no_skip_end             = false;
    bool     managed_needs_gl2_inv   = false;
    bool     iosurface_needs_gl2_inv = false;
    bool     has_cpu_accessible_read = true;
    bool     has_cpu_accessible_write = true;
    uint64_t external_dirty_gen      = 1ull;
    uint64_t synced_external_gen     = 0ull;
    uint64_t cpu_wait_epoch          = 1ull;
    uint64_t synced_cpu_wait_epoch   = 0ull;
};

inline bool native_gl2_lazy_start_env(const char *env_val) {
    return env_val && env_val[0] == '1' && env_val[1] == '\0';
}

inline bool native_gl2_no_skip_start_env(const char *env_val) {
    return env_val && env_val[0] == '1' && env_val[1] == '\0';
}

inline bool native_gl2_no_skip_end_env(const char *env_val) {
    return env_val && env_val[0] == '1' && env_val[1] == '\0';
}

struct ComputeGl2BarrierDecision {
    bool skip_start_barrier    = false;
    bool skip_end_host_barrier = false;
};

/* Decide whether a compute IB can skip GL2 barriers across consecutive command buffers:
 * - IB-end GL2_WB is skipped by default for Private-only write batches (UMQ RELEASE_MEM
 *   already WBs on retirement; kill-switches: GARNET_NATIVE_STRICT_GL2=1 or
 *   GARNET_NATIVE_GL2_NO_SKIP_END=1).
 * - IB-start GL2_INV stays enabled by default until untracked cross-CB texture hazards
 *   are isolated; opt-in via GARNET_NATIVE_LAZY_START_GL2=1 (allow_lazy_start=true). */
inline ComputeGl2BarrierDecision plan_compute_gl2_barriers(const ComputeGl2BarrierInput &in) {
    ComputeGl2BarrierDecision d{};
    if (in.strict_gl2 || in.is_window_server)
        return d;
    const bool need_external =
        in.managed_needs_gl2_inv || in.iosurface_needs_gl2_inv ||
        (in.synced_external_gen < in.external_dirty_gen);
    const bool need_cpu_inv = in.has_cpu_accessible_read;
    d.skip_start_barrier = in.allow_lazy_start && !in.no_skip_start && !need_external && !need_cpu_inv;
    d.skip_end_host_barrier = !in.no_skip_end && !in.has_cpu_accessible_write;
    return d;
}

/* Decode MTLResourceOptions and validate buffer allocation parameters. */
MtlStatus validate_buffer_alloc(uint64_t length,
                                uint64_t resource_options,
                                uint64_t max_device_bytes,
                                bool is_full_bar,
                                BufferAllocDecision &out,
                                std::string &out_error,
                                bool is_ws = false,
                                bool allow_shared_vram = true);

/* Validate setBuffer:offset:atIndex: / setBufferOffset:atIndex:. */
MtlStatus validate_buffer_binding(uint32_t index,
                                  bool is_nil_buffer,
                                  uint64_t buf_base_va,
                                  uint64_t buf_length,
                                  uint64_t offset,
                                  uint64_t &out_effective_va,
                                  std::string &out_error);

/* Validate setBytes:length:atIndex:. */
MtlStatus validate_set_bytes(uint32_t index,
                             bool has_non_null_ptr,
                             uint64_t length,
                             std::string &out_error);

/* Validate didModifyRange: bounds and storage mode. */
MtlStatus validate_did_modify_range(uint64_t buf_length,
                                    MtlStorageMode storage_mode,
                                    uint64_t location,
                                    uint64_t length,
                                    std::string &out_error);

/* Blit synchronizeResource: / synchronizeTexture:slice:level: validators. */
MtlStatus validate_blit_synchronize_resource(bool resource_non_null,
                                             bool same_device,
                                             MtlStorageMode storage_mode,
                                             bool &out_needs_host_sync,
                                             std::string &out_error);

MtlStatus validate_blit_synchronize_texture(bool texture_non_null,
                                            bool same_device,
                                            MtlStorageMode storage_mode,
                                            uint64_t slice,
                                            uint64_t effective_slices,
                                            uint64_t level,
                                            uint64_t mipmap_levels,
                                            bool &out_needs_host_sync,
                                            std::string &out_error);

/* ---- Lazy .metallib Function Entry Index & Single-Parse Cache ---- */

struct LazyLibraryEntryIndex {
    std::string name;
    std::string alias_name;
    uint64_t    bitcode_offset = 0ull;
    uint64_t    bitcode_size   = 0ull;
    uint64_t    reflection_offset = 0ull;
    uint64_t    reflection_size   = 0ull;
    uint8_t     mtlb_type      = 0u;
};

template <typename ValueT>
class LazyLibraryEntryCache {
public:
    bool register_index(LazyLibraryEntryIndex idx) {
        std::lock_guard<std::mutex> lock(mu_);
        if (idx.name.empty() || exact_idx_.find(idx.name) != exact_idx_.end()) {
            return false;
        }
        const size_t slot = entries_.size();
        const std::string name = idx.name;
        const std::string alias = idx.alias_name;
        entries_.push_back({std::move(idx), false, ValueT{}});
        exact_idx_.emplace(name, slot);
        if (!alias.empty() && alias != name && alias_idx_.find(alias) == alias_idx_.end()) {
            alias_idx_.emplace(alias, slot);
        }
        return true;
    }

    template <typename ParseFn>
    bool get_or_parse(const std::string &name, ParseFn &&parse_fn, ValueT &out_val) {
        std::lock_guard<std::mutex> lock(mu_);
        size_t slot = entries_.size();
        auto it = exact_idx_.find(name);
        if (it != exact_idx_.end()) {
            slot = it->second;
        } else {
            auto ait = alias_idx_.find(name);
            if (ait != alias_idx_.end()) {
                slot = ait->second;
            }
        }
        if (slot >= entries_.size()) {
            return false;
        }
        Entry &e = entries_[slot];
        if (!e.parsed) {
            e.value = parse_fn(e.index);
            e.parsed = true;
            ++parse_count_;
        }
        out_val = e.value;
        return true;
    }

    size_t entry_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

    uint64_t parse_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return parse_count_;
    }

    bool contains(const std::string &name) const {
        std::lock_guard<std::mutex> lock(mu_);
        return exact_idx_.find(name) != exact_idx_.end() ||
               alias_idx_.find(name) != alias_idx_.end();
    }

private:
    struct Entry {
        LazyLibraryEntryIndex index;
        bool                  parsed = false;
        ValueT                value{};
    };

    mutable std::mutex mu_;
    std::vector<Entry> entries_;
    std::unordered_map<std::string, size_t> exact_idx_;
    std::unordered_map<std::string, size_t> alias_idx_;
    uint64_t parse_count_ = 0ull;
};

/* Validate dispatchThreadgroups:threadsPerThreadgroup:. */
MtlStatus validate_dispatch_threadgroups(uint64_t groups_x,
                                         uint64_t groups_y,
                                         uint64_t groups_z,
                                         uint64_t local_x,
                                         uint64_t local_y,
                                         uint64_t local_z,
                                         uint32_t max_total_threads,
                                         std::string &out_error);

/* Validate dispatchThreads:threadsPerThreadgroup: and report whether ragged. */
MtlStatus validate_dispatch_threads(uint64_t grid_x,
                                    uint64_t grid_y,
                                    uint64_t grid_z,
                                    uint64_t local_x,
                                    uint64_t local_y,
                                    uint64_t local_z,
                                    uint32_t max_total_threads,
                                    bool &out_is_non_uniform,
                                    std::string &out_error);

/* Validate copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:. */
MtlStatus validate_buf_copy(uint64_t src_va,
                            uint64_t src_length,
                            uint64_t src_offset,
                            uint64_t dst_va,
                            uint64_t dst_length,
                            uint64_t dst_offset,
                            uint64_t size,
                            BufferCopyValidation &out,
                            std::string &out_error,
                            bool dst_read_only = false);

/* Validate fillBuffer:range:value:. */
MtlStatus validate_buf_fill(uint64_t dst_va,
                            uint64_t dst_length,
                            uint64_t dst_offset,
                            uint64_t size,
                            BufferFillValidation &out,
                            std::string &out_error,
                            bool dst_read_only = false);

/* Choose pattern BO byte size for SDMA-backed fillBuffer (page-aligned). */
uint64_t choose_fill_pattern_bytes(uint64_t fill_size);

/* Plan SDMA v7.0 COPY_LINEAR chunks for fillBuffer from a repeated pattern BO. */
MtlStatus plan_fill_chunks(uint64_t dst_va,
                           uint64_t pattern_va,
                           uint64_t total_bytes,
                           uint64_t pattern_bytes,
                           std::vector<SdmaCopyChunk> &out_chunks,
                           std::string &out_error);

/* Return true if cur_bindings references the same underlying BO as any prior
 * dispatch in the active batch at a DIFFERENT offset. Used to split the batch
 * with a HOST_VISIBLE barrier because NativeComputeRunner keys hazard tracking
 * by effective VA rather than base BO handle. */
bool batch_has_same_bo_diff_offset(const std::vector<std::vector<BindingRef>> &prior_dispatches,
                                   const std::vector<BindingRef> &cur_bindings);

/* Choose initial compile local_size for a compute function. */
void choose_default_local_size(const uint32_t reqd_wg[3], uint32_t out_local[3]);

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MTL_STATE_H */
