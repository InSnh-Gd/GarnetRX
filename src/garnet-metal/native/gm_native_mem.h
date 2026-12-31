/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mem.h - Pure-native GFX12 memory pool, Seatbelt-free BAR
 * classification directly from ac_gpu_info, size-bucketed PureVramRecyclePool
 * with cross-client zeroing and 128 MiB GTT recycle cap, global zero-page BO,
 * executable VRAM code heap, and MTLHeap free-list/aliasing sub-allocator.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MEM_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MEM_H

#include "gm_native_cache.h"
#include "gm_native_ws_policy.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct radeon_info;

namespace gm::native {

inline constexpr uint64_t kPageBytes                = 4096ull;
inline constexpr uint64_t kLinearAlignBytes         = 256ull;
inline constexpr uint64_t kTiled64KAlignBytes       = 65536ull;
inline constexpr uint64_t kCodeAlignBytes           = 256ull;
inline constexpr uint32_t kCodeGuardBytes           = 64u;
inline constexpr uint32_t kGfx12IsaCodeEnd          = 0xBF9F0000u;
/* Graphics shader archives can contain many VS/FS variants (iconservicesagent
 * routinely exceeds 4 MiB); keep the GFX heap sized like the compute heap so a
 * normal client cannot fail merely by compiling its bounded pipeline set. */
inline constexpr uint64_t kDefaultCodeHeapBytes     = 4ull * 1024ull * 1024ull; /* first chunk */
inline constexpr uint64_t kMaxCodeChunkBytes        = 32ull * 1024ull * 1024ull;
/* The GPU fetches instructions ahead of the running shader and faults on an unmapped page. */
inline constexpr uint64_t kCodeChunkTailBytes       = 4096ull;
inline constexpr uint64_t kDefaultVramRecycleCap    = 256ull * 1024ull * 1024ull;
/* Layers of a 5K desktop take about 60 MiB each; an animation cycles through more than 256 MiB. */
inline constexpr uint64_t kWsVramRecycleCap         = 512ull * 1024ull * 1024ull;
inline constexpr uint64_t kDefaultGttRecycleCap     = 128ull * 1024ull * 1024ull;
inline constexpr uint64_t kWsGttRecycleCap          = 128ull * 1024ull * 1024ull;
inline constexpr uint64_t kMaxRecycleBlockBytes     = 256ull * 1024ull * 1024ull;
inline constexpr uint64_t kRecycleIdleReapNs        = 15ull * 1000ull * 1000ull * 1000ull;

inline constexpr uint64_t default_vram_recycle_cap(bool is_window_server) {
    return is_window_server ? kWsVramRecycleCap : kDefaultVramRecycleCap;
}

inline constexpr uint64_t default_gtt_recycle_cap(bool is_window_server) {
    return is_window_server ? kWsGttRecycleCap : kDefaultGttRecycleCap;
}

inline bool native_process_is_window_server() {
#if defined(__APPLE__) && defined(__MACH__)
    const char *prog = getprogname();
    return prog != nullptr && std::strcmp(prog, "WindowServer") == 0;
#else
    return false;
#endif
}

/* Sandboxed processes may only open 'GRNT' via GarnetAccelerator (IOAccelSubmitter2);
 * WindowServer uses GarnetDriver directly. */
inline constexpr const char *native_darwin_service_class(bool is_window_server) {
    return is_window_server ? "GarnetDriver" : "GarnetAccelerator";
}

/* Map allowlisted kern.bootargs triage switches onto existing GARNET_* env vars
 * without overwriting explicit process env vars (last matching token wins). */
using NativeTriageSetEnvFn = void (*)(void *ctx, const char *key, const char *value);

inline uint32_t apply_native_triage_bootargs(const char *bootargs,
                                             NativeTriageSetEnvFn setenv_fn,
                                             void *ctx) {
    if (!bootargs || !bootargs[0] || !setenv_fn) return 0u;
    struct Rule {
        const char *arg_key;
        const char *trigger_val;
        const char *env_key;
        const char *env_val;
    };
    static constexpr Rule kRules[] = {
        { "garnet-metal-binning",      "0", "GARNET_NATIVE_HW_BINNING",    "0" },
        { "garnet-metal-dcc",          "0", "GARNET_NATIVE_NO_DCC",        "1" },
        { "garnet-metal-hiz",          "0", "GARNET_NATIVE_HIZ",           "0" },
        { "garnet-metal-async-commit", "0", "GARNET_NATIVE_ASYNC_COMMIT",  "0" },
        { "garnet-metal-async-render", "0", "GARNET_NATIVE_ASYNC_RENDER",  "0" },
        { "garnet-metal-sync-submit",  "1", "GARNET_NATIVE_SYNC_SUBMIT",   "1" },
        { "garnet-metal-vram-cache",   "0", "GARNET_NO_IOACCEL_VRAM_CACHE","1" },
        { "garnet-metal-coalesce",     "0", "GARNET_NO_RENDER_COALESCE",   "1" },
    };
    constexpr size_t kRuleCount = sizeof(kRules) / sizeof(kRules[0]);
    bool active[kRuleCount] = {};

    const char *p = bootargs;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == '\0') break;
        const char *tok = p;
        while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
        const size_t tok_len = static_cast<size_t>(p - tok);
        const char *eq = static_cast<const char *>(std::memchr(tok, '=', tok_len));
        if (!eq) continue;
        const size_t key_len = static_cast<size_t>(eq - tok);
        const char *val = eq + 1;
        const size_t val_len = tok_len - key_len - 1u;
        for (size_t i = 0u; i < kRuleCount; ++i) {
            if (std::strlen(kRules[i].arg_key) == key_len &&
                std::memcmp(tok, kRules[i].arg_key, key_len) == 0) {
                active[i] = (std::strlen(kRules[i].trigger_val) == val_len &&
                             std::memcmp(val, kRules[i].trigger_val, val_len) == 0);
            }
        }
    }

    uint32_t applied = 0u;
    for (size_t i = 0u; i < kRuleCount; ++i) {
        if (active[i]) {
            setenv_fn(ctx, kRules[i].env_key, kRules[i].env_val);
            ++applied;
        }
    }
    return applied;
}
inline constexpr uint32_t kFullBarThresholdPercent  = 90u;

