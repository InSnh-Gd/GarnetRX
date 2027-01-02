/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_iosurface.cpp - Pure-native GFX12 IOSurface import/layout planner,
 * DCN 4.01 DML parity validation, Issue #21 staging/MOVNTDQA/negative-cache
 * invariants, WindowServer commitAndHold & GARNET_AIR_ACO_WS gate, and
 * GarnetGLDrawable / garnet_glir_bridge handoff builders.
 */
#include "gm_native_iosurface.h"
#include "gm_native_xr10_pure.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "amd/common/ac_gpu_info.h"
#include "amd/common/ac_surface.h"
#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/ac_linux_drm.h"
#include "amd/common/darwin/ac_darwin_drm.h"
#include "drm-uapi/amdgpu_drm.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>

#if (defined(__x86_64__) || defined(__amd64__)) && defined(__SSE4_1__)
#include <smmintrin.h>
#define GM_NATIVE_HAVE_SSE41_MOVNTDQA 1
#else
#define GM_NATIVE_HAVE_SSE41_MOVNTDQA 0
#endif

namespace gm::native {

namespace {

inline bool has_standard_air_magic(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 4u)
        return false;
    const uint32_t m = static_cast<uint32_t>(bytes[0]) |
                       (static_cast<uint32_t>(bytes[1]) << 8u) |
                       (static_cast<uint32_t>(bytes[2]) << 16u) |
                       (static_cast<uint32_t>(bytes[3]) << 24u);
    return m == 0xDEC04342u || m == 0x0B17C0DEu || m == 0x424C544Du;
}

#if GM_NATIVE_HAVE_SSE41_MOVNTDQA
void wc_copy_span_movntdqa(uint8_t *dst, const uint8_t *src, size_t len) {
    size_t i = 0u;
    const uintptr_t saddr = reinterpret_cast<uintptr_t>(src);
    const size_t misalign = static_cast<size_t>(saddr & 15u);
    if (misalign != 0u) {
        size_t head = 16u - misalign;
        if (head > len)
            head = len;
        std::memcpy(dst, src, head);
        dst += head;
        src += head;
        len -= head;
    }
    while (i + 64u <= len) {
        const __m128i v0 = _mm_stream_load_si128(reinterpret_cast<const __m128i *>(src + i));
        const __m128i v1 = _mm_stream_load_si128(reinterpret_cast<const __m128i *>(src + i + 16u));
        const __m128i v2 = _mm_stream_load_si128(reinterpret_cast<const __m128i *>(src + i + 32u));
        const __m128i v3 = _mm_stream_load_si128(reinterpret_cast<const __m128i *>(src + i + 48u));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), v0);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 16u), v1);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 32u), v2);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i + 48u), v3);
        i += 64u;
    }
    while (i + 16u <= len) {
        const __m128i v = _mm_stream_load_si128(reinterpret_cast<const __m128i *>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(dst + i), v);
        i += 16u;
    }
    if (i < len)
        std::memcpy(dst + i, src + i, len - i);
}
#endif

} // namespace

/* ---- Bounded shared host_import resource cache ---- */

NativeHostImportEntry::~NativeHostImportEntry() {
    if (buffer.gpu_va != 0ull || buffer.bo_opaque != nullptr) {
        if (retire_callback) retire_callback(buffer);
        else buffer = {};
    }
    if (surface_ref && surface_release) {
        surface_release(surface_ref);
        surface_ref = nullptr;
    }
}

NativeHostImportCache::NativeHostImportCache(uint64_t cap_bytes, bool enabled)
    : cap_bytes_(cap_bytes), enabled_(enabled) {}

void NativeHostImportCache::set_cap_bytes(uint64_t cap_bytes) {
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    {
        std::lock_guard<std::mutex> lock(mu_);
        cap_bytes_ = cap_bytes;
        detach_idle_until_locked(cap_bytes_, dead);
    }
    dead.clear();
}

uint64_t NativeHostImportCache::cap_bytes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return cap_bytes_;
}

bool NativeHostImportCache::enabled() const {
    std::lock_guard<std::mutex> lock(mu_);
    return enabled_;
}

void NativeHostImportCache::set_enabled(bool enabled) {
    if (enabled) {
        std::lock_guard<std::mutex> lock(mu_);
        enabled_ = true;
        return;
    }
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    {
        std::lock_guard<std::mutex> lock(mu_);
        enabled_ = false;
        dead.swap(entries_);
        used_bytes_ = 0ull;
    }
    dead.clear();
}

void NativeHostImportCache::clear() {
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    {
        std::lock_guard<std::mutex> lock(mu_);
        dead.swap(entries_);
        used_bytes_ = 0ull;
    }
    dead.clear();
}

std::shared_ptr<NativeHostImportEntry> NativeHostImportCache::lookup(
    const NativeHostImportCacheKey &key, uint64_t lru_epoch) {
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    std::shared_ptr<NativeHostImportEntry> result;
    {
        std::lock_guard<std::mutex> lock(mu_);
        invalidate_mismatched_locked(key, dead);
        if (enabled_ && valid_key(key, 1ull)) {
            for (const auto &entry : entries_) {
                if (entry && entry->key == key) {
                    entry->lru_epoch = lru_epoch;
                    if (!entry->surface_state)
                        entry->surface_state = std::make_shared<HostImportSurfaceState>();
                    if (!entry->surface_state_mu)
                        entry->surface_state_mu = std::make_shared<std::mutex>();
                    {
                        std::lock_guard<std::mutex> stateLock(*entry->surface_state_mu);
                        entry->surface_state->seed_valid = false;
                        entry->surface_state->needs_gl2_inv = true;
                    }
                    result = entry;
                    break;
                }
            }
        }
    }
    dead.clear();
    return result;
}

std::shared_ptr<NativeHostImportEntry> NativeHostImportCache::insert(
    const NativeHostImportCacheKey &key,
    const std::shared_ptr<NativeHostImportEntry> &entry,
    uint64_t lru_epoch) {
    if (!entry)
        return {};
    const uint64_t byte_size = entry->byte_size ? entry->byte_size : entry->buffer.size;
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    std::shared_ptr<NativeHostImportEntry> result;
    {
        std::lock_guard<std::mutex> lock(mu_);
        invalidate_mismatched_locked(key, dead);
        if (!enabled_ || !entry->cacheable_surface || !valid_key(key, byte_size) ||
            byte_size > cap_bytes_) {
            /* Mismatched recycled-id entries were still removed above. */
        } else {
            for (const auto &old : entries_) {
                if (old && old->key == key) {
                    old->lru_epoch = lru_epoch;
                    result = old;
                    break;
                }
            }
            if (!result) {
                const uint64_t target = cap_bytes_ - byte_size;
                detach_idle_until_locked(target, dead);
                detach_surplus_idle(entries_, used_bytes_, idle_limit_, lru_epoch, dead);
                if (used_bytes_ <= cap_bytes_ && byte_size <= cap_bytes_ - used_bytes_) {
                    entry->key = key;
                    entry->byte_size = byte_size;
                    entry->lru_epoch = lru_epoch;
                    entries_.push_back(entry);
                    used_bytes_ += byte_size;
                    result = entry;
                }
            }
        }
    }
    dead.clear();
    return result;
}

size_t NativeHostImportCache::evict_idle(uint64_t target_bytes) {
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    size_t evicted = 0u;
    {
        std::lock_guard<std::mutex> lock(mu_);
        while (used_bytes_ > target_bytes) {
            auto victim = oldest_idle_locked();
            if (victim == entries_.end())
                break;
            used_bytes_ -= std::min<uint64_t>(used_bytes_, (*victim)->byte_size);
            dead.push_back(std::move(*victim));
            entries_.erase(victim);
            ++evicted;
        }
    }
    dead.clear();
    return evicted;
}

size_t NativeHostImportCache::flush_idle() {
    return evict_idle(0ull);
}

void NativeHostImportCache::invalidate(uint32_t iosurface_id) {
    std::vector<std::shared_ptr<NativeHostImportEntry>> dead;
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (*it && (*it)->key.iosurface_id == iosurface_id) {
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

uint64_t NativeHostImportCache::used_bytes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return used_bytes_;
}

size_t NativeHostImportCache::active_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size();
}

