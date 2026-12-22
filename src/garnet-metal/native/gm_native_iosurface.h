/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_iosurface.h - Pure-native GFX12 IOSurface import and scanout
 * layout planner over Mesa ac_surface / libaddrlib and gm_native_surface:
 * - Exact DCN 4.01 DML (bpp, swizzle_mode, dcc) contract for ioaccel_vram
 *   zero-copy scanout (BGRA8, RGBA8, RGB10A2, RGBA16F HDR10 'RGhA'), linear
 *   fallback, and planar NV12 / P010 YCbCr plane descriptors.
 * - Permanent Issue #21 and WindowServer invariants:
 *   * host_import + GM_SHARED_VRAM_GTT_ONLY staging policy (never spilling
 *     readback staging into slow WC BAR0 VRAM) and MOVNTDQA streaming readback.
 *   * Strict ioaccel_vram cross-usage UNSUPPORTED negative-cache isolation.
 *   * WindowServer commitAndHold deferral/flush policy and bounded 1 ms timer.
 *   * Independent fail-closed GARNET_AIR_ACO_WS WindowServer opt-in gate
 *     (UNTESTED / RELEASE-BLOCKING until extended WindowServer soak passes).
 * - Pure-native GarnetGLDrawable and garnet_glir_bridge handoff descriptors
 *   for Apple OpenGL (CGLTexImageIOSurface2D) without Vulkan or RADV.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_IOSURFACE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_IOSURFACE_H

#include "gm_native_mem.h"
#include "gm_native_surface.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native {

/* ---- Canonical IOSurface FourCCs (big-endian OSType numeric values) ---- */
inline constexpr uint32_t kIosFourccBGRA     = 0x42475241u; /* 'BGRA' */
inline constexpr uint32_t kIosFourccRGBA     = 0x52474241u; /* 'RGBA' */
inline constexpr uint32_t kIosFourccL10R     = 0x6C313072u; /* 'l10r' (BGR10A2) */
inline constexpr uint32_t kIosFourccW30R     = 0x77333072u; /* 'w30r' (PQ 10-bit) */
inline constexpr uint32_t kIosFourccAB30     = 0x41423330u; /* 'AB30' (RGB10A2) */
inline constexpr uint32_t kIosFourccRGhA     = 0x52476841u; /* 'RGhA' (RGBA16F HDR10) */
inline constexpr uint32_t kIosFourccNV12_420v = 0x34323076u; /* '420v' (NV12 video range) */
inline constexpr uint32_t kIosFourccNV12_420f = 0x34323066u; /* '420f' (NV12 full range) */
inline constexpr uint32_t kIosFourccP010_x420 = 0x78343230u; /* 'x420' (P010 video range) */
inline constexpr uint32_t kIosFourccP010_xf20 = 0x78663230u; /* 'xf20' (P010 full range) */

/* ---- Metal MTLTextureUsage bit flags ---- */
inline constexpr uint32_t kMtlTexUsageUnknown         = 0x00u;
inline constexpr uint32_t kMtlTexUsageShaderRead      = 0x01u;
inline constexpr uint32_t kMtlTexUsageShaderWrite     = 0x02u;
inline constexpr uint32_t kMtlTexUsageRenderTarget    = 0x04u;
inline constexpr uint32_t kMtlTexUsagePixelFormatView = 0x10u;

/* ---- DCN 4.01 HUBP / CNVC pixel format codes (matching native_disp_pure.h) ---- */
inline constexpr uint32_t kDcnFmtUnsupported     = 0u;
inline constexpr uint32_t kDcnFmtArgb8888        = 8u;
inline constexpr uint32_t kDcnFmtArgb2101010     = 10u;
inline constexpr uint32_t kDcnFmtArgb16161616F   = 24u;
inline constexpr uint32_t kDcnFmtAbgr16161616F   = 25u;

/* ---- DCN 4.01 / GFX12 scanout alignment & DML slot constants ---- */
inline constexpr uint32_t kIosLinearPreflightAlign  = 16u;    /* iosurfaceTextureAlignmentBytes */
inline constexpr uint32_t kDcnLinearPitchAlignBytes = 256u;
inline constexpr uint32_t kDcnTiled64kAlignBytes    = 65536u;
inline constexpr uint32_t kDcnDmlSlotCount          = 6u;
inline constexpr uint32_t kDcnMaxScanoutDim         = 8192u;
inline constexpr uint32_t kDcnMaxScanoutPitchPx     = 16384u;

