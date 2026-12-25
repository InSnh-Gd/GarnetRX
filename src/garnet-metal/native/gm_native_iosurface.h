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

#include "gm_native_ws_policy.h"
#include "gm_native_mem.h"
#include "gm_native_surface.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace gm::native {

/* ---- Canonical IOSurface FourCCs (big-endian OSType numeric values) ---- */
inline constexpr uint32_t kIosFourccARGB     = 0x41524742u; /* 'ARGB' */
inline constexpr uint32_t kIosFourccXRGB     = 0x58524742u; /* 'XRGB' */
inline constexpr uint32_t kIosFourccBGRA     = 0x42475241u; /* 'BGRA' */
inline constexpr uint32_t kIosFourccBGRX     = 0x42475258u; /* 'BGRX' */
inline constexpr uint32_t kIosFourccRGBA     = 0x52474241u; /* 'RGBA' */
inline constexpr uint32_t kIosFourccL10R     = 0x6C313072u; /* 'l10r' (BGR10A2) */
inline constexpr uint32_t kIosFourccW30R     = 0x77333072u; /* 'w30r' (PQ 10-bit) */
inline constexpr uint32_t kIosFourccAB30     = 0x41423330u; /* 'AB30' (RGB10A2) */
inline constexpr uint32_t kIosFourccRGhA     = 0x52476841u; /* 'RGhA' (RGBA16F HDR10) */
inline constexpr uint32_t kIosFourccNV12_420v = 0x34323076u; /* '420v' (NV12 video range) */
inline constexpr uint32_t kIosFourccNV12_420f = 0x34323066u; /* '420f' (NV12 full range) */
inline constexpr uint32_t kIosFourccP010_x420 = 0x78343230u; /* 'x420' (P010 video range) */
inline constexpr uint32_t kIosFourccP010_xf20 = 0x78663230u; /* 'xf20' (P010 full range) */

/* Zero-copy IOSurface backing is on; GARNET_NATIVE_IOSURFACE_ZEROCOPY=0 selects the mirrored copy.
 * WindowServer always returns false. */
inline constexpr const char *kIosurfaceZeroCopyEnvVar = "GARNET_NATIVE_IOSURFACE_ZEROCOPY";

inline bool native_iosurface_zerocopy_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::IoSurfaceZeroCopy)) {
        return false;
    }
    return !(env_override && env_override[0] == '0' && env_override[1] == '\0');
}

/* Displayable FourCC whitelist for ioaccel_vram zero-copy scanout. */
constexpr bool is_displayable_scanout_fourcc(uint32_t fourcc, uint32_t bpe) {
    if (bpe == 8u) {
        return fourcc == kIosFourccRGhA;
    }
    if (bpe == 4u) {
        return fourcc == kIosFourccARGB || fourcc == kIosFourccXRGB ||
               fourcc == kIosFourccBGRA || fourcc == kIosFourccBGRX ||
               fourcc == kIosFourccL10R || fourcc == kIosFourccW30R;
    }
    return false;
}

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
inline constexpr uint32_t kIoAccelResImportSelector       = 59u;
inline constexpr uint32_t kIoAccelResSyncStateSelector    = 60u;

inline constexpr uint32_t kIoAccelImportExpectCpuContents = (1u << 0);
inline constexpr uint32_t kIoAccelImportWritable          = (1u << 1);
inline constexpr uint32_t kIoAccelImportAllowTiled64k2d   = (1u << 2);
inline constexpr uint32_t kIoAccelImportAllowDcc64k2d     = (1u << 3);
inline constexpr uint32_t kIoAccelImportAllowDcc128B      = (1u << 4);

inline constexpr uint32_t kIoAccelSyncOpPublishWrite      = 1u;
inline constexpr uint32_t kIoAccelSyncOpSyncSeed          = 2u;

inline constexpr uint32_t kIoAccelSyncFlagHasSyncobj      = (1u << 0);
inline constexpr uint32_t kIoAccelSyncFlagHasToken        = (1u << 1);
inline constexpr uint32_t kIoAccelSyncFlagSkipPageon      = (1u << 2);
inline constexpr uint32_t kIoAccelSyncFlagForWrite        = (1u << 3);

