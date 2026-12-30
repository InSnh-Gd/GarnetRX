/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_subpass.mm - Deferred preparation, coalescing and
 * subpass construction for GarnetNativeRenderCommandEncoder.
 */

#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_command_render_coalesce.h"
#import "gm_native_objc_icb_render.h"
#import "gm_native_objc_tess.h"

#include "gm_mesa_gfx_bridge.h"
#include "gm_native_mem.h"
#include "gm_native_ngg_cull.h"
#include "gm_native_rt_accel_pure.h"
#include "gm_native_rt_cm_pure.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace gm::native::render_detail {

namespace {

struct RenderArenaAllocCtx {
    gm::native::mtl::GarnetDeviceCore *core = nullptr;
    RenderPassArenaLease *lease = nullptr;
};

bool render_arena_alloc_chunk(void *ctx,
                              uint64_t min_bytes,
                              uint64_t align,
                              gm::native::RenderArenaChunk &out) {
    (void)align;
    auto *ac = static_cast<RenderArenaAllocCtx *>(ctx);
    if (!ac || !ac->core || !ac->core->gfxRunner || !ac->lease) {
        return false;
    }
    gm::native::NativeBo bo = {};
    std::string err;
    if (!ac->core->gfxRunner->alloc_buffer(min_bytes, gm::native::StorageMode::Shared, bo, err) ||
        !bo.cpu || bo.gpu_va == 0ull) {
        if (bo.gpu_va != 0ull) {
            ac->core->gfxRunner->free_buffer(bo);
        }
        return false;
    }
    ac->lease->bos.push_back(bo);
    out.cpu = bo.cpu;
    out.gpu_va = bo.gpu_va;
    out.capacity = bo.size;
    out.offset = 0ull;
    out.handle = ac->lease->bos.size() - 1u;
    return true;
}

bool is_pseudo_draw_kind(gm::native::NativeGfxDrawKind kind) {
    return kind == gm::native::NativeGfxDrawKind::TimestampSample ||
           kind == gm::native::NativeGfxDrawKind::OcclusionBegin ||
           kind == gm::native::NativeGfxDrawKind::OcclusionEnd ||
           kind == gm::native::NativeGfxDrawKind::Barrier;
}

using gm::native::render_detail::get_clear_meta_pipeline;
using gm::native::render_detail::get_resolve_meta_pipeline;
using gm::native::render_detail::get_stencil_clear_vs_pipeline;
using gm::native::render_detail::kStageTableAllocBytes;
using gm::native::render_detail::meta_to_gfx_pso;
using gm::native::render_detail::populate_stage_table;
using gm::native::render_detail::texture_total_slices;
using gm::native::render_detail::write_color_inputs;

gm_native_gfx_depth_stencil_state_t default_depth_stencil_state() {
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    ds.front_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
                        GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
                        0xFFu, 0xFFu, 0u};
    ds.back_stencil = ds.front_stencil;
    ds.early_z_enable = true;
    return ds;
}

void set_color_target_surface(gm_native_gfx_color_target_t &rt,
                              GarnetNativeTexture *tex,
                              NSUInteger level) {
    GarnetNativeTexture *root = [tex gmRootTexture];
    rt.gpu_va = [root gmBaseGpuVA];
    rt.width = static_cast<uint32_t>(root.width);
    rt.height = static_cast<uint32_t>(root.height);
    rt.resource_type = root.textureType == MTLTextureType3D ? 2u : 1u;
    rt.depth = static_cast<uint32_t>(
        rt.resource_type == 2u ? root.depth
                               : std::max(1u, texture_total_slices(root)));
    rt.mip_level = static_cast<uint32_t>([tex gmRootLevel] + level);
    rt.max_mip = static_cast<uint32_t>(root.mipmapLevelCount - 1);
}

void push_unique_texture(std::vector<GarnetNativeTexture *> &out,
                         GarnetNativeTexture *tex) {
    if (!tex) return;
    GarnetNativeTexture *root = [tex gmRootTexture] ?: tex;
    if (std::find(out.begin(), out.end(), root) == out.end()) {
        out.push_back(root);
    }
}

void push_unique_key(std::vector<uint64_t> &out, uint64_t key) {
    if (key == 0ull) return;
    if (std::find(out.begin(), out.end(), key) == out.end()) {
        out.push_back(key);
    }
}

bool color_uses_separate_resolve(const RecordedColorTarget &ct,
                                 bool yInvert) {
    const auto *traits = gm::native::mtl::lookup_mtl_format_traits(
        static_cast<uint32_t>(ct.texture.pixelFormat));
    return yInvert || ct.texture.sampleCount <= 1u ||
           ct.resolveTexture.pixelFormat != ct.texture.pixelFormat ||
           (traits && traits->is_integer);
}

bool block_has_io_write(const RenderPassCoalesceBlock &block,
                        GarnetNativeTexture *texture) {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    const uint64_t aliasKey = [root gmIoSurfaceAliasKey];
    for (GarnetNativeTexture *prior : block.ioSurfaceWrites) {
        if (!prior) continue;
        GarnetNativeTexture *priorRoot = [prior gmRootTexture] ?: prior;
        if (priorRoot == root) return true;
        if (aliasKey != 0ull && [priorRoot gmIoSurfaceAliasKey] == aliasKey) {
            return true;
        }
    }
    return false;
}

bool block_has_full_io_write(const RenderPassCoalesceBlock &block,
                             GarnetNativeTexture *texture) {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    const uint64_t aliasKey = [root gmIoSurfaceAliasKey];
    for (GarnetNativeTexture *prior : block.ioSurfaceFullOverwrites) {
        if (!prior) continue;
        GarnetNativeTexture *priorRoot = [prior gmRootTexture] ?: prior;
        if (priorRoot == root) return true;
        if (aliasKey != 0ull && [priorRoot gmIoSurfaceAliasKey] == aliasKey) return true;
    }
    return false;
}

bool block_has_repitched_write(const RenderPassCoalesceBlock &block,
                               GarnetNativeTexture *texture) {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    for (GarnetNativeTexture *prior : block.repitchedWrites) {
        if (prior && ([prior gmRootTexture] ?: prior) == root) return true;
    }
    return false;
}

void abandon_block_io_writes(RenderPassCoalesceBlock &block) {
    for (GarnetNativeTexture *texture : block.ioSurfaceWrites) {
        if (texture) [texture gmAbandonIoSurfaceWrite];
    }
    for (GarnetNativeTexture *texture : block.repitchedWrites) {
        if (texture) [texture gmAbandonRepitchWrite];
    }
    block.ioSurfaceWrites.clear();
    block.ioSurfaceFullOverwrites.clear();
    block.repitchedWrites.clear();
}

void begin_io_write(RenderPassCoalesceBlock &block,
                    GarnetNativeTexture *texture,
                    bool overwrite) {
    if (!texture) return;
    const gm::native::mtl::RenderPassSubmitCtx &ctx = block.submitCtx;
    const bool alreadyGroup =
        block.group && block.group->has_io_surface_write(texture);
    const bool alreadyBlock = block_has_io_write(block, texture);
    if ([texture gmHasIoSurface]) {
        if (ctx.on_iosurface_use) ctx.on_iosurface_use(texture, true);
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        if (!alreadyGroup && !alreadyBlock) {
            uint64_t ftok = 0ull, fval = 0ull;
            [texture gmBeginIoSurfaceUse:YES
                               overwrite:overwrite
                           outFenceToken:&ftok
                           outFenceValue:&fval];
            if (ftok != 0ull && fval != 0ull && ctx.on_iosurface_fence) {
                ctx.on_iosurface_fence(ftok, fval, block.ioSurfaceWaits);
            }
            if (std::find(block.ioSurfaceWrites.begin(),
                          block.ioSurfaceWrites.end(),
                          root) == block.ioSurfaceWrites.end()) {
                block.ioSurfaceWrites.push_back(root);
            }
        }
        if (overwrite && std::find(block.ioSurfaceFullOverwrites.begin(),
                                   block.ioSurfaceFullOverwrites.end(), root) ==
                              block.ioSurfaceFullOverwrites.end()) {
            block.ioSurfaceFullOverwrites.push_back(root);
        }
    }
    if ([texture gmIsRepitchedShadow]) {
        const bool groupHasRepitch =
            block.group && block.group->has_repitched_write(texture);
        const bool blockHasRepitch = block_has_repitched_write(block, texture);
        if (!groupHasRepitch && !blockHasRepitch) {
            [texture gmBeginRepitchWrite:overwrite];
            block.repitchedWrites.push_back(
                [texture gmRootTexture] ?: texture);
        }
    }
}

void build_resolve_sources(const RenderPassEncoderSnapshot &enc,
                           std::vector<RenderPassResolveSource> &out) {
    out.clear();
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        const auto &ct = enc.colors[i];
        if (!ct.enabled || !ct.needsResolve || !ct.texture || !ct.resolveTexture ||
            color_uses_separate_resolve(ct, enc.colorResolveYInvert[i])) {
            continue;
        }
        const uint32_t dstSlices = texture_total_slices(ct.resolveTexture);
        for (uint32_t layer = 0u; layer < enc.resolveLayers; ++layer) {
            GarnetNativeTexture *view = ct.texture;
            if (enc.resolveLayers > 1u || ct.slice != 0u ||
                ct.texture.textureType == MTLTextureType2DMultisampleArray) {
                view = (GarnetNativeTexture *)[(id<MTLTexture>)ct.texture
                    newTextureViewWithPixelFormat:ct.texture.pixelFormat
                                      textureType:MTLTextureType2DMultisample
                                           levels:NSMakeRange(ct.level, 1u)
                                           slices:NSMakeRange(ct.slice + layer, 1u)];
            }
            if (!view || ct.resolveSlice + layer >= dstSlices) {
                [enc.cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"MSAA resolve layer is outside the source or resolve texture")];
                break;
            }
            [enc.cmdBuf gmRetainInFlight:view];
            out.push_back({i, layer, view});
        }
    }
}

