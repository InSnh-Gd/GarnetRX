// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure state machine and policy decisions for IOAccelResource2 / GarnetVidMemory
// VRAM backing, Full-BAR vs Small-BAR placement, lock-order invariants, SDMA
// pageon/pageoff skipping, and refcounted GarnetSharedVramBo lifecycle.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_boot_default_pure.h"
#include "garnet_ioaccel_offsets_pure.h"

namespace garnet_ioaccel {

constexpr uint32_t kLinearPitchAlign       = 256u;
constexpr uint64_t kVramPageSize           = 4096ull;
constexpr uint64_t kTiled64kAlign          = 65536ull;
constexpr uint64_t kDcc256kAlign           = 256ull * 1024ull; // Matches DCN4 DML2.1 / VMID 15 FRAG=6 256 KiB leaf PTEs.
constexpr uint64_t kDccZeroLinearBytes     = 1ull << 20;       // 1 MiB (256-page) read-only zero source window in VMID 0 GART.
constexpr uint8_t  kSwizzleLinear          = 0u;
constexpr uint8_t  kSwizzle64k2d           = 3u;
constexpr uint8_t  kDccMaxBlock64B         = 0u;
constexpr uint8_t  kDccMaxBlock128B        = 1u;
constexpr uint8_t  kDccMaxBlock256B        = 2u;
constexpr uint32_t kTiledMinDimPx          = 64u;
constexpr uint64_t kMaxIoAccelBoBytes      = 512ull << 20;
constexpr uint64_t kDccGartWindowBytes     = 128ull << 20; // Dedicated VMID 0 GART PTE.D=1 window for SDMA7 DCC detile/tile.
constexpr uint64_t kVisHeadroomBytes       = 64ull << 20; // Preserve visible headroom on Full-BAR before spilling to hi.
constexpr uint64_t kProducerWaitTimeoutNs  = 2000000000ull; // 2000 ms bounded wait on producer timeline.
constexpr uint32_t kPagingStageChunkBytes  = 16u * 1024u * 1024u;
constexpr uint32_t kMaxSurfaceDim          = 16384u;
constexpr int32_t  kIoSuccess              = 0;
constexpr int32_t  kIoTimeout              = static_cast<int32_t>(0xE00002D6u);

// Default-ON unless garnet-ioaccel-res=0 is passed on boot-args.
constexpr bool ioaccel_res_boot_enabled(bool argPresent, uint32_t argVal) {
    return garnetboot::on_unless_zero(argPresent, argVal);
}

// Default-ON unless garnet-tiled-scanout=0 is passed on boot-args.
constexpr bool tiled_scanout_boot_enabled(bool argPresent, uint32_t argVal) {
    return garnetboot::on_unless_zero(argPresent, argVal);
}

// Default-ON unless garnet-dcc-scanout=0 is passed on boot-args.
constexpr bool dcc_scanout_boot_enabled(bool argPresent, uint32_t argVal) {
    return garnetboot::on_unless_zero(argPresent, argVal);
}

// Passive probing runs while boot-arg enabled, GPU not hung, and prober not failed.
constexpr bool ioaccel_res_can_probe(bool bootOn, bool gpuHung, ProbeState probeState) {
    return bootOn && !gpuHung && probeState != ProbeState::kFailed;
}

// Advertise RDNA4N_CAP_IOACCEL_RES during kUnprobed/kProbing/kValid (withheld when
// garnet-ioaccel-res=0, GPU hung, or kFailed) so early daemons like WindowServer
// that cache GET_INFO once at device init still enter ioaccel_vram once kValid latches.
constexpr bool ioaccel_res_cap_advertised(bool bootOn, bool gpuHung, ProbeState probeState) {
    return ioaccel_res_can_probe(bootOn, gpuHung, probeState);
}

// Fail-closed activation: VRAM takeover activates ONLY after GarnetOffsetProber
// proves all core pointer offsets and reaches kValid (never in kUnprobed/kProbing).
constexpr bool ioaccel_res_active(bool bootOn, bool gpuHung, ProbeState probeState) {
    return bootOn && !gpuHung && probeState == ProbeState::kValid;
}

// Gate legacy res62_flow kResShortcutBit behind !ioaccelResActive.
constexpr bool res62_should_shortcut(bool legacyShortcutSwitch, bool ioaccelResActive) {
    return legacyShortcutSwitch && !ioaccelResActive;
}

// Resolve IOAccelMemory::getLength() call target: accept direct family vtable pointers
// (raw IOAccelSysMemory/IOAccelVidMemory or BootKC late-bind) and verified subclasses
// (GarnetSysMemory/GarnetVidMemory AuxKC forwarder thunks) by falling back to the
// validated IOAcceleratorFamily2 base getter when OSMetaClass ancestry matches.
enum class MemLenTarget : uint8_t {
    kReject         = 0u,
    kCallSlotFn     = 1u,
    kCallSysMemBase = 2u,
    kCallVidMemBase = 3u,
};

constexpr MemLenTarget select_mem_get_length_target(uint64_t fnAddr, uint64_t sysFn,
                                                    uint64_t vidFn, bool isSysMeta,
                                                    bool isVidMeta) {
    if (fnAddr == 0ull) return MemLenTarget::kReject;
    if ((sysFn != 0ull && fnAddr == sysFn) || (vidFn != 0ull && fnAddr == vidFn)) {
        return MemLenTarget::kCallSlotFn;
    }
    if (isSysMeta && sysFn != 0ull) return MemLenTarget::kCallSysMemBase;
    if (isVidMeta && vidFn != 0ull) return MemLenTarget::kCallVidMemBase;
    return MemLenTarget::kReject;
}

constexpr uint32_t align_up_256(uint32_t v) {
    return (v == 0u || v > (0xFFFFFFFFu - (kLinearPitchAlign - 1u)))
               ? 0u
               : ((v + (kLinearPitchAlign - 1u)) & ~(kLinearPitchAlign - 1u));
}

constexpr uint64_t align_up_page(uint64_t v) {
    return (v == 0ull || v > (0xFFFFFFFFFFFFFFFFull - (kVramPageSize - 1ull)))
               ? 0ull
               : ((v + (kVramPageSize - 1ull)) & ~(kVramPageSize - 1ull));
}

// Detect multi-plane / multi-slice IOSurfaces (e.g. NV12/P010) whose SysMem backing spans
// beyond plane 0 (`align_up_page(height * surfBpr)`), so single-plane vramPitch expansion never drops chroma.
// When `planeCount == 1u` is positively confirmed from the live IOSurface, do not falsely reject
// single-plane surfaces with extra allocation padding (e.g. kIOSurfaceAllocSize / 64K alignment).
// When `planeCount == 0u` (unknown / getter unavailable), retain the conservative size heuristic.
constexpr bool is_multiplane_iosurface(uint32_t planeCount, uint32_t surfBpr,
                                       uint32_t height, uint64_t sysMemLen) {
    if (planeCount > 1u) return true;
    if (planeCount == 1u) return false;
    if (surfBpr != 0u && height != 0u && sysMemLen != 0ull) {
        const uint64_t plane0Bytes = static_cast<uint64_t>(surfBpr) * static_cast<uint64_t>(height);
        const uint64_t plane0Aligned = align_up_page(plane0Bytes);
        if (plane0Aligned != 0ull &&
            plane0Aligned <= 0xFFFFFFFFFFFFFFFFull - kVramPageSize &&
            sysMemLen > plane0Aligned + kVramPageSize) {
            return true;
        }
    }
    return false;
}

// VidMemory-side multi-plane check: GarnetVidMemory allocates `align_up_page(align_up_256(surfBpr) * height)`
// for single-plane 64B/16B-aligned IOSurfaces, so compare against pitched VRAM bytes rather than raw surfBpr.
// When `planeCount == 1u` is positively confirmed from the live IOSurface, skip the size heuristic so
// padded single-plane surfaces (e.g. kIOSurfaceAllocSize / 64K-aligned padding) are not falsely rejected.
constexpr bool is_multiplane_vidmem(uint32_t planeCount, uint32_t surfBpr,
                                    uint32_t height, uint64_t vidMemLen) {
    if (planeCount > 1u) return true;
    if (planeCount == 1u) return false;
    if (surfBpr != 0u && height != 0u && vidMemLen != 0ull) {
        const uint32_t pitch = align_up_256(surfBpr);
        if (pitch == 0u) return true;
        const uint64_t plane0VramBytes = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(height);
        const uint64_t plane0VramAligned = align_up_page(plane0VramBytes);
        if (plane0VramAligned != 0ull &&
            plane0VramAligned <= 0xFFFFFFFFFFFFFFFFull - kVramPageSize &&
            vidMemLen > plane0VramAligned + kVramPageSize) {
            return true;
        }
    }
    return false;
}

struct LinearLayout {
    bool     ok        { false };
    uint32_t vramPitch { 0u };
    uint64_t allocSize { 0ull };
};

constexpr LinearLayout compute_linear_layout(uint32_t width, uint32_t height,
                                             uint32_t surfBpr, uint32_t bpp,
                                             uint64_t sysMemLen,
                                             uint32_t planeCount = 0u) {
    if (width == 0u || height == 0u || width > kMaxSurfaceDim || height > kMaxSurfaceDim) {
        return LinearLayout {};
    }
    if (is_multiplane_iosurface(planeCount, surfBpr, height, sysMemLen)) {
        return LinearLayout {};
    }
    const uint64_t minFromBpp = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpp);
    uint64_t rowBytes = static_cast<uint64_t>(surfBpr);
    if (minFromBpp > rowBytes) rowBytes = minFromBpp;
    if (rowBytes == 0ull || rowBytes > 0x10000000ull) {
        return LinearLayout {};
    }
    const uint32_t pitch = align_up_256(static_cast<uint32_t>(rowBytes));
    if (pitch == 0u) return LinearLayout {};

    uint64_t rawBytes = static_cast<uint64_t>(pitch) * static_cast<uint64_t>(height);
    if (sysMemLen > rawBytes && sysMemLen <= kMaxIoAccelBoBytes) {
        rawBytes = sysMemLen;
    }
    const uint64_t allocBytes = align_up_page(rawBytes);
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        return LinearLayout {};
    }
    return LinearLayout{ true, pitch, allocBytes };
}

// ---- GFX12 SW_64KB_2D layout & import swizzle negotiation ------------------

constexpr uint64_t align_up_64k(uint64_t v) {
    return (v == 0ull || v > (0xFFFFFFFFFFFFFFFFull - (kTiled64kAlign - 1ull)))
               ? 0ull
               : ((v + (kTiled64kAlign - 1ull)) & ~(kTiled64kAlign - 1ull));
}

constexpr uint64_t align_up_256k(uint64_t v) {
    return (v == 0ull || v > (0xFFFFFFFFFFFFFFFFull - (kDcc256kAlign - 1ull)))
               ? 0ull
               : ((v + (kDcc256kAlign - 1ull)) & ~(kDcc256kAlign - 1ull));
}