bool NativeHostImportCache::valid_key(const NativeHostImportCacheKey &key,
                                      uint64_t byte_size) {
    if (key.iosurface_id == 0u || key.surf_base == 0u ||
        (key.surf_base & (kPageBytes - 1u)) != 0u || key.alloc_size == 0ull ||
        key.alloc_size > kMaxHostImportSpanBytes || key.bytes_per_row == 0u ||
        key.plane_offset > key.alloc_size || (key.plane_offset & 255ull) != 0ull ||
        key.width == 0u || key.height == 0u || key.pixel_format == 0u || byte_size == 0ull) {
        return false;
    }
    const uint64_t row_bytes = static_cast<uint64_t>(key.bytes_per_row) * key.height;
    if (row_bytes / key.height != key.bytes_per_row || row_bytes > key.alloc_size - key.plane_offset)
        return false;
    return true;
}

NativeHostImportCache::EntryIterator NativeHostImportCache::oldest_idle_locked() {
    EntryIterator victim = entries_.end();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (!*it || (*it).use_count() != 1u)
            continue;
        if (victim == entries_.end() || (*it)->lru_epoch < (*victim)->lru_epoch)
            victim = it;
    }
    return victim;
}

void NativeHostImportCache::detach_idle_until_locked(
    uint64_t target_bytes, std::vector<std::shared_ptr<NativeHostImportEntry>> &dead) {
    while (used_bytes_ > target_bytes) {
        auto victim = oldest_idle_locked();
        if (victim == entries_.end())
            break;
        used_bytes_ -= std::min<uint64_t>(used_bytes_, (*victim)->byte_size);
        dead.push_back(std::move(*victim));
        entries_.erase(victim);
    }
}

