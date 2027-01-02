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
#include "gm_native_compute_runner.h"
#include "gm_native_mem.h"
#include "gm_native_surface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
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
inline constexpr uint32_t kIosFourccL10R     = 0x6C313072u; /* 'l10r' (BGR10A2 Unorm / HDR10 PQ wire) */
inline constexpr uint32_t kIosFourccW30R     = 0x77333072u; /* 'w30r' (BGR10_XR extended wide-gamut) */
inline constexpr uint32_t kIosFourccW40A     = 0x77343061u; /* 'w40a' (BGRA10_XR 64-bit wide-gamut) */
inline constexpr uint32_t kIosFourccW40M     = 0x7734306Du; /* 'w40m' (BGRA10_XR premultiplied) */
inline constexpr uint32_t kIosFourccAB30     = 0x41423330u; /* 'AB30' (RGB10A2 Unorm) */
inline constexpr uint32_t kIosFourccR10K     = 0x5231306Bu; /* 'R10k' (RGB10A2 Unorm) */
inline constexpr uint32_t kIosFourccRGhA     = 0x52476841u; /* 'RGhA' (RGBA16F HDR10 / EDR) */
inline constexpr uint32_t kIosFourccNV12_420v = 0x34323076u; /* '420v' (NV12 video range) */
inline constexpr uint32_t kIosFourccNV12_420f = 0x34323066u; /* '420f' (NV12 full range) */
inline constexpr uint32_t kIosFourccP010_x420 = 0x78343230u; /* 'x420' (P010 video range) */
inline constexpr uint32_t kIosFourccP010_xf20 = 0x78663230u; /* 'xf20' (P010 full range) */

/* Zero-copy IOSurface backing is enabled unless the shared WindowServer policy denies it or the
 * explicit GARNET_NATIVE_IOSURFACE_ZEROCOPY=0 kill-switch is supplied. */
inline constexpr const char *kIosurfaceZeroCopyEnvVar = "GARNET_NATIVE_IOSURFACE_ZEROCOPY";

inline bool native_iosurface_zerocopy_ready(bool is_windowserver, const char *env_override) {
    if (ws_refuses(is_windowserver, WsFeature::IoSurfaceZeroCopy)) {
        return false;
    }
    return !(env_override && env_override[0] == '0' && env_override[1] == '\0');
}

/* Displayable FourCC whitelist for ioaccel_vram zero-copy scanout.
 * XR10 surfaces ('w30r', 'w40a', 'w40m') are excluded: DCN 4.01 HUBP has no
 * native (u - 384) / 510 bias/scale mode and would scan out biased values. */
constexpr bool is_displayable_scanout_fourcc(uint32_t fourcc, uint32_t bpe) {
    if (bpe == 8u) {
        return fourcc == kIosFourccRGhA;
    }
    if (bpe == 4u) {
        return fourcc == kIosFourccARGB || fourcc == kIosFourccXRGB ||
               fourcc == kIosFourccBGRA || fourcc == kIosFourccBGRX ||
               fourcc == kIosFourccRGBA || fourcc == kIosFourccL10R ||
               fourcc == kIosFourccAB30;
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
inline constexpr uint32_t kProtectedIosurfImportSelector  = 62u;
inline constexpr uint32_t kProtectedIosurfFlagSubrange    = (1u << 0);
inline constexpr uint32_t kProtectedIosurfStatusOk        = 0u;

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
    Rejected         = 0u,
    IoAccelVram      = 1u, /* Zero-copy shared-VRAM scanout/render BO (tiled+DCC or linear) */
    HostImport       = 2u, /* host_import staging/planar fallback */
    CpuMirror        = 3u, /* CPU linear mirror; used for planar offsets below 256B alignment */
    ProtectedGpuOnly = 4u, /* WindowServer-only protected video IOSurface: kernel GPU-VM only, zero CPU VA */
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
    bool        is_windowserver    = false; /* True only in WindowServer (enables ProtectedGpuOnly routing) */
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

/* Pure userspace gate for protected video IOSurface routing (protection_options != 0):
 * - Non-WindowServer callers MUST be rejected with IoSurfaceImportReject::ProtectedSurface.
 * - WindowServer callers route to IoSurfaceBackingPath::ProtectedGpuOnly (kernel GPU-VM only,
 *   zero CPU VA) when iosurface_id != 0 and bytes_per_row is 256B-aligned. */
inline constexpr IoSurfaceImportReject protected_iosurface_route_check(bool is_windowserver,
                                                                       uint32_t protection_options,
                                                                       uint32_t iosurface_id,
                                                                       uint32_t bytes_per_row) {
    if (protection_options == 0u) {
        return IoSurfaceImportReject::None;
    }
    if (!is_windowserver || iosurface_id == 0u) {
        return IoSurfaceImportReject::ProtectedSurface;
    }
    if (bytes_per_row == 0u || (bytes_per_row % kDcnLinearPitchAlignBytes) != 0u) {
        return IoSurfaceImportReject::UnalignedStride;
    }
    return IoSurfaceImportReject::None;
}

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
 *   'AB30', 'RGhA') select SW_64KB_2D + Inline DCC when permitted and
 *   DCC-compatible, or cleanly fall back to SW_64KB_2D (no DCC) / SW_LINEAR.
 * - XR10 extended wide-gamut surfaces ('w30r', 'w40a', 'w40m') route to
 *   CpuMirror for XR10 <-> linear RGBA16Float transcoding.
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
    IoSurfaceBackingPath backing_path = IoSurfaceBackingPath::Rejected;
    bool           host_import_admitted = false;
    bool           cpu_mirror_fallback  = false;
    YcbcrPlaneDesc planes[2]     = {};
    std::string    error;
};