// Compute base alignment and allocation size for an Inline DCC BO: rounds up to
// 256 KiB so DCN4 MMHUB VMID 15 hits 100% FRAG=6 (256 KiB) leaf PTEs, and rejects
// allocations exceeding the 128 MiB VMID 15 slot / VMID 0 DCC GART window.
constexpr bool compute_dcc_alloc_geometry(uint64_t rawAllocBytes,
                                          uint64_t rawAlign,
                                          bool effDcc,
                                          uint64_t *outBytes,
                                          uint64_t *outAlign) {
    if (outBytes) *outBytes = rawAllocBytes;
    if (outAlign) *outAlign = rawAlign;
    if (rawAllocBytes == 0ull) return false;
    if (!effDcc) return rawAllocBytes <= kMaxIoAccelBoBytes;
    const uint64_t alignedBytes = align_up_256k(rawAllocBytes);
    if (alignedBytes == 0ull || alignedBytes > kDccGartWindowBytes) return false;
    const uint64_t align = (rawAlign < kDcc256kAlign) ? kDcc256kAlign : rawAlign;
    if (outBytes) *outBytes = alignedBytes;
    if (outAlign) *outAlign = align;
    return true;
}

constexpr bool tiled_64k_2d_align(uint32_t bpe, uint32_t *outWAlign, uint32_t *outHAlign) {
    uint32_t wa = 0u, ha = 0u;
    switch (bpe) {
    case 1u:  wa = 256u; ha = 256u; break;
    case 2u:  wa = 256u; ha = 128u; break;
    case 4u:  wa = 128u; ha = 128u; break;
    case 8u:  wa = 128u; ha = 64u;  break;
    case 16u: wa = 64u;  ha = 64u;  break;
    default:  return false;
    }
    if (outWAlign) *outWAlign = wa;
    if (outHAlign) *outHAlign = ha;
    return true;
}

// Unambiguously infer scanout BPE (4 or 8) for tiled-eligible surfaces (>= 64x64).
// Returns 0 if stride is ambiguous or non-standard, failing closed to linear.
constexpr uint32_t infer_tiled_scanout_bpe(uint32_t width, uint32_t height, uint32_t surfBpr) {
    if (width < kTiledMinDimPx || height < kTiledMinDimPx ||
        width > kMaxSurfaceDim || height > kMaxSurfaceDim || surfBpr == 0u) {
        return 0u;
    }
    const uint64_t b4 = static_cast<uint64_t>(width) * 4ull;
    const uint32_t b4Max = align_up_256(static_cast<uint32_t>(b4));
    if (b4Max != 0u && surfBpr >= b4 && surfBpr <= b4Max && (surfBpr % 4u) == 0u) {
        return 4u;
    }
    const uint64_t b8 = static_cast<uint64_t>(width) * 8ull;
    if (b8 <= 0x10000000ull) {
        const uint32_t b8Max = align_up_256(static_cast<uint32_t>(b8));
        if (b8Max != 0u && surfBpr >= b8 && surfBpr <= b8Max && (surfBpr % 8u) == 0u) {
            return 8u;
        }
    }
    return 0u;
}

struct Tiled64k2dLayout {
    bool     ok            { false };
    uint32_t bpe           { 0u };
    uint32_t pitchPx       { 0u };
    uint32_t vramPitch     { 0u };
    uint32_t alignedHeight { 0u };
    uint64_t allocSize     { 0ull };
    uint64_t baseAlign     { kTiled64kAlign };
};

constexpr Tiled64k2dLayout compute_tiled_64k_2d_layout(uint32_t width, uint32_t height,
                                                       uint32_t surfBpr, uint32_t bpe,
                                                       uint64_t sysMemLen = 0ull,
                                                       uint32_t planeCount = 0u) {
    if (width < kTiledMinDimPx || height < kTiledMinDimPx ||
        width > kMaxSurfaceDim || height > kMaxSurfaceDim) {
        return Tiled64k2dLayout {};
    }
    if (is_multiplane_iosurface(planeCount, surfBpr, height, sysMemLen)) {
        return Tiled64k2dLayout {};
    }
    uint32_t wa = 0u, ha = 0u;
    if (!tiled_64k_2d_align(bpe, &wa, &ha)) {
        return Tiled64k2dLayout {};
    }
    if (surfBpr == 0u || (surfBpr % bpe) != 0u) {
        return Tiled64k2dLayout {};
    }
    const uint64_t minRowBytes = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpe);
    if (static_cast<uint64_t>(surfBpr) < minRowBytes) {
        return Tiled64k2dLayout {};
    }

    const uint32_t pitchPx = (width + (wa - 1u)) & ~(wa - 1u);
    const uint32_t alignedH = (height + (ha - 1u)) & ~(ha - 1u);
    if (pitchPx == 0u || alignedH == 0u) return Tiled64k2dLayout {};
    const uint64_t pitchBytes64 = static_cast<uint64_t>(pitchPx) * static_cast<uint64_t>(bpe);
    if (pitchBytes64 == 0ull || pitchBytes64 > 0x10000000ull ||
        pitchBytes64 < static_cast<uint64_t>(surfBpr)) {
        return Tiled64k2dLayout {};
    }
    const uint64_t rawBytes = pitchBytes64 * static_cast<uint64_t>(alignedH);
    const uint64_t allocBytes = align_up_64k(rawBytes);
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        return Tiled64k2dLayout {};
    }
    return Tiled64k2dLayout{
        true, bpe, pitchPx, static_cast<uint32_t>(pitchBytes64),
        alignedH, allocBytes, kTiled64kAlign,
    };
}

constexpr uint32_t kImportStatusPageonDoneBit = (1u << 22);

constexpr uint32_t encode_import_status(uint32_t code, uint8_t swizzleMode,
                                        bool dcc = false,
                                        uint8_t dccMaxBlk = kDccMaxBlock256B,
                                        bool pageonDone = false) {
    uint32_t st = (code & 0x0000FFFFu) | ((static_cast<uint32_t>(swizzleMode) & 0x7u) << 16);
    if (dcc && swizzleMode == kSwizzle64k2d) {
        st |= (1u << 19) | ((static_cast<uint32_t>(dccMaxBlk) & 0x3u) << 20);
    }
    if (pageonDone && (code & 0x0000FFFFu) == 0u) {
        st |= kImportStatusPageonDoneBit;
    }
    return st;
}

enum class ImportSwizzleReject : uint8_t {
    kNone          = 0u,
    kClientNoTiled = 1u, // existing BO is SW_64KB_2D, importer omitted ALLOW_TILED_64K_2D
    kClientNoDcc   = 2u, // existing BO has GFX12 Inline DCC, importer omitted ALLOW_DCC_64K_2D
    kBadGeom       = 3u, // existing BO geometry/bpe invalid or linear BO marked DCC
};

constexpr bool import_swizzle_reject_is_unsupported(ImportSwizzleReject r) {
    return r == ImportSwizzleReject::kClientNoTiled || r == ImportSwizzleReject::kClientNoDcc;
}

// Negotiate swizzle mode and GFX12 Inline DCC on IOACCEL_RES_IMPORT with cross-process safety:
//   - If an existing BO is SW_64KB_2D and importer omits ALLOW_TILED_64K_2D, reject with
//     ImportSwizzleReject::kClientNoTiled (RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED) so the linear-only
//     importer falls back to standin + SDMA7 detile pageoff.
//   - If an existing BO is DCC-compressed and importer omits ALLOW_DCC_64K_2D (e.g. ShaderWrite
//     storage image client attaching after a DCC creator), reject with
//     ImportSwizzleReject::kClientNoDcc (RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED) so non-DCC importers
//     never alias a DCC BO without PTE.DCC=1. In-place kernel DCC decompress/demotion is
//     intentionally deferred: an active DCC BO may already be mapped in WindowServer/sibling VMIDs
//     with PTE.DCC=1 or scanned out by DCN 4.01 HUBP (DCC_EN=1), requiring synchronized cross-VMID
//     PTE invalidation and DCN flip quiesce validated on live hardware.
//   - If an existing BO is non-DCC (linear or SW_64KB_2D created by a ShaderWrite/non-DCC client),
//     preserve non-DCC so WindowServer and DCC-aware clients import cleanly without reinterpreting.
//   - For new BOs, admit SW_64KB_2D iff kernelTiledOn && clientAllowsTiled && infer_tiled_scanout_bpe != 0,
//     and admit Inline DCC iff additionally kernelDccOn && clientAllowsDcc.
constexpr bool resolve_import_swizzle_dcc(bool kernelTiledOn, bool kernelDccOn,
                                          bool clientAllowsTiled, bool clientAllowsDcc,
                                          bool clientPrefers128B,
                                          bool hasExistingBo, uint8_t existingSwMode,
                                          bool existingDcc, uint8_t existingDccMaxBlk,
                                          uint32_t width, uint32_t height, uint32_t surfBpr,
                                          uint32_t *outBpe, uint8_t *outSwMode,
                                          bool *outDcc, uint8_t *outDccMaxBlk,
                                          ImportSwizzleReject *outReject = nullptr) {
    if (outBpe) *outBpe = 0u;
    if (outSwMode) *outSwMode = kSwizzleLinear;
    if (outDcc) *outDcc = false;
    if (outDccMaxBlk) *outDccMaxBlk = kDccMaxBlock256B;
    if (outReject) *outReject = ImportSwizzleReject::kNone;

    if (hasExistingBo) {
        if (existingSwMode == kSwizzle64k2d) {
            if (!clientAllowsTiled) {
                if (outReject) *outReject = ImportSwizzleReject::kClientNoTiled;
                return false;
            }
            if (existingDcc && !clientAllowsDcc) {
                if (outReject) *outReject = ImportSwizzleReject::kClientNoDcc;
                return false;
            }
            const uint32_t bpe = infer_tiled_scanout_bpe(width, height, surfBpr);
            if (bpe == 0u) {
                if (outReject) *outReject = ImportSwizzleReject::kBadGeom;
                return false;
            }
            if (outBpe) *outBpe = bpe;
            if (outSwMode) *outSwMode = kSwizzle64k2d;
            if (outDcc) *outDcc = existingDcc;
            if (outDccMaxBlk) {
                *outDccMaxBlk = existingDcc ? existingDccMaxBlk : kDccMaxBlock256B;
            }
            return true;
        }
        if (existingDcc) {
            if (outReject) *outReject = ImportSwizzleReject::kBadGeom;
            return false;
        }
        return true;
    }
    if (kernelTiledOn && clientAllowsTiled) {
        const uint32_t bpe = infer_tiled_scanout_bpe(width, height, surfBpr);
        if (bpe != 0u) {
            const bool useDcc = kernelDccOn && clientAllowsDcc;
            if (outBpe) *outBpe = bpe;
            if (outSwMode) *outSwMode = kSwizzle64k2d;
            if (outDcc) *outDcc = useDcc;
            if (outDccMaxBlk) {
                *outDccMaxBlk = (useDcc && clientPrefers128B) ? kDccMaxBlock128B
                                                              : kDccMaxBlock256B;
            }
            return true;
        }
    }
    return true;
}

constexpr bool resolve_import_swizzle(bool kernelTiledOn, bool clientAllowsTiled,
                                      bool hasExistingBo, uint8_t existingSwMode,
                                      uint32_t width, uint32_t height, uint32_t surfBpr,
                                      uint32_t *outBpe, uint8_t *outSwMode) {
    return resolve_import_swizzle_dcc(kernelTiledOn, false, clientAllowsTiled, false, false,
                                      hasExistingBo, existingSwMode, false, kDccMaxBlock256B,
                                      width, height, surfBpr, outBpe, outSwMode, nullptr, nullptr);
}

// ---- Full-BAR vs Small-BAR placement policy --------------------------------
enum class VramPoolChoice : uint8_t {
    kNone    = 0u,
    kVisible = 1u,
    kHigh    = 2u,
};