void NativeHostImportCache::invalidate_mismatched_locked(
    const NativeHostImportCacheKey &key,
    std::vector<std::shared_ptr<NativeHostImportEntry>> &dead) {
    for (auto it = entries_.begin(); it != entries_.end();) {
        const bool recycled_surface = *it && (*it)->key.iosurface_id == key.iosurface_id &&
                                      ((*it)->key.surf_base != key.surf_base ||
                                       (*it)->key.alloc_size != key.alloc_size);
        const bool recycled_plane = *it && (*it)->key.iosurface_id == key.iosurface_id &&
                                    (*it)->key.plane == key.plane && !((*it)->key == key);
        if (recycled_surface || recycled_plane) {
            used_bytes_ -= std::min<uint64_t>(used_bytes_, (*it)->byte_size);
            dead.push_back(std::move(*it));
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
}

/* ---- DCN 4.01 Format & Tile Geometry ---- */

DcnPipeFormatSpec resolve_dcn_scanout_format(uint32_t fourcc, uint32_t bpe) {
    if ((fourcc == kIosFourccBGRA || fourcc == kIosFourccBGRX ||
         fourcc == kIosFourccARGB || fourcc == kIosFourccXRGB) && bpe == 4u) {
        return {fourcc, PixelFormat::BGRA8Unorm, kDcnFmtArgb8888, kDcnFmtArgb8888,
                4u, false, false, false, true};
    }
    if (fourcc == kIosFourccRGBA && bpe == 4u) {
        return {fourcc, PixelFormat::RGBA8Unorm, kDcnFmtArgb8888, kDcnFmtArgb8888,
                4u, true, false, false, true};
    }
    if (fourcc == kIosFourccL10R && bpe == 4u) {
        return {fourcc, PixelFormat::BGR10A2Unorm, kDcnFmtArgb2101010, kDcnFmtArgb2101010,
                4u, false, false, false, true};
    }
    if (fourcc == kIosFourccW30R && bpe == 4u) {
        /* 'w30r' is Apple BGR10_XR ((u - 384) / 510), not ST.2084 PQ ARGB2101010. */
        return {fourcc, PixelFormat::BGR10_XR, kDcnFmtUnsupported, kDcnFmtUnsupported,
                4u, false, false, false, false};
    }
    if ((fourcc == kIosFourccW40A || fourcc == kIosFourccW40M) && bpe == 8u) {
        return {fourcc, PixelFormat::BGRA10_XR, kDcnFmtUnsupported, kDcnFmtUnsupported,
                8u, false, false, false, false};
    }
    if (fourcc == kIosFourccAB30 && bpe == 4u) {
        return {fourcc, PixelFormat::RGB10A2Unorm, kDcnFmtArgb2101010, kDcnFmtArgb2101010,
                4u, true, false, false, true};
    }
    if (fourcc == kIosFourccR10K && bpe == 4u) {
        return {fourcc, PixelFormat::RGB10A2Unorm, kDcnFmtArgb2101010, kDcnFmtArgb2101010,
                4u, true, false, false, false};
    }
    if (fourcc == kIosFourccRGhA && bpe == 8u) {
        /* DCN 4.01 pairs HUBP=24 + CNVC=25 + HUBPRET R/B crossbar swap for linear FP16 'RGhA'. */
        return {fourcc, PixelFormat::RGBA16Float, kDcnFmtArgb16161616F, kDcnFmtAbgr16161616F,
                8u, true, true, false, true};
    }
    return {};
}

bool is_planar_ycbcr_fourcc(uint32_t fourcc) {
    return fourcc == kIosFourccNV12_420v || fourcc == kIosFourccNV12_420f ||
           fourcc == kIosFourccP010_x420 || fourcc == kIosFourccP010_xf20;
}

bool gfx12_64k_2d_tile_align(uint32_t bpe, uint32_t *out_w_align, uint32_t *out_h_align) {
    uint32_t wa = 0u;
    uint32_t ha = 0u;
    switch (bpe) {
    case 1u:  wa = 256u; ha = 256u; break;
    case 2u:  wa = 256u; ha = 128u; break;
    case 4u:  wa = 128u; ha = 128u; break;
    case 8u:  wa = 128u; ha =  64u; break;
    case 16u: wa =  64u; ha =  64u; break;
    default:
        return false;
    }
    if (out_w_align)
        *out_w_align = wa;
    if (out_h_align)
        *out_h_align = ha;
    return true;
}

bool gfx12_64k_2d_layout(uint32_t width,
                         uint32_t height,
                         uint32_t bpe,
                         uint32_t *out_pitch_bytes,
                         uint32_t *out_aligned_height,
                         uint64_t *out_min_bytes) {
    uint32_t wa = 0u;
    uint32_t ha = 0u;
    if (width == 0u || height == 0u || !gfx12_64k_2d_tile_align(bpe, &wa, &ha))
        return false;
    if (width > UINT32_MAX - (wa - 1u) || height > UINT32_MAX - (ha - 1u))
        return false;
    const uint32_t pitch_px = (width + (wa - 1u)) & ~(wa - 1u);
    const uint32_t aligned_h = (height + (ha - 1u)) & ~(ha - 1u);
    const uint64_t pitch_bytes = static_cast<uint64_t>(pitch_px) * static_cast<uint64_t>(bpe);
    if (pitch_bytes == 0ull || pitch_bytes > UINT32_MAX)
        return false;
    const uint64_t total_bytes = pitch_bytes * static_cast<uint64_t>(aligned_h);
    if (total_bytes / static_cast<uint64_t>(aligned_h) != pitch_bytes)
        return false;
    if (out_pitch_bytes)
        *out_pitch_bytes = static_cast<uint32_t>(pitch_bytes);
    if (out_aligned_height)
        *out_aligned_height = aligned_h;
    if (out_min_bytes)
        *out_min_bytes = total_bytes;
    return true;
}

bool iosurface_locked_plane_bounds_ok(uintptr_t surface_base,
                                      uintptr_t plane_base,
                                      uint64_t stage_bytes,
                                      uint64_t alloc_size,
                                      size_t *out_plane_offset) {
    if (out_plane_offset)
        *out_plane_offset = 0u;
    if (surface_base == 0u || plane_base == 0u || plane_base < surface_base)
        return false;
    if ((surface_base & (kPageBytes - 1u)) != 0u)
        return false;
    if (stage_bytes == 0u || alloc_size == 0u || alloc_size > (UINT64_MAX - (kPageBytes - 1u)))
        return false;
    const uint64_t off = static_cast<uint64_t>(plane_base - surface_base);
    if ((off & 3u) != 0u || off > alloc_size)
        return false;
    if (stage_bytes > alloc_size - off)
        return false;
    const uint64_t vm_span = align_up_u64(alloc_size, kPageBytes);
    const uint64_t imp_end = align_up_u64(off + stage_bytes, kPageBytes);
    if (vm_span == 0u || imp_end == 0u || imp_end > vm_span)
        return false;
    if (out_plane_offset)
        *out_plane_offset = static_cast<size_t>(off);
    return true;
}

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
                                           bool *out_pageon_done) {
    if ((raw_status & kIoAccelStatusCodeMask) != 0u)
        return false;
    if (width == 0u || height == 0u || bpe == 0u || bo_size == 0ull || (bo_size & 4095ull) != 0ull)
        return false;

    const uint32_t sw = (raw_status >> kIoAccelStatusSwizzleShift) & kIoAccelStatusSwizzleMask;
    const bool dcc = (raw_status & kIoAccelStatusDccBit) != 0u;
    const bool pageon_done = (raw_status & kIoAccelStatusPageonDoneBit) != 0u;

    if (sw == kAddr3Linear) {
        if (dcc)
            return false;
        const uint64_t min_pitch = static_cast<uint64_t>(width) * static_cast<uint64_t>(bpe);
        if (min_pitch == 0ull || vram_pitch < min_pitch || (vram_pitch & 255u) != 0u)
            return false;
        const uint64_t min_bytes = static_cast<uint64_t>(vram_pitch) * static_cast<uint64_t>(height);
        if (min_bytes / static_cast<uint64_t>(height) != static_cast<uint64_t>(vram_pitch) ||
            bo_size < min_bytes) {
            return false;
        }
        if (out_swizzle)
            *out_swizzle = kAddr3Linear;
        if (out_dcc)
            *out_dcc = false;
        if (out_dcc_max_blk)
            *out_dcc_max_blk = DccMaxBlock::Block256B;
        if (out_pageon_done)
            *out_pageon_done = pageon_done;
        return true;
    }

    if (sw == kAddr3_64KB_2D) {
        if (!caller_allowed_tiled)
            return false;
        uint32_t exp_pitch = 0u;
        uint32_t aligned_h = 0u;
        uint64_t min_bytes = 0ull;
        if (!gfx12_64k_2d_layout(width, height, bpe, &exp_pitch, &aligned_h, &min_bytes))
            return false;
        if (vram_pitch != exp_pitch || (vram_pitch & 255u) != 0u || bo_size < min_bytes)
            return false;

        DccMaxBlock blk = DccMaxBlock::Block256B;
        if (dcc) {
            if (!caller_allowed_dcc)
                return false;
            const uint32_t raw_blk =
                (raw_status >> kIoAccelStatusDccMaxBlkShift) & kIoAccelStatusDccMaxBlkMask;
            if (raw_blk == static_cast<uint32_t>(DccMaxBlock::Block256B)) {
                blk = DccMaxBlock::Block256B;
            } else if (raw_blk == static_cast<uint32_t>(DccMaxBlock::Block128B)) {
                blk = DccMaxBlock::Block128B;
            } else {
                return false;
            }
        }
        if (out_swizzle)
            *out_swizzle = kAddr3_64KB_2D;
        if (out_dcc)
            *out_dcc = dcc;
        if (out_dcc_max_blk)
            *out_dcc_max_blk = blk;
        if (out_pageon_done)
            *out_pageon_done = pageon_done;
        return true;
    }

    return false;
}

IoSurfaceImportPlan plan_iosurface_import(const NativeSurfaceContext &surf_ctx,
                                          const IoSurfaceDesc &desc) {
    IoSurfaceImportPlan plan;
    plan.kernel_writable = ioaccel_import_kernel_writable(desc.mtl_usage);
    plan.gpu_pte_writable = ioaccel_import_gpu_pte_writable(desc.mtl_usage);

    if (!surf_ctx.is_initialized()) {
        plan.path = IoSurfaceBackingPath::Rejected;
        plan.reject_reason = IoSurfaceImportReject::LayoutComputeFailed;
        plan.diagnostic = "NativeSurfaceContext is not initialized";
        return plan;
    }

    if (desc.width == 0u || desc.height == 0u || desc.bytes_per_elem == 0u ||
        desc.bytes_per_row == 0u) {
        plan.path = IoSurfaceBackingPath::Rejected;
        plan.reject_reason = IoSurfaceImportReject::InvalidGeometry;
        plan.diagnostic = "zero IOSurface dimension, element size, or row stride";
        return plan;
    }

    const uint64_t min_row = static_cast<uint64_t>(desc.width) * static_cast<uint64_t>(desc.bytes_per_elem);
    if (desc.bytes_per_row < min_row || (desc.bytes_per_row % desc.bytes_per_elem) != 0u) {
        plan.path = IoSurfaceBackingPath::Rejected;
        plan.reject_reason = IoSurfaceImportReject::UnalignedStride;
        plan.diagnostic = "IOSurface bytes_per_row smaller than width * bpe or misaligned";
        return plan;
    }

    /* Protected surfaces must never enter unprotected ioaccel_vram or CPU VA host_import.
     * WindowServer (is_windowserver) routes strictly to the kernel GPU-VM-only protected
     * import path (selector 62, UID 88 + proc_name == "WindowServer"); all other processes
     * fail closed with IoSurfaceImportReject::ProtectedSurface. */
    if (desc.protection_options != 0u) {
        const IoSurfaceImportReject prot_rej = protected_iosurface_route_check(
            desc.is_windowserver, desc.protection_options, desc.iosurface_id, desc.bytes_per_row);
        if (prot_rej != IoSurfaceImportReject::None) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = prot_rej;
            if (!desc.is_windowserver) {
                plan.diagnostic = "protected IOSurface cannot enter unprotected ioaccel_vram";
            } else if (desc.iosurface_id == 0u) {
                plan.diagnostic = "protected WindowServer IOSurface requires non-zero iosurface_id";
            } else {
                plan.diagnostic = "protected WindowServer IOSurface bytes_per_row must be 256-byte aligned";
            }
            return plan;
        }
        const DcnPipeFormatSpec prot_spec = resolve_dcn_scanout_format(desc.fourcc, desc.bytes_per_elem);
        const PixelFormat eff_mtl_fmt =
            (desc.mtl_format != PixelFormat::Invalid) ? desc.mtl_format : prot_spec.default_mtl_fmt;
        const PixelFormatInfo *pfi = lookup_pixel_format(eff_mtl_fmt);
        if (!pfi || pfi->bpe != desc.bytes_per_elem) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::UnsupportedFormat;
            plan.diagnostic = "unsupported Metal pixel format or BPE mismatch for protected IOSurface";
            return plan;
        }
        NativeTextureDesc tdesc = {};
        tdesc.texture_type = TextureType::Tex2D;
        tdesc.pixel_format = eff_mtl_fmt;
        tdesc.width = desc.width;
        tdesc.height = desc.height;
        tdesc.depth = 1u;
        tdesc.mipmap_levels = 1u;
        tdesc.array_length = 1u;
        tdesc.sample_count = 1u;
        tdesc.linear = true;
        tdesc.force_sw_64kb_2d = false;
        tdesc.allow_dcc = false;
        tdesc.scanout = false;
        tdesc.storage_write = false;
        std::string surf_err;
        if (!surf_ctx.compute_layout(tdesc, plan.surface_layout, surf_err)) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::LayoutComputeFailed;
            plan.diagnostic = "ac_compute_surface failed for protected IOSurface: " + surf_err;
            return plan;
        }
        plan.path = IoSurfaceBackingPath::ProtectedGpuOnly;
        plan.reject_reason = IoSurfaceImportReject::None;
        plan.kernel_writable = false;
        plan.gpu_pte_writable = false;
        plan.dcc_compatible = false;
        plan.linear_fallback = true;
        plan.diagnostic = "protected WindowServer IOSurface routes to kernel GPU-VM-only import";
        return plan;
    }

    /* Multi-plane YCbCr (NV12 / P010) always routes to host_import planar handling. */
    if (is_planar_ycbcr_fourcc(desc.fourcc) || desc.plane_count > 1u || desc.plane_index > 0u) {
        plan.path = IoSurfaceBackingPath::HostImport;
        plan.reject_reason = IoSurfaceImportReject::PlanarRequiresHost;
        plan.linear_fallback = true;
        plan.diagnostic = "planar YCbCr IOSurface routes to host_import";
        return plan;
    }

    /* Preflight iosurfaceTextureAlignmentBytes == 16 before ioaccel_vram admission. */
    if ((desc.bytes_per_row % kIosLinearPreflightAlign) != 0u) {
        plan.path = IoSurfaceBackingPath::HostImport;
        plan.reject_reason = IoSurfaceImportReject::UnalignedStride;
        plan.linear_fallback = true;
        plan.diagnostic = "bytes_per_row is not 16-byte aligned; failing closed to host_import";
        return plan;
    }

    /* Validate optional locked host pointer bounds when provided. */
    if (desc.surface_base != 0u && desc.alloc_size != 0u) {
        const uint64_t stage_bytes =
            static_cast<uint64_t>(desc.bytes_per_row) * static_cast<uint64_t>(desc.height);
        const uintptr_t pbase = desc.plane_base ? desc.plane_base : desc.surface_base;
        if (!iosurface_locked_plane_bounds_ok(desc.surface_base, pbase, stage_bytes,
                                              desc.alloc_size, nullptr)) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::BoundsOverflow;
            plan.diagnostic = "locked IOSurface plane bounds exceed allocation span";
            return plan;
        }
    }

    const DcnPipeFormatSpec fmt_spec = resolve_dcn_scanout_format(desc.fourcc, desc.bytes_per_elem);
    const PixelFormat eff_mtl_fmt =
        (desc.mtl_format != PixelFormat::Invalid) ? desc.mtl_format : fmt_spec.default_mtl_fmt;
    const uint32_t eff_mtl_raw = static_cast<uint32_t>(eff_mtl_fmt);
    if (xr10::is_xr10_mtl_format(eff_mtl_raw) || xr10::is_xr10_fourcc(desc.fourcc)) {
        if (!xr10::xr10_iosurface_compatible(eff_mtl_raw, desc.fourcc, desc.bytes_per_elem)) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::UnsupportedFormat;
            plan.diagnostic = "XR10 IOSurface FourCC, Metal format, or BPE mismatch";
            return plan;
        }
        if (xr10::xr10_iosurface_requires_transcode(eff_mtl_raw, desc.fourcc, desc.bytes_per_elem)) {
            plan.path = IoSurfaceBackingPath::CpuMirror;
            plan.reject_reason = IoSurfaceImportReject::None;
            plan.linear_fallback = true;
            plan.diagnostic = "XR10 IOSurface routes to CPU-mirror RGBA16Float transcoder";
            return plan;
        }
    }
    const PixelFormatInfo *pfi = lookup_pixel_format(eff_mtl_fmt);
    if (!pfi || pfi->bpe != desc.bytes_per_elem) {
        plan.path = IoSurfaceBackingPath::Rejected;
        plan.reject_reason = IoSurfaceImportReject::UnsupportedFormat;
        plan.diagnostic = "unsupported Metal pixel format or BPE mismatch";
        return plan;
    }
    if (desc.enforce_displayable_fourcc &&
        !is_displayable_scanout_fourcc(desc.fourcc, desc.bytes_per_elem)) {
        plan.path = IoSurfaceBackingPath::HostImport;
        plan.reject_reason = IoSurfaceImportReject::UnsupportedFormat;
        plan.linear_fallback = true;
        plan.diagnostic = "FourCC not in displayable scanout whitelist; routing to host_import";
        return plan;
    }

    const bool has_storage_write = (desc.mtl_usage & kMtlTexUsageShaderWrite) != 0u;
    const bool has_pfv = (desc.mtl_usage & kMtlTexUsagePixelFormatView) != 0u;
    const bool mutable_dcc_ok = (!desc.mutable_format && !has_pfv) || desc.has_srgb_partner;
    const bool dcc_compatible = (desc.plane_count == 1u) && !has_storage_write &&
                                mutable_dcc_ok && fmt_spec.scanout_eligible;
    plan.dcc_compatible = dcc_compatible;

    const bool geom_scanout_ok = fmt_spec.scanout_eligible &&
                                 desc.width <= kDcnMaxScanoutDim &&
                                 desc.height <= kDcnMaxScanoutDim;

    /*
     * Select GFX12 SW_64KB_2D (+ Inline DCC) when tiled scanout is permitted and
     * dimensions/stride are eligible; otherwise fall back cleanly to SW_LINEAR.
     */
    const bool want_tiled = desc.allow_tiled && geom_scanout_ok &&
                            ((desc.bytes_per_row % kIosLinearPreflightAlign) == 0u);
    const bool want_dcc = want_tiled && desc.allow_dcc && dcc_compatible;

    NativeTextureDesc tdesc = {};
    tdesc.texture_type = TextureType::Tex2D;
    tdesc.pixel_format = eff_mtl_fmt;
    tdesc.width = desc.width;
    tdesc.height = desc.height;
    tdesc.depth = 1u;
    tdesc.mipmap_levels = 1u;
    tdesc.array_length = 1u;
    tdesc.sample_count = 1u;
    tdesc.linear = !want_tiled;
    tdesc.force_sw_64kb_2d = want_tiled;
    tdesc.allow_dcc = want_dcc;
    tdesc.scanout = desc.is_scanout && geom_scanout_ok;
    tdesc.storage_write = has_storage_write;

    std::string surf_err;
    if (!surf_ctx.compute_layout(tdesc, plan.surface_layout, surf_err)) {
        plan.path = IoSurfaceBackingPath::Rejected;
        plan.reject_reason = IoSurfaceImportReject::LayoutComputeFailed;
        plan.diagnostic = "ac_compute_surface failed: " + surf_err;
        return plan;
    }

    const bool got_tiled = (plan.surface_layout.swizzle_mode == kAddr3_64KB_2D) &&
                           !plan.surface_layout.is_linear;
    const bool got_dcc = got_tiled && want_dcc && plan.surface_layout.gfx12_dcc_enabled;

    plan.dml.valid = true;
    plan.dml.bpp = static_cast<uint8_t>(desc.bytes_per_elem);
    plan.dml.swizzle_mode = got_tiled ? kAddr3_64KB_2D : kAddr3Linear;
    plan.dml.dcc_enabled = got_dcc;
    plan.dml.dcc_max_block =
        desc.prefer_dcc_128b ? DccMaxBlock::Block128B : DccMaxBlock::Block256B;
    plan.dml.dml_slot = dcn_dml_surface_slot(plan.dml.bpp, plan.dml.swizzle_mode, plan.dml.dcc_enabled);
    plan.dml.dml_slot_bit = dcn_dml_slot_bit(plan.dml.bpp, plan.dml.swizzle_mode, plan.dml.dcc_enabled);
    plan.dml.swath_height_rows = got_tiled ? ((plan.dml.bpp == 8u) ? 4u : 8u) : 1u;
    plan.dml.hubp_fmt = fmt_spec.hubp_fmt;
    plan.dml.cnvc_fmt = fmt_spec.cnvc_fmt;
    plan.dml.swap_rb = fmt_spec.swap_rb;
    plan.dml.is_fp16 = fmt_spec.is_fp16;
    plan.dml.is_pq_encoded = fmt_spec.is_pq_encoded;

    if (got_tiled) {
        uint32_t exp_pitch = 0u;
        uint32_t exp_h = 0u;
        uint64_t exp_min = 0ull;
        if (!gfx12_64k_2d_layout(desc.width, desc.height, desc.bytes_per_elem,
                                 &exp_pitch, &exp_h, &exp_min)) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::LayoutComputeFailed;
            plan.diagnostic = "SW_64KB_2D layout overflow";
            return plan;
        }
        /* Verify exact parity between libaddrlib surf_pitch and DCN DML 64KB_2D pitch. */
        const uint32_t addrlib_pitch_bytes = plan.surface_layout.surf_pitch * desc.bytes_per_elem;
        if (addrlib_pitch_bytes != exp_pitch || plan.surface_layout.surf_size < exp_min) {
            plan.path = IoSurfaceBackingPath::Rejected;
            plan.reject_reason = IoSurfaceImportReject::LayoutComputeFailed;
            plan.diagnostic = "libaddrlib SW_64KB_2D pitch/size drifted from DCN DML contract";
            return plan;
        }
        plan.dml.pitch_bytes = exp_pitch;
        plan.dml.aligned_height = exp_h;
        plan.dml.min_bo_bytes = std::max(exp_min, plan.surface_layout.total_size);
        plan.dml.required_align = std::max<uint64_t>(kDcnTiled64kAlignBytes, plan.surface_layout.alignment);
        plan.kernel_import_flags |= kIoAccelImportAllowTiled64k2d;
        if (got_dcc) {
            plan.kernel_import_flags |= kIoAccelImportAllowDcc64k2d;
            if (desc.prefer_dcc_128b)
                plan.kernel_import_flags |= kIoAccelImportAllowDcc128B;
        }
        plan.linear_fallback = false;
    } else {
        const uint64_t addrlib_pitch_bytes =
            static_cast<uint64_t>(plan.surface_layout.surf_pitch) * desc.bytes_per_elem;
        const uint64_t aligned_pitch =
            align_up_u64(std::max<uint64_t>(desc.bytes_per_row, addrlib_pitch_bytes),
                         kDcnLinearPitchAlignBytes);
        if (aligned_pitch == 0ull || aligned_pitch > UINT32_MAX ||
            (aligned_pitch / desc.bytes_per_elem) > kDcnMaxScanoutPitchPx) {
            plan.path = IoSurfaceBackingPath::HostImport;
            plan.reject_reason = IoSurfaceImportReject::UnalignedStride;
            plan.linear_fallback = true;
            plan.diagnostic = "linear pitch exceeds DCN scanout ceiling; routing to host_import";
            return plan;
        }
        plan.dml.pitch_bytes = static_cast<uint32_t>(aligned_pitch);
        plan.dml.aligned_height = desc.height;
        plan.dml.min_bo_bytes = std::max<uint64_t>(
            aligned_pitch * static_cast<uint64_t>(desc.height),
            plan.surface_layout.total_size);
        plan.dml.required_align = std::max<uint64_t>(kDcnLinearPitchAlignBytes, plan.surface_layout.alignment);
        plan.linear_fallback = true;
    }

    if (plan.kernel_writable) {
        plan.kernel_import_flags |= kIoAccelImportWritable;
    }
    plan.path = IoSurfaceBackingPath::IoAccelVram;
    plan.reject_reason = IoSurfaceImportReject::None;
    return plan;
}