/* ---- Kernel ioaccel_vram ABI status/flag masks (matching GarnetNativeABI.h) ---- */
inline constexpr uint32_t kIoAccelImportAllowTiled64k2d = (1u << 2);
inline constexpr uint32_t kIoAccelImportAllowDcc64k2d   = (1u << 3);
inline constexpr uint32_t kIoAccelImportAllowDcc128B    = (1u << 4);

inline constexpr uint32_t kIoAccelStatusCodeMask        = 0x0000FFFFu;
inline constexpr uint32_t kIoAccelStatusSwizzleShift    = 16u;
inline constexpr uint32_t kIoAccelStatusSwizzleMask     = 0x7u;
inline constexpr uint32_t kIoAccelStatusDccBit          = (1u << 19);
inline constexpr uint32_t kIoAccelStatusDccMaxBlkShift  = 20u;
inline constexpr uint32_t kIoAccelStatusDccMaxBlkMask   = 0x3u;
inline constexpr uint32_t kIoAccelStatusPageonDoneBit   = (1u << 22);

enum class DccMaxBlock : uint8_t {
    Block64B  = 0u,
    Block128B = 1u,
    Block256B = 2u,
};

/* ---- DCN 4.01 DML (bpp, swizzle_mode, dcc) contract ---- */

/*
 * 6 DML surface cache slots per display (byte-exact with rdna4dcn::pipe_dml_surface_slot):
 *   [0] = 4-BPP SW_LINEAR,  [1] = 4-BPP SW_64KB_2D, [2] = 4-BPP SW_64KB_2D + Inline DCC
 *   [3] = 8-BPP SW_LINEAR,  [4] = 8-BPP SW_64KB_2D, [5] = 8-BPP SW_64KB_2D + Inline DCC
 */
constexpr uint32_t dcn_dml_surface_slot(uint8_t bpp, uint8_t swizzle_mode, bool dcc) {
    const uint32_t bpp_off = (bpp == 8u) ? 3u : 0u;
    if (swizzle_mode != kAddr3_64KB_2D)
        return bpp_off;
    return bpp_off + (dcc ? 2u : 1u);
}

constexpr uint8_t dcn_dml_slot_bit(uint8_t bpp, uint8_t swizzle_mode, bool dcc) {
    return static_cast<uint8_t>(1u << dcn_dml_surface_slot(bpp, swizzle_mode, dcc));
}

struct DcnPipeFormatSpec {
    uint32_t    fourcc           = 0u;
    PixelFormat default_mtl_fmt  = PixelFormat::Invalid;
    uint32_t    hubp_fmt         = kDcnFmtUnsupported;
    uint32_t    cnvc_fmt         = kDcnFmtUnsupported;
    uint8_t     bpe              = 0u;
    bool        swap_rb          = false;
    bool        is_fp16          = false;
    bool        is_pq_encoded    = false;
    bool        scanout_eligible = false;
};

/*
 * Resolve IOSurface FourCC + BPE to the exact DCN 4.01 HUBP/CNVC scanout format.
 * 'RGhA' (RGBA16F HDR10) always pairs HUBP=24 + CNVC=25 + HUBPRET R/B swap.
 */
DcnPipeFormatSpec resolve_dcn_scanout_format(uint32_t fourcc, uint32_t bpe);

/* True when the FourCC identifies a 2-plane 4:2:0 YCbCr IOSurface (NV12 or P010). */
bool is_planar_ycbcr_fourcc(uint32_t fourcc);

/* GFX12 SW_64KB_2D tile pitch/height alignment in pixels (matching Mesa ac_surface.c). */
bool gfx12_64k_2d_tile_align(uint32_t bpe, uint32_t *out_w_align, uint32_t *out_h_align);

/* Exact GFX12 SW_64KB_2D pitched layout (pitch bytes, aligned height, min BO bytes). */
bool gfx12_64k_2d_layout(uint32_t width,
                         uint32_t height,
                         uint32_t bpe,
                         uint32_t *out_pitch_bytes,
                         uint32_t *out_aligned_height,
                         uint64_t *out_min_bytes);