constexpr VramPoolChoice choose_vram_pool(bool fullBar, bool isScanout,
                                          uint64_t visFree, uint64_t hiFree,
                                          uint64_t allocBytes,
                                          uint64_t visHeadroom = kVisHeadroomBytes) {
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes) {
        return VramPoolChoice::kNone;
    }
    if (isScanout) {
        return (visFree >= allocBytes) ? VramPoolChoice::kVisible : VramPoolChoice::kNone;
    }
    if (!fullBar) {
        // Small-BAR (256 MiB BAR0): protect visible pool for DCN scanout and kernel IBs.
        return (hiFree >= allocBytes) ? VramPoolChoice::kHigh : VramPoolChoice::kNone;
    }
    // Full-BAR: prefer visible pool while headroom remains, spill to hi pool if tight.
    if (visFree >= allocBytes && (visFree - allocBytes) >= visHeadroom) {
        return VramPoolChoice::kVisible;
    }
    if (hiFree >= allocBytes) {
        return VramPoolChoice::kHigh;
    }
    if (visFree >= allocBytes) {
        return VramPoolChoice::kVisible;
    }
    return VramPoolChoice::kNone;
}

// Secondary pool retry when the primary pool is fragmented despite sufficient aggregate bytes.
constexpr VramPoolChoice fallback_vram_pool(VramPoolChoice primary, bool fullBar, bool isScanout,
                                            uint64_t visFree, uint64_t hiFree,
                                            uint64_t allocBytes) {
    if (allocBytes == 0ull || allocBytes > kMaxIoAccelBoBytes || isScanout) {
        return VramPoolChoice::kNone;
    }
    if (primary == VramPoolChoice::kVisible && hiFree >= allocBytes) {
        return VramPoolChoice::kHigh;
    }
    if (primary == VramPoolChoice::kHigh && fullBar && visFree >= allocBytes) {
        return VramPoolChoice::kVisible;
    }
    return VramPoolChoice::kNone;
}

// Non-scanout visible VRAM BOs use full 48-bit GPU MC / BAR0 offsets (including >4 GiB on 16/24/32 GiB
// Full-BAR GPUs) and only require 256B alignment, visible-span bounds, and console non-overlap.
constexpr bool visible_vram_range_ok(uint64_t mc, uint64_t size,
                                     uint64_t vramStart, uint64_t visibleVramSize,
                                     uint64_t consoleMc, uint64_t consoleSize) {
    if (size == 0ull || (mc & (kLinearPitchAlign - 1ull)) != 0ull) return false;
    if (vramStart == 0ull || visibleVramSize == 0ull) return false;
    if (mc < vramStart || mc > 0xFFFFFFFFFFFFFFFFull - size) return false;
    const uint64_t off = mc - vramStart;
    if (off > visibleVramSize || size > visibleVramSize - off) return false;
    const uint64_t end = mc + size;
    if (consoleSize != 0ull && consoleMc <= 0xFFFFFFFFFFFFFFFFull - consoleSize) {
        const uint64_t consoleEnd = consoleMc + consoleSize;
        if (mc < consoleEnd && end > consoleMc) return false;
    }
    return true;
}

constexpr bool visible_console_hi_ok(uint64_t mc, uint64_t size,
                                     uint64_t consoleMc, uint64_t consoleSize,
                                     uint32_t consoleHi) {
    if (size == 0ull || (mc & (kLinearPitchAlign - 1ull)) != 0ull) return false;
    if (mc > 0xFFFFFFFFFFFFFFFFull - size) return false;
    const uint64_t end = mc + size;
    if (static_cast<uint32_t>(mc >> 32) != consoleHi) return false;
    if (static_cast<uint32_t>((end - 1ull) >> 32) != consoleHi) return false;
    if (consoleSize != 0ull && consoleMc <= 0xFFFFFFFFFFFFFFFFull - consoleSize) {
        const uint64_t consoleEnd = consoleMc + consoleSize;
        if (mc < consoleEnd && end > consoleMc) return false;
    }
    return true;
}

// Compute BAR0 physical segment for GarnetVidMemory::getPhysicalSegment (slot 43).
// Non-visible (Small-BAR hi-pool) BOs fail closed with phys=0, len=0.
inline bool compute_physical_segment(bool boVis, uint64_t offset, uint64_t boSize,
                                     uint64_t vramStart, uint64_t bar0Phys, uint64_t bar0Size,
                                     uint64_t gpuMc, uint64_t *physOut, uint64_t *lenOut) {
    if (physOut) *physOut = 0ull;
    if (lenOut) *lenOut = 0ull;
    if (!boVis || boSize == 0ull || offset >= boSize || gpuMc < vramStart) return false;
    const uint64_t vramOff = gpuMc - vramStart;
    if (vramOff > bar0Size || boSize > bar0Size - vramOff) return false;
    const uint64_t segOff = vramOff + offset;
    if (bar0Phys > 0xFFFFFFFFFFFFFFFFull - segOff) return false;
    if (physOut) *physOut = bar0Phys + segOff;
    if (lenOut) *lenOut = boSize - offset;
    return true;
}

// CPU span for the Full-BAR fallback copy; bar0Va is DeviceContext::bar0.
inline bool bar0_fallback_span(uintptr_t bar0Va, uint64_t bar0CpuBound, uint64_t vramStart,
                               uint64_t vramMc, uint64_t bytes, uintptr_t *cpuOut) {
    if (cpuOut) *cpuOut = 0u;
    if (!cpuOut || bar0Va == 0u || bar0CpuBound == 0ull || vramStart == 0ull || bytes == 0ull) {
        return false;
    }
    if (vramMc < vramStart || vramMc > 0xFFFFFFFFFFFFFFFFull - bytes) {
        return false;
    }
    const uint64_t off = vramMc - vramStart;
    if (off > bar0CpuBound || bytes > bar0CpuBound - off) {
        return false;
    }
    const uintptr_t maxPtr = ~static_cast<uintptr_t>(0);
    if (off > static_cast<uint64_t>(maxPtr) || bytes > static_cast<uint64_t>(maxPtr)) {
        return false;
    }
    const uintptr_t offPtr = static_cast<uintptr_t>(off);
    const uintptr_t bytesPtr = static_cast<uintptr_t>(bytes);
    if (bar0Va > maxPtr - offPtr) return false;
    const uintptr_t startVa = bar0Va + offPtr;
    if (startVa > maxPtr - bytesPtr) return false;
    *cpuOut = startVa;
    return true;
}

// ---- Paging (pageon / pageoff) & row-stride transfer planning --------------
template <typename Descriptor, typename Direction, typename Transfer>
inline auto with_paging_descriptor(Descriptor &md, bool vramToSys, Direction out, Direction in,
                                   Transfer transfer) -> decltype(transfer()) {
    const Direction direction = vramToSys ? in : out;
    const auto prepared = md.prepare(direction);
    if (prepared != 0) return prepared;
    const auto result = transfer();
    const auto completed = md.complete(direction);
    return result != 0 ? result : completed;
}

enum class PagingAction : uint8_t {
    kSkipNoOp     = 0u,
    kSdmaTransfer = 1u,
    kBar0Fallback = 2u,
    kFailClosed   = 3u,
};

constexpr PagingAction decide_pageoff(bool gpuDirty, bool sdmaReady, bool gpuHung, bool boVis) {
    if (!gpuDirty) return PagingAction::kSkipNoOp;
    if (sdmaReady && !gpuHung) return PagingAction::kSdmaTransfer;
    if (boVis) return PagingAction::kBar0Fallback;
    return PagingAction::kFailClosed;
}

constexpr PagingAction decide_pageon(uint32_t curSeed, uint32_t lastSyncedSeed, bool vramValid,
                                     bool sdmaReady, bool gpuHung, bool boVis) {
    if (vramValid && curSeed == lastSyncedSeed) return PagingAction::kSkipNoOp;
    if (sdmaReady && !gpuHung) return PagingAction::kSdmaTransfer;
    if (boVis) return PagingAction::kBar0Fallback;
    return PagingAction::kFailClosed;
}

struct TransferPlan {
    bool     ok         { false };
    bool     bulkLinear { false };
    uint32_t rowBytes   { 0u };
    uint32_t vramPitch  { 0u };
    uint32_t surfBpr    { 0u };
    uint32_t rows       { 0u };
    uint64_t totalBytes { 0ull };
};

constexpr TransferPlan plan_paging_transfer(uint32_t vramPitch, uint32_t surfBpr,
                                            uint32_t height, uint64_t boSize, uint64_t mdLen,
                                            uint32_t planeCount = 0u) {
    if (boSize == 0ull || mdLen == 0ull) return TransferPlan {};
    if (vramPitch == surfBpr || (vramPitch == 0u && surfBpr == 0u)) {
        const uint64_t bytes = (boSize < mdLen) ? boSize : mdLen;
        return TransferPlan{ bytes != 0ull, true, 0u, vramPitch, surfBpr, height, bytes };
    }
    if (is_multiplane_iosurface(planeCount, surfBpr, height, mdLen)) {
        return TransferPlan {};
    }
    if (height == 0u || surfBpr == 0u || vramPitch == 0u) {
        return TransferPlan {};
    }
    const uint32_t rowBytes = (vramPitch < surfBpr) ? vramPitch : surfBpr;
    const uint64_t vramNeed = static_cast<uint64_t>(vramPitch) * static_cast<uint64_t>(height);
    const uint64_t mdNeed   = static_cast<uint64_t>(surfBpr) * static_cast<uint64_t>(height);
    if (vramNeed > boSize || mdNeed > mdLen) return TransferPlan {};
    return TransferPlan{ true, false, rowBytes, vramPitch, surfBpr, height,
                         static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(height) };
}

// Fail-closed producer wait policy for pageoff: never proceed to VRAM->SysMem copy on timeout.
constexpr int32_t producer_wait_result(bool gpuHung, bool hasTimeline, int32_t timelineRc,
                                       bool needGfx, int32_t gfxRc,
                                       bool needKcq, int32_t kcqRc) {
    if (gpuHung) return kIoSuccess;
    if (hasTimeline) {
        if (timelineRc == kIoSuccess) return kIoSuccess;
        if (timelineRc == kIoTimeout) return kIoTimeout;
    }
    if (needGfx && gfxRc != kIoSuccess) {
        return (gfxRc == kIoTimeout) ? kIoTimeout : gfxRc;
    }
    if (needKcq && kcqRc != kIoSuccess) {
        return (kcqRc == kIoTimeout) ? kIoTimeout : kcqRc;
    }
    return kIoSuccess;
}

// Quarantine VRAM allocation if zeroing timed out or left an unresolved SDMA fence.
constexpr bool should_quarantine_zero_failure(int32_t zrc, bool sdmaUnconfirmed) {
    return zrc == kIoTimeout || sdmaUnconfirmed;
}

// Select the coherent VRAM zeroing path for an ioaccel_vram BO:
// GFX12 Inline DCC BOs MUST zero through SDMA7 COPY_TILED_SUB_WINDOW (WRITE_CM=2)
// over a PTE.DCC=1 VMID 0 GART window so hardware DCC metadata is initialized
// coherently (CP_DMA ignores PTE.D on GFX12); non-DCC BOs use linear SDMA zeroing.
enum class IoAccelBoZeroPath : uint8_t {
    kSkip    = 0u,
    kSdma    = 1u,
    kSdmaDcc = 2u,
};