template <typename SkipSeedFn, typename FullOverwriteFn, typename WriteBeginFn>
void sync_sampled_render_surfaces_with_skip(
    const RenderEncoderPools &pools,
    const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
    RenderPassCoalesceGroup *group,
    bool &ioAccelNeedsGl2Inv,
    std::vector<gm::native::NativeTimelineSubmitWait> &extraWaits,
    SkipSeedFn &&skipSeed,
    FullOverwriteFn &&isFullOverwrite,
    WriteBeginFn &&onWrite) {
    InlinePtrDedupSet<16u> syncedRoots;
    auto beginSkippedPageonRead = [&](GarnetNativeTexture *tex) {
        if (!tex || ![tex gmIsIoAccelVram]) return;
        uint64_t ftok = 0ull, fval = 0ull;
        (void)[tex gmSyncIoAccelSeedWithSkipPageon:YES
                                           forWrite:NO
                                      outFenceToken:&ftok
                                      outFenceValue:&fval
                                              error:nil];
        if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
            submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
        }
    };
    for (const auto &u : pools.usedIoSurfaceTextures) {
        GarnetNativeTexture *utex = u.first;
        if (!utex || ![utex gmHasIoSurface]) continue;
        const bool isWrite = u.second;
        GarnetNativeTexture *root = [utex gmRootTexture] ?: utex;
        if (!syncedRoots.insert((__bridge const void *)root)) continue;
        if (submitCtx.on_iosurface_use) submitCtx.on_iosurface_use(utex, isWrite);
        if (skipSeed(root)) {
            const bool fullOverwrite = isFullOverwrite(root);
            if (![root gmIsIoAccelVram] || !fullOverwrite) {
                uint64_t ftok = 0ull, fval = 0ull;
                [utex gmBeginIoSurfaceUse:NO
                                overwrite:NO
                            outFenceToken:&ftok
                            outFenceValue:&fval];
                if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                    submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
                }
            } else {
                beginSkippedPageonRead(utex);
            }
            if ([root gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
            continue;
        }
        if (isWrite) {
            onWrite(root);
        } else if (!group || !group->can_skip_readonly_ioaccel_sync(utex)) {
            uint64_t ftok = 0ull, fval = 0ull;
            [utex gmBeginIoSurfaceUse:NO
                            overwrite:NO
                        outFenceToken:&ftok
                        outFenceValue:&fval];
            if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
            }
            if (group) group->note_synced_readonly_ioaccel_root(utex);
        }
        if ([root gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
    }
    auto syncSlice = [&](gm::native::RenderSliceRange rng) {
        const uint32_t tc = pools.texPool.slice_count(rng);
        const auto *tp = pools.texPool.slice_data(rng);
        for (uint32_t ti = 0u; ti < tc; ++ti) {
            GarnetNativeTexture *stex = tp[ti].second;
            if (!stex) continue;
            GarnetNativeTexture *root = [stex gmRootTexture] ?: stex;
            if (!syncedRoots.insert((__bridge const void *)root)) continue;
            if (skipSeed(root)) {
                if ([stex gmHasIoSurface]) {
                    if (submitCtx.on_iosurface_use) {
                        submitCtx.on_iosurface_use(stex, false);
                    }
                    if (![root gmIsIoAccelVram] || !isFullOverwrite(root)) {
                        uint64_t ftok = 0ull, fval = 0ull;
                        [stex gmBeginIoSurfaceUse:NO
                                        overwrite:NO
                                    outFenceToken:&ftok
                                    outFenceValue:&fval];
                        if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                            submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
                        }
                    } else {
                        beginSkippedPageonRead(stex);
                    }
                }
                if ([root gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
                continue;
            }
            if ([stex gmHasIoSurface]) {
                if (submitCtx.on_iosurface_use) submitCtx.on_iosurface_use(stex, false);
                if (!group || !group->can_skip_readonly_ioaccel_sync(stex)) {
                    uint64_t ftok = 0ull, fval = 0ull;
                    [stex gmBeginIoSurfaceUse:NO
                                    overwrite:NO
                                outFenceToken:&ftok
                                outFenceValue:&fval];
                    if (ftok != 0ull && fval != 0ull && submitCtx.on_iosurface_fence) {
                        submitCtx.on_iosurface_fence(ftok, fval, extraWaits);
                    }
                    if (group) group->note_synced_readonly_ioaccel_root(stex);
                }
                if ([stex gmConsumeIoAccelNeedsGl2Inv]) ioAccelNeedsGl2Inv = true;
            }
            if ([stex gmIsRepitchedShadow]) [stex gmSyncFromParentBuffer];
        }
    };
    for (const auto &rd : pools.draws) {
        syncSlice(rd.vsTextures);
        syncSlice(rd.fsTextures);
        syncSlice(rd.objTextures);
    }
}

} // namespace

NSError *render_coalesce_prepare_block(RenderPassCoalesceGroup &group,
                                       RenderPassCoalesceBlock &block) {
    using namespace gm::native::mtl;
    const std::shared_ptr<RenderPassEncoderSnapshot> enc = block.encoder;
    if (!enc || !enc->core || !enc->pools) {
        return make_native_objc_error(2, @"render pass preparation snapshot missing");
    }
    if (group.core && group.core != enc->core) {
        return make_native_objc_error(2, @"coalesced render passes use different devices");
    }
    if (block.group != &group) {
        return make_native_objc_error(2, @"render pass must be added to the coalesce group");
    }
    block.core = enc->core;
    block.pools = enc->pools;
    block.resolveSources = enc->resolveSources;
    block.meta = block.capability.meta;
    block.submitCtx = group.sharedCtx;
    block.syncState = RenderPassSyncState::Preparing;
    group.core = enc->core;
    group.logVA = enc->logVA;
    group.hasTaskDraws = group.hasTaskDraws || block.meta.hasTaskDraws;
    group.writesIoAccelVram =
        group.writesIoAccelVram || block.meta.writesIoAccelVram;

    const auto &colors = enc->colors;
    auto &pools = *enc->pools;
    const auto &draws = pools.draws;
    const bool renderedWork = std::any_of(
        draws.begin(), draws.end(), [](const RecordedDraw &rd) {
            return !is_pseudo_draw_kind(rd.call.kind) &&
                   rd.call.kind != gm::native::NativeGfxDrawKind::Barrier;
        });
    auto attachmentNeedsIoWrite = [&](GarnetNativeTexture *texture,
                                      uint32_t storeAction) {
        return gm_native_store_action_writes_back(storeAction) ||
               (texture && [texture gmHasIoSurface] && renderedWork);
    };

    auto clearsWhole = [&](const RecordedColorTarget &ct) {
        return gm::native::render_clear_overwrites_whole(
            enc->areaLimited, ct.loadAction == MTLLoadActionClear,
            std::max<NSUInteger>(1, ct.texture.width >> ct.level),
            std::max<NSUInteger>(1, ct.texture.height >> ct.level),
            enc->targetW, enc->targetH);
    };

    for (const auto &ct : colors) {
        if (!ct.enabled) continue;
        const uint32_t storeAction = static_cast<uint32_t>(ct.storeAction);
        if (attachmentNeedsIoWrite(ct.texture, storeAction)) {
            begin_io_write(block, ct.texture, clearsWhole(ct));
        }
        if (ct.needsResolve &&
            (gm_native_store_action_resolves(storeAction) ||
             (ct.resolveTexture && [ct.resolveTexture gmHasIoSurface] && renderedWork))) {
            begin_io_write(block, ct.resolveTexture, !enc->areaLimited);
        }
    }
    if (enc->depthTex &&
        attachmentNeedsIoWrite(enc->depthTex, static_cast<uint32_t>(enc->depthStore))) {
        begin_io_write(block, enc->depthTex,
                       enc->depthLoad == MTLLoadActionClear && !enc->areaLimited);
    }
    if (enc->stencilTex &&
        attachmentNeedsIoWrite(enc->stencilTex, static_cast<uint32_t>(enc->stencilStore))) {
        begin_io_write(block, enc->stencilTex,
                       enc->stencilLoad == MTLLoadActionClear && !enc->areaLimited);
    }
    if (block.group) block.group->adopt_io_surface_writes(block);

    std::array<GmColorAttachmentFormat, kGmGfx12MaxColorTargets> clearColorFmts = {};
    uint8_t gpuClearColorMask = 0u;
    for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
        const auto &ct = colors[i];
        if (!ct.enabled || !ct.texture) continue;
        clearColorFmts[i] = static_cast<GmColorAttachmentFormat>(
            mtl_format_to_color_attachment_fmt(
                static_cast<uint32_t>(ct.texture.pixelFormat)));
        if (ct.loadAction != MTLLoadActionClear) continue;
        void *cpu = [ct.texture gmCpuPointer];
        if (clearsWhole(ct) && gm::native::native_render_allow_cpu_linear_clear(
                block.submitCtx.allow_async_render,
                block.submitCtx.timeline_waits.size(),
                cpu != nullptr,
                [ct.texture gmIsLinear] != NO,
                enc->targetSamples)) {
            const auto &ll = [ct.texture gmLinearLayout];
            if (ct.level >= ll.mips.size()) {
                return make_native_objc_error(
                    5, @"color attachment mip level out of bounds");
            }
            uint8_t px[16] = {};
            uint32_t bpe = 0u;
            if (!encode_clear_color_pixel(
                    static_cast<uint32_t>(ct.texture.pixelFormat),
                    ct.clearColor.red, ct.clearColor.green,
                    ct.clearColor.blue, ct.clearColor.alpha, px, bpe)) {
                return make_native_objc_error(
                    1,
                    [NSString stringWithFormat:
                          @"UNSUPPORTED: clear color pixel format encoding (MTLPixelFormat=%lu)",
                          static_cast<unsigned long>(ct.texture.pixelFormat)]);
            }
            clear_linear_surface_cpu(
                cpu, ll.mips[ct.level], static_cast<uint32_t>(ct.slice),
                ll.slice_stride_bytes, px, bpe);
        } else {
            gpuClearColorMask |= static_cast<uint8_t>(1u << i);
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    block.clearColorFmts = clearColorFmts;
    block.gpuClearColorMask = gpuClearColorMask;

    GarnetNativeTexture *effDepthTex =
        enc->depthTex ? enc->depthTex : enc->stencilTex;
    block.needGpuDepthClear =
        (enc->depthTex != nil && enc->depthLoad == MTLLoadActionClear);
    block.needGpuStencilClear =
        (enc->stencilTex != nil && enc->stencilLoad == MTLLoadActionClear &&
         (enc->stencilTex.pixelFormat == MTLPixelFormatStencil8 ||
          enc->stencilTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
          enc->stencilTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8));

    block.allSamples.clear();
    block.allSamples.reserve(enc->startSamples.size() + enc->endSamples.size() + 4u);
    for (const auto &sample : enc->startSamples) block.allSamples.push_back(sample);

    block.firstDrawIdx = static_cast<uint32_t>(draws.size());
    block.hasRealDraw = false;
    for (size_t di = 0u; di < draws.size(); ++di) {
        const RecordedDraw &rd = draws[di];
        if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample) {
            if (rd.sampleBuffer) {
                block.allSamples.push_back(
                    {rd.sampleBuffer, rd.sampleIndex, rd.call.timestamp.dst_gpu_va});
            }
        } else if (rd.call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
            block.hasRealDraw = true;
        } else if (!is_pseudo_draw_kind(rd.call.kind)) {
            if (block.firstDrawIdx == draws.size() && !rd.icb) {
                block.firstDrawIdx = static_cast<uint32_t>(di);
            }
            block.hasRealDraw = true;
        }
    }
    for (const auto &sample : enc->endSamples) block.allSamples.push_back(sample);

    const bool anyResolve = !block.resolveSources.empty();
    block.meta.subpassCountEstimate =
        ((block.gpuClearColorMask != 0u || block.needGpuDepthClear) ? 1u : 0u) +
        (block.needGpuStencilClear ? 1u : 0u) +
        (block.hasRealDraw ? 1u : 0u) +
        static_cast<uint32_t>(block.resolveSources.size());
    block.capability.meta.subpassCountEstimate =
        block.meta.subpassCountEstimate;
    const bool empty = !block.hasRealDraw && block.gpuClearColorMask == 0u &&
                       !block.needGpuDepthClear && !block.needGpuStencilClear &&
                       !anyResolve && block.allSamples.empty() && !block.occlusion;
    if (empty) {
        for (const auto &wait : block.submitCtx.timeline_waits) {
            if (!wait.event) continue;
            const auto status = wait.event->wait(wait.value, 10000000000ull, nullptr);
            if (status != gm::native::TimelineWaitStatus::Satisfied) {
                return make_native_objc_error(
                    4,
                    [NSString stringWithFormat:
                          @"empty render pass timeline wait failed (%u)",
                          static_cast<unsigned>(status)]);
            }
        }
        block.empty = true;
        block.prepared = true;
        block.syncState = RenderPassSyncState::Ready;
        return nil;
    }

    for (const auto &sample : block.allSamples) {
        if (!sample.sampleBuffer) continue;
        NSError *prepErr = nil;
        if (![sample.sampleBuffer gmPrepareSlotForSample:sample.sampleIndex
                                              timeoutNS:10000000000ull
                                                  error:&prepErr]) {
            return prepErr ?: make_native_objc_error(
                4, @"failed to prepare render timestamp slot");
        }
    }

    block.gpuClearColorMask = gpuClearColorMask;
    block.needGpuDepthClear =
        (enc->depthTex != nil && enc->depthLoad == MTLLoadActionClear);
    block.needGpuStencilClear =
        (enc->stencilTex != nil && enc->stencilLoad == MTLLoadActionClear &&
         (enc->stencilTex.pixelFormat == MTLPixelFormatStencil8 ||
          enc->stencilTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
          enc->stencilTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8));
    block.anyAmpLayerOffset = (enc->rtArrayLen > 1u);
    block.maxAmpLayerOff = (enc->rtArrayLen > 1u) ? (enc->rtArrayLen - 1u) : 0u;
    for (const auto &rd : draws) {
        if (rd.ampCount <= 1u) continue;
        for (uint32_t ai = 0u; ai < rd.ampCount; ++ai) {
            const uint32_t lo = rd.ampMappings[ai].render_target_array_index_offset;
            if (lo != 0u) {
                block.anyAmpLayerOffset = true;
                block.maxAmpLayerOff = std::max(block.maxAmpLayerOff, lo);
            }
        }
    }

    enum radeon_family gfxFamily = CHIP_GFX1200;
    bool isChipRev0 = false;
    const bool envHizEnabled = gm_native_hiz_enabled();
    block.hizInitAllowed = false;
    {
        std::lock_guard<std::mutex> runLock(enc->core->runnerMutex);
        if (enc->core->runner && enc->core->runner->radeon_info()) {
            const auto *ri = enc->core->runner->radeon_info();
            gfxFamily = ri->family;
            isChipRev0 = (ri->gfx_level == GFX12 && ri->chip_rev == 0u);
        }
        const bool skipGfxSubmit =
            !block.hasRealDraw && block.gpuClearColorMask == 0u &&
            !block.needGpuDepthClear && !block.needGpuStencilClear &&
            !anyResolve && block.allSamples.empty();
        if (!skipGfxSubmit) {
            block.hizInitAllowed =
                envHizEnabled && !isChipRev0 && effDepthTex != nil &&
                [effDepthTex gmHasHiZ] &&
                effDepthTex.pixelFormat != MTLPixelFormatStencil8;
            if (block.hizInitAllowed && [effDepthTex gmHiZNeedsInit]) {
                const auto &dsl = [effDepthTex gmSurfaceLayout];
                const uint64_t hizVA = [effDepthTex gmHiZGpuVA];
                if (enc->core->runner && dsl.hiz_size > 0u && hizVA != 0ull) {
                    const auto fres = enc->core->runner->run_compute_const_fills(
                        {{hizVA, dsl.hiz_size, GM_NATIVE_GFX12_HIZ_INITIAL_VALUE}});
                    if (!fres.ok) {
                        return make_native_objc_error(
                            4,
                            [NSString stringWithFormat:
                                  @"GFX12 HiZ init clear failed: %s",
                                  fres.error.c_str()]);
                    }
                    [effDepthTex gmSetHiZValid:YES];
                }
            } else if (!block.hizInitAllowed && effDepthTex != nil &&
                       (block.needGpuDepthClear || block.hasRealDraw)) {
                [effDepthTex gmInvalidateHiZ];
            }
        }
    }
    block.gfxFamily = gfxFamily;

    if (!block.hasRealDraw && block.gpuClearColorMask == 0u &&
        !block.needGpuDepthClear && !block.needGpuStencilClear &&
        !anyResolve && block.allSamples.empty()) {
        for (const auto &wait : block.submitCtx.timeline_waits) {
            if (!wait.event) continue;
            const auto status = wait.event->wait(wait.value, 10000000000ull, nullptr);
            if (status != gm::native::TimelineWaitStatus::Satisfied) {
                return make_native_objc_error(
                    4,
                    [NSString stringWithFormat:
                          @"empty render pass timeline wait failed (%u)",
                          static_cast<unsigned>(status)]);
            }
        }
        block.empty = true;
        block.prepared = true;
        block.syncState = RenderPassSyncState::Ready;
        return nil;
    }

    bool ioAccelNeedsGl2Inv = block.submitCtx.managed_needs_gl2_inv;
    for (const auto &ct : colors) {
        if (ct.enabled && [ct.texture gmConsumeIoAccelNeedsGl2Inv]) {
            ioAccelNeedsGl2Inv = true;
        }
        if (ct.enabled && ct.needsResolve &&
            [ct.resolveTexture gmConsumeIoAccelNeedsGl2Inv]) {
            ioAccelNeedsGl2Inv = true;
        }
    }

    sync_sampled_render_surfaces_with_skip(
        pools, block.submitCtx, block.group, ioAccelNeedsGl2Inv, block.ioSurfaceWaits,
        [&](GarnetNativeTexture *texture) {
            return block_has_io_write(block, texture) ||
                   block_has_repitched_write(block, texture) ||
                   (block.group &&
                    (block.group->has_io_surface_write(texture) ||
                     block.group->has_repitched_write(texture)));
        },
        [&](GarnetNativeTexture *texture) {
            if (block_has_full_io_write(block, texture)) return true;
            if (!block.group || !texture) return false;
            GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
            const uint64_t aliasKey = [root gmIoSurfaceAliasKey];
            for (GarnetNativeTexture *full : block.group->ioSurfaceFullOverwrites) {
                if (!full) continue;
                GarnetNativeTexture *fullRoot = [full gmRootTexture] ?: full;
                if (fullRoot == root ||
                    (aliasKey != 0ull && [fullRoot gmIoSurfaceAliasKey] == aliasKey)) {
                    return true;
                }
            }
            return false;
        },
        [&](GarnetNativeTexture *texture) {
            if (!block.group) return;
            block.group->adopt_io_surface_writes(block);
            if (!block_has_io_write(block, texture) &&
                !block.group->has_io_surface_write(texture)) {
                begin_io_write(block, texture, false);
                block.group->adopt_io_surface_writes(block);
            }
        });

    if (enc->core->managedDualCopyCount.load(std::memory_order_relaxed) > 0u) {
        if (NSError *managedErr = sync_render_managed_buffers(
                pools, colors, enc->depthTex, enc->stencilTex, ioAccelNeedsGl2Inv)) {
            return managedErr;
        }
    }

    block.ioAccelNeedsGl2Inv = ioAccelNeedsGl2Inv;
    if (block.group) {
        if (ioAccelNeedsGl2Inv) {
            block.group->ioAccelNeedsGl2Inv.store(true, std::memory_order_relaxed);
        }
        block.group->adopt_io_surface_writes(block);
    }
    block.prepared = true;
    block.syncState = RenderPassSyncState::Ready;
    return nil;
}

namespace {

void clear_render_pass_spec(
    gm::native::NativeGfxRenderPassSpec &batchSpec) {
    for (auto &subpass : batchSpec.subpasses) {
        subpass.draws.clear();
        subpass.color_targets.clear();
    }
    batchSpec.subpasses.clear();
    batchSpec.color_targets.clear();
    batchSpec.draws.clear();
    batchSpec.start_timestamps.clear();
    batchSpec.end_timestamps.clear();
    batchSpec.waits.clear();
    batchSpec.signals.clear();
}

void recycle_group_pools(
    RenderPassCoalesceGroup &group,
    gm::native::NativeGfxRenderPassSpec *batchSpec = nullptr) {
    for (auto &block : group.blocks) {
        if (!block) continue;
        if (block->pools && batchSpec &&
            block->mainSubpassIndex < batchSpec->subpasses.size()) {
            block->pools->scratchMainDraws.swap(
                batchSpec->subpasses[block->mainSubpassIndex].draws);
        }
        block->capability.encoder.reset();
        block->encoder.reset();
        block->pools.reset();
    }
    if (!group.core) {
        group.pools.clear();
        return;
    }
    for (auto &pools : group.pools) {
        if (!pools) continue;
        pools->clear_keep_capacity();
        if (group.core->recycledRenderPools.size() <
            gm::native::mtl::GarnetDeviceCore::kMaxRecycledRenderPools) {
            group.core->recycledRenderPools.push_back(std::move(pools));
        }
    }
    group.pools.clear();
}

} // namespace

NSError *render_coalesce_append_block(RenderPassCoalesceGroup &group,
                                      RenderPassCoalesceBlock &block,
                                      gm::native::NativeGfxRenderPassSpec &batchSpec) {
    using namespace gm::native::mtl;
    const std::shared_ptr<RenderPassEncoderSnapshot> enc = block.encoder;
    if (!enc || !enc->core || !enc->pools) {
        return make_native_objc_error(2, @"render pass append snapshot missing");
    }
    if (block.group != &group) {
        return make_native_objc_error(2, @"render pass must be added to the coalesce group");
    }
    if (!block.prepared || block.syncState != RenderPassSyncState::Ready) {
        return make_native_objc_error(
            2, @"render pass must be prepared before appending subpasses");
    }
    if (block.empty || block.subpassesAppended) return nil;

    auto &pools = *enc->pools;
    const auto &draws = pools.draws;
    const auto &colors = enc->colors;
    std::string err;
    if (!ensure_gfx_runner(*enc->core, err)) {
        return make_native_objc_error(
            2, [NSString stringWithFormat:@"NativeGfxRunner init failed: %s", err.c_str()]);
    }

    if (!block.lease) {
        block.lease = enc->core->renderArenaPool.acquire();
        if (!block.lease) {
            return make_native_objc_error(4, @"render arena lease acquisition failed");
        }
    }
    RenderArenaAllocCtx allocCtx{enc->core.get(), block.lease.get()};
    const gm::native::RenderArenaOps arenaOps{&allocCtx, render_arena_alloc_chunk, nullptr};

    auto buildColorTarget = [&](const RecordedColorTarget &ct,
                                const gm_native_gfx_blend_state_t &blend) {
        gm_native_gfx_color_target_t rt = {};
        if (!ct.enabled || !ct.texture) return rt;
        const auto &sl = [ct.texture gmSurfaceLayout];
        rt.enabled = true;
        rt.format = mtl_format_to_gfx_format(
            static_cast<uint32_t>(ct.texture.pixelFormat));
        const uint32_t totalSlices = texture_total_slices(ct.texture);
        set_color_target_surface(rt, ct.texture, ct.level);
        GarnetNativeTexture *root = [ct.texture gmRootTexture];
        rt.slice_start = static_cast<uint32_t>(ct.slice);
        const uint32_t maxValidSlice = (totalSlices > 0u) ? (totalSlices - 1u) : 0u;
        rt.slice_max =
            block.anyAmpLayerOffset
                ? std::min(maxValidSlice,
                           std::max(static_cast<uint32_t>(ct.slice) + block.maxAmpLayerOff,
                                    maxValidSlice))
                : static_cast<uint32_t>(ct.slice);
        rt.slice_start += static_cast<uint32_t>([ct.texture gmRootSlice]);
        rt.slice_max += static_cast<uint32_t>([ct.texture gmRootSlice]);
        rt.sample_count = enc->targetSamples;
        rt.swizzle_mode = sl.valid ? sl.swizzle_mode : ([ct.texture gmIsLinear] ? 0u : 3u);
        if ([ct.texture gmIsLinear]) {
            const auto &ll = [root gmLinearLayout];
            const auto &td = [root gmValidatedDesc];
            if (td.mipmap_levels == 1u && !ll.mips.empty() && td.bpe > 0u &&
                ll.mips[0].pitch_bytes >= static_cast<uint64_t>(rt.width) * td.bpe) {
                rt.linear_pitch_pixels = ll.mips[0].pitch_bytes / td.bpe;
            }
        }
        rt.tile_swizzle = sl.valid ? sl.tile_swizzle : 0u;
        rt.dcc_enable = (![ct.texture gmIsLinear] && sl.valid && sl.gfx12_dcc_enabled);
        rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
        rt.dcc_max_compressed_block_size = sl.dcc_max_compressed_block_size;
        rt.blend = blend;
        return rt;
    };
    auto buildDepthTarget = [&]() {
        return build_depth_target(
            {enc->depthTex, enc->depthLevel, enc->depthSlice,
             enc->stencilTex, enc->stencilLevel, enc->stencilSlice,
             enc->targetSamples, block.anyAmpLayerOffset, block.hizInitAllowed});
    };

    const uint64_t zeroPageVA = enc->core->gfxRunner->zero_page_va();
    auto pushHazardKey = [](std::vector<uint64_t> &keys, uint64_t key) {
        if (key == 0ull) return;
        if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
            keys.push_back(key);
        }
    };
    auto pushHazardAlias = [&](std::vector<uint64_t> &keys,
                               GarnetNativeTexture *texture) {
        if (!texture) return;
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        pushHazardKey(keys, [root gmIoSurfaceAliasKey]);
    };
    auto pushHazardRead = [&](std::vector<uint64_t> &keys,
                              GarnetNativeTexture *texture) {
        if (!texture) return;
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        pushHazardKey(keys, [root gmBaseGpuVA]);
        pushHazardKey(keys, [root gmIoSurfaceAliasKey]);
    };
    static const gm::native::NativeGfxEndBarrierMode kEndBarrierMode =
        gm::native::select_pass_end_barrier_mode(
            std::getenv("GARNET_SMART_PASS_BARRIER"));
    batchSpec.emit_preamble = true;
    batchSpec.emit_pre_pass_gl2_inv =
        block.ioAccelNeedsGl2Inv ||
        group.ioAccelNeedsGl2Inv.load(std::memory_order_relaxed);
    batchSpec.emit_host_end_barrier = true;
    batchSpec.end_barrier_mode = kEndBarrierMode;
    batchSpec.enable_hazard_tracking = true;
    batchSpec.required_scratch_bytes_per_wave =
        group.requiredScratchBytesPerWave;
    batchSpec.required_task_scratch_bytes_per_wave =
        group.requiredTaskScratchBytesPerWave;
    for (const auto &sample : enc->startSamples) {
        batchSpec.start_timestamps.push_back({sample.dstGpuVA, false, false});
    }
    if (!block.hasRealDraw) {
        for (const auto &rd : draws) {
            if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample) {
                batchSpec.end_timestamps.push_back(rd.call.timestamp);
            }
        }
    }
    for (const auto &sample : enc->endSamples) {
        batchSpec.end_timestamps.push_back({sample.dstGpuVA, true, false});
    }

    /* GPU meta clear for Private, tiled and multisampled color/depth targets. */
    if (block.gpuClearColorMask != 0u || block.needGpuDepthClear) {
        const auto *clearMeta = get_clear_meta_pipeline(
            *enc->core, block.gfxFamily, block.gpuClearColorMask,
            block.clearColorFmts, block.needGpuDepthClear, err);
        if (!clearMeta || !clearMeta->valid) {
            return make_native_objc_error(
                3, [NSString stringWithFormat:@"meta clear compile failed: %s", err.c_str()]);
        }
        float clearParams[36] = {};
        for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
            if ((block.gpuClearColorMask & (1u << i)) == 0u) continue;
            uint32_t words[4] = {};
            const MTLClearColor &cc = colors[i].clearColor;
            if (!clear_color_shader_words(
                    static_cast<uint32_t>(colors[i].texture.pixelFormat),
                    cc.red, cc.green, cc.blue, cc.alpha, words)) {
                return make_native_objc_error(1, @"clear color cannot be encoded for this format");
            }
            std::memcpy(&clearParams[i * 4u], words, sizeof(words));
        }
        clearParams[32u] = static_cast<float>(enc->clearDepth);
        void *paramCpu = nullptr;
        uint64_t paramVA = 0ull;
        if (!block.lease->arena.alloc(256ull, 256ull, arenaOps, paramCpu, paramVA)) {
            return make_native_objc_error(4, @"meta clear param arena alloc failed");
        }
        std::memcpy(paramCpu, clearParams, sizeof(clearParams));
        uint64_t clearStVA = zeroPageVA;
        if (clearMeta->fs_uses_stage_table) {
            void *clearStCpu = nullptr;
            if (!block.lease->arena.alloc(
                    kStageTableAllocBytes, 256ull, arenaOps, clearStCpu, clearStVA)) {
                return make_native_objc_error(4, @"meta clear stage table arena alloc failed");
            }
            uint64_t bvas[kMaxBufferBindings] = {};
            uint32_t blens[kMaxBufferBindings] = {};
            bvas[0] = paramVA;
            blens[0] = sizeof(clearParams);
            populate_stage_table(static_cast<uint8_t *>(clearStCpu), zeroPageVA, 0ull,
                                 bvas, blens, nullptr, 0u, nullptr, 0u);
        }
        gm::native::NativeGfxSubpassSpec csp;
        csp.screen_scissor = {0u, 0u, enc->targetW, enc->targetH};
        csp.initial_viewport = {0.0f, 0.0f, static_cast<float>(enc->targetW),
                                static_cast<float>(enc->targetH), 0.0f, 1.0f, true};
        csp.initial_scissor = {0u, 0u, enc->targetW, enc->targetH};
        csp.initial_raster = gm_native_gfx_default_metal_raster_state();
        csp.initial_depth_stencil = default_depth_stencil_state();
        csp.initial_depth_stencil.depth_test_enable = block.needGpuDepthClear;
        csp.initial_depth_stencil.depth_write_enable = block.needGpuDepthClear;
        csp.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        csp.initial_depth_stencil.ps_exports_depth = block.needGpuDepthClear;
        csp.initial_depth_stencil.early_z_enable = false;
        csp.initial_pipeline = meta_to_gfx_pso(*clearMeta, enc->targetSamples);
        csp.color_targets.resize(kGfx12MaxColorTargets);
        const gm_native_gfx_blend_state_t opaqueBlend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
        for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
            if ((block.gpuClearColorMask & (1u << i)) != 0u) {
                csp.color_targets[i] = buildColorTarget(colors[i], opaqueBlend);
                pushHazardAlias(csp.hazard_write_keys, colors[i].texture);
            }
        }
        GarnetNativeTexture *effDepthTex =
            enc->depthTex ? enc->depthTex : enc->stencilTex;
        if (block.needGpuDepthClear && effDepthTex) {
            csp.has_depth_target = true;
            csp.depth_target = buildDepthTarget();
            csp.hiz_is_meta_op = csp.depth_target.hiz_enabled;
            pushHazardAlias(csp.hazard_write_keys, enc->depthTex);
            pushHazardAlias(csp.hazard_write_keys, enc->stencilTex);
        }
        for (uint32_t clearOff = 0u; clearOff <= block.maxAmpLayerOff; ++clearOff) {
            gm::native::NativeGfxDrawCall cdraw;
            cdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            cdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            cdraw.vertex_count = 3u;
            cdraw.instance_count = 1u;
            cdraw.has_rt_slice_offset = (clearOff != 0u);
            cdraw.rt_slice_offset = clearOff;
            cdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32),
                                  0u, 0u, 0u, 0u, 0u, 0u};
            cdraw.ps_user_data = {static_cast<uint32_t>(clearStVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(clearStVA >> 32), 0u, 0u};
            for (uint8_t k = 0u; k < clearMeta->fs_inline_count; ++k) {
                const uint64_t va =
                    (clearMeta->fs_inline_slots[k] == 0u) ? paramVA : zeroPageVA;
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                cdraw.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
            }
            csp.draws.push_back(std::move(cdraw));
        }
        batchSpec.subpasses.push_back(std::move(csp));
    }

    /* GPU stencil clear. */
    if (block.needGpuStencilClear && (enc->depthTex ? enc->depthTex : enc->stencilTex)) {
        const auto *stencilVs = get_stencil_clear_vs_pipeline(
            *enc->core, block.gfxFamily, err);
        if (!stencilVs || !stencilVs->valid) {
            return make_native_objc_error(
                3,
                [NSString stringWithFormat:@"stencil clear VS compile/upload failed: %s",
                                           err.c_str()]);
        }
        gm::native::NativeGfxSubpassSpec ssp;
        ssp.screen_scissor = {0u, 0u, enc->targetW, enc->targetH};
        ssp.initial_viewport = {0.0f, 0.0f, static_cast<float>(enc->targetW),
                                static_cast<float>(enc->targetH), 0.0f, 1.0f, true};
        ssp.initial_scissor = {0u, 0u, enc->targetW, enc->targetH};
        ssp.initial_raster = gm_native_gfx_default_metal_raster_state();
        ssp.initial_depth_stencil = default_depth_stencil_state();
        ssp.initial_depth_stencil.depth_test_enable = false;
        ssp.initial_depth_stencil.depth_write_enable = false;
        ssp.initial_depth_stencil.stencil_enable = true;
        ssp.initial_depth_stencil.front_stencil = {
            GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
            GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_REPLACE,
            0xFFu, 0xFFu, static_cast<uint8_t>(enc->clearStencil & 0xFFu)};
        ssp.initial_depth_stencil.back_stencil = ssp.initial_depth_stencil.front_stencil;
        ssp.initial_pipeline = meta_to_gfx_pso(*stencilVs, enc->targetSamples);
        ssp.has_depth_target = true;
        ssp.depth_target = buildDepthTarget();
        ssp.hiz_is_meta_op = false;
        pushHazardAlias(ssp.hazard_write_keys, enc->stencilTex);
        pushHazardAlias(ssp.hazard_write_keys, enc->depthTex);
        for (uint32_t clearOff = 0u; clearOff <= block.maxAmpLayerOff; ++clearOff) {
            gm::native::NativeGfxDrawCall sdraw;
            sdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            sdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            sdraw.vertex_count = 3u;
            sdraw.instance_count = 1u;
            sdraw.has_rt_slice_offset = (clearOff != 0u);
            sdraw.rt_slice_offset = clearOff;
            sdraw.gs_user_data = {static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                                  static_cast<uint32_t>(zeroPageVA >> 32),
                                  0u, 0u, 0u, 0u, 0u, 0u};
            ssp.draws.push_back(std::move(sdraw));
        }
        batchSpec.subpasses.push_back(std::move(ssp));
    }

    if (block.hasRealDraw) {
        const bool hasGfxDraw = (block.firstDrawIdx < draws.size());
        const RecordedDraw &firstDraw =
            hasGfxDraw ? draws[block.firstDrawIdx] : draws[0];
        gm::native::NativeGfxSubpassSpec msp;
        const uint64_t heapVal = enc->core->resourceHeap.user_value(zeroPageVA);
        msp.screen_scissor = {0u, 0u, enc->targetW, enc->targetH};
        msp.initial_viewport =
            hasGfxDraw
                ? firstDraw.viewport
                : gm_native_gfx_viewport_t{0.0f, 0.0f,
                                           static_cast<float>(enc->targetW),
                                           static_cast<float>(enc->targetH),
                                           0.0f, 1.0f, true};
        msp.initial_scissor =
            hasGfxDraw ? firstDraw.scissor
                       : gm_native_gfx_scissor_t{0u, 0u, enc->targetW, enc->targetH};
        msp.initial_raster =
            hasGfxDraw ? firstDraw.raster : gm_native_gfx_default_metal_raster_state();
        msp.initial_depth_stencil =
            hasGfxDraw ? firstDraw.depthStencil : default_depth_stencil_state();
        msp.hiz_is_meta_op = false;
        msp.sample_positions = enc->samplePositions;
        msp.bare_sample_count = enc->targetSamples;
        if (hasGfxDraw && firstDraw.meshPipeline) {
            msp.initial_pipeline = [firstDraw.meshPipeline gmGfxPipelineState];
            msp.initial_baked_pso_pm4 = nullptr;
        } else if (hasGfxDraw && firstDraw.pipeline) {
            GarnetNativeRenderPipelineState *firstPso = firstDraw.pipeline;
            msp.initial_pipeline = [firstPso gmGfxPipelineState];
            msp.initial_baked_pso_pm4 = &[firstPso gmBakedPipelinePm4];
        }
        msp.color_targets.resize(kGfx12MaxColorTargets);
        gm::native::mtl::GfxColorTargetList passColorTargets = {};
        uint32_t colorEnableMask = 0u;
        gm_native_gfx_blend_state_t initBlends[kGfx12MaxColorTargets] = {};
        for (uint32_t i = 0u; i < kGfx12MaxColorTargets; ++i) {
            if (!colors[i].enabled || !colors[i].texture) continue;
            gm_native_gfx_blend_state_t blend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
            if (hasGfxDraw && firstDraw.meshPipeline) {
                blend = [firstDraw.meshPipeline gmBlendForAttachment:i];
            } else if (hasGfxDraw && firstDraw.pipeline) {
                blend = [firstDraw.pipeline gmBlendForAttachment:i];
            }
            msp.color_targets[i] = buildColorTarget(colors[i], blend);
            passColorTargets[i] = msp.color_targets[i];
            initBlends[i] = blend;
            colorEnableMask |= (1u << i);
            pushHazardAlias(msp.hazard_write_keys, colors[i].texture);
        }
        if (enc->depthTex || enc->stencilTex) {
            const auto zt = buildDepthTarget();
            if (zt.format != GM_NATIVE_FMT_INVALID) {
                msp.has_depth_target = true;
                msp.depth_target = zt;
            }
            pushHazardAlias(msp.hazard_write_keys, enc->depthTex);
            pushHazardAlias(msp.hazard_write_keys, enc->stencilTex);
        }
        for (const auto &used : pools.usedIoSurfaceTextures) {
            if (!used.first) continue;
            if (used.second) {
                pushHazardAlias(msp.hazard_write_keys, used.first);
            } else {
                pushHazardRead(msp.hazard_read_keys, used.first);
            }
        }
        for (const auto &rd : draws) {
            for (const auto *rng :
                 {&rd.vsTextures, &rd.fsTextures, &rd.objTextures}) {
                const uint32_t tc = pools.texPool.slice_count(*rng);
                const auto *tp = pools.texPool.slice_data(*rng);
                for (uint32_t ti = 0u; ti < tc; ++ti) {
                    pushHazardRead(msp.hazard_read_keys, tp[ti].second);
                }
            }
        }
        for (const auto &rd : draws) {
            if (is_pseudo_draw_kind(rd.call.kind) ||
                rd.call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
                continue;
            }
            if (rd.pipeline) {
                group.requiredScratchBytesPerWave = std::max(
                    group.requiredScratchBytesPerWave,
                    [rd.pipeline gmMaxScratchBytesPerWave]);
            } else if (rd.meshPipeline) {
                group.requiredScratchBytesPerWave = std::max(
                    group.requiredScratchBytesPerWave,
                    [rd.meshPipeline gmMaxScratchBytesPerWave]);
                if (rd.call.has_task_shader) {
                    group.requiredTaskScratchBytesPerWave = std::max(
                        group.requiredTaskScratchBytesPerWave,
                        rd.call.task_shader.scratch_bytes_per_wave);
                }
            }
        }
        batchSpec.required_scratch_bytes_per_wave =
            group.requiredScratchBytesPerWave;
        batchSpec.required_task_scratch_bytes_per_wave =
            group.requiredTaskScratchBytesPerWave;

        NSMutableArray *icbBuffers = [NSMutableArray array];
        block.retainedObjects.push_back(icbBuffers);
        if (std::any_of(draws.begin(), draws.end(),
                        [](const auto &rd) { return rd.icb != nullptr; })) {
            group.requiredScratchBytesPerWave = std::max(
                group.requiredScratchBytesPerWave,
                gm::native::mtl::render_icb_max_scratch(*enc->core));
            batchSpec.required_scratch_bytes_per_wave =
                group.requiredScratchBytesPerWave;
        }
        auto pipeKeyFor = [](const RecordedDraw &rd) -> uint64_t {
            return rd.meshPipeline
                       ? reinterpret_cast<uint64_t>((__bridge const void *)rd.meshPipeline)
                       : reinterpret_cast<uint64_t>((__bridge const void *)rd.pipeline);
        };
        gm::native::RenderDirtyStateTracker dirtyTracker;
        if (hasGfxDraw) {
            dirtyTracker.seed_initial(
                pipeKeyFor(firstDraw), msp.initial_viewport, msp.initial_scissor,
                msp.initial_raster, msp.initial_depth_stencil,
                colorEnableMask, initBlends);
        } else {
            dirtyTracker.reset();
        }
        gm::native::StageTableReuseCache objStCache;
        gm::native::StageTableReuseCache vsStCache;
        gm::native::StageTableReuseCache fsStCache;
        uint32_t curBinding = gm::native::kColorMapIdentity;
        uint32_t writtenColorSlots = 0u;
        pools.scratchMainDraws.clear();
        for (size_t di = 0u; di < draws.size(); ++di) {
            const auto &rd = draws[di];
            if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample ||
                rd.call.kind == gm::native::NativeGfxDrawKind::Barrier) {
                if (rd.call.kind == gm::native::NativeGfxDrawKind::Barrier &&
                    rd.call.barrier_flush_cb) {
                    writtenColorSlots = 0u;
                }
                pools.scratchMainDraws.push_back(rd.call);
                continue;
            }
            if (rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionBegin ||
                rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionEnd) {
                if (!block.occlusion || block.occlusion->va == 0ull ||
                    block.occlusion->rbCount == 0u) {
                    return make_native_objc_error(
                        4, @"occlusion query scratch buffer missing during render encode");
                }
                gm::native::NativeGfxDrawCall qcall = rd.call;
                qcall.occlusion_va =
                    block.occlusion->va +
                    static_cast<uint64_t>(rd.occlusionQueryIndex) *
                        gm_native_occlusion_query_bytes(block.occlusion->rbCount);
                pools.scratchMainDraws.push_back(std::move(qcall));
                continue;
            }
            if (rd.call.kind == gm::native::NativeGfxDrawKind::TileDispatch) {
                void *tStCpu = nullptr;
                uint64_t tStVA = 0ull;
                if (!block.lease->arena.alloc(
                        kStageTableAllocBytes, 256ull, arenaOps, tStCpu, tStVA)) {
                    return make_native_objc_error(4, @"tile stage table arena alloc failed");
                }
                populate_stage_table(
                    static_cast<uint8_t *>(tStCpu), zeroPageVA, enc->logVA,
                    rd.vsBufVAs, rd.vsBufLens,
                    pools.texPool.slice_data(rd.vsTextures),
                    pools.texPool.slice_count(rd.vsTextures),
                    pools.sampPool.slice_data(rd.vsSamplers),
                    pools.sampPool.slice_count(rd.vsSamplers));
                if (rd.tilePipeline) {
                    NSError *sampErr = nil;
                    if (![rd.tilePipeline gmWriteInlineSamplers:tStCpu
                                                           core:*enc->core
                                                          error:&sampErr]) {
                        return sampErr ?: make_native_objc_error(
                            4, @"tile inline sampler pack failed");
                    }
                }
                gm::native::NativeGfxDrawCall tcall = rd.call;
                std::string terr;
                if (gm::native::pack_tile_stage_table_imageblock(
                        static_cast<uint8_t *>(tStCpu), tcall.tile_plan.imageblock,
                        &terr) != gm::native::TileStatus::Ok) {
                    return make_native_objc_error(
                        5, [NSString stringWithFormat:@"tile stage-table pack failed: %s",
                                                      terr.c_str()]);
                }
                tcall.tile_req.fb_width = enc->targetW;
                tcall.tile_req.fb_height = enc->targetH;
                tcall.tile_req.fb_layers = 1u;
                const uint32_t tw =
                    tcall.tile_plan.imageblock.tile_width
                        ? tcall.tile_plan.imageblock.tile_width : 16u;
                const uint32_t th =
                    tcall.tile_plan.imageblock.tile_height
                        ? tcall.tile_plan.imageblock.tile_height : 16u;
                const uint32_t gx = (enc->targetW + tw - 1u) / tw;
                const uint32_t gy = (enc->targetH + th - 1u) / th;
                const uint32_t gz = 1u;
                const uint32_t tx =
                    tcall.tile_req.threads_per_tile[0]
                        ? tcall.tile_req.threads_per_tile[0] : 1u;
                const uint32_t ty =
                    tcall.tile_req.threads_per_tile[1]
                        ? tcall.tile_req.threads_per_tile[1] : 1u;
                const uint32_t tz =
                    tcall.tile_req.threads_per_tile[2]
                        ? tcall.tile_req.threads_per_tile[2] : 1u;
                const uint32_t gridSize[4] = {gx * tx, gy * ty, gz * tz, 0u};
                const uint32_t numWg[4] = {gx, gy, gz, 0u};
                const uint32_t localSz[4] = {tx, ty, tz, 0u};
                auto *tStBytes = static_cast<uint8_t *>(tStCpu);
                std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE,
                            gridSize, sizeof(gridSize));
                std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE,
                            numWg, sizeof(numWg));
                std::memcpy(tStBytes + GM_NATIVE_STAGE_TABLE_LOCAL_SIZE_BASE,
                            localSz, sizeof(localSz));
                uint32_t packedTileSgprs = 0u;
                const auto tileBindings =
                    [[rd.tilePipeline gmComputePipeline] gmBindings];
                const uint32_t numTileBufs = std::min<uint32_t>(
                    static_cast<uint32_t>(kMaxBufferBindings),
                    GM_NATIVE_STAGE_TABLE_MAX_BUFFERS);
                if (!gm_native_pack_inline_user_sgprs(
                        tStVA,
                        tileBindings && tileBindings->uses_heap
                            ? heapVal
                            : tStVA + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE,
                        tcall.tile_plan.inline_buffer_mask, rd.vsBufVAs,
                        numTileBufs, zeroPageVA, tcall.tile_req.user_data,
                        &packedTileSgprs)) {
                    return make_native_objc_error(
                        5, @"tile inline user SGPR packing failed");
                }
                tcall.tile_req.num_user_sgprs =
                    std::max(tcall.tile_plan.num_user_sgprs, packedTileSgprs);
                pools.scratchMainDraws.push_back(std::move(tcall));
                dirtyTracker.reset();
                continue;
            }

            const bool embeddedIcb =
                rd.icb && ![rd.icb->icb gmInheritPipelineState];
            uint32_t declaredColors = 0u;
            if (rd.colorMap != gm::native::kColorMapIdentity && !embeddedIcb) {
                declaredColors = gm::native::render_detail::pipeline_color_map_declared(
                    rd.meshPipeline ? (id)rd.meshPipeline : (id)rd.pipeline);
            }
            uint32_t binding = gm::native::kColorMapIdentity;
            uint32_t conflict = 0u;
            if (!gm::native::color_map_binding(rd.colorMap, declaredColors,
                                               colorEnableMask, binding, conflict)) {
                return make_native_objc_error(
                    5,
                    [NSString stringWithFormat:
                          @"the color attachment map gives logical attachment %u "
                          @"an attachment another output already writes",
                          conflict]);
            }
            const uint32_t drawMask =
                gm::native::color_binding_mask(binding, colorEnableMask);
            if (binding != curBinding) {
                auto targets =
                    std::make_shared<std::vector<gm_native_gfx_color_target_t>>(
                        kGfx12MaxColorTargets);
                for (uint32_t slot = 0u; slot < kGfx12MaxColorTargets; ++slot) {
                    if (((drawMask >> slot) & 1u) == 0u) continue;
                    const gm_native_gfx_blend_state_t blend =
                        rd.meshPipeline
                            ? [rd.meshPipeline gmBlendForAttachment:slot]
                            : [rd.pipeline gmBlendForAttachment:slot];
                    (*targets)[slot] = buildColorTarget(
                        colors[gm::native::color_map_get(binding, slot)], blend);
                }
                gm::native::NativeGfxDrawCall retarget;
                retarget.kind = gm::native::NativeGfxDrawKind::ColorTargets;
                retarget.color_targets = std::move(targets);
                pools.scratchMainDraws.push_back(std::move(retarget));
                curBinding = binding;
                writtenColorSlots = 0u;
                dirtyTracker.reset();
                fsStCache.reset();
            }
            uint32_t colorFetch =
                rd.meshPipeline ? [rd.meshPipeline gmGfxPipelineState].ps_color_fetch_mask
                                : rd.pipeline ? [rd.pipeline gmGfxPipelineState].ps_color_fetch_mask
                                              : 0u;
            if (rd.icb && ![rd.icb->icb gmInheritPipelineState]) {
                colorFetch = gm::native::mtl::render_icb_color_fetch_mask(*enc->core);
            }
            if (colorFetch != 0u) {
                const uint32_t fetchPhys =
                    gm::native::render_detail::color_fetch_phys_mask(colorFetch, binding);
                if ((writtenColorSlots & fetchPhys) != 0u) {
                    gm::native::NativeGfxDrawCall flush;
                    flush.kind = gm::native::NativeGfxDrawKind::Barrier;
                    flush.barrier_flush_cb = true;
                    flush.barrier_flush_db = false;
                    flush.barrier_sync_pfp = false;
                    pools.scratchMainDraws.push_back(std::move(flush));
                    writtenColorSlots &= ~fetchPhys;
                }
            }
            const uint32_t ampLoop = (rd.ampCount > 1u) ? rd.ampCount : 1u;
            const auto *vpSlice = pools.vpPool.slice_data(rd.extraViewports);
            const uint32_t vpCount = pools.vpPool.slice_count(rd.extraViewports);
            const auto *scSlice = pools.scPool.slice_data(rd.extraScissors);
            const uint32_t scCount = pools.scPool.slice_count(rd.extraScissors);
            uint32_t layerOff = 0u, ampVpOff = 0u;
            auto selectView = [&](uint32_t ampId,
                                  gm::native::NativeGfxDrawCall &call,
                                  gm_native_gfx_viewport_t &effVp,
                                  gm_native_gfx_scissor_t &effSc) -> NSError * {
                layerOff = 0u;
                ampVpOff = 0u;
                if (ampLoop > 1u) {
                    const uint32_t vpOff =
                        rd.ampMappings[ampId].viewport_array_index_offset;
                    layerOff =
                        rd.ampMappings[ampId].render_target_array_index_offset;
                    if (vpOff >= vpCount) {
                        return make_native_objc_error(
                            5,
                            @"vertex amplification viewportArrayIndexOffset out of bounds");
                    }
                    effVp = vpSlice[vpOff];
                    ampVpOff = vpOff;
                    if (scCount > 1u) {
                        if (vpOff >= scCount) {
                            return make_native_objc_error(
                                5,
                                @"vertex amplification scissor index out of bounds");
                        }
                        effSc = scSlice[vpOff];
                    }
                    call.has_rt_slice_offset = (layerOff != 0u);
                    call.rt_slice_offset = layerOff;
                }
                return nil;
            };

            if (rd.icb) {
                for (uint32_t ampId = 0u; ampId < ampLoop; ++ampId) {
                    gm::native::NativeGfxDrawCall icall = rd.call;
                    gm_native_gfx_viewport_t effVp = rd.viewport;
                    gm_native_gfx_scissor_t effSc = rd.scissor;
                    if (NSError *viewError =
                            selectView(ampId, icall, effVp, effSc)) {
                        return viewError;
                    }
                    icall.viewport = effVp;
                    icall.has_viewport = true;
                    icall.scissor = effSc;
                    icall.has_scissor = true;
                    for (uint32_t vi = 1u;
                         ampLoop > 1u && ampVpOff + vi < std::max(vpCount, scCount);
                         ++vi) {
                        const uint32_t at = ampVpOff + vi;
                        icall.more_viewports.push_back(
                            at < vpCount ? vpSlice[at] : effVp);
                        icall.more_scissors.push_back(
                            at < scCount ? scSlice[at] : effSc);
                    }
                    icall.has_blend_constants = rd.hasBlendConstants;
                    std::memcpy(icall.blend_constants, rd.blendConstants,
                                sizeof(rd.blendConstants));
                    gm::native::mtl::bind_render_icb_prepare(
                        enc->core, rd, drawMask, colorEnableMask, rd.colorMap,
                        passColorTargets, heapVal, zeroPageVA, ampId, colors,
                        binding, layerOff, icbBuffers, icall);
                    pools.scratchMainDraws.push_back(std::move(icall));
                }
                if (embeddedIcb &&
                    rd.colorMap != gm::native::kColorMapIdentity) {
                    curBinding = 0xEEEEEEEEu;
                    fsStCache.reset();
                }
                dirtyTracker.reset();
                continue;
            }

            const uint64_t pipeKey = pipeKeyFor(rd);
            gm_native_gfx_blend_state_t curBlends[kGfx12MaxColorTargets] = {};
            if (drawMask != 0u) {
                for (uint32_t bi = 0u; bi < kGfx12MaxColorTargets; ++bi) {
                    if ((drawMask & (1u << bi)) == 0u) continue;
                    curBlends[bi] =
                        rd.meshPipeline
                            ? [rd.meshPipeline gmBlendForAttachment:bi]
                            : [rd.pipeline gmBlendForAttachment:bi];
                }
            }
            for (uint32_t ampId = 0u; ampId < ampLoop; ++ampId) {
                gm::native::NativeGfxDrawCall call = rd.call;
                gm_native_gfx_viewport_t effVp = rd.viewport;
                gm_native_gfx_scissor_t effSc = rd.scissor;
                if (NSError *viewError =
                        selectView(ampId, call, effVp, effSc)) {
                    return viewError;
                }
                const uint32_t dirty = dirtyTracker.diff_draw(
                    pipeKey, effVp, effSc, rd.raster, rd.depthStencil,
                    rd.hasBlendConstants, rd.blendConstants, drawMask,
                    curBlends);
                call.viewport = effVp;
                call.has_viewport = (dirty & gm::native::kRenderDirtyViewport) != 0u;
                call.scissor = effSc;
                call.has_scissor = (dirty & gm::native::kRenderDirtyScissor) != 0u;
                for (uint32_t vi = 1u;
                     ampLoop > 1u && ampVpOff + vi < std::max(vpCount, scCount);
                     ++vi) {
                    const uint32_t at = ampVpOff + vi;
                    call.more_viewports.push_back(
                        at < vpCount ? vpSlice[at] : effVp);
                    call.more_scissors.push_back(
                        at < scCount ? scSlice[at] : effSc);
                }
                call.raster = rd.raster;
                call.has_raster = (dirty & gm::native::kRenderDirtyRaster) != 0u;
                call.depth_stencil = rd.depthStencil;
                call.has_depth_stencil =
                    (dirty & gm::native::kRenderDirtyDepthStencil) != 0u;
                call.has_blend_constants =
                    (dirty & gm::native::kRenderDirtyBlendConst) != 0u;
                if (call.has_blend_constants) {
                    std::memcpy(call.blend_constants, rd.blendConstants,
                                sizeof(rd.blendConstants));
                }
                if ((dirty & gm::native::kRenderDirtyPipeline) != 0u) {
                    call.has_pipeline = true;
                    if (rd.meshPipeline) {
                        call.pipeline = [rd.meshPipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = nullptr;
                    } else {
                        call.pipeline = [rd.pipeline gmGfxPipelineState];
                        call.baked_pso_pm4 = &[rd.pipeline gmBakedPipelinePm4];
                    }
                }
                if ((dirty & gm::native::kRenderDirtyColorBlends) != 0u) {
                    call.has_color_blends = true;
                    std::memcpy(call.color_blends, curBlends, sizeof(curBlends));
                }
                if (call.has_task_shader && rd.meshPipeline) {
                    if (!enc->core->gfxRunner->ensure_task_rings(
                            [rd.meshPipeline gmPayloadMemoryLength], err)) {
                        return make_native_objc_error(
                            4, [NSString stringWithFormat:@"task ring alloc failed: %s",
                                                          err.c_str()]);
                    }
                    uint64_t objStVA = zeroPageVA;
                    if ([rd.meshPipeline gmObjectUsesStageTable]) {
                        if (objStCache.can_reuse(pipeKey, rd.objBindVer, ampId)) {
                            objStVA = objStCache.stage_table_va;
                        } else {
                            void *oStCpu = nullptr;
                            if (!block.lease->arena.alloc(
                                    kStageTableAllocBytes, 256ull, arenaOps,
                                    oStCpu, objStVA)) {
                                return make_native_objc_error(
                                    4, @"Object stage table arena alloc failed");
                            }
                            populate_stage_table(
                                static_cast<uint8_t *>(oStCpu), zeroPageVA,
                                enc->logVA, rd.objBufVAs, rd.objBufLens,
                                pools.texPool.slice_data(rd.objTextures),
                                pools.texPool.slice_count(rd.objTextures),
                                pools.sampPool.slice_data(rd.objSamplers),
                                pools.sampPool.slice_count(rd.objSamplers));
                            [rd.meshPipeline gmWriteObjectInlineSamplers:oStCpu];
                            objStCache.record(pipeKey, rd.objBindVer, objStVA, ampId);
                        }
                    }
                    uint64_t nwgVA = zeroPageVA;
                    if (call.kind == gm::native::NativeGfxDrawKind::MeshDirect) {
                        void *nwgCpu = nullptr;
                        if (!block.lease->arena.alloc(
                                16ull, 16ull, arenaOps, nwgCpu, nwgVA)) {
                            return make_native_objc_error(
                                4, @"Object num_work_groups arena alloc failed");
                        }
                        const uint32_t dims[4] = {
                            call.task_grid_dims[0], call.task_grid_dims[1],
                            call.task_grid_dims[2], 0u};
                        std::memcpy(nwgCpu, dims, sizeof(dims));
                    } else if (call.kind ==
                               gm::native::NativeGfxDrawKind::MeshIndirect) {
                        nwgVA = call.task_indirect_desc.indirect_data_va;
                    }
                    const uint64_t taskRingOffVA =
                        enc->core->gfxRunner->task_ring_offsets_va();
                    call.task_user_data = {
                        static_cast<uint32_t>(objStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(objStVA >> 32),
                        static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                        static_cast<uint32_t>(heapVal >> 32),
                        static_cast<uint32_t>(taskRingOffVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(taskRingOffVA >> 32),
                        static_cast<uint32_t>(nwgVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(nwgVA >> 32),
                        0u,
                        static_cast<uint32_t>(di),
                    };
                }
                uint64_t vsStVA = zeroPageVA;
                const BOOL usesGsSt =
                    rd.meshPipeline ? [rd.meshPipeline gmMeshUsesStageTable]
                                    : [rd.pipeline gmVsUsesStageTable];
                gm::air::GmNggCullState cullState{};
                if (!rd.meshPipeline && rd.pipeline &&
                    [rd.pipeline gmGfxPipelineState].ngg_culling) {
                    cullState = gm::native::ngg_cull_state_for_draw(
                        rd.raster, effVp, vpSlice, vpCount, enc->targetSamples,
                        enc->samplePositions.count != 0u);
                }
                if (usesGsSt || ampLoop > 1u) {
                    if (vsStCache.can_reuse(
                            pipeKey, rd.vsBindVer, ampId,
                            gm::native::ngg_cull_reuse_key(cullState))) {
                        vsStVA = vsStCache.stage_table_va;
                    } else {
                        void *stCpu = nullptr;
                        if (!block.lease->arena.alloc(
                                kStageTableAllocBytes, 256ull, arenaOps,
                                stCpu, vsStVA)) {
                            return make_native_objc_error(
                                4, @"VS/Mesh stage table arena alloc failed");
                        }
                        populate_stage_table(
                            static_cast<uint8_t *>(stCpu), zeroPageVA,
                            enc->logVA, rd.vsBufVAs, rd.vsBufLens,
                            pools.texPool.slice_data(rd.vsTextures),
                            pools.texPool.slice_count(rd.vsTextures),
                            pools.sampPool.slice_data(rd.vsSamplers),
                            pools.sampPool.slice_count(rd.vsSamplers));
                        std::memcpy(static_cast<uint8_t *>(stCpu) +
                                        gm::native::render_detail::kStVtxStrideBase,
                                    rd.vsStrides, sizeof(rd.vsStrides));
                        if (ampLoop > 1u) {
                            std::memcpy(
                                static_cast<uint8_t *>(stCpu) +
                                    gm::native::mtl::kStageTableAmplificationIdOffset,
                                &ampId, sizeof(ampId));
                        }
                        gm::native::write_stage_cull_state(
                            static_cast<uint8_t *>(stCpu), cullState);
                        if (rd.meshPipeline) {
                            [rd.meshPipeline gmWriteInlineSamplers:stCpu fragment:NO];
                        } else if (rd.pipeline) {
                            [rd.pipeline gmWriteInlineSamplers:stCpu fragment:NO];
                        }
                        vsStCache.record(
                            pipeKey, rd.vsBindVer, vsStVA, ampId,
                            gm::native::ngg_cull_reuse_key(cullState));
                    }
                }
                call.gs_user_start = 0u;
                if (rd.meshPipeline) {
                    uint64_t meshNwgVA = zeroPageVA;
                    if (!call.has_task_shader) {
                        if (call.kind ==
                            gm::native::NativeGfxDrawKind::MeshDirect) {
                            void *mNwgCpu = nullptr;
                            if (!block.lease->arena.alloc(
                                    16ull, 16ull, arenaOps, mNwgCpu,
                                    meshNwgVA)) {
                                return make_native_objc_error(
                                    4, @"Mesh num_work_groups arena alloc failed");
                            }
                            const uint32_t mDims[4] = {
                                call.mesh_plan.effective_grid_dims[0],
                                call.mesh_plan.effective_grid_dims[1],
                                call.mesh_plan.effective_grid_dims[2], 0u};
                            std::memcpy(mNwgCpu, mDims, sizeof(mDims));
                        } else if (
                            call.kind ==
                                gm::native::NativeGfxDrawKind::MeshIndirect &&
                            call.mesh_indirect_desc.indirect_buffer_va != 0ull) {
                            meshNwgVA =
                                call.mesh_indirect_desc.indirect_buffer_va +
                                call.mesh_indirect_desc.data_offset;
                        }
                    }
                    call.gs_user_data = {
                        static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(vsStVA >> 32),
                        static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                        static_cast<uint32_t>(heapVal >> 32),
                        static_cast<uint32_t>(meshNwgVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(meshNwgVA >> 32),
                        static_cast<uint32_t>(di),
                        0u, 0u,
                    };
                } else if (
                    call.kind == gm::native::NativeGfxDrawKind::TessPatches ||
                    call.kind ==
                        gm::native::NativeGfxDrawKind::TessIndexedPatches) {
                    if (!enc->core->gfxRunner->ensure_tess_rings(err)) {
                        return make_native_objc_error(
                            4, [NSString stringWithFormat:@"tess ring alloc failed: %s",
                                                          err.c_str()]);
                    }
                    const uint64_t hsRingOffVA =
                        enc->core->gfxRunner->tess_hs_ring_offsets_va();
                    uint32_t scaleBits = 0u;
                    std::memcpy(&scaleBits, &call.tess_factor_scale,
                                sizeof(scaleBits));
                    call.hs_ring_offsets_va = hsRingOffVA;
                    gm::native::mtl::TessPipelineMeta tessMeta{};
                    void *fetchCpu = nullptr;
                    uint64_t fetchVA = 0ull;
                    if (!gm::native::mtl::get_tess_pipeline_meta(
                            rd.pipeline, tessMeta) ||
                        !block.lease->arena.alloc(
                            kGmTessFetchTableBytes, 256ull, arenaOps,
                            fetchCpu, fetchVA)) {
                        return make_native_objc_error(
                            4, @"tess fetch table arena alloc failed");
                    }
                    gm::native::mtl::write_tess_fetch_table(
                        tessMeta, fetchCpu,
                        call.kind ==
                                gm::native::NativeGfxDrawKind::TessIndexedPatches
                            ? call.index_va
                            : 0ull,
                        rd.vsBufVAs, rd.vsBufLens, rd.vsStrides);
                    call.hs_user_data = {
                        static_cast<uint32_t>(hsRingOffVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(hsRingOffVA >> 32),
                        static_cast<uint32_t>(call.tess_factor_va & 0xFFFFFFFFull),
                        static_cast<uint32_t>(call.tess_factor_va >> 32),
                        static_cast<uint32_t>(call.tess_patch_index_va & 0xFFFFFFFFull),
                        static_cast<uint32_t>(call.tess_patch_index_va >> 32),
                        call.tess_factor_stride,
                        scaleBits,
                        call.tess_offchip_layout,
                        call.tess_patch_start,
                        call.tess_factor_patch_stride,
                        0u,
                        call.base_instance,
                        static_cast<uint32_t>(fetchVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(fetchVA >> 32),
                    };
                    call.gs_user_data = {
                        static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull),
                        static_cast<uint32_t>(vsStVA >> 32),
                        static_cast<uint32_t>(heapVal & 0xFFFFFFFFull),
                        static_cast<uint32_t>(heapVal >> 32),
                        call.tess_offchip_layout,
                        0u,
                    };
                } else {
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull));
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(vsStVA >> 32));
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(heapVal & 0xFFFFFFFFull));
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(heapVal >> 32));
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(call.base_vertex));
                    call.gs_user_data.push_back(
                        static_cast<uint32_t>(call.base_instance));
                    call.gs_user_data.push_back(static_cast<uint32_t>(di));
                    call.gs_user_data.push_back(0u);
                    const uint8_t vsInCnt = [rd.pipeline gmVsInlineCount];
                    for (uint8_t k = 0u; k < vsInCnt; ++k) {
                        const uint8_t slot = [rd.pipeline gmVsInlineSlot:k];
                        const uint64_t va =
                            (slot < kMaxBufferBindings && rd.vsBufVAs[slot])
                                ? rd.vsBufVAs[slot]
                                : zeroPageVA;
                        call.gs_user_data.push_back(
                            static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.gs_user_data.push_back(
                            static_cast<uint32_t>(va >> 32));
                    }
                }
                const BOOL hasFs =
                    rd.meshPipeline ? [rd.meshPipeline gmHasFragmentStage]
                                    : [rd.pipeline gmHasFragmentStage];
                if (hasFs) {
                    uint64_t fsStVA = zeroPageVA;
                    const BOOL fsUsesSt =
                        rd.meshPipeline ? [rd.meshPipeline gmFsUsesStageTable]
                                        : [rd.pipeline gmFsUsesStageTable];
                    if (fsUsesSt) {
                        const uint32_t fsAmpId = ampLoop > 1u ? ampId : 0u;
                        const gm::native::StageTableState fsState = {
                            colorFetch,
                            colorFetch ? binding : gm::native::kColorMapIdentity,
                            colorFetch ? layerOff : 0u, 0u, 0u};
                        if (fsStCache.can_reuse(pipeKey, rd.fsBindVer, fsAmpId,
                                                fsState)) {
                            fsStVA = fsStCache.stage_table_va;
                        } else {
                            void *stCpu = nullptr;
                            if (!block.lease->arena.alloc(
                                    kStageTableAllocBytes, 256ull, arenaOps,
                                    stCpu, fsStVA)) {
                                return make_native_objc_error(
                                    4, @"FS stage table arena alloc failed");
                            }
                            populate_stage_table(
                                static_cast<uint8_t *>(stCpu), zeroPageVA,
                                enc->logVA, rd.fsBufVAs, rd.fsBufLens,
                                pools.texPool.slice_data(rd.fsTextures),
                                pools.texPool.slice_count(rd.fsTextures),
                                pools.sampPool.slice_data(rd.fsSamplers),
                                pools.sampPool.slice_count(rd.fsSamplers));
                            gm::native::render_detail::write_stage_sample_positions(
                                static_cast<uint8_t *>(stCpu),
                                enc->samplePositions, enc->targetSamples);
                            std::memcpy(
                                static_cast<uint8_t *>(stCpu) +
                                    gm::native::mtl::kStageTableAmplificationIdOffset,
                                &fsAmpId, sizeof(fsAmpId));
                            if (!write_color_inputs(
                                    static_cast<uint8_t *>(stCpu), colorFetch,
                                    colors, binding, layerOff)) {
                                return make_native_objc_error(
                                    5,
                                    @"a color target cannot be read by the fragment function");
                            }
                            if (rd.meshPipeline) {
                                [rd.meshPipeline gmWriteInlineSamplers:stCpu
                                                                fragment:YES];
                            } else if (rd.pipeline) {
                                [rd.pipeline gmWriteInlineSamplers:stCpu
                                                            fragment:YES];
                            }
                            fsStCache.record(pipeKey, rd.fsBindVer, fsStVA,
                                             fsAmpId, fsState);
                        }
                    }
                    call.ps_user_start = 0u;
                    call.ps_user_data.push_back(
                        static_cast<uint32_t>(fsStVA & 0xFFFFFFFFull));
                    call.ps_user_data.push_back(
                        static_cast<uint32_t>(fsStVA >> 32));
                    call.ps_user_data.push_back(
                        static_cast<uint32_t>(heapVal & 0xFFFFFFFFull));
                    call.ps_user_data.push_back(
                        static_cast<uint32_t>(heapVal >> 32));
                    const uint8_t fsInCnt =
                        rd.meshPipeline ? [rd.meshPipeline gmFsInlineCount]
                                        : [rd.pipeline gmFsInlineCount];
                    for (uint8_t k = 0u; k < fsInCnt; ++k) {
                        const uint8_t slot =
                            rd.meshPipeline ? [rd.meshPipeline gmFsInlineSlot:k]
                                            : [rd.pipeline gmFsInlineSlot:k];
                        const uint64_t va =
                            (slot < kMaxBufferBindings && rd.fsBufVAs[slot])
                                ? rd.fsBufVAs[slot]
                                : zeroPageVA;
                        call.ps_user_data.push_back(
                            static_cast<uint32_t>(va & 0xFFFFFFFFull));
                        call.ps_user_data.push_back(
                            static_cast<uint32_t>(va >> 32));
                    }
                }
                const bool resetDirtyAfterSpecial =
                    (call.kind == gm::native::NativeGfxDrawKind::MeshDirect ||
                     call.kind == gm::native::NativeGfxDrawKind::MeshIndirect ||
                     call.kind == gm::native::NativeGfxDrawKind::TessPatches ||
                     call.kind ==
                         gm::native::NativeGfxDrawKind::TessIndexedPatches);
                pools.scratchMainDraws.push_back(std::move(call));
                writtenColorSlots |=
                    (rd.icb
                         ? colorEnableMask
                         : gm::native::render_detail::color_fetch_phys_mask(
                               drawMask, binding));
                if (resetDirtyAfterSpecial) dirtyTracker.reset();
            }
        }
        msp.draws.swap(pools.scratchMainDraws);
        block.mainSubpassIndex =
            static_cast<uint32_t>(batchSpec.subpasses.size());
        batchSpec.subpasses.push_back(std::move(msp));
    }

    if (!block.resolveSources.empty()) {
        for (const auto &src : block.resolveSources) {
            const auto &ct = colors[src.target];
            const auto cfmt = static_cast<GmColorAttachmentFormat>(
                mtl_format_to_color_attachment_fmt(
                    static_cast<uint32_t>(ct.resolveTexture.pixelFormat)));
            const auto *resMeta = get_resolve_meta_pipeline(
                *enc->core, block.gfxFamily, enc->targetSamples, cfmt, err);
            if (!resMeta || !resMeta->valid) {
                return make_native_objc_error(
                    3, [NSString stringWithFormat:@"MSAA resolve compile failed: %s",
                                                  err.c_str()]);
            }
            void *rStCpu = nullptr;
            uint64_t rStVA = 0ull;
            if (!block.lease->arena.alloc(
                    kStageTableAllocBytes, 256ull, arenaOps, rStCpu, rStVA)) {
                return make_native_objc_error(
                    4, @"MSAA resolve stage table arena alloc failed");
            }
            uint64_t bvas[kMaxBufferBindings] = {};
            uint32_t blens[kMaxBufferBindings] = {};
            const std::pair<uint32_t, GarnetNativeTexture *> rTexPair{
                0u, src.view};
            populate_stage_table(static_cast<uint8_t *>(rStCpu), zeroPageVA,
                                 0ull, bvas, blens, &rTexPair, 1u, nullptr, 0u);
            const auto &rsl = [ct.resolveTexture gmSurfaceLayout];
            gm::native::NativeGfxSubpassSpec rsp;
            rsp.screen_scissor = {0u, 0u, enc->targetW, enc->targetH};
            rsp.initial_viewport = {0.0f, 0.0f,
                                    static_cast<float>(enc->targetW),
                                    static_cast<float>(enc->targetH),
                                    0.0f, 1.0f, true};
            rsp.initial_scissor = {0u, 0u, enc->targetW, enc->targetH};
            rsp.initial_raster = gm_native_gfx_default_metal_raster_state();
            rsp.initial_depth_stencil = default_depth_stencil_state();
            rsp.initial_pipeline = meta_to_gfx_pso(*resMeta, 1u);
            rsp.has_depth_target = false;
            rsp.hiz_is_meta_op = false;
            rsp.emit_pre_barrier_cb_db_to_tc = true;
            pushHazardRead(rsp.hazard_read_keys, ct.texture);
            pushHazardRead(rsp.hazard_read_keys, src.view);
            pushHazardAlias(rsp.hazard_write_keys, ct.resolveTexture);
            rsp.color_targets.resize(1);
            auto &rt = rsp.color_targets[0];
            rt.enabled = true;
            rt.format = mtl_format_to_gfx_format(
                static_cast<uint32_t>(ct.resolveTexture.pixelFormat));
            set_color_target_surface(rt, ct.resolveTexture, ct.resolveLevel);
            rt.slice_start = rt.slice_max = static_cast<uint32_t>(
                [ct.resolveTexture gmRootSlice] + ct.resolveSlice) + src.layer;
            rt.sample_count = 1u;
            rt.swizzle_mode =
                rsl.valid ? rsl.swizzle_mode
                          : ([ct.resolveTexture gmIsLinear] ? 0u : 3u);
            rt.tile_swizzle = rsl.valid ? rsl.tile_swizzle : 0u;
            rt.dcc_enable =
                (![ct.resolveTexture gmIsLinear] && rsl.valid &&
                 rsl.gfx12_dcc_enabled);
            rt.has_dcc_max_compressed_block_size = rt.dcc_enable;
            rt.dcc_max_compressed_block_size = rsl.dcc_max_compressed_block_size;
            rt.blend = {false, 1, 0, 0, 1, 0, 0, 0xFu};
            gm::native::NativeGfxDrawCall rdraw;
            rdraw.kind = gm::native::NativeGfxDrawKind::Auto;
            rdraw.prim_type = GM_NATIVE_PRIM_TRILIST;
            rdraw.vertex_count = 3u;
            rdraw.instance_count = 1u;
            rdraw.gs_user_data = {
                static_cast<uint32_t>(zeroPageVA & 0xFFFFFFFFull),
                static_cast<uint32_t>(zeroPageVA >> 32),
                0u, 0u, 0u, 0u, 0u, 0u};
            rdraw.ps_user_data = {
                static_cast<uint32_t>(rStVA & 0xFFFFFFFFull),
                static_cast<uint32_t>(rStVA >> 32), 0u, 0u};
            rsp.draws.push_back(std::move(rdraw));
            batchSpec.subpasses.push_back(std::move(rsp));
        }
    }

    block.subpassesAppended = true;
    return nil;
}