/*
 * Build 2-plane Y + CbCr descriptors and compute linear Mesa ac_surface layouts
 * for NV12 ('420v'/'420f') and P010 ('x420'/'xf20') IOSurfaces. A 256B-valid
 * UV offset selects HostImport; a 4B-only offset selects CpuMirror.
 */
PlanarYcbcrDescriptor plan_planar_ycbcr_iosurface(const NativeSurfaceContext &surf_ctx,
                                                  uint32_t fourcc,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t y_bytes_per_row,
                                                  uint32_t uv_bytes_per_row,
                                                  uint64_t uv_byte_offset,
                                                  uint64_t alloc_size,
                                                  uintptr_t surf_base = 0u,
                                                  uintptr_t uv_plane_base = 0u);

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
    return fmt == PixelFormat::R8Unorm || fmt == PixelFormat::R8Unorm_sRGB ||
           fmt == PixelFormat::RG8Unorm || fmt == PixelFormat::RG8Unorm_sRGB ||
           fmt == PixelFormat::BGRA8Unorm || fmt == PixelFormat::BGRA8Unorm_sRGB ||
           fmt == PixelFormat::RGBA8Unorm || fmt == PixelFormat::RGBA8Unorm_sRGB;
}

/* True when viewing root_fmt as view_fmt preserves GFX12 DCC compatibility (same or sRGB partner). */
inline constexpr bool dcc_view_format_compatible(PixelFormat root_fmt, PixelFormat view_fmt) {
    if (root_fmt == view_fmt) return true;
    const auto srgb_partner = [](PixelFormat fmt) constexpr {
        switch (fmt) {
        case PixelFormat::R8Unorm:       return PixelFormat::R8Unorm_sRGB;
        case PixelFormat::R8Unorm_sRGB:  return PixelFormat::R8Unorm;
        case PixelFormat::RG8Unorm:      return PixelFormat::RG8Unorm_sRGB;
        case PixelFormat::RG8Unorm_sRGB: return PixelFormat::RG8Unorm;
        case PixelFormat::BGRA8Unorm:    return PixelFormat::BGRA8Unorm_sRGB;
        case PixelFormat::BGRA8Unorm_sRGB:return PixelFormat::BGRA8Unorm;
        case PixelFormat::RGBA8Unorm:    return PixelFormat::RGBA8Unorm_sRGB;
        case PixelFormat::RGBA8Unorm_sRGB:return PixelFormat::RGBA8Unorm;
        default:                         return PixelFormat::Invalid;
        }
    };
    return srgb_partner(root_fmt) == view_fmt;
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

/* The minimums are the steady-state swapchain churn floors. The cap constants are the process
 * aware upper bounds used by the pure-native device path. */
inline constexpr uint64_t kIoAccelVramCacheMinAppBytes = 64ull * 1024ull * 1024ull;
inline constexpr uint64_t kIoAccelVramCacheMinWsBytes  = 128ull * 1024ull * 1024ull;
inline constexpr uint64_t kIoAccelVramCacheCapAppBytes = 256ull * 1024ull * 1024ull;
inline constexpr uint64_t kIoAccelVramCacheCapWsBytes  = 512ull * 1024ull * 1024ull;

/* Every cached surface also takes entries in kernel tables that all processes share, so the number of
 * idle surfaces is limited too: icons are far too small to reach a byte limit. */
inline constexpr size_t   kSurfaceCacheIdleApp   = 32u;
inline constexpr size_t   kSurfaceCacheIdleWs    = 64u;
inline constexpr uint64_t kSurfaceCacheIdleTtlNs = 2000000000ull; /* 2.0 s */

inline constexpr size_t surface_cache_idle_limit(bool is_windowserver) {
    return is_windowserver ? kSurfaceCacheIdleWs : kSurfaceCacheIdleApp;
}

/* Moves idle entries (held by the cache alone) to `dead`: those not used for the TTL, then the oldest
 * ones above the limit. */
template <typename Entry>
inline void detach_surplus_idle(std::vector<std::shared_ptr<Entry>> &entries, uint64_t &used_bytes,
                                size_t idle_limit, uint64_t now, std::vector<std::shared_ptr<Entry>> &dead) {
    std::vector<uint64_t> idle;
    for (const auto &e : entries)
        if (e.use_count() == 1) idle.push_back(e->lru_epoch);
    if (idle.empty()) return;
    std::sort(idle.begin(), idle.end());
    size_t surplus = idle.size() > idle_limit ? idle.size() - idle_limit : 0u;
    const uint64_t newest_surplus = surplus ? idle[surplus - 1u] : 0ull;
    auto keep = entries.begin();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const uint64_t epoch = (*it)->lru_epoch;
        const bool isIdle = it->use_count() == 1;
        const bool over = isIdle && surplus && epoch <= newest_surplus;
        if (over) --surplus;
        if (over || (isIdle && now > epoch && now - epoch > kSurfaceCacheIdleTtlNs)) {
            used_bytes -= std::min<uint64_t>(used_bytes, (*it)->byte_size);
            dead.push_back(std::move(*it));
        } else {
            if (keep != it) *keep = std::move(*it);
            ++keep;
        }
    }
    entries.erase(keep, entries.end());
}