constexpr IoAccelBoZeroPath choose_ioaccel_bo_zero_path(bool needsZero, bool effDcc) {
    if (!needsZero) return IoAccelBoZeroPath::kSkip;
    return effDcc ? IoAccelBoZeroPath::kSdmaDcc : IoAccelBoZeroPath::kSdma;
}

// Pure tile-strip geometry for zeroing any 64 KiB-aligned GFX12 Inline DCC BO
// (<= 128 MiB) via SDMA7 COPY_TILED_SUB_WINDOW (bpe=4, SW_64KB_2D, WRITE_CM=2)
// from a 1 MiB read-only zero linear GART source window:
//   - Bulk: full 1 MiB chunks as 2048 x (128 * fullMiB) in 128-row (1 MiB) strips.
//   - Tail: remaining 1..15 64 KiB tiles at tailByteOffset as 128 x (128 * tailTiles).
struct DccZeroPlan {
    bool     valid             { false };
    uint32_t bulkWidthPx       { 0u };
    uint32_t bulkHeightPx      { 0u };
    uint32_t bulkStripHeightPx { 0u };
    uint64_t tailByteOffset    { 0ull };
    uint32_t tailWidthPx       { 0u };
    uint32_t tailHeightPx      { 0u };
};

constexpr bool plan_sdma7_dcc_zero(uint64_t sizeBytes,
                                   uint64_t maxWindowBytes,
                                   DccZeroPlan *out) {
    if (!out) return false;
    *out = DccZeroPlan {};
    if (sizeBytes == 0ull || maxWindowBytes == 0ull) return false;
    const uint64_t cap = (maxWindowBytes < kDccGartWindowBytes) ? maxWindowBytes : kDccGartWindowBytes;
    if (sizeBytes > cap || (sizeBytes & (kTiled64kAlign - 1ull)) != 0ull) return false;

    const uint64_t fullMiB = sizeBytes >> 20;
    const uint32_t tailTiles = static_cast<uint32_t>((sizeBytes & 0xFFFFFull) >> 16);
    if (fullMiB * 128ull > kMaxSurfaceDim) return false;
    if (tailTiles * 128u > kMaxSurfaceDim) return false;

    out->valid = true;
    if (fullMiB > 0ull) {
        out->bulkWidthPx       = 2048u;
        out->bulkHeightPx      = static_cast<uint32_t>(fullMiB * 128ull);
        out->bulkStripHeightPx = 128u;
    }
    if (tailTiles > 0u) {
        out->tailByteOffset = fullMiB << 20;
        out->tailWidthPx    = 128u;
        out->tailHeightPx   = tailTiles * 128u;
    }
    return true;
}

// Monotonically advance a per-BO IOSurface unlock seed without regressing backwards
// across overlapping PUBLISH_WRITE calls or clobbering a known non-zero seed with 0.
constexpr uint32_t advance_synced_seed(uint32_t prevSeed, uint32_t nextSeed) {
    if (nextSeed == 0u) return prevSeed;
    if (prevSeed == 0u) return nextSeed;
    return (static_cast<int32_t>(nextSeed - prevSeed) > 0) ? nextSeed : prevSeed;
}

// Decide whether IMPORT or SYNC_SEED must run SDMA pageon from CPU SysMem to VRAM.
// Suppresses spurious pageon while PUBLISH_WRITE is mid-dirtyLevel() or when the
// caller's observed IOSurface seed lags behind the already-synced VRAM seed.
constexpr bool should_pageon_for_seed(bool allowPageon,
                                      bool vramValid,
                                      bool gpuDirty,
                                      uint32_t publishDirtyInflight,
                                      uint32_t curSeed,
                                      uint32_t lastSyncedSeed) {
    if (!allowPageon) return false;
    if (!vramValid) return true;
    if (publishDirtyInflight > 0u) return false;
    if (curSeed == lastSyncedSeed) return false;
    if (curSeed == 0u) return !gpuDirty;
    if (lastSyncedSeed != 0u) {
        return static_cast<int32_t>(curSeed - lastSyncedSeed) > 0;
    }
    return true;
}

// Decide whether DisplayPipe prepare_scanout_bo_for_res must run SDMA pageon.
// When the live IOSurface unlock seed cannot be queried, only page on if VRAM
// has never been validated; otherwise apply the same monotonic / publish-inflight
// guard used by IMPORT and SYNC_SEED.
constexpr bool should_scanout_prepare_pageon(bool vramValid,
                                             bool gpuDirty,
                                             uint32_t publishDirtyInflight,
                                             bool seedKnown,
                                             uint32_t liveSeed,
                                             uint32_t lastSyncedSeed) {
    if (!vramValid) return true;
    if (!seedKnown) return false;
    return should_pageon_for_seed(true, vramValid, gpuDirty, publishDirtyInflight,
                                  liveSeed, lastSyncedSeed);
}

// ---- Bounded same-task retired VRAM recycle pool (eliminates per-frame zeroing) ----
constexpr uint32_t kVramRecyclePoolCap       = 16u;
constexpr uint64_t kVramRecyclePoolMaxBytes  = 128ull << 20;
constexpr uint64_t kVramRecycleMaxEntryBytes = 64ull << 20;
constexpr uint64_t kVramRecycleMaxSlackBytes = 2ull << 20;
constexpr uint64_t kVramRecycleSlabGranBytes = 1ull << 20;

// Round cold >=1 MiB resize BO allocations up to 1 MiB slabs (clamped to kMaxIoAccelBoBytes)
// so outward drag steps hit the same recycled VRAM allocation across ~1 MiB of growth.
constexpr uint64_t ioaccel_slab_alloc_bytes(uint64_t allocBytes) {
    const uint64_t pageAligned = align_up_page(allocBytes);
    if (pageAligned == 0ull || pageAligned > kMaxIoAccelBoBytes) return 0ull;
    if (pageAligned < kVramRecycleSlabGranBytes) return pageAligned;
    if (pageAligned > kMaxIoAccelBoBytes - (kVramRecycleSlabGranBytes - 1ull)) return kMaxIoAccelBoBytes;
    const uint64_t slab = (pageAligned + (kVramRecycleSlabGranBytes - 1ull)) &
                          ~(kVramRecycleSlabGranBytes - 1ull);
    return (slab <= kMaxIoAccelBoBytes) ? slab : kMaxIoAccelBoBytes;
}

constexpr uint64_t vram_recycle_slack_bytes(uint64_t allocBytes) {
    if (allocBytes == 0ull) return 0ull;
    const uint64_t quarter = allocBytes >> 2;
    if (allocBytes >= kVramRecycleSlabGranBytes) {
        const uint64_t bounded = (quarter > kVramRecycleMaxSlackBytes) ? kVramRecycleMaxSlackBytes : quarter;
        return (bounded > kVramRecycleSlabGranBytes) ? bounded : kVramRecycleSlabGranBytes;
    }
    if (quarter >= 65536ull) return quarter;
    return (allocBytes >= 65536ull) ? 65536ull : allocBytes;
}

// Monotonic process identity match for same-owner VRAM recycle pooling.
// Zero represents unresolved _proc_uniqueid (pre-init/missing), kernel task (pid 0),
// or cleared cross-process ownership; two zero UIDs NEVER match or alias.
constexpr bool same_proc_uid(uint64_t ownerUid, uint64_t callerUid) {
    return ownerUid != 0ull && callerUid != 0ull && ownerUid == callerUid;
}

struct PurePooledVram {
    uint64_t gpuVa        { 0ull };
    uint64_t cpuPtr       { 0ull };
    uint64_t size         { 0ull };
    uint64_t alignment    { 0ull };
    uint64_t ownerUid     { 0ull };
    uint64_t retireGfxSeq { 0ull };
    uint64_t retireKcqSeq { 0ull };
    uint64_t ageSeq       { 0ull };
    int32_t  ownerPid     { 0 };
    uint32_t width        { 0u };
    uint32_t height       { 0u };
    uint32_t vramPitch    { 0u };
    uint8_t  swizzleMode  { kSwizzleLinear };
    uint8_t  bpe          { 4u };
    bool     inUse        { false };
    bool     vis          { false };
    bool     wasShared    { false };
    bool     dcc          { false };
};

// Same-task recycled VRAM skips SDMA zeroing only for exact-geometry linear blocks;
// any size, swizzle, BPE, DCC, or geometry (width/height/pitch) mismatch — and all
// recycled SW_64KB_2D tiled allocations — must zero so stale tiled pixels/padding never leak.
constexpr bool pooled_vram_needs_zero(const PurePooledVram &hit,
                                      uint64_t allocBytes,
                                      uint8_t swizzleMode,
                                      uint8_t bpe,
                                      bool dcc,
                                      uint32_t width = 0u,
                                      uint32_t height = 0u,
                                      uint32_t vramPitch = 0u) {
    return swizzleMode != kSwizzleLinear ||
           hit.swizzleMode != kSwizzleLinear ||
           hit.size != allocBytes ||
           hit.bpe != bpe ||
           hit.dcc != dcc ||
           hit.width == 0u || hit.height == 0u || hit.vramPitch == 0u ||
           width == 0u || height == 0u || vramPitch == 0u ||
           hit.width != width ||
           hit.height != height ||
           hit.vramPitch != vramPitch;
}

struct PureVramRecyclePool {
    PurePooledVram entries[kVramRecyclePoolCap] {};
    uint32_t       count      { 0u };
    uint64_t       totalBytes { 0ull };
    uint64_t       nextAgeSeq { 0ull };
    uint64_t       hits       { 0ull };
    uint64_t       misses     { 0ull };

    static constexpr bool can_pool(uint64_t ownerUid, int32_t ownerPid, uint64_t size,
                                   bool wasShared = false) {
        return ownerUid != 0ull && ownerPid > 0 && !wasShared && size != 0ull &&
               size <= kVramRecycleMaxEntryBytes && size <= kVramRecyclePoolMaxBytes;
    }