/* ---- Selector 59 Import Validation into IoAccelVramSurfaceState ---- */

bool IoAccelVramSurfaceState::apply_import_result(uint32_t raw_status,
                                                  uint32_t out_synced_seed,
                                                  bool caller_allowed_tiled,
                                                  bool caller_allowed_dcc,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t bpe,
                                                  uint32_t vram_pitch,
                                                  uint64_t bo_size) {
    uint8_t sw = kAddr3Linear;
    bool dcc = false;
    DccMaxBlock blk = DccMaxBlock::Block256B;
    bool pageon_done = false;
    if (!validate_kernel_ioaccel_import_status(
            raw_status, caller_allowed_tiled, caller_allowed_dcc,
            width, height, bpe, vram_pitch, bo_size,
            &sw, &dcc, &blk, &pageon_done)) {
        return false;
    }
    swizzle_mode = sw;
    dcc_enabled = dcc;
    dcc_max_block = blk;
    synced_seed = out_synced_seed;
    vram_valid = true;
    if (ioaccel_import_needs_gl2_inv(pageon_done)) {
        needs_gl2_inv = true;
    }
    return true;
}

/* ---- Planar NV12 / P010 YCbCr Plane Descriptors ---- */

PlanarYcbcrDescriptor plan_planar_ycbcr_iosurface(const NativeSurfaceContext &surf_ctx,
                                                  uint32_t fourcc,
                                                  uint32_t width,
                                                  uint32_t height,
                                                  uint32_t y_bytes_per_row,
                                                  uint32_t uv_bytes_per_row,
                                                  uint64_t uv_byte_offset,
                                                  uint64_t alloc_size,
                                                  uintptr_t surf_base,
                                                  uintptr_t uv_plane_base) {
    PlanarYcbcrDescriptor out;
    out.fourcc = fourcc;
    out.width = width;
    out.height = height;

    if (!surf_ctx.is_initialized()) {
        out.error = "NativeSurfaceContext is not initialized";
        return out;
    }
    if (!is_planar_ycbcr_fourcc(fourcc)) {
        out.error = "FourCC is not a supported 2-plane YCbCr format (NV12/P010)";
        return out;
    }
    if (width == 0u || height == 0u || width > kGlDrawableMaxDim || height > kGlDrawableMaxDim) {
        out.error = "invalid YCbCr dimensions";
        return out;
    }

    const bool is_p010 = (fourcc == kIosFourccP010_x420 || fourcc == kIosFourccP010_xf20);
    out.bit_depth = is_p010 ? 10u : 8u;
    out.full_range = (fourcc == kIosFourccNV12_420f || fourcc == kIosFourccP010_xf20);

    const uint32_t y_bpe = is_p010 ? 2u : 1u;
    const uint32_t uv_bpe = is_p010 ? 4u : 2u; /* Interleaved CbCr pairs */
    const uint32_t uv_w = (width + 1u) / 2u;
    const uint32_t uv_h = (height + 1u) / 2u;

    const uint64_t y_min_row = static_cast<uint64_t>(width) * y_bpe;
    const uint64_t uv_min_row = static_cast<uint64_t>(uv_w) * uv_bpe;
    const uint32_t eff_y_bpr =
        y_bytes_per_row ? y_bytes_per_row
                        : static_cast<uint32_t>(align_up_u64(y_min_row, kLinearAlignBytes));
    const uint32_t eff_uv_bpr =
        uv_bytes_per_row ? uv_bytes_per_row
                         : static_cast<uint32_t>(align_up_u64(uv_min_row, kLinearAlignBytes));

    if (eff_y_bpr < y_min_row || (eff_y_bpr % y_bpe) != 0u ||
        eff_uv_bpr < uv_min_row || (eff_uv_bpr % uv_bpe) != 0u) {
        out.error = "YCbCr plane stride smaller than width * bpe or misaligned";
        return out;
    }

    const uint64_t y_bytes = static_cast<uint64_t>(eff_y_bpr) * height;
    const uint64_t uv_bytes = static_cast<uint64_t>(eff_uv_bpr) * uv_h;
    const uint64_t eff_uv_off = uv_byte_offset ? uv_byte_offset : align_up_u64(y_bytes, 64ull);

    if ((eff_uv_off & 3u) != 0u || eff_uv_off < y_bytes) {
        out.error = "UV plane offset overlaps Y plane or is not 4-byte aligned";
        return out;
    }
    if (eff_uv_off > UINT64_MAX - uv_bytes) {
        out.error = "YCbCr total size overflow";
        return out;
    }
    const uint64_t req_total = eff_uv_off + uv_bytes;
    if (alloc_size != 0u && req_total > alloc_size) {
        out.error = "YCbCr planes exceed IOSurface alloc_size";
        return out;
    }

    /* GFX12 host_import truncates the low 8 VA bits. A 4-byte-valid offset is
     * therefore a CPU-mirror case, never a host_import admission. */
    bool actual_plane_bounds_ok = true;
    if (surf_base != 0u) {
        actual_plane_bounds_ok = (surf_base % kPageBytes) == 0u;
        if (actual_plane_bounds_ok && uv_plane_base != 0u) {
            size_t actual_offset = 0u;
            actual_plane_bounds_ok = iosurface_locked_plane_bounds_ok(
                surf_base, uv_plane_base, uv_bytes, alloc_size, &actual_offset) &&
                actual_offset == eff_uv_off;
        }
    }
    const bool pitch_host_aligned = (eff_y_bpr % 256u) == 0u && (eff_uv_bpr % 256u) == 0u;
    const bool offset_host_aligned = (eff_uv_off & 255u) == 0u;
    out.host_import_admitted = pitch_host_aligned && offset_host_aligned &&
                               actual_plane_bounds_ok;
    if (out.host_import_admitted) {
        out.backing_path = IoSurfaceBackingPath::HostImport;
    } else if ((eff_uv_off & 3u) == 0u) {
        out.backing_path = IoSurfaceBackingPath::CpuMirror;
        out.cpu_mirror_fallback = true;
    } else {
        out.error = "YCbCr UV plane offset is not 4-byte aligned";
        return out;
    }

    NativeTextureDesc y_td = {};
    y_td.texture_type = TextureType::Tex2D;
    y_td.pixel_format = is_p010 ? PixelFormat::R16Unorm : PixelFormat::R8Unorm;
    y_td.width = width;
    y_td.height = height;
    y_td.linear = true;
    y_td.allow_dcc = false;
    y_td.scanout = false;

    NativeTextureDesc uv_td = {};
    uv_td.texture_type = TextureType::Tex2D;
    uv_td.pixel_format = is_p010 ? PixelFormat::RG16Unorm : PixelFormat::RG8Unorm;
    uv_td.width = uv_w;
    uv_td.height = uv_h;
    uv_td.linear = true;
    uv_td.allow_dcc = false;
    uv_td.scanout = false;

    std::string err;
    if (!surf_ctx.compute_layout(y_td, out.planes[0].surface_layout, err)) {
        out.error = "Y plane ac_compute_surface failed: " + err;
        return out;
    }
    if (!surf_ctx.compute_layout(uv_td, out.planes[1].surface_layout, err)) {
        out.error = "UV plane ac_compute_surface failed: " + err;
        return out;
    }

    out.planes[0].plane_index = 0u;
    out.planes[0].mtl_format = y_td.pixel_format;
    out.planes[0].width = width;
    out.planes[0].height = height;
    out.planes[0].bpe = y_bpe;
    out.planes[0].bytes_per_row = eff_y_bpr;
    out.planes[0].byte_offset = 0u;
    out.planes[0].plane_bytes = y_bytes;

    out.planes[1].plane_index = 1u;
    out.planes[1].mtl_format = uv_td.pixel_format;
    out.planes[1].width = uv_w;
    out.planes[1].height = uv_h;
    out.planes[1].bpe = uv_bpe;
    out.planes[1].bytes_per_row = eff_uv_bpr;
    out.planes[1].byte_offset = eff_uv_off;
    out.planes[1].plane_bytes = uv_bytes;

    out.total_bytes = std::max(req_total, alloc_size);
    out.valid = true;
    return out;
}