/* Not the values of AMDGPU_VM_*: to_amdgpu_vm_flags() converts them. */
inline constexpr uint64_t kVmFlagReadable    = (1ull << 0);
inline constexpr uint64_t kVmFlagWriteable   = (1ull << 1);
inline constexpr uint64_t kVmFlagExecutable  = (1ull << 2);
inline constexpr uint64_t kVmFlagMtypeNc     = (0ull << 5);
inline constexpr uint64_t kVmFlagMtypeUc     = (2ull << 5);
inline constexpr uint64_t kVmFlagGfx12Dcc    = (1ull << 7);

inline constexpr uint64_t kMaxHostImportSpanBytes = 4096ull * 1024ull * 1024ull;
inline constexpr uint64_t kDccMinAlignBytes       = 256ull * 1024ull;
inline constexpr uint64_t kDccMaxBoBytes          = 128ull * 1024ull * 1024ull;
inline constexpr uint64_t kMaxPrivateBoAlignBytes = 2ull * 1024ull * 1024ull;

/* Default-ON gate for zero-copy host_import with =0 kill-switch (WindowServer always false). */
inline bool native_host_import_enabled(const char *env_val) {
    return !(env_val != nullptr && env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_host_import_ready(bool is_window_server, const char *env_val) {
    if (ws_refuses(is_window_server, WsFeature::HostImport)) {
        return false;
    }
    return native_host_import_enabled(env_val);
}

inline bool validate_host_import_params(const void *ptr,
                                        uint64_t length,
                                        uint64_t page_size,
                                        std::string &out_error) {
    if (!ptr || length == 0ull) {
        out_error = "host_import requires non-null pointer and non-zero length";
        return false;
    }
    if (page_size == 0ull || (page_size & (page_size - 1ull)) != 0ull) {
        out_error = "host_import requires power-of-two page size";
        return false;
    }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
    if ((addr & (page_size - 1ull)) != 0ull) {
        out_error = "host_import pointer must be page-aligned";
        return false;
    }
    if ((length & (page_size - 1ull)) != 0ull) {
        out_error = "host_import length must be page-aligned";
        return false;
    }
    if (addr > UINTPTR_MAX - static_cast<size_t>(length)) {
        out_error = "host_import pointer + length overflow";
        return false;
    }
    return true;
}

inline uint64_t compute_host_import_vm_flags(uint64_t base_vm_flags, bool read_only) {
    uint64_t flags = base_vm_flags | kVmFlagReadable;
    if (read_only) {
        flags &= ~kVmFlagWriteable;
    } else {
        flags |= kVmFlagWriteable;
    }
    return flags;
}

inline bool classify_host_vm_prot(bool any_missing_read,
                                  bool any_missing_write,
                                  bool &out_read_only,
                                  std::string &out_error) {
    out_read_only = false;
    if (any_missing_read) {
        out_error = "host_import range contains non-readable memory";
        return false;
    }
    out_read_only = any_missing_write;
    return true;
}

inline void flush_write_combined_store_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_sfence();
#endif
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

inline constexpr size_t kAmdDarwinWcMemcpyChunkBytes = 256u * 1024u;

#if defined(__x86_64__) || defined(__amd64__)
inline bool is_amd_x86_64_cpu() {
    static const bool kIsAmd = []() {
        uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ __volatile__("cpuid"
                             : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(0u), "c"(0u));
        /* "AuthenticAMD": EBX="Auth", EDX="enti", ECX="cAMD" */
        return ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u;
    }();
    return kIsAmd;
}

inline bool cpu_has_sse4_1() {
    static const bool kHasSse41 = []() {
        uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ __volatile__("cpuid"
                             : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                             : "a"(1u), "c"(0u));
        return (ecx & (1u << 19)) != 0u;
    }();
    return kHasSse41;
}

inline void wc_bar0_read_sse41_aligned(uint8_t *dst, const uint8_t *src, size_t len16) {
    for (size_t i = 0u; i < len16; i += 16u) {
        __asm__ __volatile__(
            "movntdqa (%1), %%xmm0\n\t"
            "movdqu %%xmm0, (%0)"
            :
            : "r"(dst + i), "r"(src + i)
            : "xmm0", "memory");
    }
}
#endif

/* Split large WC BAR0 writes into 256 KiB chunks so macOS x86_64 libplatform
 * memcpy stays on its fast WC-friendly path on AuthenticAMD CPUs. */
inline void wc_bar0_memcpy_chunked(void *dst, const void *src, size_t len,
                                   size_t chunk_bytes = kAmdDarwinWcMemcpyChunkBytes) {
    if (!dst || !src || len == 0u) return;
    if (chunk_bytes == 0u) chunk_bytes = kAmdDarwinWcMemcpyChunkBytes;
    auto *d = static_cast<uint8_t *>(dst);
    const auto *s = static_cast<const uint8_t *>(src);
    size_t off = 0u;
    while (off < len) {
        const size_t n = std::min(chunk_bytes, len - off);
        std::memcpy(d + off, s + off, n);
        off += n;
    }
}

inline void wc_bar0_memcpy(void *dst, const void *src, size_t len) {
    if (!dst || !src || len == 0u) return;
#if defined(__APPLE__) && (defined(__x86_64__) || defined(__amd64__))
    if (len > kAmdDarwinWcMemcpyChunkBytes && is_amd_x86_64_cpu()) {
        wc_bar0_memcpy_chunked(dst, src, len, kAmdDarwinWcMemcpyChunkBytes);
        return;
    }
#endif
    std::memcpy(dst, src, len);
}

/* Emergency WC BAR0 streaming-read fallback using SSE4.1 MOVNTDQA for 16B-aligned
 * body bytes with plain memcpy head/tail when SDMA readback is unavailable. */
inline void wc_bar0_read_memcpy(void *dst, const void *src, size_t len) {
    if (!dst || !src || len == 0u) return;
#if defined(__x86_64__) || defined(__amd64__)
    if (len >= 64u && cpu_has_sse4_1()) {
        auto *d = static_cast<uint8_t *>(dst);
        const auto *s = static_cast<const uint8_t *>(src);
        const uintptr_t mis = reinterpret_cast<uintptr_t>(s) & 15u;
        const size_t head = mis ? (16u - static_cast<size_t>(mis)) : 0u;
        if (head) std::memcpy(d, s, head);
        const size_t body = (len - head) & ~size_t(15u);
        if (body) {
            __asm__ __volatile__("mfence" ::: "memory");
            wc_bar0_read_sse41_aligned(d + head, s + head, body);
            __asm__ __volatile__("mfence" ::: "memory");
        }
        const size_t tail = len - head - body;
        if (tail) std::memcpy(d + head + body, s + head + body, tail);
        return;
    }
#endif
    std::memcpy(dst, src, len);
}

struct HostImportSpanPlan {
    uint64_t page_base   = 0ull;
    uint64_t page_offset = 0ull;
    uint64_t page_span   = 0ull;
};

inline bool plan_host_import_subpage_span(const void *ptr,
                                          uint64_t length,
                                          uint64_t page_size,
                                          uint64_t max_span_bytes,
                                          HostImportSpanPlan &out_plan,
                                          std::string &out_error) {
    out_plan = {};
    if (!ptr || length == 0ull) {
        out_error = "host_import requires non-null pointer and non-zero length";
        return false;
    }
    if (page_size == 0ull || (page_size & (page_size - 1ull)) != 0ull) {
        out_error = "host_import requires power-of-two page size";
        return false;
    }
    const uint64_t cap = (max_span_bytes > 0ull)
                             ? std::min(max_span_bytes, kMaxHostImportSpanBytes)
                             : kMaxHostImportSpanBytes;
    const uint64_t addr = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ptr));
    if (addr > UINT64_MAX - length) {
        out_error = "host_import pointer + length overflow";
        return false;
    }
    const uint64_t page_mask = page_size - 1ull;
    const uint64_t page_base = addr & ~page_mask;
    const uint64_t page_offset = addr - page_base;
    if (length > UINT64_MAX - page_offset) {
        out_error = "host_import sub-page span overflow";
        return false;
    }
    const uint64_t total_unaligned = page_offset + length;
    if (total_unaligned > UINT64_MAX - page_mask) {
        out_error = "host_import sub-page span alignment overflow";
        return false;
    }
    const uint64_t page_span = (total_unaligned + page_mask) & ~page_mask;
    if (page_span == 0ull || page_span > cap) {
        out_error = "host_import sub-page span exceeds 4 GiB cap";
        return false;
    }
    out_plan.page_base = page_base;
    out_plan.page_offset = page_offset;
    out_plan.page_span = page_span;
    return true;
}