inline constexpr uint32_t kIoAccelSyncOutPageonDone       = (1u << 0);
inline constexpr uint32_t kIoAccelSyncOutGpuDirty         = (1u << 1);
inline constexpr uint32_t kIoAccelSyncOutVramValid        = (1u << 2);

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
    ProtectedSurface     = 9u,
};

struct IoSurfaceDesc {
    uint32_t    iosurface_id       = 0u;
    uint32_t    fourcc             = kIosFourccBGRA;
    PixelFormat mtl_format         = PixelFormat::BGRA8Unorm;
    uint32_t    width              = 0u;
    uint32_t    height             = 0u;
    uint32_t    bytes_per_row      = 0u;
    uint32_t    bytes_per_elem     = 4u;
    uint32_t    plane_count        = 1u;
    uint32_t    plane_index        = 0u;
    uint32_t    mtl_usage          = kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget;
    uint32_t    protection_options = 0u; /* Non-zero protected surface must not enter unprotected ioaccel_vram */
    uintptr_t   surface_base       = 0u; /* Page-aligned locked IOSurface base address */
    uintptr_t   plane_base         = 0u; /* Plane base pointer (equals surface_base for plane 0) */
    uint64_t    alloc_size         = 0u;
    bool        is_scanout         = true;
    bool        allow_tiled        = true;
    bool        allow_dcc          = true;
    bool        prefer_dcc_128b    = false;
    bool        enforce_displayable_fourcc = false;
    bool        mutable_format     = false;
    bool        has_srgb_partner   = false;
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

/* True for 8-bit UNORM/sRGB paired scanout formats that support DCC-compatible PixelFormatView. */
inline constexpr bool pixel_format_has_srgb_partner(PixelFormat fmt) {
    return fmt == PixelFormat::BGRA8Unorm || fmt == PixelFormat::BGRA8Unorm_sRGB ||
           fmt == PixelFormat::RGBA8Unorm || fmt == PixelFormat::RGBA8Unorm_sRGB;
}

/* True when viewing root_fmt as view_fmt preserves GFX12 DCC compatibility (same or sRGB partner). */
inline constexpr bool dcc_view_format_compatible(PixelFormat root_fmt, PixelFormat view_fmt) {
    if (root_fmt == view_fmt) return true;
    if ((root_fmt == PixelFormat::BGRA8Unorm && view_fmt == PixelFormat::BGRA8Unorm_sRGB) ||
        (root_fmt == PixelFormat::BGRA8Unorm_sRGB && view_fmt == PixelFormat::BGRA8Unorm)) {
        return true;
    }
    if ((root_fmt == PixelFormat::RGBA8Unorm && view_fmt == PixelFormat::RGBA8Unorm_sRGB) ||
        (root_fmt == PixelFormat::RGBA8Unorm_sRGB && view_fmt == PixelFormat::RGBA8Unorm)) {
        return true;
    }
    return false;
}

/* ---- Issue #21: Strict ioaccel_vram Cross-Usage UNSUPPORTED Negative-Cache Isolation ---- */

inline constexpr uint32_t kIoAccelNegCacheCap         = 256u;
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

/* ---- 2-Hit Admission Cache for ioaccel_vram (64 MiB app / 128 MiB WS) ---- */

/* App budget fits triple-buffered 4K HDR RGBA16Float (63.75 MiB/frame) zero-copy in VRAM. */
inline constexpr uint64_t kIoAccelVramCacheCapAppBytes = 256ull * 1024ull * 1024ull;
inline constexpr uint64_t kIoAccelVramCacheCapWsBytes  = 512ull * 1024ull * 1024ull;

class NativeIoAccelVramCache {
public:
    explicit NativeIoAccelVramCache(uint64_t cap_bytes = kIoAccelVramCacheCapAppBytes)
        : cap_bytes_(cap_bytes) {}

    inline void set_cap_bytes(uint64_t cap_bytes) {
        std::lock_guard<std::mutex> lock(mu_);
        cap_bytes_ = cap_bytes;
        while (used_bytes_ > cap_bytes_ && !active_.empty()) {
            auto victim = std::min_element(
                active_.begin(), active_.end(),
                [](const ActiveEntry &a, const ActiveEntry &b) {
                    return a.last_used_ns < b.last_used_ns;
                });
            used_bytes_ -= victim->bo_bytes;
            active_.erase(victim);
        }
    }