/* ---- Issue #21: Staging Policy & MOVNTDQA WC Readback ---- */

StagingPlacementDecision choose_iosurface_staging_placement(BarClass bar_class,
                                                            SharedVramStagingMode device_mode,
                                                            SharedVramStagingMode request_mode,
                                                            bool is_windowserver,
                                                            bool gtt_oom) {
    StagingPlacementDecision d;
    if (bar_class == BarClass::Unknown)
        return d;

    /*
     * GttOnly (host_import CPU readback/writeback staging): strictly HOST_CACHED
     * GTT. Never silently spill into slow write-combined BAR0 VRAM on GTT OOM.
     */
    if (request_mode == SharedVramStagingMode::GttOnly) {
        if (gtt_oom)
            return d; /* Fail closed rather than spilling into WC BAR0 */
        d.admitted = true;
        d.domain = MemDomain::Gtt;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
        return d;
    }

    /* Device-wide ForceOff (GARNET_SHARED_VRAM=0) or Small-BAR keeps staging in GTT only. */
    const bool bar0_spill_permitted =
        (bar_class == BarClass::FullBar) &&
        (device_mode != SharedVramStagingMode::ForceOff) &&
        (request_mode != SharedVramStagingMode::ForceOff);

    /*
     * WindowServer and GttPreferFallback keep steady-state staging in HOST_CACHED GTT
     * and spill to Full-BAR WC BAR0 VRAM strictly on GTT OOM, requiring sfence on writes
     * and MOVNTDQA streaming loads on readback.
     */
    if (is_windowserver || request_mode == SharedVramStagingMode::GttPreferFallback ||
        request_mode == SharedVramStagingMode::ForceOff) {
        if (!gtt_oom) {
            d.admitted = true;
            d.domain = MemDomain::Gtt;
            d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
            return d;
        }
        if (bar0_spill_permitted) {
            d.admitted = true;
            d.domain = MemDomain::Vram;
            d.spilled_to_wc_vram = true;
            d.requires_wc_sfence = true;
            d.requires_movntdqa_readback = true;
            d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc;
            return d;
        }
        return d;
    }

    /* Non-WindowServer ForceOn / Auto on Full-BAR may place in BAR0 VRAM directly. */
    if (bar0_spill_permitted &&
        (request_mode == SharedVramStagingMode::ForceOn ||
         device_mode == SharedVramStagingMode::ForceOn || gtt_oom)) {
        d.admitted = true;
        d.domain = MemDomain::Vram;
        d.spilled_to_wc_vram = gtt_oom;
        d.requires_wc_sfence = true;
        d.requires_movntdqa_readback = true;
        d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeUc;
        return d;
    }

    if (gtt_oom)
        return d;
    d.admitted = true;
    d.domain = MemDomain::Gtt;
    d.vm_flags = kVmFlagReadable | kVmFlagWriteable | kVmFlagMtypeNc;
    return d;
}