struct HostVmRecurseEntry {
    uint64_t addr = 0ull;
    uint64_t size = 0ull;
    bool readable = false;
    bool writable = false;
    bool is_submap = false;
    bool external_pager = false;
};

using HostVmRecurseStepFn = bool (*)(void *ctx,
                                     uint64_t &in_out_addr,
                                     uint32_t &in_out_depth,
                                     HostVmRecurseEntry &out_entry);

/*
 * Resolve leaf VM region for query_addr across nested Mach VM submaps.
 * Always resets cur = query_addr before every depth++ descent so submap_start
 * never hijacks the next probe iteration.
 */
inline bool resolve_host_vm_leaf_region(uint64_t query_addr,
                                        uint32_t max_depth,
                                        HostVmRecurseStepFn step,
                                        void *ctx,
                                        HostVmRecurseEntry &out_leaf,
                                        std::string &out_error) {
    out_leaf = {};
    if (!step) {
        out_error = "host_import VM probe callback missing";
        return false;
    }
    uint32_t depth = 0u;
    for (uint32_t iter = 0u; iter <= max_depth; ++iter) {
        uint64_t cur = query_addr;
        HostVmRecurseEntry ent{};
        if (!step(ctx, cur, depth, ent) || ent.size == 0ull || ent.addr > query_addr) {
            out_error = "host_import range contains unmapped memory";
            return false;
        }
        if (ent.addr <= UINT64_MAX - ent.size && (ent.addr + ent.size) <= query_addr) {
            out_error = "host_import range contains unmapped memory";
            return false;
        }
        if (!ent.is_submap) {
            out_leaf = ent;
            return true;
        }
        if (depth >= max_depth) {
            out_error = "host_import VM submap recursion depth exceeded";
            return false;
        }
        ++depth;
    }
    out_error = "host_import VM submap recursion did not terminate";
    return false;
}

struct HostVmRangeProps {
    bool any_read_only      = false;
    bool fully_read_only    = false;
    bool all_external_pager = false;
};

inline bool probe_host_vm_range_props(uint64_t start_addr,
                                      uint64_t length,
                                      uint32_t max_depth,
                                      HostVmRecurseStepFn step,
                                      void *ctx,
                                      HostVmRangeProps &out_props,
                                      std::string &out_error) {
    out_props = {};
    if (length == 0ull) {
        out_error = "host_import requires non-zero length";
        return false;
    }
    if (start_addr > UINT64_MAX - length) {
        out_error = "host_import address range overflow";
        return false;
    }
    const uint64_t end = start_addr + length;
    uint64_t cur = start_addr;
    bool any_missing_read = false;
    bool any_missing_write = false;
    bool any_writable = false;
    bool any_non_external_pager = false;
    bool saw_leaf = false;
    while (cur < end) {
        HostVmRecurseEntry leaf{};
        if (!resolve_host_vm_leaf_region(cur, max_depth, step, ctx, leaf, out_error)) {
            return false;
        }
        saw_leaf = true;
        if (!leaf.readable) {
            any_missing_read = true;
        }
        if (!leaf.writable) {
            any_missing_write = true;
        } else {
            any_writable = true;
        }
        if (!leaf.external_pager) {
            any_non_external_pager = true;
        }
        if (leaf.addr > UINT64_MAX - leaf.size) {
            break;
        }
        const uint64_t next = leaf.addr + leaf.size;
        if (next <= cur) {
            out_error = "host_import VM region walk did not advance";
            return false;
        }
        cur = next;
    }
    bool read_only = false;
    if (!classify_host_vm_prot(any_missing_read, any_missing_write, read_only, out_error)) {
        return false;
    }
    out_props.any_read_only = read_only;
    out_props.fully_read_only = saw_leaf && !any_writable;
    out_props.all_external_pager = saw_leaf && !any_non_external_pager;
    return true;
}