struct DcnDmlContract {
    bool        valid            = false;
    uint8_t     bpp              = 0u; /* 4 or 8 */
    uint8_t     swizzle_mode     = kAddr3Linear;
    bool        dcc_enabled      = false;
    DccMaxBlock dcc_max_block    = DccMaxBlock::Block256B;
    uint32_t    dml_slot         = 0u;
    uint8_t     dml_slot_bit     = 0u;
    uint32_t    swath_height_rows = 0u; /* 8 rows for 4-BPP 64KB_2D, 4 rows for 8-BPP 64KB_2D, 1 linear */
    uint32_t    hubp_fmt         = kDcnFmtUnsupported;
    uint32_t    cnvc_fmt         = kDcnFmtUnsupported;
    bool        swap_rb          = false;
    bool        is_fp16          = false;
    bool        is_pq_encoded    = false;
    uint32_t    pitch_bytes      = 0u;
    uint32_t    aligned_height   = 0u;
    uint64_t    min_bo_bytes     = 0u;
    uint64_t    required_align   = kDcnLinearPitchAlignBytes;
};

/* ---- Pure-Native IOSurface Import & Layout Planner ---- */

enum class IoSurfaceBackingPath : uint8_t {
    Rejected    = 0u,
    IoAccelVram = 1u, /* Zero-copy shared-VRAM scanout/render BO (tiled+DCC or linear) */
    HostImport  = 2u, /* host_import staging/planar fallback */
};

enum class IoSurfaceImportReject : uint8_t {
    None                 = 0u,
    InvalidGeometry      = 1u,
    UnsupportedFormat    = 2u,
    UnalignedStride      = 3u,
    PlanarRequiresHost   = 4u,
    NegCacheHit          = 5u,
    KernelStatusMismatch = 6u,
    LayoutComputeFailed  = 7u,
    BoundsOverflow       = 8u,
};

struct IoSurfaceDesc {
    uint32_t    iosurface_id   = 0u;
    uint32_t    fourcc         = kIosFourccBGRA;
    PixelFormat mtl_format     = PixelFormat::BGRA8Unorm;
    uint32_t    width          = 0u;
    uint32_t    height         = 0u;
    uint32_t    bytes_per_row  = 0u;
    uint32_t    bytes_per_elem = 4u;
    uint32_t    plane_count    = 1u;
    uint32_t    plane_index    = 0u;
    uint32_t    mtl_usage      = kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget;
    uintptr_t   surface_base   = 0u; /* Page-aligned locked IOSurface base address */
    uintptr_t   plane_base     = 0u; /* Plane base pointer (equals surface_base for plane 0) */
    uint64_t    alloc_size     = 0u;
    bool        is_scanout     = true;
    bool        allow_tiled    = true;
    bool        allow_dcc      = true;
    bool        prefer_dcc_128b = false;
    bool        mutable_format = false;
    bool        has_srgb_partner = false;
};

struct IoSurfaceImportPlan {
    IoSurfaceBackingPath  path             = IoSurfaceBackingPath::Rejected;
    IoSurfaceImportReject reject_reason    = IoSurfaceImportReject::None;
    DcnDmlContract        dml              = {};
    NativeSurfaceLayout   surface_layout   = {};
    uint32_t              kernel_import_flags = 0u;
    bool                  kernel_writable  = false;
    bool                  gpu_pte_writable = true; /* Always true for Metal blit uploads */
    bool                  dcc_compatible   = false;
    bool                  linear_fallback  = false;
    std::string           diagnostic;
};

/* Kernel RDNA4N_IOACCEL_IMPORT_F_WRITABLE vs GPU PTE AMDGPU_VM_PAGE_WRITEABLE invariants. */
constexpr bool ioaccel_import_kernel_writable(uint32_t mtl_usage) {
    return (mtl_usage == kMtlTexUsageUnknown) ||
           ((mtl_usage & (kMtlTexUsageShaderWrite | kMtlTexUsageRenderTarget)) != 0u);
}

constexpr bool ioaccel_import_gpu_pte_writable(uint32_t mtl_usage) {
    (void)mtl_usage;
    return true;
}

/* Validate locked IOSurface plane offset and page-rounded allocation span bounds. */
bool iosurface_locked_plane_bounds_ok(uintptr_t surface_base,
                                      uintptr_t plane_base,
                                      uint64_t stage_bytes,
                                      uint64_t alloc_size,
                                      size_t *out_plane_offset);