bool RenderPassCoalesceMeta::has_io_surface_read(uint64_t aliasKey) const {
    return aliasKey != 0ull &&
           std::find(readIoSurfaceKeys.begin(), readIoSurfaceKeys.end(), aliasKey) !=
               readIoSurfaceKeys.end();
}

bool RenderPassCoalesceMeta::has_io_surface_write(uint64_t aliasKey) const {
    return aliasKey != 0ull &&
           std::find(writtenIoSurfaceKeys.begin(), writtenIoSurfaceKeys.end(), aliasKey) !=
               writtenIoSurfaceKeys.end();
}

bool RenderPassCoalesceMeta::has_raw_or_waw_hazard_with(
    const RenderPassCoalesceMeta &next) const {
    auto rootOf = [](GarnetNativeTexture *texture) -> GarnetNativeTexture * {
        return texture ? ([texture gmRootTexture] ?: texture) : nil;
    };
    /* WAW on the same texture or IOSurface plane is always a hazard. */
    for (GarnetNativeTexture *tex : writtenTextures) {
        GarnetNativeTexture *root = rootOf(tex);
        for (GarnetNativeTexture *nextTex : next.writtenTextures) {
            GarnetNativeTexture *nextRoot = rootOf(nextTex);
            if (root && nextRoot && root == nextRoot) return true;
        }
    }
    for (uint64_t key : writtenIoSurfaceKeys) {
        if (next.has_io_surface_write(key)) return true;
    }

    /* A read through a different view of the same IOSurface is a RAW alias hazard.
     * Reading the exact texture written by the prior pass stays in the same GFX
     * submission and uses the group's write reservation without another pageon. */
    for (GarnetNativeTexture *tex : writtenTextures) {
        GarnetNativeTexture *root = rootOf(tex);
        const uint64_t key = root ? [root gmIoSurfaceAliasKey] : 0ull;
        if (key == 0ull) continue;
        for (GarnetNativeTexture *nextTex : next.readTextures) {
            GarnetNativeTexture *nextRoot = rootOf(nextTex);
            if (nextRoot && nextRoot != root &&
                [nextRoot gmIoSurfaceAliasKey] == key) {
                return true;
            }
        }
    }
    return false;
}