inline bool probe_host_vm_range_readonly(uint64_t start_addr,
                                         uint64_t length,
                                         uint32_t max_depth,
                                         HostVmRecurseStepFn step,
                                         void *ctx,
                                         bool &out_read_only,
                                         std::string &out_error) {
    HostVmRangeProps props{};
    if (!probe_host_vm_range_props(start_addr, length, max_depth, step, ctx, props, out_error)) {
        out_read_only = false;
        return false;
    }
    out_read_only = props.any_read_only;
    return true;
}

inline constexpr uint32_t    kKextSelQueryInfo            = 1u;
inline constexpr size_t      kRdna4nInfoV2Bytes           = 224u;
inline constexpr size_t      kRdna4nInfoVramFreeOffset    = 200u;
inline constexpr const char *kRoNoCopyVramEnvVar          = "GARNET_NATIVE_RO_MMAP_VRAM";
inline constexpr uint64_t    kRoNoCopyVramDefaultMinBytes = 1024ull * 1024ull;          /* 1 MiB */
inline constexpr uint64_t    kRoNoCopyVramHeadroomBytes   = 512ull * 1024ull * 1024ull; /* 512 MiB */

inline bool parse_rdna4n_info_vram_free_bytes(const void *info_buf,
                                              size_t info_size,
                                              uint64_t &out_free_bytes) {
    out_free_bytes = 0ull;
    if (!info_buf || info_size < kRdna4nInfoVramFreeOffset + sizeof(uint64_t)) {
        return false;
    }
    uint64_t free_bytes = 0ull;
    std::memcpy(&free_bytes,
                static_cast<const uint8_t *>(info_buf) + kRdna4nInfoVramFreeOffset,
                sizeof(free_bytes));
    out_free_bytes = free_bytes;
    return true;
}

struct RoNoCopyVramPlanInput {
    bool        is_window_server = false;
    bool        is_read_only     = false;
    bool        external_pager   = false;
    bool        is_full_bar      = false;
    uint64_t    length_bytes     = 0ull;
    uint64_t    free_vram_bytes  = 0ull;
    uint64_t    min_bytes        = kRoNoCopyVramDefaultMinBytes;
    uint64_t    headroom_bytes   = kRoNoCopyVramHeadroomBytes;
    const char *env_override     = nullptr;
};

/* Decide whether a verified file-backed (external_pager) read-only mmap
 * newBufferWithBytesNoCopy: range should be promoted to a Full-BAR VRAM copy
 * (keeping _noCopyUserPtr for CPU reads) instead of zero-copy GTT host_import.
 * Excludes cross-process shm (external_pager == false). Default-ON;
 * GARNET_NATIVE_RO_MMAP_VRAM=0 disables. */
inline bool plan_ro_nocopy_vram_promotion(const RoNoCopyVramPlanInput &in) {
    if (in.env_override && in.env_override[0] == '0' && in.env_override[1] == '\0') {
        return false;
    }
    if (in.is_window_server || !in.is_read_only || !in.external_pager || !in.is_full_bar) {
        return false;
    }
    if (in.length_bytes == 0ull || in.length_bytes < in.min_bytes) {
        return false;
    }
    if (in.free_vram_bytes <= in.headroom_bytes) {
        return false;
    }
    return in.length_bytes <= (in.free_vram_bytes - in.headroom_bytes);
}

/* GFX12 linear SQ_IMG_RSRC shifts base_va by 8 bits (truncating [7:0]) and takes any row pitch
 * that is a multiple of 128 bytes. Everything else needs a 4 KiB-aligned shadow repitch, for
 * non-texel-buffer 2D buffer-backed textures. */
inline constexpr uint64_t kLinearPitchAlignBytes = 128ull;
inline bool buffer_texture_needs_shadow_repitch(bool is_texel_buffer,
                                                uint64_t base_gpu_va,
                                                uint64_t offset,
                                                uint64_t bytes_per_row) {
    if (is_texel_buffer) {
        return false;
    }
    if ((bytes_per_row % kLinearPitchAlignBytes) != 0ull) {
        return true;
    }
    if (base_gpu_va > UINT64_MAX - offset) {
        return true;
    }
    return ((base_gpu_va + offset) & (kLinearAlignBytes - 1ull)) != 0ull;
}

inline bool compute_radeon_has_gfx12_dcc(bool is_gfx12,
                                         uint32_t drm_minor,
                                         bool supports_dcc_write_compress_disable) {
    return is_gfx12 && (supports_dcc_write_compress_disable || drm_minor >= 60u);
}

/* The kernel maps a buffer with 2 MiB pages only when its GPU address starts on a 2 MiB
 * boundary; anything else gets 4 KiB pages and many more TLB misses. Same rule as RADV's
 * radv_amdgpu_get_optimal_vm_alignment(), capped at the 2 MiB PTE fragment. */
inline constexpr uint64_t kGpuVaHugePageBytes = 2ull * 1024ull * 1024ull;
[[nodiscard]] constexpr uint64_t preferred_gpu_va_alignment(uint64_t size_bytes, uint64_t alignment) noexcept {
    uint64_t preferred = 4096ull;
    while (preferred < kGpuVaHugePageBytes && preferred * 2ull <= size_bytes)
        preferred *= 2ull;
    return alignment > preferred ? alignment : preferred;
}

struct PrivateTextureDccPlan {
    bool     allow_dcc  = false;
    bool     downgraded = false;
    uint64_t alloc_size = 0ull;
    uint64_t alignment  = 0ull;
};

/*
 * Plan Private texture backing allocation so CB, SQ_IMG_RSRC (T#), and GPUVM PTE.DCC
 * agree strictly: enable AMDGPU_GEM_CREATE_GFX12_DCC (>= 256 KiB alignment/size,
 * <= 128 MiB) only for standalone non-linear Private VRAM textures when supported;
 * downgrade cleanly and clear gfx12_dcc_enabled for mixed MTLHeap or unsupported paths.
 */