    inline uint64_t cap_bytes() const {
        std::lock_guard<std::mutex> lock(mu_);
        return cap_bytes_;
    }

    inline void clear() {
        std::lock_guard<std::mutex> lock(mu_);
        active_.clear();
        used_bytes_ = 0ull;
    }

    /* Read-only eligibility check before selector 59: never evicts live LRU entries on failure. */
    inline bool can_admit(uint32_t iosurface_id,
                          uint32_t width,
                          uint32_t height,
                          uint32_t bytes_per_row,
                          uint64_t bo_bytes) const {
        if (iosurface_id == 0u || width == 0u || height == 0u || bytes_per_row == 0u ||
            bo_bytes == 0ull) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        return bo_bytes <= cap_bytes_;
    }

    /* Commit an admitted surface into the bounded LRU cache AFTER selector 59 import succeeds.
     * Recycled iosurface_id with changed geometry replaces the stale entry. */
    inline bool commit_admitted(uint32_t iosurface_id,
                                uint32_t width,
                                uint32_t height,
                                uint32_t bytes_per_row,
                                uint64_t bo_bytes,
                                uint64_t now_ns) {
        if (iosurface_id == 0u || width == 0u || height == 0u || bytes_per_row == 0u ||
            bo_bytes == 0ull) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        if (bo_bytes > cap_bytes_) {
            return false;
        }
        for (auto it = active_.begin(); it != active_.end(); ++it) {
            if (it->iosurface_id == iosurface_id) {
                if (it->width == width && it->height == height &&
                    it->bytes_per_row == bytes_per_row) {
                    it->last_used_ns = now_ns;
                    return true;
                }
                used_bytes_ -= it->bo_bytes;
                active_.erase(it);
                break;
            }
        }
        while (bo_bytes > cap_bytes_ - used_bytes_ && !active_.empty()) {
            auto victim = std::min_element(
                active_.begin(), active_.end(),
                [](const ActiveEntry &a, const ActiveEntry &b) {
                    return a.last_used_ns < b.last_used_ns;
                });
            used_bytes_ -= victim->bo_bytes;
            active_.erase(victim);
        }
        active_.push_back({iosurface_id, width, height, bytes_per_row, bo_bytes, now_ns});
        used_bytes_ += bo_bytes;
        return true;
    }

    inline bool record_sighting_and_should_admit(uint32_t iosurface_id,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 uint32_t bytes_per_row,
                                                 uint64_t bo_bytes,
                                                 uint64_t now_ns) {
        return commit_admitted(iosurface_id, width, height, bytes_per_row, bo_bytes, now_ns);
    }

    inline bool is_admitted(uint32_t iosurface_id,
                            uint32_t width,
                            uint32_t height,
                            uint32_t bytes_per_row) const {
        if (iosurface_id == 0u) return false;
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto &e : active_) {
            if (e.iosurface_id == iosurface_id &&
                e.width == width && e.height == height && e.bytes_per_row == bytes_per_row) {
                return true;
            }
        }
        return false;
    }

    inline void invalidate(uint32_t iosurface_id) {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = active_.begin(); it != active_.end(); ++it) {
            if (it->iosurface_id == iosurface_id) {
                used_bytes_ -= it->bo_bytes;
                active_.erase(it);
                break;
            }
        }
    }

    inline uint64_t used_bytes() const {
        std::lock_guard<std::mutex> lock(mu_);
        return used_bytes_;
    }

    inline size_t active_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return active_.size();
    }

private:
    struct ActiveEntry {
        uint32_t iosurface_id  = 0u;
        uint32_t width         = 0u;
        uint32_t height        = 0u;
        uint32_t bytes_per_row = 0u;
        uint64_t bo_bytes      = 0ull;
        uint64_t last_used_ns  = 0ull;
    };

    mutable std::mutex mu_;
    uint64_t cap_bytes_ = kIoAccelVramCacheCapAppBytes;
    uint64_t used_bytes_ = 0ull;
    std::vector<ActiveEntry> active_;
};

/* ---- Cached host_import IOSurface Seed-Tracking Coherency State ---- */