bool RenderPassCoalesceMeta::can_coalesce() const {
    return !hasTaskDraws && !hasPatchPrepasses && !hasSeparateResolves &&
           !hasMidPassFences && !hasFenceBoundary && !hasPerPassTimestamps &&
           !hasOcclusionQueries && !hasSparseIcb;
}

bool RenderPassCoalesceMeta::has_cross_wrapper_alias_hazard_with(
    const RenderPassCoalesceMeta &next) const {
    auto rootOf = [](GarnetNativeTexture *texture) -> GarnetNativeTexture * {
        return texture ? ([texture gmRootTexture] ?: texture) : nil;
    };
    auto aliasOf = [&](GarnetNativeTexture *texture) -> uint64_t {
        GarnetNativeTexture *root = rootOf(texture);
        return root ? [root gmIoSurfaceAliasKey] : 0ull;
    };
    auto hasCrossWrapper = [&](const std::vector<GarnetNativeTexture *> &writers,
                               const std::vector<GarnetNativeTexture *> &others) -> bool {
        for (GarnetNativeTexture *tex : writers) {
            GarnetNativeTexture *root = rootOf(tex);
            const uint64_t key = aliasOf(tex);
            if (!root || key == 0ull) continue;
            for (GarnetNativeTexture *other : others) {
                GarnetNativeTexture *otherRoot = rootOf(other);
                if (otherRoot && otherRoot != root && aliasOf(other) == key) {
                    return true;
                }
            }
        }
        return false;
    };
    /* Cross-wrapper WAW and RAW: this pass writes an IOSurface plane that the next
     * pass writes or reads through a different wrapper texture. */
    if (hasCrossWrapper(writtenTextures, next.writtenTextures) ||
        hasCrossWrapper(writtenTextures, next.readTextures)) {
        return true;
    }
    /* Cross-wrapper WAR: this pass reads a plane that the next pass writes. */
    if (hasCrossWrapper(next.writtenTextures, readTextures)) {
        return true;
    }
    return false;
}