inline PrivateTextureDccPlan plan_private_texture_dcc_alloc(bool is_private,
                                                            bool is_linear,
                                                            bool layout_requests_dcc,
                                                            bool device_has_gfx12_dcc,
                                                            bool heap_suballocated,
                                                            uint64_t raw_size_bytes,
                                                            uint64_t base_align) {
    PrivateTextureDccPlan plan{};
    const uint64_t safe_base_align =
        (base_align >= kPageBytes && (base_align & (base_align - 1ull)) == 0ull)
            ? base_align
            : kPageBytes;
    const uint64_t page_size_floor = (raw_size_bytes > kPageBytes) ? raw_size_bytes : kPageBytes;
    const uint64_t default_size =
        (page_size_floor <= UINT64_MAX - (kPageBytes - 1ull))
            ? ((page_size_floor + (kPageBytes - 1ull)) & ~(kPageBytes - 1ull))
            : 0ull;
    plan.alloc_size = default_size;
    plan.alignment = safe_base_align;

    if (heap_suballocated || !is_private || is_linear || !layout_requests_dcc) {
        plan.allow_dcc = false;
        plan.downgraded = layout_requests_dcc;
        return plan;
    }
    if (!device_has_gfx12_dcc || raw_size_bytes == 0ull) {
        plan.allow_dcc = false;
        plan.downgraded = true;
        return plan;
    }
    const uint64_t eff_align = std::max(safe_base_align, kDccMinAlignBytes);
    if (eff_align > kMaxPrivateBoAlignBytes ||
        page_size_floor > UINT64_MAX - (kDccMinAlignBytes - 1ull)) {
        plan.allow_dcc = false;
        plan.downgraded = true;
        return plan;
    }
    const uint64_t dcc_size = (page_size_floor + (kDccMinAlignBytes - 1ull)) & ~(kDccMinAlignBytes - 1ull);
    if (dcc_size == 0ull || dcc_size > kDccMaxBoBytes) {
        plan.allow_dcc = false;
        plan.downgraded = true;
        return plan;
    }
    plan.allow_dcc = true;
    plan.downgraded = false;
    plan.alloc_size = dcc_size;
    plan.alignment = eff_align;
    return plan;
}

enum class BarClass : uint8_t {
    Unknown  = 0,
    SmallBar = 1, /* Visible VRAM < 90% of total VRAM (e.g. 256 MiB BAR0) */
    FullBar  = 2, /* Visible VRAM >= 90% of total VRAM (Resizable BAR) */
};

enum class MemDomain : uint8_t {
    None = 0,
    Vram = 1,
    Gtt  = 2,
};

enum class StorageMode : uint8_t {
    Shared     = 0, /* MTLStorageModeShared */
    Managed    = 1, /* MTLStorageModeManaged */
    Private    = 2, /* MTLStorageModePrivate */
    Memoryless = 3, /* MTLStorageModeMemoryless */
};

enum class CpuCacheMode : uint8_t {
    DefaultCache  = 0, /* MTLCPUCacheModeDefaultCache */
    WriteCombined = 1, /* MTLCPUCacheModeWriteCombined */
};

enum class HeapType : uint8_t {
    Automatic = 0, /* MTLHeapTypeAutomatic */
    Placement = 1, /* MTLHeapTypePlacement */
};

inline constexpr const char *kSharedReadbackGttEnvVar   = "GARNET_SHARED_READBACK_GTT";
inline constexpr uint64_t    kSharedReadbackGttMinBytes = 64ull * 1024ull; /* 64 KiB */

struct SharedReadbackGttPlanInput {
    bool        is_window_server   = false;
    StorageMode storage_mode       = StorageMode::Shared;
    bool        bo_is_vram         = false;
    uint64_t    length_bytes       = 0ull;
    const char *env_override       = nullptr;
    bool        contents_exposed   = false;
    bool        gpu_va_bound       = false;
    bool        is_bda_pinned      = false;
    bool        is_heap_backed     = false;
    bool        is_nocopy          = false;
    bool        is_write_combined  = false;
    bool        has_cpu_init_bytes = false;
    bool        src_is_non_shared  = false;
    uint64_t    dst_offset         = 0ull;
    uint64_t    copy_size          = 0ull;
};

/* Decide whether a Shared VRAM buffer (>= 64 KiB) proven to be a blit readback
 * destination from Private/Managed/Texture may safely migrate to HOST_CACHED GTT
 * before its CPU pointer or GPU VA has ever been exposed.
 * Default-ON for non-WindowServer processes; GARNET_SHARED_READBACK_GTT=0 disables. */
inline bool plan_shared_readback_gtt_migration(const SharedReadbackGttPlanInput &in) {
    if (in.env_override && in.env_override[0] == '0' && in.env_override[1] == '\0')
        return false;
    if (in.is_window_server || in.storage_mode != StorageMode::Shared || !in.bo_is_vram)
        return false;
    if (in.length_bytes < kSharedReadbackGttMinBytes || in.copy_size == 0ull)
        return false;
    if (in.dst_offset > in.length_bytes || in.copy_size > in.length_bytes - in.dst_offset)
        return false;
    if (in.contents_exposed || in.gpu_va_bound || in.is_bda_pinned ||
        in.is_heap_backed || in.is_nocopy || in.is_write_combined)
        return false;
    if (!in.src_is_non_shared)
        return false;
    if (in.has_cpu_init_bytes && !(in.dst_offset == 0ull && in.copy_size == in.length_bytes))
        return false;
    return true;
}

inline constexpr uint64_t kSharedContentsMoveMaxBytes = 256ull << 20;

struct SharedContentsMoveInput {
    bool        is_window_server  = false;
    StorageMode storage_mode      = StorageMode::Shared;
    bool        bo_is_vram        = false;
    uint64_t    length_bytes      = 0ull;
    const char *env_override      = nullptr;
    bool        contents_exposed  = false;
    bool        gpu_written       = false;
    bool        is_heap_backed    = false;
    bool        is_nocopy         = false;
    bool        is_write_combined = false;
    bool        gpu_busy          = false;
};

/* A program that takes the CPU pointer of a Shared buffer only after a shader wrote it is about to
 * read the results, and CPU reads of VRAM run at about 18 MB/s. */
inline bool plan_shared_contents_move(const SharedContentsMoveInput &in) {
    if (in.env_override && in.env_override[0] == '0' && in.env_override[1] == '\0') return false;
    return !in.is_window_server && in.storage_mode == StorageMode::Shared && in.bo_is_vram &&
           in.length_bytes >= kSharedReadbackGttMinBytes && in.length_bytes <= kSharedContentsMoveMaxBytes &&
           in.gpu_written && !in.contents_exposed && !in.is_heap_backed && !in.is_nocopy &&
           !in.is_write_combined && !in.gpu_busy;
}

struct BarClassification {
    BarClass bar_class       = BarClass::Unknown;
    uint64_t vram_size_kb    = 0;
    uint64_t vram_vis_size_kb = 0;
    uint32_t visible_pct     = 0;
};