struct HostImportSurfaceState {
    uint32_t synced_seed   = 0u;
    bool     seed_valid    = false;
    bool     needs_gl2_inv = false;

    inline void init_from_locked_seed(uint32_t locked_seed) {
        synced_seed = locked_seed;
        seed_valid = true;
        needs_gl2_inv = true;
    }

    inline bool needs_pageoff_for_read(bool is_full_overwrite, uint32_t cur_seed) const {
        if (is_full_overwrite) return false;
        return !seed_valid || cur_seed != synced_seed;
    }

    inline void apply_pageoff_seed(uint32_t locked_seed) {
        synced_seed = locked_seed;
        seed_valid = true;
        needs_gl2_inv = true;
    }

    inline void apply_pageoff_failed(uint32_t observed_seed) {
        synced_seed = observed_seed;
        seed_valid = true;
        needs_gl2_inv = true;
    }

    inline void apply_write_seed(uint32_t new_seed) {
        synced_seed = new_seed;
        seed_valid = true;
        needs_gl2_inv = false;
    }

    inline bool consume_gl2_inv() {
        const bool v = needs_gl2_inv;
        needs_gl2_inv = false;
        return v;
    }
};

/* ---- Selector 59/60 ioaccel_vram Sync & Coherency State Machine ---- */

struct IoAccelVramSurfaceState {
    uint32_t    iosurface_id        = 0u;
    uint32_t    ioaccel_resource_id = 0u;
    uint32_t    synced_seed         = 0u;
    uint64_t    last_fence_token    = 0ull;
    uint64_t    last_fence_value    = 0ull;
    uint8_t     swizzle_mode        = kAddr3Linear;
    bool        dcc_enabled         = false;
    DccMaxBlock dcc_max_block       = DccMaxBlock::Block256B;
    bool        needs_gl2_inv       = false;
    bool        gpu_dirty           = false;
    bool        vram_valid          = false;
    bool        retired_for_cpu     = true;

    bool apply_import_result(uint32_t raw_status,
                             uint32_t out_synced_seed,
                             bool caller_allowed_tiled,
                             bool caller_allowed_dcc,
                             uint32_t width,
                             uint32_t height,
                             uint32_t bpe,
                             uint32_t vram_pitch,
                             uint64_t bo_size);

    static constexpr uint32_t build_sync_seed_flags(bool is_full_overwrite,
                                                    bool caller_will_gpu_write) {
        return (is_full_overwrite ? kIoAccelSyncFlagSkipPageon : 0u) |
               (caller_will_gpu_write ? kIoAccelSyncFlagForWrite : 0u);
    }

    inline bool apply_sync_seed_result(uint32_t out_flags,
                                       uint32_t out_synced_seed,
                                       uint64_t out_fence_token = 0ull,
                                       uint64_t out_fence_value = 0ull) {
        const bool did_pageon = (out_flags & kIoAccelSyncOutPageonDone) != 0u;
        const bool seed_changed = (out_synced_seed != synced_seed);
        const bool new_fence = (out_fence_token != 0ull && out_fence_value != 0ull &&
                                (out_fence_token != last_fence_token ||
                                 out_fence_value != last_fence_value));
        const bool external_write = did_pageon || seed_changed || new_fence;
        synced_seed = out_synced_seed;
        if (out_fence_token != 0ull && out_fence_value != 0ull) {
            last_fence_token = out_fence_token;
            last_fence_value = out_fence_value;
        }
        if (external_write) {
            needs_gl2_inv = true;
        }
        if ((out_flags & kIoAccelSyncOutVramValid) != 0u) {
            vram_valid = true;
        }
        if ((out_flags & kIoAccelSyncOutGpuDirty) != 0u) {
            gpu_dirty = true;
            retired_for_cpu = false;
        }
        return external_write;
    }

    inline bool consume_gl2_inv() {
        const bool needed = needs_gl2_inv;
        needs_gl2_inv = false;
        return needed;
    }

    inline void note_gpu_write_submitted() {
        gpu_dirty = true;
        retired_for_cpu = false;
        vram_valid = true;
    }

    inline void apply_publish_write_ok(uint32_t new_seed,
                                       uint64_t fence_token = 0ull,
                                       uint64_t fence_value = 0ull) {
        synced_seed = new_seed;
        if (fence_token != 0ull && fence_value != 0ull) {
            last_fence_token = fence_token;
            last_fence_value = fence_value;
        }
        gpu_dirty = false;
        vram_valid = true;
    }