/* Validate kernel-returned packed RDNA4N_SEL_IOACCEL_RES_IMPORT status & geometry fail-closed. */
bool validate_kernel_ioaccel_import_status(uint32_t raw_status,
                                           bool caller_allowed_tiled,
                                           bool caller_allowed_dcc,
                                           uint32_t width,
                                           uint32_t height,
                                           uint32_t bpe,
                                           uint32_t vram_pitch,
                                           uint64_t bo_size,
                                           uint8_t *out_swizzle,
                                           bool *out_dcc,
                                           DccMaxBlock *out_dcc_max_blk,
                                           bool *out_pageon_done);

/*
 * Plan an IOSurface import directly against Mesa ac_surface / libaddrlib via
 * NativeSurfaceContext:
 * - Single-plane scanout-eligible RGB/HDR10 formats ('BGRA', 'RGBA', 'l10r',
 *   'w30r', 'AB30', 'RGhA') select SW_64KB_2D + Inline DCC when permitted and
 *   DCC-compatible, or cleanly fall back to SW_64KB_2D (no DCC) / SW_LINEAR.
 * - Unaligned strides (bytes_per_row % 16 != 0) or planar formats (NV12/P010)
 *   route deterministically to HostImport rather than failing into an invalid
 *   scanout layout.
 */
IoSurfaceImportPlan plan_iosurface_import(const NativeSurfaceContext &surf_ctx,
                                          const IoSurfaceDesc &desc);

/* ---- Planar NV12 / P010 YCbCr Plane Descriptors ---- */

struct YcbcrPlaneDesc {
    uint32_t            plane_index    = 0u;
    PixelFormat         mtl_format     = PixelFormat::Invalid;
    uint32_t            width          = 0u;
    uint32_t            height         = 0u;
    uint32_t            bpe            = 0u;
    uint32_t            bytes_per_row  = 0u;
    uint64_t            byte_offset    = 0u;
    uint64_t            plane_bytes    = 0u;
    NativeSurfaceLayout surface_layout = {};
};

struct PlanarYcbcrDescriptor {
    bool           valid         = false;
    uint32_t       fourcc        = 0u;
    uint32_t       width         = 0u;
    uint32_t       height        = 0u;
    uint8_t        bit_depth     = 8u; /* 8 for NV12, 10 for P010 */
    bool           full_range    = false;
    uint64_t       total_bytes   = 0u;
    YcbcrPlaneDesc planes[2]     = {};
    std::string    error;
};

/*
 * Build 2-plane Y + CbCr descriptors and compute linear Mesa ac_surface layouts
 * for NV12 ('420v'/'420f') and P010 ('x420'/'xf20') IOSurfaces.
 */
PlanarYcbcrDescriptor plan_planar_ycbcr_iosurface(const NativeSurfaceContext &surf_ctx,
                                                  uint32_t fourcc,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t y_bytes_per_row,
                                                  uint32_t uv_bytes_per_row,
                                                  uint64_t uv_byte_offset,
                                                  uint64_t alloc_size);

/* ---- Issue #21: host_import + GM_SHARED_VRAM_GTT_ONLY Staging & MOVNTDQA Readback ---- */

enum class SharedVramStagingMode : uint8_t {
    Auto              = 0u,
    ForceOn           = 1u,
    ForceOff          = 2u, /* GARNET_SHARED_VRAM=0 */
    GttPreferFallback = 3u, /* Steady-state HOST_CACHED GTT; Full-BAR BAR0 spill only on GTT OOM */
    GttOnly           = 4u, /* Strict HOST_CACHED GTT; NEVER spill into slow WC BAR0 VRAM */
};

struct StagingPlacementDecision {
    bool      admitted                 = false;
    MemDomain domain                   = MemDomain::None;
    bool      spilled_to_wc_vram       = false;
    bool      requires_wc_sfence       = false;
    bool      requires_movntdqa_readback = false;
    uint64_t  vm_flags                 = 0u;
};

/*
 * Resolve backing domain for host_import / IOSurface staging buffers:
 * - GttOnly NEVER spills to WC BAR0 VRAM even on Full-BAR GTT OOM.
 * - GttPreferFallback stays in HOST_CACHED GTT under normal conditions and spills
 *   to WC BAR0 VRAM only on Full-BAR GTT OOM (never on Small-BAR or ForceOff).
 */
StagingPlacementDecision choose_iosurface_staging_placement(BarClass bar_class,
                                                            SharedVramStagingMode device_mode,
                                                            SharedVramStagingMode request_mode,
                                                            bool is_windowserver,
                                                            bool gtt_oom);