RenderPassCoalesceBlock &RenderPassCoalesceGroup::add_block(
    const RenderPassPrepareBlock &prepareBlock) {
    auto block = std::make_unique<RenderPassCoalesceBlock>();
    block->blockId = static_cast<uint32_t>(blocks.size() + 1u);
    block->group = this;
    block->capability = prepareBlock;
    block->meta = prepareBlock.meta;
    block->encoder = prepareBlock.encoder;
    block->occlusion = prepareBlock.occlusion;
    if (block->encoder) {
        block->core = block->encoder->core;
        block->pools = block->encoder->pools;
        if (block->pools &&
            std::find(pools.begin(), pools.end(), block->pools) == pools.end()) {
            pools.push_back(block->pools);
        }
    }
    RenderPassCoalesceBlock &ref = *block;
    blocks.push_back(std::move(block));
    return ref;
}

RenderPassCoalesceBlock *RenderPassCoalesceGroup::find_block(uint32_t blockId) {
    for (auto &block : blocks) {
        if (block && block->blockId == blockId) return block.get();
    }
    return nullptr;
}

bool RenderPassCoalesceGroup::has_io_surface_write(GarnetNativeTexture *texture) const {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    const uint64_t aliasKey = [root gmIoSurfaceAliasKey];
    for (GarnetNativeTexture *prior : ioSurfaceWrites) {
        if (!prior) continue;
        GarnetNativeTexture *priorRoot = [prior gmRootTexture] ?: prior;
        if (priorRoot == root) return true;
        if (aliasKey != 0ull && [priorRoot gmIoSurfaceAliasKey] == aliasKey) {
            return true;
        }
    }
    return false;
}