    inline bool requires_cpu_read_sync() const {
        return dcc_enabled || gpu_dirty || !retired_for_cpu;
    }

    inline void note_cpu_sync_completed() {
        gpu_dirty = false;
        retired_for_cpu = true;
    }
};

/* Keep scheduled handlers non-blocking when every written IOSurface on the CB is ioaccel_vram
 * and succeeded submit-time PUBLISH_WRITE with a kernel timeline syncobj; defer to retire only
 * for non-ioaccel_vram (host_import / CPU-mirror) or unpublished writes. */
inline constexpr bool should_defer_scheduled_until_retire(bool has_unpublished_iosurface_write,
                                                          bool has_pending_retire_iosurface_writes) {
    return has_unpublished_iosurface_write || has_pending_retire_iosurface_writes;
}

/* Validate kernel-returned ioaccel_vram BO size and linear vram_pitch before mapping
 * or writing _surfaceLayout / _linearLayout. Fails closed to prevent GFX12 UTCL2
 * out-of-bounds faults or skewed linear scanout rows. */
inline bool validate_ioaccel_vram_layout_bounds(bool is_linear,
                                                uint32_t width,
                                                uint32_t height,
                                                uint32_t bpe,
                                                uint64_t layout_total_size,
                                                uint32_t vram_pitch_bytes,
                                                uint64_t bo_size,
                                                uint32_t *out_linear_pitch_px = nullptr,
                                                uint64_t *out_linear_slice_bytes = nullptr) {
    if (width == 0u || height == 0u || bpe == 0u || bo_size == 0ull) {
        return false;
    }
    if (is_linear) {
        const uint64_t min_row = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpe);
        if (static_cast<uint64_t>(vram_pitch_bytes) < min_row ||
            (vram_pitch_bytes % bpe) != 0u) {
            return false;
        }
        const uint64_t slice_bytes =
            static_cast<uint64_t>(vram_pitch_bytes) * static_cast<uint64_t>(height);
        if (slice_bytes == 0ull || slice_bytes > bo_size) {
            return false;
        }
        if (out_linear_pitch_px) {
            *out_linear_pitch_px = vram_pitch_bytes / bpe;
        }
        if (out_linear_slice_bytes) {
            *out_linear_slice_bytes = slice_bytes;
        }
        return true;
    }
    if (layout_total_size == 0ull || layout_total_size > bo_size) {
        return false;
    }
    return true;
}

/* Pure-C++ eligibility check for multi-plane / unaligned IOSurface host_import NoCopy
 * fallback: requires non-null page-aligned base address, 256B GFX12 linear row pitch,
 * and alloc_size <= 256 MiB (kMaxHostImportSpanBytes). */
inline bool iosurface_host_import_eligible(uint64_t alloc_size,
                                           uint32_t bytes_per_row,
                                           uintptr_t base_addr) {
    if (base_addr == 0u || (base_addr % kPageBytes) != 0u) {
        return false;
    }
    if (alloc_size == 0ull || alloc_size > kMaxHostImportSpanBytes) {
        return false;
    }
    if (bytes_per_row == 0u || (bytes_per_row % 256u) != 0u) {
        return false;
    }
    return true;
}

/* Full host_import fallback gate: never bypass IoSurfaceBackingPath::Rejected
 * (e.g. ProtectedSurface) and require bytes_per_row divisible by bpe. */
inline bool iosurface_host_import_allowed(IoSurfaceBackingPath plan_path,
                                          uint64_t alloc_size,
                                          uint32_t bytes_per_row,
                                          uint32_t bpe,
                                          uintptr_t base_addr) {
    if (plan_path == IoSurfaceBackingPath::Rejected || bpe == 0u || (bytes_per_row % bpe) != 0u) {
        return false;
    }
    return iosurface_host_import_eligible(alloc_size, bytes_per_row, base_addr);
}

/* Planar IOSurface host_import fallback: allows importing a page-aligned surf_base
 * (full alloc_size) with a 256B-aligned non-page-aligned plane offset (e.g. NV12/P010 UV plane). */