void copy_rows_wc_streaming(uint8_t *dst,
                            const uint8_t *src,
                            size_t width_bytes,
                            size_t pitch,
                            size_t rows) {
    if (!dst || !src || width_bytes == 0u || rows == 0u || pitch < width_bytes)
        return;
#if GM_NATIVE_HAVE_SSE41_MOVNTDQA
    if (width_bytes == pitch) {
        wc_copy_span_movntdqa(dst, src, pitch * rows);
        return;
    }
    for (size_t y = 0u; y < rows; ++y) {
        wc_copy_span_movntdqa(dst + pitch * y, src + pitch * y, width_bytes);
    }
#else
    if (width_bytes == pitch) {
        std::memcpy(dst, src, pitch * rows);
        return;
    }
    for (size_t y = 0u; y < rows; ++y) {
        std::memcpy(dst + pitch * y, src + pitch * y, width_bytes);
    }
#endif
}

bool wc_streaming_uses_movntdqa() {
    return GM_NATIVE_HAVE_SSE41_MOVNTDQA != 0;
}

/* ---- Issue #21: Negative-Cache Cross-Usage Isolation ---- */

void NativeIoAccelNegCache::clear() {
    std::lock_guard<std::mutex> lock(mu_);
    entries_ = {};
}

void NativeIoAccelNegCache::record(uint32_t iosurface_id,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t bytes_per_row,
                                   uint32_t usage_key,
                                   uint64_t ttl_ns,
                                   uint64_t now_ns) {
    if (iosurface_id == 0u)
        return;
    const uint64_t eff_ttl = ttl_ns ? ttl_ns : kIoAccelNegTransientTtlNs;

    std::lock_guard<std::mutex> lock(mu_);
    int slot = -1;
    int oldest_slot = 0;
    uint64_t oldest_ns = UINT64_MAX;

    for (uint32_t i = 0u; i < kIoAccelNegCacheCap; ++i) {
        Entry &e = entries_[i];
        if (e.occupied && e.iosurface_id == iosurface_id) {
            if (e.width != width || e.height != height || e.bytes_per_row != bytes_per_row) {
                /* Recycled iosurface_id with new geometry: purge stale negative record. */
                e.occupied = false;
                if (slot < 0)
                    slot = static_cast<int>(i);
                continue;
            }
            if (e.usage_key == usage_key) {
                slot = static_cast<int>(i);
                break;
            }
        }
        if (!e.occupied && slot < 0) {
            slot = static_cast<int>(i);
        } else if (e.occupied && e.recorded_ns < oldest_ns) {
            oldest_ns = e.recorded_ns;
            oldest_slot = static_cast<int>(i);
        }
    }

    if (slot < 0)
        slot = oldest_slot;

    Entry &dst = entries_[static_cast<size_t>(slot)];
    dst.iosurface_id = iosurface_id;
    dst.width = width;
    dst.height = height;
    dst.bytes_per_row = bytes_per_row;
    dst.usage_key = usage_key;
    dst.ttl_ns = eff_ttl;
    dst.recorded_ns = now_ns;
    dst.occupied = true;
}