bool RenderPassCoalesceGroup::has_repitched_write(GarnetNativeTexture *texture) const {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    for (GarnetNativeTexture *prior : repitchedWrites) {
        if (prior && ([prior gmRootTexture] ?: prior) == root) return true;
    }
    return false;
}

bool RenderPassCoalesceGroup::has_any_block_io_write_or_alias(
    GarnetNativeTexture *texture) const {
    if (!texture) return false;
    if (has_io_surface_write(texture) || has_repitched_write(texture)) return true;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    const uint64_t aliasKey = [root gmIoSurfaceAliasKey];
    for (const auto &block : blocks) {
        if (!block) continue;
        if (block_has_io_write(*block, root) || block_has_repitched_write(*block, root)) {
            return true;
        }
        for (GarnetNativeTexture *written : block->meta.writtenTextures) {
            if (!written) continue;
            GarnetNativeTexture *wRoot = [written gmRootTexture] ?: written;
            if (wRoot == root) return true;
            if (aliasKey != 0ull && [wRoot gmIoSurfaceAliasKey] == aliasKey) return true;
        }
        if (aliasKey != 0ull && block->meta.has_io_surface_write(aliasKey)) {
            return true;
        }
    }
    return false;
}

bool RenderPassCoalesceGroup::can_skip_readonly_ioaccel_sync(
    GarnetNativeTexture *texture) const {
    if (!texture) return false;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    if (![root gmIsIoAccelVram] || [root gmIsRepitchedShadow] ||
        [texture gmIsRepitchedShadow]) {
        return false;
    }
    if (has_any_block_io_write_or_alias(root)) return false;
    return syncedReadOnlyIoAccelRoots.contains((__bridge const void *)root);
}