    bool retire_push(const PurePooledVram &in,
                     PurePooledVram *evictedOut, uint32_t *evictedCount, uint32_t evictedCap) {
        if (evictedCount) *evictedCount = 0u;
        if (!can_pool(in.ownerUid, in.ownerPid, in.size, in.wasShared) || in.gpuVa == 0ull) {
            return false;
        }
        uint32_t nEvicted = 0u;
        while (count >= kVramRecyclePoolCap || totalBytes + in.size > kVramRecyclePoolMaxBytes) {
            int oldestIdx = -1;
            uint64_t oldestAge = UINT64_MAX;
            for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
                if (entries[i].inUse && entries[i].ageSeq < oldestAge) {
                    oldestAge = entries[i].ageSeq;
                    oldestIdx = static_cast<int>(i);
                }
            }
            if (oldestIdx < 0) break;
            if (evictedOut && nEvicted < evictedCap) {
                evictedOut[nEvicted++] = entries[oldestIdx];
            }
            totalBytes = (totalBytes >= entries[oldestIdx].size)
                             ? (totalBytes - entries[oldestIdx].size) : 0ull;
            entries[oldestIdx] = PurePooledVram {};
            if (count > 0u) --count;
        }
        if (evictedCount) *evictedCount = nEvicted;

        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            if (!entries[i].inUse) {
                entries[i] = in;
                entries[i].inUse = true;
                entries[i].ageSeq = ++nextAgeSeq;
                ++count;
                totalBytes += in.size;
                return true;
            }
        }
        return false;
    }

    // Security invariant: NEVER match unless monotonic ownerUid, ownerPid, !wasShared, vis,
    // and GPU retirement hold.
    bool acquire_same_owner(uint64_t callerUid, int32_t callerPid, bool wantVis,
                            uint64_t allocBytes, uint64_t gfxRetired, uint64_t kcqRetired,
                            PurePooledVram *out) {
        if (out) *out = PurePooledVram {};
        if (callerUid == 0ull || callerPid <= 0 || allocBytes == 0ull) {
            ++misses;
            return false;
        }
        const uint64_t slack = vram_recycle_slack_bytes(allocBytes);
        const uint64_t maxSize = (allocBytes <= UINT64_MAX - slack) ? (allocBytes + slack) : UINT64_MAX;

        int bestIdx = -1;
        uint64_t bestSize = UINT64_MAX;
        uint64_t bestAge = 0ull;
        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            const PurePooledVram &e = entries[i];
            if (!e.inUse || e.ownerPid <= 0 || e.wasShared) continue;
            if (!same_proc_uid(e.ownerUid, callerUid) || e.ownerPid != callerPid) continue;
            if (e.vis != wantVis) continue;
            if (gfxRetired < e.retireGfxSeq || kcqRetired < e.retireKcqSeq) continue;
            if (e.size < allocBytes || e.size > maxSize) continue;
            if (bestIdx < 0 || e.size < bestSize || (e.size == bestSize && e.ageSeq > bestAge)) {
                bestIdx = static_cast<int>(i);
                bestSize = e.size;
                bestAge = e.ageSeq;
            }
        }
        if (bestIdx < 0) {
            ++misses;
            return false;
        }
        if (out) *out = entries[bestIdx];
        totalBytes = (totalBytes >= entries[bestIdx].size)
                         ? (totalBytes - entries[bestIdx].size) : 0ull;
        entries[bestIdx] = PurePooledVram {};
        if (count > 0u) --count;
        ++hits;
        return true;
    }

    uint32_t flush_pid(int32_t pid, PurePooledVram *out, uint32_t outCap) {
        if (pid <= 0) return 0u;
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            if (!entries[i].inUse || entries[i].ownerPid != pid) continue;
            if (out && n < outCap) out[n++] = entries[i];
            totalBytes = (totalBytes >= entries[i].size) ? (totalBytes - entries[i].size) : 0ull;
            entries[i] = PurePooledVram {};
            if (count > 0u) --count;
        }
        return n;
    }

    uint32_t flush_all(PurePooledVram *out, uint32_t outCap) {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            if (!entries[i].inUse) continue;
            if (out && n < outCap) out[n++] = entries[i];
            entries[i] = PurePooledVram {};
        }
        count = 0u;
        totalBytes = 0ull;
        return n;
    }

    void discard_on_hang() {
        for (uint32_t i = 0u; i < kVramRecyclePoolCap; ++i) {
            entries[i] = PurePooledVram {};
        }
        count = 0u;
        totalBytes = 0ull;
    }
};

constexpr uint32_t kVramQuarantineCap = 64u;

struct PureVramQuarantine {
    PurePooledVram entries[kVramQuarantineCap] {};
    uint32_t       count { 0u };
    uint64_t       totalQuarantinedEver { 0ull };

    bool push(uint64_t gpuVa, uint64_t cpuPtr, uint64_t size, uint64_t alignment, bool vis) {
        if (size == 0ull || gpuVa == 0ull) return false;
        ++totalQuarantinedEver;
        for (uint32_t i = 0u; i < kVramQuarantineCap; ++i) {
            if (!entries[i].inUse) {
                entries[i] = PurePooledVram {};
                entries[i].inUse = true;
                entries[i].gpuVa = gpuVa;
                entries[i].cpuPtr = cpuPtr;
                entries[i].size = size;
                entries[i].alignment = alignment;
                entries[i].vis = vis;
                ++count;
                return true;
            }
        }
        // Full: caller must still NOT free the range back to vram_alloc (intentional safe leak).
        return false;
    }

    bool pop_one_safe(bool sdmaConfirmedClear, PurePooledVram *out) {
        if (!sdmaConfirmedClear || count == 0u) return false;
        for (uint32_t i = 0u; i < kVramQuarantineCap; ++i) {
            if (!entries[i].inUse) continue;
            if (out) *out = entries[i];
            entries[i] = PurePooledVram {};
            --count;
            return true;
        }
        return false;
    }

    uint32_t drain_if_safe(bool sdmaConfirmedClear, PurePooledVram *out, uint32_t outCap) {
        if (!sdmaConfirmedClear || count == 0u) return 0u;
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kVramQuarantineCap; ++i) {
            if (!entries[i].inUse) continue;
            if (out && n < outCap) out[n++] = entries[i];
            entries[i] = PurePooledVram {};
            if (count > 0u) --count;
        }
        return n;
    }

    void discard_on_hang() {
        for (uint32_t i = 0u; i < kVramQuarantineCap; ++i) {
            entries[i] = PurePooledVram {};
        }
        count = 0u;
    }
};

// ---- Lock-order invariant verifier -----------------------------------------
enum class LockId : uint8_t {
    kIOSurfaceLock    = 0u, // External: IOSurface+0x50
    kAccelCacheGate   = 1u, // External: IOGraphicsAccelerator2::deviceCacheControl
    kResRegLock       = 2u, // Leaf metadata lock: MUST be dropped before wire/SDMA/Ranks 0..4
    kGfxOffGuard      = 3u, // Rank 0
    kSessionLock      = 4u, // Rank 1
    kVramPoolLock     = 5u, // Rank 2a
    kVmidLock         = 6u, // Rank 2b
    kSdmaLock         = 7u, // Rank 3
    kTlbLock          = 8u, // Rank 4
    kCount            = 9u,
};

constexpr uint32_t lock_bit(LockId id) {
    return 1u << static_cast<uint32_t>(id);
}

struct LockOrderChecker {
    uint32_t heldMask { 0u };
    bool     violated { false };

    static constexpr uint32_t bit(LockId id) {
        return lock_bit(id);
    }

    static constexpr uint32_t kRanks0To4Mask =
        lock_bit(LockId::kGfxOffGuard) | lock_bit(LockId::kSessionLock) |
        lock_bit(LockId::kVramPoolLock) | lock_bit(LockId::kVmidLock) |
        lock_bit(LockId::kSdmaLock) | lock_bit(LockId::kTlbLock);

    bool acquire(LockId id) {
        const uint32_t b = bit(id);
        if ((heldMask & b) != 0u) {
            violated = true;
            return false;
        }
        // Never acquire external IOSurface / DisplayPipe gates under Ranks 0..4 or gResRegLock.
        if ((id == LockId::kIOSurfaceLock || id == LockId::kAccelCacheGate) &&
            (heldMask & (kRanks0To4Mask | bit(LockId::kResRegLock))) != 0u) {
            violated = true;
            return false;
        }
        // gResRegLock is strictly a leaf: nothing else may be acquired while holding it.
        if ((heldMask & bit(LockId::kResRegLock)) != 0u) {
            violated = true;
            return false;
        }
        // Strict ascending rank order within Ranks 0..4.
        if ((b & kRanks0To4Mask) != 0u) {
            const uint32_t higherMask = ~((b << 1) - 1u) & kRanks0To4Mask;
            if ((heldMask & higherMask) != 0u) {
                violated = true;
                return false;
            }
        }
        heldMask |= b;
        return true;
    }

    bool release(LockId id) {
        const uint32_t b = bit(id);
        if ((heldMask & b) == 0u) {
            violated = true;
            return false;
        }
        heldMask &= ~b;
        return true;
    }

    // IOMemoryDescriptor::prepare/complete must never run under gResRegLock or Ranks 0..4.
    bool check_wire_md_allowed() {
        if ((heldMask & (kRanks0To4Mask | bit(LockId::kResRegLock))) != 0u) {
            violated = true;
            return false;
        }
        return true;
    }
};

// ---- Pure refcounted registry model (for host ASan/UBSan tests) ------------
struct PureSharedBo {
    bool     inUse          { false };
    uint32_t id             { 0u };
    uint32_t refcnt         { 0u };
    uint64_t owner_uid      { 0ull };
    int32_t  owner_pid      { 0 };
    uint64_t gpu_mc         { 0ull };
    uint64_t size           { 0ull };
    uint32_t vram_pitch     { 0u };
    uint32_t width          { 0u };
    uint32_t height         { 0u };
    uint32_t surf_bpr       { 0u };
    uint32_t iosurface_id   { 0u };
    bool     vis            { false };
    bool     was_shared     { false };
    bool     vram_valid     { false };
    bool     gpu_dirty      { false };
    uint32_t last_synced_seed { 0u };
    uint64_t write_gen      { 0ull };
    uint64_t fence_token    { 0ull };
    uint64_t fence_value    { 0ull };
};

struct PureResSlot {
    bool     inUse        { false };
    uint64_t resSelf      { 0ull };
    uint64_t vmSelf       { 0ull };
    uint64_t surfPtr      { 0ull };
    uint64_t ownerTask    { 0ull };
    uint64_t ownerUid     { 0ull };
    uint32_t resourceId   { 0u };
    uint32_t iosurfaceId  { 0u };
    uint32_t prepareDepth { 0u };
    uint32_t boIdx        { 0xFFFFFFFFu };
};

struct PureVmSlot {
    bool     inUse  { false };
    uint64_t vmSelf { 0ull };
    uint32_t boIdx  { 0xFFFFFFFFu };
};

struct PureResRegistry {
    static constexpr uint32_t kCap = 32u;

    PureSharedBo bos[kCap] {};
    PureResSlot  res[kCap] {};
    PureVmSlot   vms[kCap] {};
    uint32_t     nextBoId      { 1u };
    uint32_t     deferredFrees { 0u };
    uint64_t     lastFreedMc   { 0ull };
    PureVramRecyclePool recyclePool {};