/* Streaming-load (x86_64 SSE4.1 MOVNTDQA) row copy for emergency WC BAR0 readback. */
void copy_rows_wc_streaming(uint8_t *dst,
                            const uint8_t *src,
                            size_t width_bytes,
                            size_t pitch,
                            size_t rows);

/* True when copy_rows_wc_streaming uses hardware SSE4.1 MOVNTDQA on this build. */
bool wc_streaming_uses_movntdqa();

/* ---- Issue #21: Strict ioaccel_vram Cross-Usage UNSUPPORTED Negative-Cache Isolation ---- */

inline constexpr uint32_t kIoAccelNegCacheCap         = 16u;
inline constexpr uint64_t kIoAccelNegTransientTtlNs   = 2000000000ull;  /* 2.0 s */
inline constexpr uint64_t kIoAccelNegUnsupportedTtlNs = 10000000000ull; /* 10.0 s */

/*
 * Build a non-zero capability bucket key so usage-specific UNSUPPORTED rejections
 * (e.g. PixelFormatView, ShaderWrite, storage image, or DCC mismatch) never poison
 * normal ShaderRead/RenderTarget scanout imports of the same IOSurface.
 * usage_key == 0 is reserved strictly for surface-wide failures.
 */
constexpr uint32_t ioaccel_neg_usage_key(uint32_t mtl_usage,
                                         bool want_storage,
                                         bool want_dcc) {
    uint32_t key = 1u; /* non-zero bucket sentinel */
    if (want_storage)
        key |= (1u << 1);
    if ((mtl_usage & kMtlTexUsageShaderWrite) != 0u)
        key |= (1u << 2);
    if ((mtl_usage & kMtlTexUsagePixelFormatView) != 0u)
        key |= (1u << 3);
    if (mtl_usage == kMtlTexUsageUnknown)
        key |= (1u << 4);
    if (want_dcc)
        key |= (1u << 5);
    return key;
}

class NativeIoAccelNegCache {
public:
    NativeIoAccelNegCache() = default;

    void clear();

    /* Record a surface-wide (usage_key == 0) or usage-scoped (usage_key != 0) rejection. */
    void record(uint32_t iosurface_id,
                uint32_t width,
                uint32_t height,
                uint32_t bytes_per_row,
                uint32_t usage_key,
                uint64_t ttl_ns,
                uint64_t now_ns);

    /* Query whether (iosurface_id, geometry, usage_key) is currently negatively cached. */
    bool contains(uint32_t iosurface_id,
                  uint32_t width,
                  uint32_t height,
                  uint32_t bytes_per_row,
                  uint32_t usage_key,
                  uint64_t now_ns);

    uint32_t active_entries(uint64_t now_ns);

private:
    struct Entry {
        uint32_t iosurface_id  = 0u;
        uint32_t width         = 0u;
        uint32_t height        = 0u;
        uint32_t bytes_per_row = 0u;
        uint32_t usage_key     = 0u;
        uint64_t ttl_ns        = 0u;
        uint64_t recorded_ns   = 0u;
        bool     occupied      = false;
    };

    mutable std::mutex mu_;
    std::array<Entry, kIoAccelNegCacheCap> entries_ = {};
};

/* ---- WindowServer commitAndHold Semantics & Bounded 1 ms Flush Queue ---- */

inline constexpr uint64_t kHeldCbFlushTimeoutNs = 1000000ull; /* 1 ms */

struct CommitAndHoldInput {
    bool env_hold_allowed       = true; /* false when GARNET_NO_COMMIT_AND_HOLD=1 */
    bool has_queue              = true;
    bool is_metal4              = false;
    bool has_error              = false;
    bool already_committed      = false;
    bool already_held           = false;
    bool has_present_drawables  = false;
    bool has_event_segments     = false;
    bool has_pending_signals    = false;
    bool has_pending_waits      = false;
    bool has_scheduled_handlers = false;
    bool has_completed_handlers = false;
    bool has_ios_writes         = false;
};

/* Fail-closed deferral gate matching gm_cb_commit_and_hold_can_defer. */
bool commit_and_hold_can_defer(const CommitAndHoldInput &in);

/* Polling status/timestamps/error on a held CB must flush the queue immediately. */
constexpr bool commit_and_hold_should_flush_on_query(bool held_on_queue) {
    return held_on_queue;
}