bool NativeIoAccelNegCache::contains(uint32_t iosurface_id,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t bytes_per_row,
                                     uint32_t usage_key,
                                     uint64_t now_ns) {
    if (iosurface_id == 0u)
        return false;

    std::lock_guard<std::mutex> lock(mu_);
    for (uint32_t i = 0u; i < kIoAccelNegCacheCap; ++i) {
        Entry &e = entries_[i];
        if (!e.occupied || e.iosurface_id != iosurface_id)
            continue;
        const uint64_t ttl = e.ttl_ns ? e.ttl_ns : kIoAccelNegTransientTtlNs;
        if (now_ns >= e.recorded_ns && (now_ns - e.recorded_ns) >= ttl) {
            e.occupied = false;
            continue;
        }
        if (e.width != width || e.height != height || e.bytes_per_row != bytes_per_row) {
            e.occupied = false;
            continue;
        }
        if (e.usage_key == 0u || usage_key == 0u || e.usage_key == usage_key)
            return true;
    }
    return false;
}

uint32_t NativeIoAccelNegCache::active_entries(uint64_t now_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < kIoAccelNegCacheCap; ++i) {
        Entry &e = entries_[i];
        if (!e.occupied)
            continue;
        const uint64_t ttl = e.ttl_ns ? e.ttl_ns : kIoAccelNegTransientTtlNs;
        if (now_ns >= e.recorded_ns && (now_ns - e.recorded_ns) >= ttl) {
            e.occupied = false;
            continue;
        }
        ++n;
    }
    return n;
}

/* ---- WindowServer commitAndHold Semantics ---- */

bool commit_and_hold_can_defer(const CommitAndHoldInput &in) {
    if (!in.env_hold_allowed || !in.has_queue || in.is_metal4 || in.has_error)
        return false;
    if (in.already_committed || in.already_held)
        return false;
    if (in.has_present_drawables || in.has_event_segments ||
        in.has_pending_signals || in.has_pending_waits) {
        return false;
    }
    if (in.has_scheduled_handlers || in.has_completed_handlers || in.has_ios_writes)
        return false;
    return true;
}

bool CommitAndHoldBatcher::try_hold(uint64_t cb_id,
                                    const CommitAndHoldInput &in,
                                    uint64_t now_ns) {
    if (cb_id == 0u || !commit_and_hold_can_defer(in))
        return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (held_ids_.empty())
        first_held_ns_ = now_ns;
    held_ids_.push_back(cb_id);
    return true;
}

bool CommitAndHoldBatcher::timer_expired(uint64_t now_ns) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (held_ids_.empty())
        return false;
    return now_ns >= first_held_ns_ && (now_ns - first_held_ns_) >= flush_timeout_ns_;
}

bool CommitAndHoldBatcher::is_held(uint64_t cb_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    return std::find(held_ids_.begin(), held_ids_.end(), cb_id) != held_ids_.end();
}

std::vector<uint64_t> CommitAndHoldBatcher::flush_all() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<uint64_t> out;
    if (!held_ids_.empty()) {
        out.swap(held_ids_);
        first_held_ns_ = 0u;
        ++total_flushes_;
    }
    return out;
}

std::vector<uint64_t> CommitAndHoldBatcher::flush_if_expired(uint64_t now_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<uint64_t> out;
    if (!held_ids_.empty() && now_ns >= first_held_ns_ &&
        (now_ns - first_held_ns_) >= flush_timeout_ns_) {
        out.swap(held_ids_);
        first_held_ns_ = 0u;
        ++total_flushes_;
    }
    return out;
}

size_t CommitAndHoldBatcher::held_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return held_ids_.size();
}

uint64_t CommitAndHoldBatcher::total_flushes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return total_flushes_;
}

/* ---- Independent Fail-Closed WindowServer Gate (GARNET_AIR_ACO_WS) ---- */

WsNativeGateStatus evaluate_ws_native_gate(bool is_windowserver,
                                           const char *ws_env_val,
                                           const char *app_env_val,
                                           bool safe_mode,
                                           bool device_lost) {
    /* App-level GARNET_AIR_ACO never enables WindowServer implicitly. */
    (void)app_env_val;

    WsNativeGateStatus st;
    st.release_status = kWsNativeGateReleaseMarker;

    if (!is_windowserver) {
        st.allowed = false;
        st.decision = WsNativeGateDecision::NotWindowServer;
        st.reason = "non-WindowServer process";
        return st;
    }
    if (safe_mode) {
        st.allowed = false;
        st.decision = WsNativeGateDecision::DeniedSafeMode;
        st.reason = "safe mode forces WindowServer native gate off";
        return st;
    }
    if (device_lost) {
        st.allowed = false;
        st.decision = WsNativeGateDecision::DeniedDeviceLost;
        st.reason = "device-lost latch forces WindowServer native gate off";
        return st;
    }
    if (ws_env_val && ws_env_val[0] == '1' && ws_env_val[1] == '\0') {
        st.allowed = true;
        st.decision = WsNativeGateDecision::AllowedOptIn;
        st.reason = "GARNET_AIR_ACO_WS=1 opt-in active";
        return st;
    }

    st.allowed = false;
    st.decision = WsNativeGateDecision::DeniedDefaultOff;
    st.reason = "GARNET_AIR_ACO_WS default-off (UNTESTED / RELEASE-BLOCKING)";
    return st;
}

/* ---- Pure-Native GarnetGLDrawable & garnet_glir_bridge Handoff ---- */

void gl_drawable_color_depth_to_format(uint32_t color_depth_mode,
                                       uint32_t *out_fourcc,
                                       PixelFormat *out_mtl_fmt,
                                       uint32_t *out_bpp) {
    uint32_t fourcc = kIosFourccBGRA;
    PixelFormat mtl_fmt = PixelFormat::BGRA8Unorm;
    uint32_t bpp = 4u;

    if (color_depth_mode == 0xBu || color_depth_mode == 0xCu || color_depth_mode == 0xDu) {
        fourcc = kIosFourccRGhA;
        mtl_fmt = PixelFormat::RGBA16Float;
        bpp = 8u;
    } else if (color_depth_mode == 0xFu) {
        fourcc = kIosFourccL10R;
        mtl_fmt = PixelFormat::BGR10A2Unorm;
        bpp = 4u;
    }

    if (out_fourcc)
        *out_fourcc = fourcc;
    if (out_mtl_fmt)
        *out_mtl_fmt = mtl_fmt;
    if (out_bpp)
        *out_bpp = bpp;
}

size_t gl_drawable_aligned_row_bytes(uint32_t width, uint32_t bpp) {
    if (width == 0u || width > kGlDrawableMaxDim)
        return 0u;
    if (bpp != 4u && bpp != 8u)
        bpp = 4u;
    const size_t raw = static_cast<size_t>(width) * static_cast<size_t>(bpp);
    return (raw + static_cast<size_t>(kGlDrawableRowAlign - 1u)) &
           ~static_cast<size_t>(kGlDrawableRowAlign - 1u);
}