inline bool native_ioaccel_vram_cache_env_enabled(const char *env_value) {
    return !(env_value && env_value[0] == '1' && env_value[1] == '\0');
}

inline uint64_t native_ioaccel_vram_cache_byte_cap_for_vram(uint64_t vram_bytes,
                                                            bool is_windowserver) {
    const uint64_t floor = is_windowserver ? kIoAccelVramCacheMinWsBytes
                                           : kIoAccelVramCacheMinAppBytes;
    const uint64_t ceiling = is_windowserver ? kIoAccelVramCacheCapWsBytes
                                             : kIoAccelVramCacheCapAppBytes;
    const uint64_t scaled = is_windowserver ? vram_bytes / 16ull : vram_bytes / 32ull;
    return std::min<uint64_t>(ceiling, std::max<uint64_t>(floor, scaled));
}

struct NativeIoAccelVramCacheKey {
    uint32_t iosurface_id = 0u;
    uint32_t plane = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t stride_bytes = 0u;
    uint64_t alloc_size = 0ull;
    uint32_t pixel_format = 0u;
    uint32_t usage = 0u;
    uint32_t swizzle = 0u;
};

inline bool operator==(const NativeIoAccelVramCacheKey &a, const NativeIoAccelVramCacheKey &b) {
    return a.iosurface_id == b.iosurface_id && a.plane == b.plane &&
           a.width == b.width && a.height == b.height && a.stride_bytes == b.stride_bytes &&
           a.alloc_size == b.alloc_size && a.pixel_format == b.pixel_format &&
           a.usage == b.usage && a.swizzle == b.swizzle;
}