class CommitAndHoldBatcher {
public:
    explicit CommitAndHoldBatcher(uint64_t flush_timeout_ns = kHeldCbFlushTimeoutNs)
        : flush_timeout_ns_(flush_timeout_ns) {}

    /* Attempt to defer cb_id; returns true if held, false if caller must submit immediately. */
    bool try_hold(uint64_t cb_id, const CommitAndHoldInput &in, uint64_t now_ns);

    /* True when the bounded flush timer has elapsed since the oldest held CB. */
    bool timer_expired(uint64_t now_ns) const;

    /* True when cb_id is currently held on this queue. */
    bool is_held(uint64_t cb_id) const;

    /* Flush all held CBs in submission order (called on non-held commit, wait, query, or timer). */
    std::vector<uint64_t> flush_all();

    /* Flush if timer expired at now_ns; returns flushed CB IDs (empty if not expired). */
    std::vector<uint64_t> flush_if_expired(uint64_t now_ns);

    size_t held_count() const;
    uint64_t total_flushes() const;

private:
    uint64_t flush_timeout_ns_ = kHeldCbFlushTimeoutNs;
    mutable std::mutex mu_;
    uint64_t first_held_ns_ = 0u;
    uint64_t total_flushes_ = 0u;
    std::vector<uint64_t> held_ids_;
};

/* ---- Independent Fail-Closed WindowServer Opt-In Gate (GARNET_AIR_ACO_WS) ---- */

/*
 * UNTESTED / RELEASE-BLOCKING:
 * Native WindowServer graphics execution remains fail-closed OFF by default
 * until extended WindowServer soak validation passes. Enabling app-level
 * GARNET_AIR_ACO=1 never enables WindowServer implicitly; WindowServer
 * requires explicit GARNET_AIR_ACO_WS=1 with no safe-mode or device-lost latch.
 */
inline constexpr const char *kWsNativeGateEnvVar        = "GARNET_AIR_ACO_WS";
inline constexpr const char *kWsNativeGateReleaseMarker = "UNTESTED / RELEASE-BLOCKING";

enum class WsNativeGateDecision : uint8_t {
    NotWindowServer  = 0u, /* Caller is not WindowServer (governed by app gate) */
    DeniedDefaultOff = 1u, /* GARNET_AIR_ACO_WS unset or not strictly "1" */
    DeniedSafeMode   = 2u, /* Safe-mode / recovery boot disables native WS gate */
    DeniedDeviceLost = 3u, /* Device-lost latch active */
    AllowedOptIn     = 4u, /* Explicit GARNET_AIR_ACO_WS=1 opt-in active */
};

struct WsNativeGateStatus {
    bool                 allowed        = false;
    WsNativeGateDecision decision       = WsNativeGateDecision::DeniedDefaultOff;
    const char          *release_status = kWsNativeGateReleaseMarker;
    const char          *reason         = "default-off";
};

WsNativeGateStatus evaluate_ws_native_gate(bool is_windowserver,
                                           const char *ws_env_val,
                                           const char *app_env_val,
                                           bool safe_mode,
                                           bool device_lost);

/* ---- Pure-Native GarnetGLDrawable & garnet_glir_bridge Handoff Descriptors ---- */

inline constexpr uint64_t kGlDrawableConnectTag = 0x47524E5400000000ull; /* 'GRNT' << 32 */
inline constexpr uint32_t kGlDrawableRowAlign   = 256u;
inline constexpr uint32_t kGlDrawableMaxDim     = 16384u;
inline constexpr uint32_t kGlDrawableNumBuffers = 2u;

enum class GlirBitcodeKind : uint32_t {
    StandardAir = 0u,
    GlCoreIr    = 1u,
    GlesIr      = 2u,
};

struct GarnetGLDrawableBuffer {
    uint32_t            iosurface_id   = 0u;
    uint32_t            mach_port      = 0u;
    uint32_t            bytes_per_row  = 0u;
    uint64_t            gpu_va         = 0u;
    uint64_t            bo_size        = 0u;
    NativeSurfaceLayout surface_layout = {};
    bool                valid          = false;
};

/*
 * Pure-native double-buffered OpenGL drawable handoff descriptor for
 * AppleMetalOpenGLRenderer / CGLTexImageIOSurface2D without Vulkan/RADV.
 */