    uint32_t alloc_vidmem(uint64_t vmSelf, uint64_t mc, uint64_t size, uint32_t pitch, bool vis,
                          uint64_t ownerUid = 0ull, int32_t ownerPid = 0) {
        if (vmSelf == 0ull || size == 0ull) return 0xFFFFFFFFu;
        uint32_t bi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!bos[i].inUse) { bi = i; break; }
        }
        uint32_t vi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) return vms[i].boIdx;
            if (!vms[i].inUse && vi == 0xFFFFFFFFu) vi = i;
        }
        if (bi == 0xFFFFFFFFu || vi == 0xFFFFFFFFu) return 0xFFFFFFFFu;

        bos[bi] = PureSharedBo{};
        bos[bi].inUse = true;
        bos[bi].id = nextBoId++;
        bos[bi].refcnt = 1u; // Held by GarnetVidMemory
        bos[bi].owner_uid = ownerUid;
        bos[bi].owner_pid = ownerPid;
        bos[bi].was_shared = (ownerUid == 0ull);
        bos[bi].gpu_mc = mc;
        bos[bi].size = size;
        bos[bi].vram_pitch = pitch;
        bos[bi].vis = vis;

        vms[vi] = PureVmSlot{ true, vmSelf, bi };
        return bi;
    }

    void retain_bo(uint32_t bi) {
        if (bi < kCap && bos[bi].inUse) {
            ++bos[bi].refcnt;
        }
    }

    void release_bo(uint32_t bi, bool gpuHung = false) {
        if (bi >= kCap || !bos[bi].inUse || bos[bi].refcnt == 0u) return;
        --bos[bi].refcnt;
        if (bos[bi].refcnt == 0u) {
            bool pooled = false;
            if (!gpuHung && PureVramRecyclePool::can_pool(
                    bos[bi].owner_uid, bos[bi].owner_pid, bos[bi].size, bos[bi].was_shared)) {
                PurePooledVram entry {};
                entry.gpuVa = bos[bi].gpu_mc;
                entry.size = bos[bi].size;
                entry.alignment = kVramPageSize;
                entry.ownerUid = bos[bi].owner_uid;
                entry.ownerPid = bos[bi].owner_pid;
                entry.vis = bos[bi].vis;
                entry.wasShared = bos[bi].was_shared;
                pooled = recyclePool.retire_push(entry, nullptr, nullptr, 0u);
            }
            if (!gpuHung && !pooled) {
                ++deferredFrees;
                lastFreedMc = bos[bi].gpu_mc;
            }
            bos[bi].inUse = false;
        }
    }

    void vidmem_dealloc_or_free(uint64_t vmSelf, bool gpuHung = false) {
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) {
                const uint32_t bi = vms[i].boIdx;
                vms[i].inUse = false;
                vms[i].vmSelf = 0ull;
                vms[i].boIdx = 0xFFFFFFFFu;
                release_bo(bi, gpuHung);
                return;
            }
        }
    }

    bool res_initialize(uint64_t resSelf, uint64_t vmSelf, uint64_t surfPtr,
                        uint64_t ownerTask, uint32_t resourceId, uint32_t iosurfId,
                        uint64_t ownerUid = 0ull) {
        if (resSelf == 0ull || ownerTask == 0ull) return false;
        uint32_t bi = 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (vms[i].inUse && vms[i].vmSelf == vmSelf) { bi = vms[i].boIdx; break; }
        }
        if (bi == 0xFFFFFFFFu) return false;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!res[i].inUse) {
                retain_bo(bi);
                res[i] = PureResSlot{ true, resSelf, vmSelf, surfPtr, ownerTask, ownerUid, resourceId, iosurfId, 0u, bi };
                if (!same_proc_uid(bos[bi].owner_uid, ownerUid)) {
                    bos[bi].was_shared = true;
                }
                if (iosurfId != 0u && bos[bi].iosurface_id == 0u) {
                    bos[bi].iosurface_id = iosurfId;
                }
                return true;
            }
        }
        return false;
    }

    void res_free(uint64_t resSelf, bool gpuHung = false) {
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (res[i].inUse && res[i].resSelf == resSelf) {
                const uint32_t bi = res[i].boIdx;
                res[i].inUse = false;
                release_bo(bi, gpuHung);
                return;
            }
        }
    }

    // Zero-trust ownership lookup: requires ownerTask == callerTask and matching iosurface/resource IDs.
    uint32_t import_for_task(uint64_t callerTask, uint32_t iosurfId, uint32_t resourceId,
                             uint64_t callerUid = 0ull, bool writable = false) {
        if (callerTask == 0ull || iosurfId == 0u || resourceId == 0u) return 0xFFFFFFFFu;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!res[i].inUse || res[i].ownerTask != callerTask) continue;
            if (res[i].resourceId != 0u && res[i].resourceId != resourceId) continue;
            if (res[i].iosurfaceId != 0u && res[i].iosurfaceId != iosurfId) continue;
            const uint32_t bi = res[i].boIdx;
            if (bi >= kCap || !bos[bi].inUse) continue;
            if (bos[bi].iosurface_id != 0u && bos[bi].iosurface_id != iosurfId) continue;
            if (!same_proc_uid(bos[bi].owner_uid, callerUid)) {
                bos[bi].was_shared = true;
                if (writable) bos[bi].owner_uid = 0ull;
            }
            res[i].resourceId = resourceId;
            res[i].iosurfaceId = iosurfId;
            bos[bi].iosurface_id = iosurfId;
            retain_bo(bi); // Session BO handle ref
            return bi;
        }
        return 0xFFFFFFFFu;
    }

    bool publish_write(uint64_t callerTask, uint32_t iosurfId, uint32_t resourceId, uint64_t callerUid) {
        if (callerTask == 0ull || iosurfId == 0u || resourceId == 0u) return false;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (!res[i].inUse || res[i].ownerTask != callerTask) continue;
            if (res[i].resourceId != resourceId || res[i].iosurfaceId != iosurfId) continue;
            const uint32_t bi = res[i].boIdx;
            if (bi >= kCap || !bos[bi].inUse) continue;
            if (!same_proc_uid(bos[bi].owner_uid, callerUid)) {
                bos[bi].was_shared = true;
                bos[bi].owner_uid = 0ull;
            }
            bos[bi].gpu_dirty = true;
            bos[bi].vram_valid = true;
            bos[bi].write_gen += 1ull;
            return true;
        }
        return false;
    }
};

// Bounded LRU-evicting map of kernel IOSurface* pointers confirmed by DisplayPipe
// as primary (dispIdx == 0) or secondary (dispIdx > 0) scanout sources, so shared-VRAM
// BOs imported before or after DisplayPipe submission (or via a sibling IOAccelResource2
// wrapper) inherit deterministic primary vs secondary ownership.
struct PrimarySurfaceSet {
    static constexpr uint32_t kCap = 16u;
    static constexpr uint32_t kUnknownDisp = 0xFFFFFFFFu;
    uint64_t ptrs[kCap] {};
    uint64_t ticks[kCap] {};
    uint32_t dispIdx[kCap] {
        kUnknownDisp, kUnknownDisp, kUnknownDisp, kUnknownDisp,
        kUnknownDisp, kUnknownDisp, kUnknownDisp, kUnknownDisp,
        kUnknownDisp, kUnknownDisp, kUnknownDisp, kUnknownDisp,
        kUnknownDisp, kUnknownDisp, kUnknownDisp, kUnknownDisp,
    };
    uint64_t clock { 0ull };

    void clear() {
        for (uint32_t i = 0u; i < kCap; ++i) {
            ptrs[i] = 0ull;
            ticks[i] = 0ull;
            dispIdx[i] = kUnknownDisp;
        }
        clock = 0ull;
    }

    uint32_t display_index(uint64_t surf) const {
        if (surf == 0ull) return kUnknownDisp;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (ptrs[i] == surf) return dispIdx[i];
        }
        return kUnknownDisp;
    }

    bool contains(uint64_t surf) const {
        return display_index(surf) == 0u;
    }

    bool is_secondary(uint64_t surf) const {
        const uint32_t di = display_index(surf);
        return di != kUnknownDisp && di != 0u;
    }

    void mark_display(uint64_t surf, uint32_t disp) {
        if (surf == 0ull || disp == kUnknownDisp) return;
        const uint64_t now = ++clock;
        uint32_t victim = 0u;
        uint64_t oldest = ~0ull;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (ptrs[i] == surf) {
                ticks[i] = now;
                dispIdx[i] = disp;
                return;
            }
            if (ptrs[i] == 0ull) {
                victim = i;
                oldest = 0ull;
            } else if (oldest != 0ull && ticks[i] < oldest) {
                oldest = ticks[i];
                victim = i;
            }
        }
        ptrs[victim] = surf;
        ticks[victim] = now;
        dispIdx[victim] = disp;
    }

    void erase(uint64_t surf) {
        if (surf == 0ull) return;
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (ptrs[i] == surf) {
                ptrs[i] = 0ull;
                ticks[i] = 0ull;
                dispIdx[i] = kUnknownDisp;
            }
        }
    }

    void mark(uint64_t surf, bool primary) {
        mark_display(surf, primary ? 0u : 1u);
    }
};

constexpr uint32_t display_plane_sync_flags(bool primaryPlane,
                                            uint32_t displayIndex,
                                            uint32_t flagPrimary,
                                            uint32_t flagSecondary) {
    if (primaryPlane || displayIndex == 0u) return flagPrimary;
    if (displayIndex != PrimarySurfaceSet::kUnknownDisp) return flagSecondary;
    return 0u;
}

// ---- Fail-closed x86-64 verifier for IOGraphicsAccelerator2::{acceleratorLock,acceleratorUnlock} ----
// IOGraphicsAccelerator2::lock_busy()/unlock_busy() are atomic busy counters, NOT mutexes.
// Calling IOAccelResource2::{retain,release,prepare,complete,dirtyLevel} without acceleratorLock()
// races on accel->fVidMemoryList (+0xb48) and non-atomic refcounts. This verifier proves both
// symbols wrap lock_busy/unlock_busy with an IOLock* load at the exact same object offset.
namespace accel_lock_detail {

inline uint32_t rd_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

inline bool match_mov_rdi_from_base(const uint8_t *code, size_t len, size_t pos,
                                    uint32_t *outOff, size_t *outInstLen) {
    if (!code || !outOff || !outInstLen || pos + 4u > len) return false;
    const uint8_t rex = code[pos];
    if ((rex != 0x48u && rex != 0x49u) || code[pos + 1u] != 0x8Bu) return false;
    const uint8_t modrm = code[pos + 2u];
    const uint8_t mod = (modrm >> 6u) & 0x3u;
    const uint8_t reg = (modrm >> 3u) & 0x7u;
    const uint8_t rm  = modrm & 0x7u;
    if (reg != 7u || rm == 4u) return false; // must load into rdi, no SIB/rsp base
    if (mod == 1u) {
        const int8_t d8 = static_cast<int8_t>(code[pos + 3u]);
        if (d8 < 0x20) return false;
        const uint32_t off = static_cast<uint32_t>(d8);
        if ((off & 7u) != 0u) return false;
        *outOff = off;
        *outInstLen = 4u;
        return true;
    }
    if (mod == 2u) {
        if (pos + 7u > len) return false;
        const uint32_t off = rd_le32(code + pos + 3u);
        if (off < 0x20u || off > 0x400u || (off & 7u) != 0u) return false;
        *outOff = off;
        *outInstLen = 7u;
        return true;
    }
    return false;
}

inline bool find_rel32_call_target(const uint8_t *code, size_t len, uint64_t fnVm,
                                   uint64_t wantTarget, size_t *outPos) {
    if (!code || !outPos || wantTarget == 0ull || len < 5u) return false;
    for (size_t i = 0u; i + 5u <= len; ++i) {
        if (code[i] != 0xE8u) continue;
        const int32_t rel = static_cast<int32_t>(rd_le32(code + i + 1u));
        const uint64_t target = fnVm + static_cast<uint64_t>(i) + 5ull +
                                static_cast<uint64_t>(static_cast<int64_t>(rel));
        if (target == wantTarget) {
            *outPos = i;
            return true;
        }
    }
    return false;
}

} // namespace accel_lock_detail