inline bool native_ioaccel_vram_cache_geometry_eq(const NativeIoAccelVramCacheKey &a,
                                                  const NativeIoAccelVramCacheKey &b) {
    return a.iosurface_id == b.iosurface_id && a.plane == b.plane &&
           a.width == b.width && a.height == b.height && a.stride_bytes == b.stride_bytes &&
           a.alloc_size == b.alloc_size && a.pixel_format == b.pixel_format;
}

inline constexpr bool ioaccel_vram_plane_geometry_exact(uint32_t desc_width,
                                                        uint32_t desc_height,
                                                        uint32_t plane_width,
                                                        uint32_t plane_height) {
    return desc_width != 0u && desc_height != 0u && desc_width == plane_width &&
           desc_height == plane_height;
}

inline constexpr bool ioaccel_sync_retryable_bad_argument(int call_rc, uint32_t status) {
    /* -EINVAL is the portable spelling; 0xe00002c2 is kIOReturnBadArgument. */
    return status == 4u || call_rc == -22 || static_cast<uint32_t>(call_rc) == 0xe00002c2u;
}

inline size_t ioaccel_sync_retry_flag_sequence(uint32_t requested_flags, uint32_t out_flags[3]) {
    if (!out_flags) return 0u;
    size_t count = 0u;
    out_flags[count++] = requested_flags;
    if ((requested_flags & kIoAccelSyncFlagForWrite) != 0u) {
        out_flags[count] = out_flags[count - 1u] & ~kIoAccelSyncFlagForWrite;
        ++count;
    }
    if ((out_flags[count - 1u] & kIoAccelSyncFlagSkipPageon) != 0u) {
        out_flags[count] = out_flags[count - 1u] & ~kIoAccelSyncFlagSkipPageon;
        ++count;
    }
    return count;
}

struct IoAccelVramSurfaceState;

struct NativeIoAccelVramEntry {
    NativeIoAccelVramCacheKey key = {};
    NativeBuffer buffer = {};
    uint32_t ioaccel_resource_id = 0u;
    std::shared_ptr<NativeSurfaceLayout> surface_layout;
    std::shared_ptr<IoAccelVramSurfaceState> sync_state;
    std::shared_ptr<std::mutex> sync_mutex;
    void *anchor_handle = nullptr;
    void (*anchor_release)(void *) = nullptr;
    uint64_t byte_size = 0ull;
    uint32_t linear_pitch_bytes = 0u;
    uint64_t linear_slice_bytes = 0ull;
    uint64_t lru_epoch = 0ull;
    std::function<void(NativeBuffer &)> retire_callback;

    ~NativeIoAccelVramEntry() {
        if (anchor_handle && anchor_release) {
            anchor_release(anchor_handle);
            anchor_handle = nullptr;
        }
        if (buffer.gpu_va != 0ull || buffer.bo_opaque != nullptr) {
            if (retire_callback) retire_callback(buffer);
            else buffer = {};
        }
    }
};

class NativeIoAccelVramCache {
public:
    explicit NativeIoAccelVramCache(uint64_t cap_bytes = kIoAccelVramCacheCapAppBytes,
                                    bool enabled = true)
        : cap_bytes_(cap_bytes), enabled_(enabled) {}