inline bool iosurface_planar_host_import_allowed(IoSurfaceBackingPath plan_path,
                                                 uint64_t alloc_size,
                                                 uint32_t bytes_per_row,
                                                 uint32_t bpe,
                                                 uintptr_t surf_base,
                                                 uintptr_t plane_base,
                                                 uint64_t span,
                                                 size_t *out_plane_offset) {
    if (out_plane_offset) *out_plane_offset = 0u;
    if (plan_path == IoSurfaceBackingPath::Rejected || bpe == 0u || (bytes_per_row % bpe) != 0u) {
        return false;
    }
    if (!iosurface_host_import_eligible(alloc_size, bytes_per_row, surf_base)) {
        return false;
    }
    size_t off = 0u;
    if (!iosurface_locked_plane_bounds_ok(surf_base, plane_base, span,
                                          static_cast<size_t>(alloc_size), &off)) {
        return false;
    }
    if ((off % 256u) != 0u) {
        return false;
    }
    if (out_plane_offset) *out_plane_offset = off;
    return true;
}

/* Non-ioaccel_vram IOSurface linear mirror BOs strictly stay in GTT (never WC BAR0 VRAM)
 * on both Full-BAR and Small-BAR to prevent Issue #21 WC BAR0 CPU readback cliffs. */
inline constexpr bool iosurface_mirror_uses_gtt_only(BarClass /*bar_class*/) {
    return true;
}

enum class DrawablePresentSyncMode : uint8_t {
    LinearMirrorCopy       = 0u,
    IoAccelVramPublishOnly = 1u,
    HostImportZeroCopy     = 2u,
};

inline constexpr DrawablePresentSyncMode resolve_drawable_present_sync_mode(
    bool has_iosurface,
    bool is_ioaccel_vram,
    bool is_host_import) {
    if (!has_iosurface) {
        return DrawablePresentSyncMode::LinearMirrorCopy;
    }
    if (is_ioaccel_vram) {
        return DrawablePresentSyncMode::IoAccelVramPublishOnly;
    }
    if (is_host_import) {
        return DrawablePresentSyncMode::HostImportZeroCopy;
    }
    return DrawablePresentSyncMode::LinearMirrorCopy;
}

/* ---- WindowServer commitAndHold Semantics & Bounded 1 ms Flush Queue ---- */

inline constexpr uint64_t kHeldCbFlushTimeoutNs = 1000000ull; /* 1 ms */
inline constexpr const char *kNativeCommitHoldEnvVar = "GARNET_NATIVE_COMMIT_HOLD";

inline bool native_commit_hold_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::CommitHold)) {
        return false;
    }
    return !(env_override != nullptr && env_override[0] == '0' && env_override[1] == '\0');
}

struct CommitAndHoldCoalescePlan {
    bool     can_hold       = false;
    bool     must_flush_now = false;
    uint32_t batch_count    = 0u;
};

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

inline constexpr bool commit_and_hold_can_defer_pure(const CommitAndHoldInput &in) {
    return in.env_hold_allowed &&
           in.has_queue &&
           !in.is_metal4 &&
           !in.has_error &&
           !in.already_committed &&
           !in.already_held &&
           !in.has_present_drawables &&
           !in.has_event_segments &&
           !in.has_pending_signals &&
           !in.has_pending_waits &&
           !in.has_scheduled_handlers &&
           !in.has_completed_handlers &&
           !in.has_ios_writes;
}

inline CommitAndHoldCoalescePlan plan_commit_and_hold_coalesce(
    const CommitAndHoldInput &in,
    uint32_t currently_held_count,
    uint32_t max_held_batch = 8u) {
    CommitAndHoldCoalescePlan p{};
    const uint32_t eff_max = max_held_batch ? max_held_batch : 1u;
    if (commit_and_hold_can_defer_pure(in)) {
        const uint32_t next_count = currently_held_count + 1u;
        if (next_count >= eff_max) {
            p.can_hold = false;
            p.must_flush_now = true;
            p.batch_count = next_count;
        } else {
            p.can_hold = true;
            p.must_flush_now = false;
            p.batch_count = next_count;
        }
    } else {
        p.can_hold = false;
        p.must_flush_now = true;
        p.batch_count = currently_held_count + 1u;
    }
    return p;
}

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