inline bool validate_accel_lock_pair(const uint8_t *lockCode, size_t lockLen, uint64_t lockVm,
                                     const uint8_t *unlockCode, size_t unlockLen, uint64_t unlockVm,
                                     uint64_t lockBusyVm, uint64_t unlockBusyVm,
                                     uint32_t *outLockOff) {
    if (outLockOff) *outLockOff = 0u;
    if (!lockCode || !unlockCode || lockLen < 32u || unlockLen < 32u) return false;
    if (lockVm == 0ull || unlockVm == 0ull || lockBusyVm == 0ull || unlockBusyVm == 0ull) return false;
    if (lockVm == lockBusyVm || unlockVm == unlockBusyVm || lockVm == unlockVm) return false;
    // Standard x86-64 frame prologue: push rbp; mov rbp, rsp
    if (lockCode[0] != 0x55u || lockCode[1] != 0x48u || lockCode[2] != 0x89u || lockCode[3] != 0xE5u) return false;
    if (unlockCode[0] != 0x55u || unlockCode[1] != 0x48u || unlockCode[2] != 0x89u || unlockCode[3] != 0xE5u) return false;

    const size_t scanLockLen   = (lockLen > 96u) ? 96u : lockLen;
    const size_t scanUnlockLen = (unlockLen > 96u) ? 96u : unlockLen;

    size_t lockBusyPos = 0u;
    if (!accel_lock_detail::find_rel32_call_target(lockCode, scanLockLen, lockVm, lockBusyVm, &lockBusyPos)) {
        return false;
    }
    size_t unlockBusyPos = 0u;
    if (!accel_lock_detail::find_rel32_call_target(unlockCode, scanUnlockLen, unlockVm, unlockBusyVm, &unlockBusyPos)) {
        return false;
    }

    // In acceleratorLock: mov rdi, [base + lockOff]; call IOLockLock BEFORE call lock_busy.
    for (size_t i = 4u; i + 9u <= lockBusyPos; ++i) {
        uint32_t lockOff = 0u;
        size_t instLen = 0u;
        if (!accel_lock_detail::match_mov_rdi_from_base(lockCode, lockBusyPos, i, &lockOff, &instLen)) {
            continue;
        }
        bool hasLockCall = false;
        const size_t callWindowEnd = (i + instLen + 16u < lockBusyPos) ? (i + instLen + 16u) : lockBusyPos;
        for (size_t c = i + instLen; c + 5u <= callWindowEnd; ++c) {
            if (lockCode[c] == 0xE8u) {
                hasLockCall = true;
                break;
            }
        }
        if (!hasLockCall) continue;

        // In acceleratorUnlock: AFTER call unlock_busy, mov rdi, [base + SAME lockOff]
        // followed by E9/E8 (IOLockUnlock).
        for (size_t j = unlockBusyPos + 5u; j + 9u <= scanUnlockLen; ++j) {
            uint32_t unlockOff = 0u;
            size_t uInstLen = 0u;
            if (!accel_lock_detail::match_mov_rdi_from_base(unlockCode, scanUnlockLen, j, &unlockOff, &uInstLen)) {
                continue;
            }
            if (unlockOff != lockOff) continue;
            const size_t tailEnd = (j + uInstLen + 16u < scanUnlockLen) ? (j + uInstLen + 16u) : scanUnlockLen;
            for (size_t t = j + uInstLen; t + 5u <= tailEnd; ++t) {
                if (unlockCode[t] == 0xE9u || unlockCode[t] == 0xE8u) {
                    if (outLockOff) *outLockOff = lockOff;
                    return true;
                }
            }
        }
    }
    return false;
}

constexpr bool res_entry_matches_token(bool inUse,
                                       const void *resSelf,
                                       uint64_t seq,
                                       const void *accelPtr,
                                       const void *wantRes,
                                       uint64_t wantSeq,
                                       const void *wantAccel) {
    return inUse &&
           wantRes != nullptr &&
           wantSeq != 0ull &&
           wantAccel != nullptr &&
           resSelf == wantRes &&
           seq == wantSeq &&
           accelPtr == wantAccel;
}

// Identity of a resource across a section that drops gResRegLock. The sequence number tells a
// freed and reallocated object from the original at the same address.
struct ResIdentity {
    void    *res { nullptr };
    uint64_t seq { 0ull };
    void    *vm  { nullptr };
};

constexpr bool res_identity_matches(const ResIdentity &want, bool found, uint64_t seq,
                                    const void *vm) {
    return want.res != nullptr && want.seq != 0ull && want.vm != nullptr &&
           found && seq == want.seq && vm == want.vm;
}

// Intrusive live-BO list tracking every active GarnetSharedVramBo from allocation
// until its final refcount drops to 0 (including BOs whose producer gVmTable slot
// was already torn down while a consumer session or gResTable still holds a ref).
template <typename Node>
struct LiveSharedBoList {
    Node    *head  { nullptr };
    uint32_t count { 0u };

    void link(Node *n) {
        if (!n || n->live_linked) return;
        n->live_prev = nullptr;
        n->live_next = head;
        if (head) head->live_prev = n;
        head = n;
        n->live_linked = true;
        ++count;
    }

    void unlink(Node *n) {
        if (!n || !n->live_linked) return;
        if (n->live_prev) n->live_prev->live_next = n->live_next;
        else              head = n->live_next;
        if (n->live_next) n->live_next->live_prev = n->live_prev;
        n->live_prev = nullptr;
        n->live_next = nullptr;
        n->live_linked = false;
        if (count > 0u) --count;
    }
};

struct S3VramRangeSnap {
    uint64_t mc          { 0ull };
    uint64_t size        { 0ull };
    bool     hi          { false };
    bool     dcc         { false };
    uint8_t  dccMaxBlock { kDccMaxBlock256B };
};

// Deduplicate an S3 VRAM range by gpu_mc, preserving the largest span and any
// DCC metadata. Returns false only if a new unique range does not fit in cap.
inline bool s3_vram_range_merge_or_append(S3VramRangeSnap *out, uint32_t cap,
                                          uint32_t *ioCount,
                                          uint64_t mc, uint64_t size, bool hi,
                                          bool dcc, uint8_t dccMaxBlock) {
    if (!ioCount || size == 0ull) return true;
    if (!out) return false;
    for (uint32_t j = 0u; j < *ioCount; ++j) {
        if (out[j].mc == mc) {
            if (size > out[j].size) out[j].size = size;
            if (dcc) {
                out[j].dcc = true;
                out[j].dccMaxBlock = dccMaxBlock;
            }
            return true;
        }
    }
    if (*ioCount >= cap) return false;
    out[(*ioCount)++] = S3VramRangeSnap{ mc, size, hi, dcc, dccMaxBlock };
    return true;
}

/* First unused slot at or above every used one, so that scans of a large table stop there. */
struct SlotEnd {
    uint32_t value = 0u;

    void used(uint32_t slot) {
        if (slot >= value) value = slot + 1u;
    }
    template <typename Entry>
    void trim(const Entry *table) {
        while (value != 0u && !table[value - 1u].inUse) --value;
    }
};

// ---- Singular IOAccelResource2::setPurgeable & selective S3 discard policy ----
constexpr uint32_t kPurgeNonVolatile = 0u;
constexpr uint32_t kPurgeVolatile    = 1u;
constexpr uint32_t kPurgeEmpty       = 2u;
constexpr uint32_t kPurgeKeepCurrent = 3u;

struct PurgeableState {
    uint8_t state  { static_cast<uint8_t>(kPurgeNonVolatile) };
    bool    purged { false };
};

enum class PurgeAction : uint8_t {
    kNone           = 0u, // Metadata update only (no immediate VRAM reclaim)
    kDiscardNow     = 1u, // Safely unmapped & unpinned: reclaim backing VRAM now
    kRefuseMapped   = 2u, // Fail closed: mapped in active session/UMQ or pinned for scanout
    kInvalidRequest = 3u, // Unknown requestedState
};

struct PurgeTransitionResult {
    bool        ok        { false };
    uint32_t    oldState  { kPurgeNonVolatile };
    uint32_t    newState  { kPurgeNonVolatile };
    bool        newPurged { false };
    PurgeAction action    { PurgeAction::kNone };
};

constexpr bool is_valid_purge_state(uint32_t state) {
    return state <= kPurgeKeepCurrent;
}

constexpr uint32_t effective_purgeable_state(const PurgeableState &cur) {
    return cur.purged ? kPurgeEmpty : static_cast<uint32_t>(cur.state);
}

// Live discard of a purgeable BO is permitted ONLY when it is not aliased/mapped
// into any active UMQ/GPUVM session and not pinned for scanout or in-flight I/O.
constexpr bool can_discard_purgeable_live(const PurgeableState &cur,
                                          bool umqMapped,
                                          bool scanoutPinned,
                                          bool hasBackingVram = true) {
    if (!hasBackingVram || cur.purged) return false;
    if (umqMapped || scanoutPinned) return false;
    return cur.state == kPurgeVolatile || cur.state == kPurgeEmpty;
}

// During quiesced S3 suspend (after MES UMQs and rings have drained/stopped),
// Volatile and Empty BOs that are not actively pinned for scanout skip SDMA7
// copy-out and are marked purged; NonVolatile BOs are always preserved.
constexpr bool s3_should_discard_purgeable(const PurgeableState &cur,
                                           bool scanoutPinned,
                                           bool s3Quiesced) {
    if (!s3Quiesced || scanoutPinned) return false;
    return cur.purged || cur.state == kPurgeVolatile || cur.state == kPurgeEmpty;
}

constexpr PurgeTransitionResult transition_purgeable_state(const PurgeableState &cur,
                                                           uint32_t requestedState,
                                                           bool umqMapped,
                                                           bool scanoutPinned,
                                                           bool hasBackingVram = true) {
    const uint32_t effCur = effective_purgeable_state(cur);
    if (!is_valid_purge_state(requestedState)) {
        return PurgeTransitionResult{
            false, effCur, static_cast<uint32_t>(cur.state), cur.purged,
            PurgeAction::kInvalidRequest
        };
    }
    if (requestedState == kPurgeKeepCurrent) {
        return PurgeTransitionResult{
            true, effCur, effCur, cur.purged, PurgeAction::kNone
        };
    }
    if (requestedState == kPurgeNonVolatile) {
        // When backing VRAM is still owned (e.g. post-S3 content discard), clear purged
        // after reporting kPurgeEmpty once so the caller owns live VRAM again. When
        // backing VRAM was reclaimed live, keep purged=true until re-backed.
        const bool nextPurged = hasBackingVram ? false : cur.purged;
        return PurgeTransitionResult{
            true, effCur, kPurgeNonVolatile, nextPurged, PurgeAction::kNone
        };
    }
    if (requestedState == kPurgeVolatile) {
        if (cur.purged && !hasBackingVram) {
            return PurgeTransitionResult{
                true, kPurgeEmpty, kPurgeEmpty, true, PurgeAction::kNone
            };
        }
        return PurgeTransitionResult{
            true, effCur, kPurgeVolatile, cur.purged, PurgeAction::kNone
        };
    }
    // requestedState == kPurgeEmpty
    if (!hasBackingVram) {
        return PurgeTransitionResult{
            true, kPurgeEmpty, kPurgeEmpty, true, PurgeAction::kNone
        };
    }
    if (umqMapped || scanoutPinned) {
        // Fail closed: never reclaim or UAF VRAM while mapped in an active UMQ/session
        // or pinned for scanout. Leave state intact and let caller receive kIOReturnBusy.
        return PurgeTransitionResult{
            false, effCur, static_cast<uint32_t>(cur.state), cur.purged,
            PurgeAction::kRefuseMapped
        };
    }
    return PurgeTransitionResult{
        true, effCur, kPurgeEmpty, true, PurgeAction::kDiscardNow
    };
}

// setPurgeable(Empty) keeps the shared BO object so state queries still report Empty, but takes its
// VRAM away for good. Such a BO is never backed again: binding code must replace it.
template <class Bo>
constexpr bool shared_bo_backed(const Bo *bo) {
    return bo != nullptr && bo->vram.size != 0ull;
}