void RenderPassCoalesceGroup::note_synced_readonly_ioaccel_root(
    GarnetNativeTexture *texture) {
    if (!texture) return;
    GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
    if (![root gmIsIoAccelVram] || [root gmIsRepitchedShadow] ||
        [texture gmIsRepitchedShadow]) {
        return;
    }
    if (has_any_block_io_write_or_alias(root)) return;
    (void)syncedReadOnlyIoAccelRoots.insert((__bridge const void *)root);
}

void RenderPassCoalesceGroup::adopt_io_surface_writes(RenderPassCoalesceBlock &block) {
    for (GarnetNativeTexture *texture : block.ioSurfaceWrites) {
        if (!texture) continue;
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        if (std::find(ioSurfaceWrites.begin(), ioSurfaceWrites.end(), root) ==
            ioSurfaceWrites.end()) {
            ioSurfaceWrites.push_back(root);
        }
    }
    for (GarnetNativeTexture *texture : block.ioSurfaceFullOverwrites) {
        if (!texture) continue;
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        if (std::find(ioSurfaceFullOverwrites.begin(), ioSurfaceFullOverwrites.end(), root) ==
            ioSurfaceFullOverwrites.end()) {
            ioSurfaceFullOverwrites.push_back(root);
        }
    }
    for (GarnetNativeTexture *texture : block.repitchedWrites) {
        if (!texture) continue;
        GarnetNativeTexture *root = [texture gmRootTexture] ?: texture;
        if (std::find(repitchedWrites.begin(), repitchedWrites.end(), root) ==
            repitchedWrites.end()) {
            repitchedWrites.push_back(root);
        }
    }
    for (const auto &wait : block.ioSurfaceWaits) {
        if (wait.event) ioSurfaceWaits.push_back(wait);
    }
    block.ioSurfaceWaits.clear();
    if (!block.ioSurfaceWrites.empty() || !block.repitchedWrites.empty()) {
        block.ioWritesAdopted = true;
    }
}

void RenderPassCoalesceGroup::publish_io_surface_writes(bool confirmed) {
    for (GarnetNativeTexture *texture : ioSurfaceWrites) {
        if (!texture) continue;
        if (confirmed) [texture gmSyncToIoSurfaceWithError:nil];
        else [texture gmAbandonIoSurfaceWrite];
    }
    for (GarnetNativeTexture *texture : repitchedWrites) {
        if (!texture) continue;
        if (confirmed) [texture gmSyncToParentBuffer];
        else [texture gmAbandonRepitchWrite];
    }
    ioSurfaceWrites.clear();
    repitchedWrites.clear();
    ioSurfaceWaits.clear();
    for (auto &block : blocks) {
        if (!block || !block->ioWritesAdopted) continue;
        block->ioSurfaceWrites.clear();
        block->ioSurfaceFullOverwrites.clear();
        block->repitchedWrites.clear();
    }
}

void RenderPassCoalesceGroup::abandon_io_surface_writes() {
    publish_io_surface_writes(false);
}

void RenderPassCoalesceGroup::clear() {
    blocks.clear();
    pools.clear();
    ioSurfaceWaits.clear();
    ioSurfaceWrites.clear();
    ioSurfaceFullOverwrites.clear();
    repitchedWrites.clear();
    syncedReadOnlyIoAccelRoots.clear();
    sharedCtx = {};
    submitOut = {};
    core.reset();
    retire.reset();
    hasTaskDraws = false;
    writesIoAccelVram = false;
    retired = false;
    requiredScratchBytesPerWave = 0u;
    requiredTaskScratchBytesPerWave = 0u;
    logVA = 0ull;
    ioAccelNeedsGl2Inv.store(false, std::memory_order_relaxed);
}

NSError *render_coalesce_submit_group(RenderPassCoalesceGroup &group,
                                      gm::native::NativeGfxRenderPassSpec &batchSpec) {
    using namespace gm::native::mtl;
    InlinePtrDedupSet<32u> retainedSeen;
    auto retainUnique = [&](id object) {
        if (!object) return;
        if (retainedSeen.insert((__bridge const void *)object)) {
            group.submitOut.retained_objects.push_back(object);
        }
    };
    for (const auto &block : group.blocks) {
        if (!block) continue;
        for (id object : block->retainedObjects) {
            retainUnique(object);
        }
    }
    const gm::native::mtl::RenderPassSubmitCtx &submitCtx = group.sharedCtx;
    const bool hasSubmit =
        !batchSpec.subpasses.empty() || !batchSpec.start_timestamps.empty() ||
        !batchSpec.end_timestamps.empty();
    if (hasSubmit) {
        if (!group.core || !group.core->gfxRunner) {
            NSError *failure = make_native_objc_error(
                2, @"GFX runner unavailable during render submit");
            render_coalesce_abandon_locked(group, &batchSpec);
            return failure;
        }
        batchSpec.waits = submitCtx.timeline_waits;
        for (const auto &wait : group.ioSurfaceWaits) {
            if (submitCtx.allow_async_render &&
                batchSpec.waits.size() < gm::native::kTimelineMaxDeps) {
                batchSpec.waits.push_back(wait);
            } else if (wait.event) {
                (void)wait.event->wait(wait.value, 10000000000ull, nullptr);
            }
        }
        batchSpec.signals = submitCtx.timeline_signals;
        gm::native::flush_write_combined_store_fence();

        if (submitCtx.allow_async_render) {
            uint64_t gfxSeq = 0ull;
            const gm::native::NativeGfxSubmitResult result =
                group.core->gfxRunner->submit_async(batchSpec, gfxSeq);
            if (!result.ok) {
                NSError *failure = make_native_objc_error(
                    4, [NSString stringWithFormat:
                            @"GFX12 async batched render pass failed: %s",
                            result.error.c_str()]);
                render_coalesce_abandon_locked(group, &batchSpec);
                return failure;
            }
            if (gfxSeq != 0ull || result.comp_seqno != 0ull ||
                result.retirement_unconfirmed) {
                if (gfxSeq != 0ull || result.comp_seqno != 0ull) {
                    group.submitOut.ticket = {
                        gm::native::PendingGpuEngine::Gfx,
                        gfxSeq,
                        result.comp_seqno};
                    /* CARenderer may submit on a private command queue while
                     * the caller synchronizes the same Managed texture on a
                     * different queue. Record the real GFX writer ticket on
                     * every render target to establish that dependency. */
                    for (const auto &writtenBlock : group.blocks) {
                        if (!writtenBlock || !writtenBlock->encoder) continue;
                        const auto &writtenEnc = *writtenBlock->encoder;
                        for (const auto &ct : writtenEnc.colors) {
                            if (!ct.enabled || !ct.texture) continue;
                            [ct.texture gmTrackPendingGpuWrite:group.submitOut.ticket];
                            if (ct.needsResolve && ct.resolveTexture)
                                [ct.resolveTexture gmTrackPendingGpuWrite:group.submitOut.ticket];
                        }
                        if (writtenEnc.depthTex)
                            [writtenEnc.depthTex gmTrackPendingGpuWrite:group.submitOut.ticket];
                        if (writtenEnc.stencilTex)
                            [writtenEnc.stencilTex gmTrackPendingGpuWrite:group.submitOut.ticket];
                    }
                }
                group.submitOut.retirement_unconfirmed =
                    result.retirement_unconfirmed;
                group.submitOut.signal_committed =
                    !batchSpec.signals.empty();
                std::vector<GarnetNativeTexture *> ioSyncTextures;
                publish_ioaccel_writes_at_submit(
                    group.ioSurfaceWrites,
                    submitCtx.publish_syncobj_handle,
                    submitCtx.publish_fence_value,
                    group.submitOut.signal_committed,
                    ioSyncTextures,
                    group.submitOut.has_unpublished_iosurface_write);
                const std::vector<GarnetNativeTexture *> repitched =
                    group.repitchedWrites;
                for (const auto &block : group.blocks) {
                    for (const auto &sample : block->allSamples) {
                        if (!sample.sampleBuffer) continue;
                        retainUnique(sample.sampleBuffer);
                        if (result.ok && gfxSeq != 0ull) {
                            [sample.sampleBuffer
                                gmMarkSlotSampled:sample.sampleIndex
                                    gfxRetireSeq:gfxSeq];
                        }
                    }
                    if (!block->encoder) continue;
                    const auto &enc = *block->encoder;
                    for (const auto &ct : enc.colors) {
                        if (!ct.enabled) continue;
                        retainUnique(ct.texture);
                        if (ct.needsResolve) {
                            retainUnique(ct.resolveTexture);
                        }
                    }
                    retainUnique(enc.depthTex);
                    retainUnique(enc.stencilTex);
                    if (!block->pools) continue;
                    for (const auto &rd : block->pools->draws) {
                        retainUnique(rd.pipeline);
                        retainUnique(rd.meshPipeline);
                        retainUnique(rd.tilePipeline);
                        const uint32_t bc = block->pools->bufPool.slice_count(rd.retainedBuffers);
                        const auto *bp = block->pools->bufPool.slice_data(rd.retainedBuffers);
                        for (uint32_t i = 0u; i < bc; ++i) {
                            retainUnique(bp[i]);
                        }
                        auto retainTex = [&](gm::native::RenderSliceRange rng) {
                            const uint32_t tc = block->pools->texPool.slice_count(rng);
                            const auto *tp = block->pools->texPool.slice_data(rng);
                            for (uint32_t i = 0u; i < tc; ++i) {
                                retainUnique(tp[i].second);
                            }
                        };
                        retainTex(rd.vsTextures);
                        retainTex(rd.fsTextures);
                        retainTex(rd.objTextures);
                        auto retainSamp = [&](gm::native::RenderSliceRange rng) {
                            const uint32_t sc = block->pools->sampPool.slice_count(rng);
                            const auto *sp = block->pools->sampPool.slice_data(rng);
                            for (uint32_t i = 0u; i < sc; ++i) {
                                retainUnique(sp[i].second);
                            }
                        };
                        retainSamp(rd.vsSamplers);
                        retainSamp(rd.fsSamplers);
                        retainSamp(rd.objSamplers);
                    }
                }
                if (!group.retire) group.retire = std::make_shared<RenderPassRetireState>();
                group.retire->core = group.core;
                group.retire->ioSurfaceWrites = std::move(ioSyncTextures);
                group.retire->repitchedWrites = repitched;
                for (auto &block : group.blocks) {
                    if (block->lease) {
                        group.retire->leases.push_back(std::move(block->lease));
                    }
                }
                auto retire = group.retire;
                auto retireState = retire;
                group.submitOut.post_retire_block = [^(BOOL confirmed) {
                    if (confirmed) {
                        __atomic_thread_fence(__ATOMIC_ACQUIRE);
                        for (GarnetNativeTexture *texture : retireState->ioSurfaceWrites) {
                            [texture gmSyncToIoSurfaceWithError:nil];
                        }
                        for (GarnetNativeTexture *texture : retireState->repitchedWrites) {
                            [texture gmSyncToParentBuffer];
                        }
                    } else {
                        for (GarnetNativeTexture *texture : retireState->ioSurfaceWrites) {
                            [texture gmAbandonIoSurfaceWrite];
                        }
                        for (GarnetNativeTexture *texture : retireState->repitchedWrites) {
                            [texture gmAbandonRepitchWrite];
                        }
                    }
                    if (!retireState->core) return;
                    std::lock_guard<std::mutex> lock(retireState->core->gfxMutex);
                    for (auto &lease : retireState->leases) {
                        if (!lease) continue;
                        retireState->core->renderArenaPool.release(
                            lease, confirmed != NO,
                            [&](gm::native::NativeBo &bo) {
                                if (retireState->core->gfxRunner) {
                                    retireState->core->gfxRunner->free_buffer(bo);
                                }
                            });
                    }
                    retireState->leases.clear();
                } copy];
                group.ioSurfaceWrites.clear();
                group.ioSurfaceFullOverwrites.clear();
                group.repitchedWrites.clear();
                for (auto &block : group.blocks) {
                    if (!block) continue;
                    block->ioSurfaceWrites.clear();
                    block->ioSurfaceFullOverwrites.clear();
                    block->repitchedWrites.clear();
                }
                group.retired = true;
                recycle_group_pools(group, &batchSpec);
                clear_render_pass_spec(batchSpec);
                return nil;
            }
        } else {
            const gm::native::NativeGfxSubmitResult result =
                group.core->gfxRunner->run_render_pass(batchSpec);
            if (!result.ok) {
                NSError *failure = make_native_objc_error(
                    4, [NSString stringWithFormat:
                            @"GFX12 batched render pass failed: %s",
                            result.error.c_str()]);
                render_coalesce_abandon_locked(group, &batchSpec);
                return failure;
            }
        }
        for (const auto &block : group.blocks) {
            for (const auto &sample : block->allSamples) {
                if (sample.sampleBuffer) {
                    [sample.sampleBuffer gmMarkSlotSampled:sample.sampleIndex
                                             gfxRetireSeq:0ull];
                }
            }
        }
        group.submitOut.signal_committed = !batchSpec.signals.empty();
    } else {
        for (const auto &wait : group.ioSurfaceWaits) {
            if (wait.event) {
                (void)wait.event->wait(wait.value, 10000000000ull, nullptr);
            }
        }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    group.publish_io_surface_writes(true);
    for (auto &block : group.blocks) {
        if (block->lease && group.core) {
            group.core->renderArenaPool.release(
                block->lease, true, [&](gm::native::NativeBo &bo) {
                    if (group.core->gfxRunner) group.core->gfxRunner->free_buffer(bo);
                });
        }
    }
    group.retired = true;
    recycle_group_pools(group, &batchSpec);
    clear_render_pass_spec(batchSpec);
    return nil;
}

NSError *render_coalesce_run_single(const RenderPassPrepareBlock &prepareBlock,
                                    const gm::native::mtl::RenderPassSubmitCtx &submitCtx,
                                    gm::native::mtl::RenderPassSubmitOut &submitOut) {
    using namespace gm::native::mtl;
    RenderPassCoalesceGroup group;
    group.sharedCtx = submitCtx;
    group.logVA = prepareBlock.encoder ? prepareBlock.encoder->logVA : 0ull;
    RenderPassCoalesceBlock &block = group.add_block(prepareBlock);
    NSError *err = block.capability.prepare
                       ? block.capability.prepare(block)
                       : render_coalesce_prepare_block(group, block);
    if (err) {
        render_coalesce_abandon(group, nullptr);
        return err;
    }
    gm::native::NativeGfxRenderPassSpec batchSpec;
    {
        std::lock_guard<std::mutex> lock(block.core->gfxMutex);
        if (!group.core || !block.core) {
            render_coalesce_abandon_locked(group, &batchSpec);
            return make_native_objc_error(2, @"render pass core missing");
        }
        err = block.capability.append
                  ? block.capability.append(block, batchSpec)
                  : render_coalesce_append_block(group, block, batchSpec);
        if (!err) {
            err = render_coalesce_submit_group(group, batchSpec);
        }
        if (err) {
            render_coalesce_abandon_locked(group, &batchSpec);
        }
    }
    if (!err) submitOut = std::move(group.submitOut);
    group.clear();
    return err;
}

void render_coalesce_abandon_locked(RenderPassCoalesceGroup &group,
                                    gm::native::NativeGfxRenderPassSpec *batchSpec) {
    if (group.retired) {
        recycle_group_pools(group, batchSpec);
        if (batchSpec) clear_render_pass_spec(*batchSpec);
        return;
    }
    group.abandon_io_surface_writes();
    if (group.retire) {
        auto retire = std::move(group.retire);
        for (GarnetNativeTexture *texture : retire->ioSurfaceWrites) {
            if (texture) [texture gmAbandonIoSurfaceWrite];
        }
        for (GarnetNativeTexture *texture : retire->repitchedWrites) {
            if (texture) [texture gmAbandonRepitchWrite];
        }
        retire->ioSurfaceWrites.clear();
        retire->repitchedWrites.clear();
        if (retire->core) {
            for (auto &lease : retire->leases) {
                if (!lease) continue;
                retire->core->renderArenaPool.release(
                    lease, true, [&](gm::native::NativeBo &bo) {
                        if (retire->core->gfxRunner) {
                            retire->core->gfxRunner->free_buffer(bo);
                        }
                    });
            }
        }
        retire->leases.clear();
    }
    for (auto &block : group.blocks) {
        if (!block) continue;
        if (block->ioWritesAdopted) {
            block->ioSurfaceWrites.clear();
            block->ioSurfaceFullOverwrites.clear();
            block->repitchedWrites.clear();
        } else {
            abandon_block_io_writes(*block);
        }
        if (block->lease && group.core) {
            group.core->renderArenaPool.release(
                block->lease, true, [&](gm::native::NativeBo &bo) {
                    if (group.core->gfxRunner) group.core->gfxRunner->free_buffer(bo);
                });
        }
    }
    recycle_group_pools(group, batchSpec);
    if (batchSpec) clear_render_pass_spec(*batchSpec);
}

void render_coalesce_abandon(RenderPassCoalesceGroup &group,
                             gm::native::NativeGfxRenderPassSpec *batchSpec) {
    if (!group.core) {
        group.abandon_io_surface_writes();
        recycle_group_pools(group, batchSpec);
        if (batchSpec) clear_render_pass_spec(*batchSpec);
        return;
    }
    std::lock_guard<std::mutex> lock(group.core->gfxMutex);
    render_coalesce_abandon_locked(group, batchSpec);
}

NSError *begin_render_occlusion(
    GarnetNativeCommandBuffer *cmd,
    gm::native::mtl::GarnetDeviceCore &core,
    std::vector<gm::native::mtl::OcclusionQueryRecord> queries,
    std::shared_ptr<gm::native::mtl::OcclusionQueryScratch> &out) {
    auto occ = std::make_shared<gm::native::mtl::OcclusionQueryScratch>();
    {
        std::lock_guard<std::mutex> lock(core.runnerMutex);
        const auto *info = core.runner ? core.runner->radeon_info() : nullptr;
        if (!info) {
            return gm::native::mtl::make_native_objc_error(
                2, @"compute runner unavailable for occlusion queries");
        }
        occ->family = info->family;
        occ->rbCount = info->max_render_backends;
    }
    if (occ->rbCount == 0u) {
        return gm::native::mtl::make_native_objc_error(
            2, @"render backend count unavailable for occlusion queries");
    }
    const std::vector<uint8_t> zero(
        gm_native_occlusion_query_bytes(occ->rbCount) * queries.size());
    NSError *error = nil;
    if (zero.empty() ||
        ![cmd gmAllocateTransientBytes:zero.data()
                                 length:zero.size()
                               outGpuVA:occ->va
                                  error:&error]) {
        return error ?: gm::native::mtl::make_native_objc_error(
            4, @"occlusion query memory allocation failed");
    }
    occ->queries = std::move(queries);
    out = std::move(occ);
    return nil;
}

} // namespace gm::native::render_detail