    inline void set_cap_bytes(uint64_t cap_bytes) {
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cap_bytes_ = cap_bytes;
            detach_idle_until_locked(cap_bytes_, dead);
        }
        dead.clear();
    }

    inline void set_idle_limit(size_t limit) {
        std::lock_guard<std::mutex> lock(mu_);
        idle_limit_ = limit;
    }

    inline uint64_t cap_bytes() const {
        std::lock_guard<std::mutex> lock(mu_);
        return cap_bytes_;
    }

    inline bool enabled() const {
        std::lock_guard<std::mutex> lock(mu_);
        return enabled_;
    }

    inline void set_enabled(bool enabled) {
        if (enabled) {
            std::lock_guard<std::mutex> lock(mu_);
            enabled_ = true;
            return;
        }
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            enabled_ = false;
            dead.swap(entries_);
            used_bytes_ = 0ull;
        }
        dead.clear();
    }

    inline void clear() {
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            dead.swap(entries_);
            used_bytes_ = 0ull;
        }
        dead.clear();
    }

    inline bool can_admit(const NativeIoAccelVramCacheKey &key, uint64_t byte_size) const {
        std::lock_guard<std::mutex> lock(mu_);
        return enabled_ && valid_key(key, byte_size) && byte_size <= cap_bytes_;
    }

    /* Legacy metadata-only admission wrapper for existing planner tests. */
    inline bool can_admit(uint32_t iosurface_id, uint32_t width, uint32_t height,
                          uint32_t bytes_per_row, uint64_t bo_bytes) const {
        return can_admit(legacy_key(iosurface_id, width, height, bytes_per_row, bo_bytes), bo_bytes);
    }

    /* The only method allowed to evict for a new import, and it is called after selector 59. */
    inline std::shared_ptr<NativeIoAccelVramEntry> insert(
        const NativeIoAccelVramCacheKey &key,
        const std::shared_ptr<NativeIoAccelVramEntry> &entry,
        uint64_t lru_epoch) {
        if (!entry) return {};
        const uint64_t byte_size = entry->byte_size ? entry->byte_size : entry->buffer.size;
        if (!valid_key(key, byte_size)) return {};
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        std::shared_ptr<NativeIoAccelVramEntry> result;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (!enabled_ || byte_size > cap_bytes_) return {};
            for (const auto &old : entries_) {
                if (old->key == key) {
                    old->lru_epoch = lru_epoch;
                    return old;
                }
            }
            for (auto it = entries_.begin(); it != entries_.end();) {
                if ((*it)->key.iosurface_id == key.iosurface_id &&
                    (*it)->key.plane == key.plane &&
                    !native_ioaccel_vram_cache_geometry_eq((*it)->key, key)) {
                    used_bytes_ -= std::min<uint64_t>(used_bytes_, (*it)->byte_size);
                    dead.push_back(std::move(*it));
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
            /* The cap limits idle entries only. Refusing a surface that is in use saves nothing, since the
             * surface already owns the memory, and costs a CPU copy of it on every use. */
            detach_idle_until_locked(cap_bytes_ - byte_size, dead);
            detach_surplus_idle(entries_, used_bytes_, idle_limit_, lru_epoch, dead);
            entry->key = key;
            entry->byte_size = byte_size;
            entry->lru_epoch = lru_epoch;
            entries_.push_back(entry);
            used_bytes_ += byte_size;
            result = entry;
        }
        dead.clear();
        return result;
    }

    inline std::shared_ptr<NativeIoAccelVramEntry> lookup(const NativeIoAccelVramCacheKey &key,
                                                          uint64_t lru_epoch) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!enabled_ || !valid_key(key, 1ull)) return {};
        for (const auto &entry : entries_) {
            if (entry->key == key) {
                entry->lru_epoch = lru_epoch;
                return entry;
            }
        }
        return {};
    }

    inline size_t evict_idle(uint64_t target_bytes = 0ull) {
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        size_t evicted = 0u;
        {
            std::lock_guard<std::mutex> lock(mu_);
            while (used_bytes_ > target_bytes) {
                auto victim = oldest_idle_locked();
                if (victim == entries_.end()) break;
                used_bytes_ -= std::min<uint64_t>(used_bytes_, (*victim)->byte_size);
                dead.push_back(std::move(*victim));
                entries_.erase(victim);
                ++evicted;
            }
        }
        dead.clear();
        return evicted;
    }

    inline size_t flush_idle() { return evict_idle(0ull); }

    inline bool commit_admitted(uint32_t iosurface_id, uint32_t width, uint32_t height,
                                uint32_t bytes_per_row, uint64_t bo_bytes, uint64_t now_ns) {
        auto entry = std::make_shared<NativeIoAccelVramEntry>();
        entry->byte_size = bo_bytes;
        entry->buffer.size = bo_bytes;
        return static_cast<bool>(insert(legacy_key(iosurface_id, width, height, bytes_per_row,
                                                   bo_bytes), entry, now_ns));
    }

    inline bool record_sighting_and_should_admit(uint32_t iosurface_id, uint32_t width,
                                                 uint32_t height, uint32_t bytes_per_row,
                                                 uint64_t bo_bytes, uint64_t now_ns) {
        return commit_admitted(iosurface_id, width, height, bytes_per_row, bo_bytes, now_ns);
    }

    inline bool is_admitted(uint32_t iosurface_id, uint32_t width, uint32_t height,
                            uint32_t bytes_per_row) const {
        if (iosurface_id == 0u) return false;
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto &entry : entries_) {
            if (entry->key.iosurface_id == iosurface_id && entry->key.width == width &&
                entry->key.height == height && entry->key.stride_bytes == bytes_per_row) return true;
        }
        return false;
    }

    inline void invalidate(uint32_t iosurface_id) {
        std::vector<std::shared_ptr<NativeIoAccelVramEntry>> dead;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (auto it = entries_.begin(); it != entries_.end();) {
                if ((*it)->key.iosurface_id == iosurface_id) {
                    used_bytes_ -= std::min<uint64_t>(used_bytes_, (*it)->byte_size);
                    dead.push_back(std::move(*it));
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        dead.clear();
    }

    inline uint64_t used_bytes() const {
        std::lock_guard<std::mutex> lock(mu_);
        return used_bytes_;
    }

    inline size_t active_count() const {
        std::lock_guard<std::mutex> lock(mu_);
        return entries_.size();
    }

private:
    static inline NativeIoAccelVramCacheKey legacy_key(uint32_t iosurface_id, uint32_t width,
                                                       uint32_t height, uint32_t stride,
                                                       uint64_t bytes) {
        NativeIoAccelVramCacheKey key = {};
        key.iosurface_id = iosurface_id;
        key.width = width;
        key.height = height;
        key.stride_bytes = stride;
        key.alloc_size = std::max<uint64_t>(bytes, static_cast<uint64_t>(stride) * height);
        key.pixel_format = 1u;
        return key;
    }

    static inline bool valid_key(const NativeIoAccelVramCacheKey &key, uint64_t byte_size) {
        if (key.iosurface_id == 0u || key.width == 0u || key.height == 0u ||
            key.stride_bytes == 0u || key.alloc_size == 0ull || key.pixel_format == 0u ||
            byte_size == 0ull) return false;
        const uint64_t rows = static_cast<uint64_t>(key.stride_bytes) * key.height;
        return rows / key.height == key.stride_bytes && key.alloc_size >= rows;
    }

    using EntryIterator = std::vector<std::shared_ptr<NativeIoAccelVramEntry>>::iterator;

    EntryIterator oldest_idle_locked() {
        EntryIterator victim = entries_.end();
        for (auto it = entries_.begin(); it != entries_.end(); ++it) {
            if ((*it).use_count() != 1u) continue;
            if (victim == entries_.end() || (*it)->lru_epoch < (*victim)->lru_epoch) victim = it;
        }
        return victim;
    }

    void detach_idle_until_locked(uint64_t target_bytes,
                                  std::vector<std::shared_ptr<NativeIoAccelVramEntry>> &dead) {
        while (used_bytes_ > target_bytes) {
            auto victim = oldest_idle_locked();
            if (victim == entries_.end()) break;
            used_bytes_ -= std::min<uint64_t>(used_bytes_, (*victim)->byte_size);
            dead.push_back(std::move(*victim));
            entries_.erase(victim);
        }
    }

    mutable std::mutex mu_;
    uint64_t cap_bytes_ = kIoAccelVramCacheCapAppBytes;
    uint64_t used_bytes_ = 0ull;
    size_t idle_limit_ = kSurfaceCacheIdleApp;
    bool enabled_ = true;
    std::vector<std::shared_ptr<NativeIoAccelVramEntry>> entries_;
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
        /* A zero seed is the mirror/host-import sentinel for contents that have
         * never been made coherent.  Preserve the read-lock pageoff contract
         * even when a cache wrapper happens to carry the same zero seed. */
        if (cur_seed == 0u) return !is_full_overwrite;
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

/* ---- Bounded shared host_import resource cache ---- */

inline constexpr uint64_t kHostImportCacheCapAppBytes = 64ull * 1024ull * 1024ull;
inline constexpr uint64_t kHostImportCacheCapWsBytes  = 128ull * 1024ull * 1024ull;

inline bool native_host_import_cache_env_enabled(const char *env_value) {
    return !(env_value && env_value[0] == '1' && env_value[1] == '\0');
}

inline constexpr uint64_t native_host_import_cache_byte_cap(bool is_windowserver) {
    return is_windowserver ? kHostImportCacheCapWsBytes : kHostImportCacheCapAppBytes;
}

struct NativeHostImportCacheKey {
    uint32_t  iosurface_id = 0u;
    uint32_t  plane = 0u;
    uintptr_t surf_base = 0u;
    uint64_t  alloc_size = 0ull;
    uint32_t  bytes_per_row = 0u;
    uint64_t  plane_offset = 0ull;
    uint32_t  width = 0u;
    uint32_t  height = 0u;
    uint32_t  pixel_format = 0u;
};

inline bool operator==(const NativeHostImportCacheKey &a, const NativeHostImportCacheKey &b) {
    return a.iosurface_id == b.iosurface_id && a.plane == b.plane &&
           a.surf_base == b.surf_base && a.alloc_size == b.alloc_size &&
           a.bytes_per_row == b.bytes_per_row && a.plane_offset == b.plane_offset &&
           a.width == b.width && a.height == b.height && a.pixel_format == b.pixel_format;
}

struct NativeHostImportEntry {
    NativeHostImportCacheKey key = {};
    NativeBuffer buffer = {};
    uint64_t buffer_offset = 0ull;
    uint64_t byte_size = 0ull;
    uint32_t locked_seed = 0u;
    std::shared_ptr<NativeSurfaceLayout> surface_layout;
    uint32_t linear_pitch_bytes = 0u;
    uint64_t linear_slice_bytes = 0ull;
    uint64_t lru_epoch = 0ull;
    std::shared_ptr<HostImportSurfaceState> surface_state;
    std::shared_ptr<std::mutex> surface_state_mu;
    bool cacheable_surface = true;
    void *surface_ref = nullptr;
    void (*surface_retain)(void *) = nullptr;
    void (*surface_release)(void *) = nullptr;
    std::function<void(NativeBuffer &)> retire_callback;

    ~NativeHostImportEntry();
};

class NativeHostImportCache {
public:
    explicit NativeHostImportCache(uint64_t cap_bytes = kHostImportCacheCapAppBytes,
                                   bool enabled = true);

    void set_cap_bytes(uint64_t cap_bytes);
    void set_idle_limit(size_t limit) {
        std::lock_guard<std::mutex> lock(mu_);
        idle_limit_ = limit;
    }
    uint64_t cap_bytes() const;
    bool enabled() const;
    void set_enabled(bool enabled);
    void clear();

    std::shared_ptr<NativeHostImportEntry> lookup(const NativeHostImportCacheKey &key,
                                                  uint64_t lru_epoch);
    std::shared_ptr<NativeHostImportEntry> insert(
        const NativeHostImportCacheKey &key,
        const std::shared_ptr<NativeHostImportEntry> &entry,
        uint64_t lru_epoch);

    size_t evict_idle(uint64_t target_bytes = 0ull);
    size_t flush_idle();
    void invalidate(uint32_t iosurface_id);
    uint64_t used_bytes() const;
    size_t active_count() const;

private:
    static bool valid_key(const NativeHostImportCacheKey &key, uint64_t byte_size);
    using EntryIterator = std::vector<std::shared_ptr<NativeHostImportEntry>>::iterator;

    EntryIterator oldest_idle_locked();
    void detach_idle_until_locked(uint64_t target_bytes,
                                  std::vector<std::shared_ptr<NativeHostImportEntry>> &dead);
    void invalidate_mismatched_locked(const NativeHostImportCacheKey &key,
                                      std::vector<std::shared_ptr<NativeHostImportEntry>> &dead);

    mutable std::mutex mu_;
    uint64_t cap_bytes_ = kHostImportCacheCapAppBytes;
    uint64_t used_bytes_ = 0ull;
    size_t idle_limit_ = kSurfaceCacheIdleApp;
    bool enabled_ = true;
    std::vector<std::shared_ptr<NativeHostImportEntry>> entries_;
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

    /* A cached backing can be adopted by a new texture wrapper after a partial
     * IOSurface update.  Force the first consumer to invalidate the GPU texture
     * cache even when selector 60 reports an unchanged IOSurface seed. */
    inline void mark_cached_reuse_needs_gl2_inv() {
        needs_gl2_inv = true;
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
 * and alloc_size <= kMaxHostImportSpanBytes (4 GiB). */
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
    if (plan_path == IoSurfaceBackingPath::Rejected ||
        plan_path == IoSurfaceBackingPath::CpuMirror ||
        plan_path == IoSurfaceBackingPath::ProtectedGpuOnly ||
        bpe == 0u || (bytes_per_row % bpe) != 0u) {
        return false;
    }
    return iosurface_host_import_eligible(alloc_size, bytes_per_row, base_addr);
}

/* Planar IOSurface host_import admission: the plane offset is deliberately stricter than the
 * generic 4-byte bounds check. GFX12 shifts the imported VA by 8 and truncates bits [7:0]. */
inline bool iosurface_planar_host_import_allowed(IoSurfaceBackingPath plan_path,
                                                 uint64_t alloc_size,
                                                 uint32_t bytes_per_row,
                                                 uint32_t bpe,
                                                 uintptr_t surf_base,
                                                 uintptr_t plane_base,
                                                 uint64_t span,
                                                 size_t *out_plane_offset) {
    if (out_plane_offset) *out_plane_offset = 0u;
    if (plan_path != IoSurfaceBackingPath::HostImport || bpe == 0u ||
        (bytes_per_row % bpe) != 0u) {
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

/* CPU-mirror admission for planar surfaces whose offset is valid for CPU addressing but not for
 * GFX12 host_import. This path intentionally does not relax iosurface_planar_host_import_allowed. */
inline bool iosurface_planar_cpu_mirror_allowed(IoSurfaceBackingPath plan_path,
                                                uint64_t alloc_size,
                                                uint32_t bytes_per_row,
                                                uint32_t bpe,
                                                uintptr_t surf_base,
                                                uintptr_t plane_base,
                                                uint64_t span,
                                                size_t *out_plane_offset) {
    if (out_plane_offset) *out_plane_offset = 0u;
    if (plan_path != IoSurfaceBackingPath::CpuMirror || bpe == 0u ||
        (bytes_per_row % bpe) != 0u || surf_base == 0u ||
        (surf_base % kPageBytes) != 0u || alloc_size == 0ull ||
        alloc_size > kMaxHostImportSpanBytes) {
        return false;
    }
    size_t off = 0u;
    if (!iosurface_locked_plane_bounds_ok(surf_base, plane_base, span, alloc_size, &off)) {
        return false;
    }
    if ((off & 3u) != 0u) {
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

enum class DrawablePresentMode : uint8_t {
    Immediate            = 0u,
    AtTime               = 1u,
    AfterMinimumDuration = 2u,
};

inline DrawablePresentMode resolve_drawable_present_mode(double present_time,
                                                         double min_duration) {
    if (std::isfinite(min_duration) && min_duration > 0.0) {
        return DrawablePresentMode::AfterMinimumDuration;
    }
    if (std::isfinite(present_time) && present_time > 0.0) {
        return DrawablePresentMode::AtTime;
    }
    return DrawablePresentMode::Immediate;
}

inline int64_t compute_drawable_present_delay_ns(double now_sec,
                                                 double present_time,
                                                 double min_duration,
                                                 double &out_target_sec) {
    const double safe_now = std::isfinite(now_sec) ? now_sec : 0.0;
    const auto mode = resolve_drawable_present_mode(present_time, min_duration);
    if (mode == DrawablePresentMode::Immediate) {
        out_target_sec = safe_now;
        return 0;
    }
    const double target = (mode == DrawablePresentMode::AfterMinimumDuration)
                              ? (safe_now + min_duration)
                              : present_time;
    if (!std::isfinite(target) || target <= safe_now) {
        out_target_sec = (std::isfinite(target) && target > 0.0) ? target : safe_now;
        return 0;
    }
    out_target_sec = target;
    const double delta_ns = (target - safe_now) * 1e9;
    constexpr double kMaxInt64Ns = 9.2233720368547747e18; /* largest double <= INT64_MAX */
    if (!std::isfinite(delta_ns) || delta_ns >= kMaxInt64Ns) {
        return std::numeric_limits<int64_t>::max();
    }
    const int64_t ns = static_cast<int64_t>(std::llround(delta_ns));
    return ns > 0 ? ns : 0;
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

/* Kernel SDMA pageon writes VRAM behind GFX GL2; invalidate GL2 before GPU reads. */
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