// References taken out of the resource tables under the registry lock, to release after it drops.
template <class Bo>
struct ReplacedBoRefs {
    // gVmTable slot before and after the unlocked allocation, storage resource, client wrapper.
    static constexpr uint32_t kCap = 4u;
    Bo      *bo[kCap]   {};
    uint32_t refs[kCap] {};

    void add(Bo *dead) {
        for (uint32_t i = 0u; i < kCap; ++i) {
            if (bo[i] == nullptr || bo[i] == dead) {
                bo[i] = dead;
                ++refs[i];
                return;
            }
        }
    }
};

// Bind `next` to `e` when `e` has no backing VRAM. If `e` still points at a purged BO, every table
// entry that shares it moves to `next`, so resources aliasing one IOSurface keep aliasing one BO.
// An entry with live backing is left alone.
template <class Entry, class Bo, class RetainFn>
void bind_backing_bo(Entry *table, uint32_t cap, Entry &e, Bo *next,
                     ReplacedBoRefs<Bo> &replaced, RetainFn retain) {
    if (next == nullptr || shared_bo_backed(e.bo)) return;
    Bo *const dead = e.bo;
    if (dead == nullptr) {
        retain(next);
        e.bo = next;
        next->prepare_depth += e.prepare_depth;
        return;
    }
    for (uint32_t i = 0u; i < cap; ++i) {
        Entry &t = table[i];
        if (!t.inUse || t.bo != dead) continue;
        retain(next);
        t.bo = next;
        next->prepare_depth += t.prepare_depth;
        dead->prepare_depth -= (dead->prepare_depth >= t.prepare_depth) ? t.prepare_depth
                                                                       : dead->prepare_depth;
        replaced.add(dead);
    }
}

struct S3SharedBoSelectResult {
    bool pushRange  { false };
    bool markPurged { false };
};

constexpr S3SharedBoSelectResult classify_shared_bo_for_s3(const PurgeableState &cur,
                                                           bool scanoutPinned,
                                                           bool s3Quiesced,
                                                           uint64_t boSize,
                                                           uint64_t backingVramSize) {
    if (boSize == 0ull || backingVramSize == 0ull) {
        return S3SharedBoSelectResult{ false, false };
    }
    if (s3_should_discard_purgeable(cur, scanoutPinned, s3Quiesced)) {
        return S3SharedBoSelectResult{ false, true };
    }
    return S3SharedBoSelectResult{ true, false };
}

// ---- Driver allocation accounting (per-PID and driver-private VRAM/GTT) ------
struct GarnetPidAllocEntry {
    int32_t  pid         { 0 };
    uint32_t boCount     { 0u };
    uint64_t vramBytes   { 0ull };
    uint64_t gttBytes    { 0ull };
    uint64_t sharedBytes { 0ull };
};

struct GarnetDriverAllocSummary {
    uint64_t driverVramBytes { 0ull };
    uint64_t driverGttBytes  { 0ull };
    uint64_t totalVramBytes  { 0ull };
    uint64_t totalGttBytes   { 0ull };
    uint32_t pidCount        { 0u };
    uint32_t overflowCount   { 0u };
};

struct DriverAllocAccumulator {
    GarnetPidAllocEntry     *entries    { nullptr };
    uint32_t                 maxEntries { 0u };
    GarnetDriverAllocSummary summary    {};

    void init(GarnetPidAllocEntry *outEntries, uint32_t cap) {
        entries    = outEntries;
        maxEntries = outEntries ? cap : 0u;
        summary    = GarnetDriverAllocSummary {};
        if (entries) {
            for (uint32_t i = 0u; i < maxEntries; ++i) {
                entries[i] = GarnetPidAllocEntry {};
            }
        }
    }

    GarnetPidAllocEntry *find_or_add_pid(int32_t pid) {
        if (pid <= 0) return nullptr;
        for (uint32_t i = 0u; i < summary.pidCount; ++i) {
            if (entries[i].pid == pid) return &entries[i];
        }
        if (entries && summary.pidCount < maxEntries) {
            GarnetPidAllocEntry &slot = entries[summary.pidCount++];
            slot = GarnetPidAllocEntry {};
            slot.pid = pid;
            return &slot;
        }
        ++summary.overflowCount;
        return nullptr;
    }

    void add_driver_vram(uint64_t bytes) {
        if (bytes == 0ull) return;
        summary.driverVramBytes += bytes;
        summary.totalVramBytes  += bytes;
    }

    void add_driver_gtt(uint64_t bytes) {
        if (bytes == 0ull) return;
        summary.driverGttBytes += bytes;
        summary.totalGttBytes  += bytes;
    }

    // Aggregate a session BO while skipping aliased sharedVramBo slots so shared
    // VRAM BOs are counted once via gLiveSharedBos with zero double-counting.
    void add_session_bo(int32_t pid, uint64_t size, bool isVram, bool isGtt, bool hasSharedAlias) {
        if (size == 0ull || hasSharedAlias) return;
        if (isVram) {
            if (pid <= 0) {
                add_driver_vram(size);
                return;
            }
            summary.totalVramBytes += size;
            if (GarnetPidAllocEntry *e = find_or_add_pid(pid)) {
                e->vramBytes += size;
                ++e->boCount;
            }
        } else if (isGtt) {
            if (pid <= 0) {
                add_driver_gtt(size);
                return;
            }
            summary.totalGttBytes += size;
            if (GarnetPidAllocEntry *e = find_or_add_pid(pid)) {
                e->gttBytes += size;
                ++e->boCount;
            }
        }
    }

    // Aggregate a unique live GarnetSharedVramBo from gLiveSharedBos, excluding purged BOs.
    void add_shared_bo(int32_t ownerPid, uint64_t size, bool purged) {
        if (purged || size == 0ull) return;
        if (ownerPid <= 0) {
            add_driver_vram(size);
            return;
        }
        summary.totalVramBytes += size;
        if (GarnetPidAllocEntry *e = find_or_add_pid(ownerPid)) {
            e->vramBytes   += size;
            e->sharedBytes += size;
            ++e->boCount;
        }
    }
};

// ---- WindowServer-only protected video IOSurface GPU-VM import policy ------

constexpr uint32_t kProtectedIosurfWindowServerUid = 88u;
constexpr uint64_t kProtectedIosurfMaxBytes        = 256ull << 20; // 256 MiB ceiling per plane import

// Exact process-name match against "WindowServer" (rejects null, prefixes, suffixes).
constexpr bool protected_iosurface_proc_name_ok(const char *procName) {
    if (procName == nullptr) return false;
    constexpr const char kTarget[] = "WindowServer";
    for (size_t i = 0u; i < sizeof(kTarget); ++i) {
        if (procName[i] != kTarget[i]) return false;
    }
    return true;
}

// Strict WindowServer-only security gate for RDNA4N_SEL_PROTECTED_IOSURF_IMPORT.
// Requires BOTH exact proc_name == "WindowServer" AND uid == 88 (kWindowServerUid).
// Root (UID 0), non-WindowServer UID-88 processes, and prefixed/suffixed names
// (e.g. "WindowServer2", "Safari") fail closed.
constexpr bool protected_iosurface_caller_allowed(uint32_t uid, const char *procName) {
    return uid == kProtectedIosurfWindowServerUid &&
           protected_iosurface_proc_name_ok(procName);
}

// Fail-closed x86-64 function entry prologue verification for dynamically resolved
// BootKC IOSurface / IOSurfaceRoot symbols.
// Accepts optional Intel CET endbr64 (F3 0F 1E FA) followed by either:
//   - Standard XNU frame-pointer prologue: 55 48 89 E5 (push rbp; mov rbp, rsp), OR
//   - When allowLeafFieldGetter is true, a verified leaf field getter matching
//     decode_x86_this_field_getter() with optional exact width requirement (4 or 8 B).
// Rejects trap/padding/unmapped/data bytes (0x00, 0xCC, 0x90, 0x0F0B, bare ret, etc.).
inline bool verify_x86_func_prologue(const uint8_t *code, size_t codeLen,
                                     bool allowLeafFieldGetter = false,
                                     uint32_t requiredLeafWidthBytes = 0u) {
    if (!code || codeLen < 4u) return false;
    size_t off = 0u;
    if (code[0] == 0xF3u && code[1] == 0x0Fu && code[2] == 0x1Eu && code[3] == 0xFAu) {
        off = 4u; // Optional CET endbr64.
    }
    if (off + 4u <= codeLen &&
        code[off] == 0x55u && code[off + 1u] == 0x48u &&
        code[off + 2u] == 0x89u && code[off + 3u] == 0xE5u) {
        return true;
    }
    if (allowLeafFieldGetter) {
        uint32_t fieldOff = 0u;
        uint32_t fieldWidth = 0u;
        if (decode_x86_this_field_getter(code, codeLen, &fieldOff, &fieldWidth)) {
            if (requiredLeafWidthBytes == 0u || fieldWidth == requiredLeafWidthBytes) {
                return true;
            }
        }
    }
    return false;
}

struct ProtectedIosurfSubrangePlan {
    bool     ok           { false };
    bool     useSubRange  { false };
    uint64_t pageStart    { 0ull }; // 4 KiB-aligned byte offset into parent IOMemoryDescriptor
    uint64_t inPageOffset { 0ull }; // Sub-page byte offset (0..4095) to plane start inside mapped BO
    uint64_t mapBytes     { 0ull }; // 4 KiB-aligned byte length to wire/map into GPU VM
};

// Pure page-aligned subrange planner for protected IOSurface IOMemoryDescriptor GPU-VM
// mapping via IOSubMemoryDescriptor::withSubRange(). Enforces whole-page mapping inside
// [0, mdLen), overflow safety, and bounded import size; never maps past mdLen.
constexpr ProtectedIosurfSubrangePlan plan_protected_iosurf_subrange(
    uint64_t mdLen,
    uint64_t planeByteOffset,
    uint64_t requestedSpan,
    uint64_t maxImportBytes = kProtectedIosurfMaxBytes) {
    ProtectedIosurfSubrangePlan p {};
    if (mdLen == 0ull || (mdLen & (kVramPageSize - 1ull)) != 0ull) return p;
    if (maxImportBytes == 0ull || planeByteOffset >= mdLen) return p;
    if (requestedSpan == 0ull || requestedSpan > mdLen - planeByteOffset) return p;
    // GFX12 linear texture base addresses require 256-byte alignment.
    if ((planeByteOffset & (kLinearPitchAlign - 1ull)) != 0ull) return p;

    const uint64_t pageStart = planeByteOffset & ~(kVramPageSize - 1ull);
    const uint64_t inPageOff = planeByteOffset & (kVramPageSize - 1ull);
    const uint64_t spanEnd   = planeByteOffset + requestedSpan;
    const uint64_t pageEnd   = align_up_page(spanEnd);
    if (pageEnd == 0ull || pageEnd > mdLen || pageEnd <= pageStart) return p;

    const uint64_t mapBytes = pageEnd - pageStart;
    if (mapBytes == 0ull || mapBytes > maxImportBytes || (mapBytes & (kVramPageSize - 1ull)) != 0ull) {
        return p;
    }

    p.ok           = true;
    p.useSubRange  = (pageStart != 0ull) || (mapBytes != mdLen);
    p.pageStart    = pageStart;
    p.inPageOffset = inPageOff;
    p.mapBytes     = mapBytes;
    return p;
}

} // namespace garnet_ioaccel