struct GarnetGLDrawableHandoff {
    uint64_t               connect_handle    = 0u; /* kGlDrawableConnectTag | seq */
    uint32_t               surface_id        = 0u;
    uint32_t               width             = 0u;
    uint32_t               height            = 0u;
    uint32_t               color_depth_mode  = 0u;
    uint32_t               fourcc            = kIosFourccBGRA;
    PixelFormat            mtl_format        = PixelFormat::BGRA8Unorm;
    uint32_t               bpp               = 4u;
    uint32_t               active_buffer_idx = 0u;
    int32_t                swap_interval     = 1;
    uint32_t               swap_rect[4]      = {0u, 0u, 0u, 0u};
    uint64_t               timeline_token    = 0u;
    uint64_t               timeline_value    = 0u;
    GarnetGLDrawableBuffer buffers[kGlDrawableNumBuffers] = {};
    bool                   valid             = false;
};

/* Map Apple OpenGL color_depth_mode to canonical FourCC, PixelFormat, and BPP. */
void gl_drawable_color_depth_to_format(uint32_t color_depth_mode,
                                       uint32_t *out_fourcc,
                                       PixelFormat *out_mtl_fmt,
                                       uint32_t *out_bpp);

/* Compute 256-byte-aligned OpenGL drawable row stride (0 on invalid dimensions). */
size_t gl_drawable_aligned_row_bytes(uint32_t width, uint32_t bpp);

/* Build a pure-native double-buffered GarnetGLDrawableHandoff using Mesa ac_surface. */
bool build_gl_drawable_handoff(const NativeSurfaceContext &surf_ctx,
                               uint32_t seq,
                               uint32_t width,
                               uint32_t height,
                               uint32_t color_depth_mode,
                               const uint32_t iosurface_ids[kGlDrawableNumBuffers],
                               const uint32_t mach_ports[kGlDrawableNumBuffers],
                               const uint64_t gpu_vas[kGlDrawableNumBuffers],
                               GarnetGLDrawableHandoff &out_handoff,
                               std::string &out_error);

/*
 * Pure-native handoff descriptor bridging garnet_glir_bridge.h (GLCoreIR/GLESIR
 * -> LLVM AIR lowering) directly to Garnet's native compiler & GL drawable seam.
 */
struct GlirBridgeHandoffDesc {
    GlirBitcodeKind                bitcode_kind          = GlirBitcodeKind::StandardAir;
    uint32_t                       llvm_version          = 32023u;
    const uint8_t                 *air_bitcode           = nullptr;
    size_t                         air_bitcode_size      = 0u;
    bool                           bridge_lowered        = false;
    bool                           rasterization_enabled = true; /* Depth-only passes keep rasterization ON */
    bool                           opencl_mode           = false;
    bool                           late_resolve_pending  = false;
    bool                           y_invert              = false;
    const GarnetGLDrawableHandoff *drawable              = nullptr;
};

/* Validate a pure-native GLIR -> AIR -> GarnetGLDrawable handoff descriptor. */
bool validate_glir_bridge_handoff(const GlirBridgeHandoffDesc &desc, std::string &out_error);

/* Compute GPU VM flags for an imported ioaccel_vram BO (never writable when read_only). */
inline uint64_t compute_ioaccel_import_vm_flags(uint64_t vm_flags, bool read_only) {
    uint64_t flags = vm_flags | kVmFlagReadable;
    if (read_only) {
        flags &= ~kVmFlagWriteable;
    } else {
        flags |= kVmFlagWriteable;
    }
    return flags;
}

/* Kernel SDMA pageon writes VRAM behind GFX GL2; invalidate GL2 before GPU reads.
 * Shared contract helper for live ioaccel_vram import callers (gm_native_objc_texture.mm
 * keeps allow_tiled = false until live RX 9060 XT verification completes). */
constexpr bool ioaccel_import_needs_gl2_inv(bool pageon_done) {
    return pageon_done;
}

#ifdef HAVE_AMDGPU_DARWIN
/*
 * Import an existing Garnet.kext shared-VRAM IOSurface BO through Mesa
 * ac_darwin_* (strictly respecting read_only for AMDGPU_VM_PAGE_WRITEABLE).
 */
bool import_darwin_ioaccel_vram_bo(void *ac_drm_device_ptr,
                                   uint32_t kms_handle,
                                   uint64_t bo_size,
                                   uint64_t alignment,
                                   uint64_t vm_flags,
                                   NativeBo &out_bo,
                                   std::string &out_error,
                                   bool read_only = false);
#endif

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_IOSURFACE_H */