@implementation GarnetNativeRenderCommandEncoder (Subpass)

- (gm::native::render_detail::RenderPassPrepareBlock)gmRenderPassPrepareBlock {
    using namespace gm::native::render_detail;
    auto enc = std::make_shared<RenderPassEncoderSnapshot>();
    enc->cmdBuf = _cmdBuf;
    enc->core = _core;
    enc->pools = std::move(_pools);
    enc->logVA = _cmdBuf->_logVA;
    enc->targetW = _targetW;
    enc->targetH = _targetH;
    enc->targetSamples = _targetSamples;
    enc->areaLimited = _areaLimited == YES;
    enc->rtArrayLen = _rtArrayLen;
    enc->samplePositions = _samplePositions;
    enc->colors = _colors;
    enc->depthTex = _depthTex;
    enc->depthSlice = _depthSlice;
    enc->depthLevel = _depthLevel;
    enc->depthStore = _depthStore;
    enc->depthLoad = _depthLoad;
    enc->clearDepth = _clearDepth;
    enc->stencilTex = _stencilTex;
    enc->stencilSlice = _stencilSlice;
    enc->stencilLevel = _stencilLevel;
    enc->stencilStore = _stencilStore;
    enc->stencilLoad = _stencilLoad;
    enc->clearStencil = _clearStencil;
    enc->startSamples = std::move(_startSampleTimestamps);
    enc->endSamples = std::move(_endSampleTimestamps);
    enc->occQueries = std::move(_occQueries);
    enc->colorResolveYInvert.fill(false);
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        enc->colorResolveYInvert[i] = _colorResolveYInvert[i];
    }
    enc->depthResolve = _depthResolve;
    enc->stencilResolve = _stencilResolve;
    const bool renderedWork = enc->pools && std::any_of(
        enc->pools->draws.begin(), enc->pools->draws.end(), [](const RecordedDraw &rd) {
            return !is_pseudo_draw_kind(rd.call.kind) &&
                   rd.call.kind != gm::native::NativeGfxDrawKind::Barrier;
        });
    bool markedIoSurfaceWrite = false;
    for (const auto &ct : enc->colors) {
        if (!ct.enabled) continue;
        const uint32_t storeAction = static_cast<uint32_t>(ct.storeAction);
        if (ct.texture && [ct.texture gmHasIoSurface] &&
            (gm_native_store_action_writes_back(storeAction) || renderedWork)) {
            [enc->cmdBuf gmMarkIoSurfaceWrite];
            markedIoSurfaceWrite = true;
            break;
        }
        if (ct.needsResolve && ct.resolveTexture &&
            [ct.resolveTexture gmHasIoSurface] &&
            (gm_native_store_action_resolves(storeAction) || renderedWork)) {
            [enc->cmdBuf gmMarkIoSurfaceWrite];
            markedIoSurfaceWrite = true;
            break;
        }
    }
    if (!markedIoSurfaceWrite) {
        if (enc->depthTex && [enc->depthTex gmHasIoSurface] &&
            (gm_native_store_action_writes_back(static_cast<uint32_t>(enc->depthStore)) ||
             renderedWork)) {
            [enc->cmdBuf gmMarkIoSurfaceWrite];
        } else if (enc->stencilTex && [enc->stencilTex gmHasIoSurface] &&
                   (gm_native_store_action_writes_back(static_cast<uint32_t>(enc->stencilStore)) ||
                    renderedWork)) {
            [enc->cmdBuf gmMarkIoSurfaceWrite];
        }
    }

    uint32_t layers = std::max(1u, enc->rtArrayLen);
    if (enc->pools) {
        for (const auto &rd : enc->pools->draws) {
            for (uint32_t ai = 0u; rd.ampCount > 1u && ai < rd.ampCount; ++ai) {
                layers = std::max(
                    layers,
                    rd.ampMappings[ai].render_target_array_index_offset + 1u);
            }
        }
    }
    enc->resolveLayers = layers;
    build_resolve_sources(*enc, enc->resolveSources);

    RenderPassPrepareBlock capability;
    capability.encoder = enc;
    RenderPassCoalesceMeta &meta = capability.meta;
    /* A mid-pass updateFence appends a SignalFence batch right after this pass;
     * keep the fence boundary visible so the pass never joins a coalesced IB. */
    meta.hasFenceBoundary = !_pendingUpdateFences.empty();
    meta.hasPatchPrepasses = !_patchPrepasses.empty();
    meta.hasPerPassTimestamps = !enc->startSamples.empty() ||
                                !enc->endSamples.empty();
    meta.hasOcclusionQueries = !enc->occQueries.empty();
    meta.writesIoAccelVram =
        pass_writes_ioaccel_vram(enc->colors, enc->pools.get());
    bool hasRealDraw = false;
    if (enc->pools) {
        const auto &draws = enc->pools->draws;
        for (const auto &rd : draws) {
            if (rd.call.has_task_shader) meta.hasTaskDraws = true;
            if (rd.call.kind == gm::native::NativeGfxDrawKind::Barrier) {
                meta.hasMidPassFences = true;
            }
            if (rd.call.kind == gm::native::NativeGfxDrawKind::TimestampSample) {
                if (rd.sampleBuffer) meta.hasPerPassTimestamps = true;
            } else if (rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionBegin ||
                       rd.call.kind == gm::native::NativeGfxDrawKind::OcclusionEnd) {
                meta.hasOcclusionQueries = true;
            } else if (rd.call.kind != gm::native::NativeGfxDrawKind::Barrier) {
                ++meta.drawCount;
                hasRealDraw = true;
            }
            if (rd.icb && [rd.icb->icb gmIsSparse] &&
                ([enc->cmdBuf gmHasEncodedWaits] ||
                 [rd.icb->icb gmMayBeGpuWritten])) {
                meta.hasSparseIcb = true;
            }
            for (const auto *rng :
                 {&rd.vsTextures, &rd.fsTextures, &rd.objTextures}) {
                const uint32_t count = enc->pools->texPool.slice_count(*rng);
                const auto *items = enc->pools->texPool.slice_data(*rng);
                for (uint32_t i = 0u; i < count; ++i) {
                    GarnetNativeTexture *tex = items[i].second;
                    if (!tex) continue;
                    push_unique_texture(meta.readTextures, tex);
                    push_unique_key(meta.readIoSurfaceKeys,
                                    [tex gmIoSurfaceAliasKey]);
                }
            }
        }
        for (const auto &used : enc->pools->usedIoSurfaceTextures) {
            GarnetNativeTexture *tex = used.first;
            if (!tex) continue;
            if (used.second) {
                push_unique_texture(meta.writtenTextures, tex);
                push_unique_key(meta.writtenIoSurfaceKeys, [tex gmIoSurfaceAliasKey]);
            } else {
                push_unique_texture(meta.readTextures, tex);
                push_unique_key(meta.readIoSurfaceKeys, [tex gmIoSurfaceAliasKey]);
            }
        }
    }
    bool hasColorClear = false;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        const auto &ct = enc->colors[i];
        if (!ct.enabled) continue;
        if (ct.loadAction == MTLLoadActionClear) hasColorClear = true;
        if (ct.texture) {
            push_unique_texture(meta.writtenTextures, ct.texture);
            push_unique_key(meta.writtenIoSurfaceKeys,
                            [ct.texture gmIoSurfaceAliasKey]);
            if (ct.needsResolve && ct.resolveTexture &&
                color_uses_separate_resolve(ct, enc->colorResolveYInvert[i])) {
                meta.hasSeparateResolves = true;
            }
        }
        if (ct.needsResolve && ct.resolveTexture) {
            push_unique_texture(meta.writtenTextures, ct.resolveTexture);
            push_unique_key(meta.writtenIoSurfaceKeys,
                            [ct.resolveTexture gmIoSurfaceAliasKey]);
        }
    }
    if (enc->depthTex) {
        push_unique_texture(meta.writtenTextures, enc->depthTex);
        push_unique_key(meta.writtenIoSurfaceKeys, [enc->depthTex gmIoSurfaceAliasKey]);
    }
    if (enc->stencilTex) {
        push_unique_texture(meta.writtenTextures, enc->stencilTex);
        push_unique_key(meta.writtenIoSurfaceKeys, [enc->stencilTex gmIoSurfaceAliasKey]);
    }
    if (render_pass_resolve_is_active(enc->depthResolve, enc->depthStore) ||
        render_pass_resolve_is_active(enc->stencilResolve, enc->stencilStore)) {
        meta.hasSeparateResolves = true;
    }
    if (render_pass_resolve_is_active(enc->depthResolve, enc->depthStore) &&
        enc->depthResolve.texture) {
        push_unique_texture(meta.writtenTextures, enc->depthResolve.texture);
        push_unique_key(meta.writtenIoSurfaceKeys,
                        [enc->depthResolve.texture gmIoSurfaceAliasKey]);
    }
    if (render_pass_resolve_is_active(enc->stencilResolve, enc->stencilStore) &&
        enc->stencilResolve.texture) {
        push_unique_texture(meta.writtenTextures, enc->stencilResolve.texture);
        push_unique_key(meta.writtenIoSurfaceKeys,
                        [enc->stencilResolve.texture gmIoSurfaceAliasKey]);
    }
    const bool mayDepthClear =
        enc->depthTex != nil && enc->depthLoad == MTLLoadActionClear;
    const bool mayStencilClear =
        enc->stencilTex != nil && enc->stencilLoad == MTLLoadActionClear &&
        (enc->stencilTex.pixelFormat == MTLPixelFormatStencil8 ||
         enc->stencilTex.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ||
         enc->stencilTex.pixelFormat == MTLPixelFormatDepth24Unorm_Stencil8);
    meta.subpassCountEstimate =
        ((hasColorClear || mayDepthClear) ? 1u : 0u) +
        (mayStencilClear ? 1u : 0u) +
        (hasRealDraw ? 1u : 0u) +
        static_cast<uint32_t>(enc->resolveSources.size());

    capability.prepare = [](RenderPassCoalesceBlock &block) -> NSError * {
        RenderPassCoalesceGroup *group = block.group;
        if (!group) {
            return gm::native::mtl::make_native_objc_error(
                2, @"render pass preparation requires a coalesce group");
        }
        return gm::native::render_detail::render_coalesce_prepare_block(*group, block);
    };
    capability.append = [](RenderPassCoalesceBlock &block,
                           gm::native::NativeGfxRenderPassSpec &batchSpec) -> NSError * {
        RenderPassCoalesceGroup *group = block.group;
        if (!group) {
            return gm::native::mtl::make_native_objc_error(
                2, @"render pass append requires a coalesce group");
        }
        return gm::native::render_detail::render_coalesce_append_block(
            *group, block, batchSpec);
    };
    if (enc->cmdBuf) {
        [enc->cmdBuf gmStageRenderPassPrepareBlock:capability];
    }
    return capability;
}

@end