struct PlacementDecision {
    bool      valid       = false;
    MemDomain domain      = MemDomain::None;
    bool      cpu_mapped  = false;
    bool      executable  = false;
    uint64_t  vm_flags    = 0;
};

/*
 * Seatbelt-free Full-BAR vs Small-BAR classification directly from Garnet.kext
 * ac_gpu_info metrics (never queries IORegistry iokit-get-properties).
 */
BarClassification classify_bar_from_kb(uint64_t vram_size_kb, uint64_t vram_vis_size_kb);
BarClassification classify_bar_from_radeon_info(const struct radeon_info *info);

/*
 * Adaptive Metal storage-mode placement policy:
 * - Private: VRAM (non-CPU-mapped) on both Full-BAR and Small-BAR.
 * - Shared / Managed: GTT on Small-BAR (avoids 256 MiB BAR0 exhaustion),
 *   CPU-visible VRAM on Full-BAR.
 * - Memoryless: invalid for backing BO allocation.
 */
PlacementDecision choose_memory_placement(BarClass bar_class,
                                          StorageMode storage_mode,
                                          CpuCacheMode cpu_cache_mode,
                                          bool executable = false);

/* Canonical 48-bit GPU virtual address check (bits [63:47] identical). */
inline bool is_canonical_gpu_va(uint64_t va) {
    const uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

inline bool is_power_of_two(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

inline uint64_t align_up_u64(uint64_t v, uint64_t a) {
    if (!is_power_of_two(a))
        return 0ull;
    if (v > UINT64_MAX - (a - 1ull))
        return 0ull;
    return (v + a - 1ull) & ~(a - 1ull);
}

/* Native BO + GPU VA binding handle. */
struct NativeBo {
    uint64_t  gpu_va      = 0;
    uint64_t  size        = 0;
    void     *cpu         = nullptr;
    uint32_t  kms_handle  = 0;
    void     *bo_opaque   = nullptr;
    void     *va_opaque   = nullptr;
    MemDomain domain      = MemDomain::None;
    uint64_t  vm_flags    = 0;
    uint64_t  owner_id    = 0;
    uint64_t  phys_align  = 0; /* only kept for DCC memory */
    bool      cpu_mapped    = false;
    bool      zeroed        = false;
    bool      has_gfx12_dcc = false;
    uint64_t  zero_seq      = 0; /* a GPU clear that writes this BO; 0 when none is running */
};

/*
 * Pluggable low-level BO/VA/zeroing transport:
 * - Production macOS uses Mesa ac_darwin_* (Garnet.kext) via make_darwin_mem_backend().
 * - Offline Linux tests supply a deterministic host-memory mock backend.
 */
struct NativeMemBackendOps {
    bool (*alloc_bo)(void *ctx,
                     uint64_t size_bytes,
                     uint64_t alignment,
                     MemDomain domain,
                     uint64_t vm_flags,
                     bool cpu_map,
                     NativeBo *out_bo,
                     std::string *out_error) = nullptr;
    void (*free_bo)(void *ctx, NativeBo *bo) = nullptr;
    /* Zero the entire BO contents (CPU memset for mapped BOs or GPU SDMA/compute clear). */
    bool (*zero_bo)(void *ctx, NativeBo *bo) = nullptr;
    /* Optional: clear BOs without a CPU mapping on the GPU and return at once. zero_done() tells
     * whether the clear with that number has finished; with wait it waits for it first. */
    bool (*zero_bos_async)(void *ctx, const std::vector<NativeBo> &bos, uint64_t *out_seq) = nullptr;
    bool (*zero_done)(void *ctx, uint64_t seq, bool wait) = nullptr;
    void *ctx = nullptr;
};

#ifdef HAVE_AMDGPU_DARWIN
/* kVmFlag* as AMDGPU_VM_*. The bit positions differ: kVmFlagExecutable has the value of
 * AMDGPU_VM_PAGE_WRITEABLE. */
uint64_t to_amdgpu_vm_flags(uint64_t vm_flags);
/* Build backend ops backed by an open Mesa ac_drm_device handle (borrowed, not owned). */
NativeMemBackendOps make_darwin_mem_backend(void *ac_drm_device_ptr);
#endif

struct RecyclePoolStats {
    uint64_t vram_cached_bytes  = 0;
    uint64_t gtt_cached_bytes   = 0;
    uint64_t vram_cap_bytes     = 0;
    uint64_t gtt_cap_bytes      = 0;
    uint64_t total_acquires     = 0;
    uint64_t same_owner_hits    = 0;
    uint64_t cross_client_hits  = 0;
    uint64_t cross_client_zeroes = 0;
    uint64_t zero_fail_evicts   = 0;
    uint64_t cap_evictions      = 0;
    uint64_t idle_evictions      = 0;
    uint64_t direct_frees       = 0;
    uint64_t async_zeroes       = 0;
};

/*
 * Size-bucketed VRAM & GTT BO recycle pool:
 * - Strictly tracks owner_id per recycled BO and zeroes recycled VRAM
 *   allocations before any cross-client reuse (failing closed by destroying
 *   the BO if zeroing cannot be guaranteed).
 * - Enforces a separate per-process 128 MiB GTT recycle cap independent of
 *   the VRAM recycle cap.
 */
class PureVramRecyclePool {
public:
    PureVramRecyclePool(NativeMemBackendOps ops,
                        uint64_t vram_cap_bytes = kDefaultVramRecycleCap,
                        uint64_t gtt_cap_bytes = kDefaultGttRecycleCap,
                        uint64_t idle_reap_ns = kRecycleIdleReapNs);
    ~PureVramRecyclePool();

    PureVramRecyclePool(const PureVramRecyclePool &) = delete;
    PureVramRecyclePool &operator=(const PureVramRecyclePool &) = delete;

    /* Bucket size calculation: rounds up to power-of-two >= 4 KiB. */
    static uint64_t bucket_size_for(uint64_t req_bytes);
    static uint32_t bucket_index_for(uint64_t bucket_bytes);

    /*
     * Acquire a BO of at least size_bytes matching domain, vm_flags, and cpu_map.
     * Reuses a bucketed BO when available; zeroes before returning across different
     * owner_id values or when require_zeroed is true. With zero_bos_async it never waits for
     * that clear: it starts one for the dirty BOs of the bucket and takes a clean or a new BO.
     */
    bool acquire(uint64_t size_bytes,
                 uint64_t alignment,
                 MemDomain domain,
                 uint64_t vm_flags,
                 bool cpu_map,
                 uint64_t owner_id,
                 bool require_zeroed,
                 NativeBo &out_bo,
                 bool *out_reused,
                 std::string &out_error);

    /*
     * Return a BO to the recycle pool (marks zeroed=false because client may
     * have written data). Directly frees if oversized or domain cap cannot fit it.
     */
    void recycle(NativeBo &bo);

    /*
     * Keep compressed (DCC) textures for reuse too. Only for a process whose clients draw or
     * clear a new texture before they sample it: the memory comes back with its old contents.
     */
    void set_recycle_dcc(bool enable) { recycle_dcc_ = enable; }
    bool recycles_dcc() const { return recycle_dcc_; }
    /* Layers that change size a little from frame to frame share a size class (at most 1/8 larger). */
    static uint64_t dcc_class_size(uint64_t size_bytes);
    /* A cached DCC BO of this alignment, mapping and owner that holds size_bytes (at most 1/3 larger), or false. */
    bool reuse_dcc(uint64_t size_bytes, uint64_t alignment, uint64_t vm_flags, uint64_t owner_id,
                   NativeBo &out_bo);

    /* Evict and free all cached blocks (e.g. on OOM, device teardown, or system sleep). */
    void flush_all();
    void flush_domain(MemDomain domain);

    RecyclePoolStats stats() const;

private:
    static constexpr uint32_t kMinBucketShift = 12u; /* 4 KiB */
    static constexpr uint32_t kMaxBucketShift = 28u; /* 256 MiB */
    static constexpr uint32_t kNumBuckets     = (kMaxBucketShift - kMinBucketShift) + 1u;

    struct Entry {
        NativeBo bo;
        uint64_t lru_seq = 0;
        uint64_t idle_since_ns = 0;
    };

    void reap_idle_locked(uint64_t now_ns, std::vector<NativeBo> &out_victims);
    void evict_oldest_locked(MemDomain domain,
                             uint64_t target_free_bytes,
                             std::vector<NativeBo> &out_victims);
    void destroy_bo(NativeBo &bo);
    /* Notes which GPU clears of a bucket finished and starts one for its dirty BOs. */
    void zero_bucket_async(std::deque<Entry> &q);

    NativeMemBackendOps ops_;
    uint64_t vram_cap_bytes_ = kDefaultVramRecycleCap;
    uint64_t gtt_cap_bytes_  = kDefaultGttRecycleCap;
    uint64_t idle_reap_ns_   = kRecycleIdleReapNs;
    bool recycle_dcc_        = false; /* set once, before the first use */

    mutable std::mutex mu_;
    std::deque<Entry> vram_buckets_[kNumBuckets];
    std::deque<Entry> gtt_buckets_[kNumBuckets];
    uint64_t vram_cached_bytes_ = 0;
    uint64_t gtt_cached_bytes_  = 0;
    uint64_t lru_seq_           = 0;
    RecyclePoolStats stats_     = {};
};

/*
 * Executable VRAM shader code heap with 256-byte ISA alignment and
 * 64-byte GFX12 s_code_end (0xBF9F0000) prefetch guard tail. Grows in chunks: one
 * program can need any amount of code (all kernels of Cycles take over 60 MiB).
 */
class NativeCodeHeap {
public:
    NativeCodeHeap() = default;
    ~NativeCodeHeap();

    NativeCodeHeap(const NativeCodeHeap &) = delete;
    NativeCodeHeap &operator=(const NativeCodeHeap &) = delete;

    bool init(NativeMemBackendOps ops, uint64_t capacity_bytes, std::string &out_error);
    void shutdown();

    bool upload_isa(const uint32_t *code_words,
                    size_t word_count,
                    uint64_t &out_code_va,
                    std::string &out_error);

    bool is_initialized() const { return !chunks_.empty(); }
    size_t chunk_count() const { return chunks_.size(); }
    uint64_t capacity_bytes() const {
        uint64_t total = 0ull;
        for (const Chunk &c : chunks_) total += c.bo.size;
        return total;
    }
    const uint8_t *last_chunk_end() const {
        return chunks_.empty() ? nullptr : static_cast<const uint8_t *>(chunks_.back().bo.cpu) + chunks_.back().bo.size;
    }
    uint64_t vm_flags() const { return chunks_.empty() ? 0ull : chunks_.front().bo.vm_flags; }
    MemDomain domain() const { return chunks_.empty() ? MemDomain::None : chunks_.front().bo.domain; }

private:
    struct Chunk {
        NativeBo bo     = {};
        uint64_t cursor = 0;
    };
    bool add_chunk_locked(uint64_t bytes, std::string &out_error);

    NativeMemBackendOps ops_ = {};
    std::vector<Chunk> chunks_;
    /* Digest of the code to its address. Code is never freed: indirect command buffers and ray tracing
     * tables keep addresses. A program that makes the same pipeline again and again gets the same copy. */
    std::map<Sha256Digest, uint64_t> uploaded_;
    mutable std::mutex mu_;
};

struct HeapSuballoc {
    uint64_t alloc_id  = 0;
    uint64_t offset    = 0;
    uint64_t size      = 0;
    uint64_t req_size  = 0;
    uint64_t alignment = 0;
    uint64_t gpu_va    = 0;
    void    *cpu       = nullptr;
    bool     aliasable = false;
    bool     reused    = false;
};

/*
 * MTLHeap sub-allocator over a single native BO:
 * - Free-list first-fit allocation with coalescing and power-of-two offset alignment
 *   (256B linear, 64 KiB tiled SW_64KB_2D, or stricter caller alignment).
 * - Explicit resource aliasing (make_aliasable): releases backing interval for reuse
 *   by subsequent sub-allocations while preserving handle identity until free().
 * - Optional useHeap deferral gate so aliased spans are never recycled while in-flight.
 */
class NativeHeap {
public:
    NativeHeap() = default;
    ~NativeHeap() = default;

    bool init(const NativeBo &backing_bo, HeapType heap_type, StorageMode storage_mode);
    void reset();

    bool suballocate(uint64_t req_size,
                     uint64_t alignment,
                     HeapSuballoc &out_alloc);

    bool suballocate_linear(uint64_t req_size, HeapSuballoc &out_alloc) {
        return suballocate(req_size, kLinearAlignBytes, out_alloc);
    }

    bool suballocate_tiled_64k(uint64_t req_size, HeapSuballoc &out_alloc) {
        return suballocate(req_size, kTiled64KAlignBytes, out_alloc);
    }

    /* Placement sub-allocation at an explicit offset (MTLHeapTypePlacement). */
    bool suballocate_at(uint64_t offset,
                        uint64_t req_size,
                        uint64_t alignment,
                        HeapSuballoc &out_alloc);

    /*
     * Mark a live allocation aliasable (MTLResource.makeAliasable).
     * When no useHeap gate is active, its interval is returned to the free list
     * immediately so subsequent allocations may alias the same heap bytes.
     * Idempotent on already-aliasable allocations.
     */
    bool make_aliasable(uint64_t alloc_id);
    bool is_aliasable(uint64_t alloc_id) const;

    /* Release a live or aliasable allocation handle. */
    bool free_suballoc(uint64_t alloc_id);

    /* Optional in-flight useHeap / useResidencySet alias deferral gate. */
    void begin_use_heap();
    void end_use_heap();

    uint64_t size() const { return backing_bo_.size; }
    uint64_t base_va() const { return backing_bo_.gpu_va; }
    uint64_t current_allocated_size() const;
    uint64_t max_available_size(uint64_t alignment) const;
    HeapType heap_type() const { return heap_type_; }
    StorageMode storage_mode() const { return storage_mode_; }
    bool is_initialized() const { return initialized_; }

private:
    struct FreeRange {
        uint64_t offset = 0;
        uint64_t size   = 0;
    };

    struct HandleRecord {
        uint64_t offset           = 0;
        uint64_t size             = 0;
        uint64_t req_size         = 0;
        uint64_t alignment        = 0;
        bool     aliasable        = false;
        bool     interval_active  = true; /* False once returned to free_list_ */
        bool     deferred_release = false;
    };

    void return_interval_locked(uint64_t offset, uint64_t size);
    void flush_deferred_locked();

    mutable std::mutex mu_;
    bool initialized_          = false;
    NativeBo backing_bo_       = {};
    HeapType heap_type_        = HeapType::Automatic;
    StorageMode storage_mode_  = StorageMode::Private;
    uint64_t next_id_          = 1;
    uint64_t used_bytes_       = 0;
    uint64_t high_water_       = 0;
    uint32_t use_heap_depth_   = 0;
    std::vector<FreeRange> free_list_;
    std::unordered_map<uint64_t, HandleRecord> handles_;
};

/*
 * Top-level pure-native memory manager owning:
 * - Seatbelt-free BAR classification
 * - Global zero-page BO (never 0x0 BDA for unbound slots)
 * - Executable VRAM code heap
 * - PureVramRecyclePool (VRAM + 128 MiB GTT cap)
 */
class NativeMemoryManager {
public:
    NativeMemoryManager() = default;
    ~NativeMemoryManager();

    NativeMemoryManager(const NativeMemoryManager &) = delete;
    NativeMemoryManager &operator=(const NativeMemoryManager &) = delete;

    bool init(NativeMemBackendOps ops,
              const BarClassification &bar_info,
              uint64_t code_heap_bytes,
              uint64_t vram_recycle_cap,
              uint64_t gtt_recycle_cap,
              std::string &out_error);
    void shutdown();

    bool is_initialized() const { return initialized_; }
    const BarClassification &bar_info() const { return bar_info_; }
    const NativeBo &zero_page_bo() const { return zero_page_bo_; }
    uint64_t zero_page_va() const { return zero_page_bo_.gpu_va; }
    NativeCodeHeap &code_heap() { return code_heap_; }
    const NativeCodeHeap &code_heap() const { return code_heap_; }
    PureVramRecyclePool *recycle_pool() { return pool_; }
    const PureVramRecyclePool *recycle_pool() const { return pool_; }

    /* Allocate a resource BO following Small-BAR / Full-BAR adaptive storage policy. */
    bool alloc_resource(uint64_t size_bytes,
                        uint64_t alignment,
                        StorageMode storage_mode,
                        CpuCacheMode cpu_cache_mode,
                        uint64_t owner_id,
                        bool require_zeroed,
                        NativeBo &out_bo,
                        bool *out_reused,
                        std::string &out_error);

    void free_resource(NativeBo &bo);

private:
    bool initialized_           = false;
    NativeMemBackendOps ops_    = {};
    BarClassification bar_info_ = {};
    NativeBo zero_page_bo_      = {};
    NativeCodeHeap code_heap_;
    PureVramRecyclePool *pool_  = nullptr;
};

/* ---- MTLPurgeableState lifecycle state machine ---- */

enum class NativePurgeableState : uint32_t {
    KeepCurrent = 1u,
    NonVolatile = 2u,
    Volatile    = 3u,
    Empty       = 4u,
};

struct NativePurgeableTracker {
    NativePurgeableState state = NativePurgeableState::NonVolatile;

    /* Metal setPurgeableState: contract:
     * - Returns the previous state.
     * - KeepCurrent (1) queries without modifying state and is never stored.
     * - NonVolatile (2) <-> Volatile (3) -> Empty (4). NonVolatile leaves Empty: its return value tells
     *   the caller once that the contents are gone. Volatile does not, or that answer would be lost.
     * - Any invalid enum value fails closed (leaves state unchanged, returns current). */
    NativePurgeableState set_state(uint32_t requested_raw) {
        const NativePurgeableState prev = state;
        if (requested_raw == static_cast<uint32_t>(NativePurgeableState::KeepCurrent)) {
            return prev;
        }
        if (requested_raw != static_cast<uint32_t>(NativePurgeableState::NonVolatile) &&
            requested_raw != static_cast<uint32_t>(NativePurgeableState::Volatile) &&
            requested_raw != static_cast<uint32_t>(NativePurgeableState::Empty)) {
            return prev;
        }
        if (state == NativePurgeableState::Empty &&
            requested_raw == static_cast<uint32_t>(NativePurgeableState::Volatile)) {
            return prev;
        }
        state = static_cast<NativePurgeableState>(requested_raw);
        return prev;
    }
};

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_MEM_H */