bool build_gl_drawable_handoff(const NativeSurfaceContext &surf_ctx,
                               uint32_t seq,
                               uint32_t width,
                               uint32_t height,
                               uint32_t color_depth_mode,
                               const uint32_t iosurface_ids[kGlDrawableNumBuffers],
                               const uint32_t mach_ports[kGlDrawableNumBuffers],
                               const uint64_t gpu_vas[kGlDrawableNumBuffers],
                               GarnetGLDrawableHandoff &out_handoff,
                               std::string &out_error) {
    out_handoff = {};
    if (!surf_ctx.is_initialized()) {
        out_error = "NativeSurfaceContext is not initialized";
        return false;
    }
    if (seq == 0u || (seq & 0xFF000000u) != 0u) {
        out_error = "invalid GarnetGLDrawable sequence token";
        return false;
    }
    if (width == 0u || height == 0u || width > kGlDrawableMaxDim || height > kGlDrawableMaxDim) {
        out_error = "invalid GarnetGLDrawable dimensions";
        return false;
    }
    if (!iosurface_ids || !mach_ports || !gpu_vas) {
        out_error = "missing double-buffer IOSurface/Mach-port/VA arrays";
        return false;
    }

    uint32_t fourcc = 0u;
    PixelFormat mtl_fmt = PixelFormat::Invalid;
    uint32_t bpp = 0u;
    gl_drawable_color_depth_to_format(color_depth_mode, &fourcc, &mtl_fmt, &bpp);
    const size_t row_bytes = gl_drawable_aligned_row_bytes(width, bpp);
    if (row_bytes == 0u || row_bytes > UINT32_MAX) {
        out_error = "failed to compute 256-byte-aligned GL drawable row stride";
        return false;
    }

    out_handoff.connect_handle = kGlDrawableConnectTag | static_cast<uint64_t>(seq);
    out_handoff.surface_id = seq;
    out_handoff.width = width;
    out_handoff.height = height;
    out_handoff.color_depth_mode = color_depth_mode;
    out_handoff.fourcc = fourcc;
    out_handoff.mtl_format = mtl_fmt;
    out_handoff.bpp = bpp;
    out_handoff.swap_rect[2] = width;
    out_handoff.swap_rect[3] = height;

    for (uint32_t i = 0u; i < kGlDrawableNumBuffers; ++i) {
        if (iosurface_ids[i] == 0u || !is_canonical_gpu_va(gpu_vas[i]) || gpu_vas[i] == 0u) {
            out_error = "invalid GL drawable buffer IOSurface ID or GPU VA";
            out_handoff = {};
            return false;
        }
        IoSurfaceDesc sdesc = {};
        sdesc.iosurface_id = iosurface_ids[i];
        sdesc.fourcc = fourcc;
        sdesc.mtl_format = mtl_fmt;
        sdesc.width = width;
        sdesc.height = height;
        sdesc.bytes_per_row = static_cast<uint32_t>(row_bytes);
        sdesc.bytes_per_elem = bpp;
        sdesc.mtl_usage = kMtlTexUsageShaderRead | kMtlTexUsageRenderTarget;
        sdesc.is_scanout = true;
        sdesc.allow_tiled = true;
        sdesc.allow_dcc = true;

        IoSurfaceImportPlan iplan = plan_iosurface_import(surf_ctx, sdesc);
        if (iplan.path != IoSurfaceBackingPath::IoAccelVram || !iplan.surface_layout.valid) {
            out_error = "GL drawable buffer layout failed: " + iplan.diagnostic;
            out_handoff = {};
            return false;
        }
        if ((gpu_vas[i] & (iplan.dml.required_align - 1ull)) != 0ull) {
            out_error = "GL drawable GPU VA does not satisfy required surface alignment";
            out_handoff = {};
            return false;
        }

        GarnetGLDrawableBuffer &buf = out_handoff.buffers[i];
        buf.iosurface_id = iosurface_ids[i];
        buf.mach_port = mach_ports[i];
        buf.bytes_per_row = iplan.dml.pitch_bytes;
        buf.gpu_va = gpu_vas[i];
        buf.bo_size = iplan.dml.min_bo_bytes;
        buf.surface_layout = std::move(iplan.surface_layout);
        buf.valid = true;
    }

    out_handoff.valid = true;
    return true;
}

bool validate_glir_bridge_handoff(const GlirBridgeHandoffDesc &desc, std::string &out_error) {
    if (!desc.air_bitcode || desc.air_bitcode_size < 4u) {
        out_error = "missing lowered AIR bitcode buffer";
        return false;
    }
    if (desc.air_bitcode_size > (16u * 1024u * 1024u)) {
        out_error = "AIR bitcode exceeds 16 MiB bridge ceiling";
        return false;
    }
    if (!has_standard_air_magic(desc.air_bitcode, desc.air_bitcode_size)) {
        out_error = "GLIR bridge output lacks standard LLVM bitcode or MTLB magic";
        return false;
    }
    if ((desc.bitcode_kind == GlirBitcodeKind::GlCoreIr ||
         desc.bitcode_kind == GlirBitcodeKind::GlesIr) &&
        !desc.bridge_lowered) {
        out_error = "GLCoreIR/GLESIR payload must be lowered to standard AIR before native compile";
        return false;
    }
    if (desc.drawable) {
        if (!desc.drawable->valid ||
            (desc.drawable->connect_handle >> 32) != (kGlDrawableConnectTag >> 32) ||
            desc.drawable->active_buffer_idx >= kGlDrawableNumBuffers ||
            !desc.drawable->buffers[desc.drawable->active_buffer_idx].valid) {
            out_error = "attached GarnetGLDrawableHandoff is invalid";
            return false;
        }
    }
    return true;
}

#ifdef HAVE_AMDGPU_DARWIN
bool import_darwin_ioaccel_vram_bo(void *ac_drm_device_ptr,
                                   uint32_t kms_handle,
                                   uint64_t bo_size,
                                   uint64_t alignment,
                                   uint64_t vm_flags,
                                   NativeBo &out_bo,
                                   std::string &out_error,
                                   bool read_only) {
    (void)read_only; /* GPU PTE stays AMDGPU_VM_PAGE_WRITEABLE per docs/INVARIANTS.md. */
    out_bo = {};
    if (!ac_drm_device_ptr || kms_handle == 0u || bo_size == 0ull) {
        out_error = "invalid Darwin ioaccel_vram BO import arguments";
        return false;
    }
    auto *dev = static_cast<ac_drm_device *>(ac_drm_device_ptr);
    ac_drm_bo bo = {};
    const int rc = ac_drm_darwin_bo_import_handle(dev, kms_handle, bo_size, &bo);
    if (rc != 0 || !bo.abo) {
        out_error = "ac_drm_darwin_bo_import_handle failed for ioaccel_vram handle";
        return false;
    }
    const uint64_t eff_size = align_up_u64(bo_size, kPageBytes);
    if (eff_size == 0ull) {
        ac_drm_bo_free(dev, bo);
        out_error = "ioaccel_vram BO size overflow";
        return false;
    }
    const uint64_t eff_align = std::max<uint64_t>(alignment, kPageBytes);
    uint64_t gpu_va = 0ull;
    amdgpu_va_handle va_handle = nullptr;
    if (ac_drm_va_range_alloc(dev, amdgpu_gpu_va_range_general, eff_size,
                              preferred_gpu_va_alignment(eff_size, eff_align), 0ull,
                              &gpu_va, &va_handle, 0u) != 0) {
        ac_drm_bo_free(dev, bo);
        out_error = "ac_drm_va_range_alloc failed for ioaccel_vram BO";
        return false;
    }
    /* Always map imported ioaccel_vram BOs with AMDGPU_VM_PAGE_WRITEABLE for legal
     * blit uploads while RDNA4N_IOACCEL_IMPORT_F_WRITABLE is gated by mtl_usage. */
    const uint64_t eff_vm_flags = compute_ioaccel_import_vm_flags(vm_flags, false);
    const uint64_t drm_vm_flags =
        ((eff_vm_flags & kVmFlagReadable) ? AMDGPU_VM_PAGE_READABLE : 0ull) |
        ((eff_vm_flags & kVmFlagWriteable) ? AMDGPU_VM_PAGE_WRITEABLE : 0ull) |
        ((eff_vm_flags & kVmFlagMtypeUc) ? AMDGPU_VM_MTYPE_UC : AMDGPU_VM_MTYPE_NC);
    if (ac_drm_bo_va_op_raw(dev, kms_handle, 0ull, eff_size, gpu_va, drm_vm_flags,
                            AMDGPU_VA_OP_MAP) != 0) {
        ac_drm_va_range_free(va_handle);
        ac_drm_bo_free(dev, bo);
        out_error = "ac_drm_bo_va_op_raw(MAP) failed for ioaccel_vram BO";
        return false;
    }
    out_bo.gpu_va = gpu_va;
    out_bo.size = eff_size;
    out_bo.kms_handle = kms_handle;
    out_bo.bo_opaque = bo.abo;
    out_bo.va_opaque = va_handle;
    out_bo.domain = MemDomain::Vram;
    out_bo.vm_flags = eff_vm_flags;
    out_bo.cpu_mapped = false;
    return true;
}
#endif

} // namespace gm::native
