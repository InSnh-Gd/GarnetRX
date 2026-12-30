/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_icb_render.mm - Render indirect command buffers.
 *
 * Commands are 640-byte slots written by the CPU or by compute shaders. At
 * execution a compute expander turns the range into a PM4 chain: for every
 * command the pipeline's register state block (recorded from the live pass
 * state) followed by the command's user data and draw. The pass runs the chain
 * as an IB2.
 */
#import "gm_native_objc_icb_render.h"
#import "gm_native_objc_color_map.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_render_internal.h"
#import "gm_native_objc_tess.h"

#include "gm_native_color_map_pure.h"
#include "gm_native_gfx_icb.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace {

using gm::native::NativeIcbDrawKind;
using gm::native::NativeIcbDrawSlot;
using gm::native::NativeIcbRenderPsoMirror;

constexpr uint32_t kHandleRecordBytes = 64u;
/* Slot kind of a CPU-recorded patch draw; the expander treats it as empty. */
constexpr uint32_t kSlotKindPatches = 3u;
constexpr uint32_t kTemplateMinBytes = 640u;
constexpr uint64_t kMaxStageTableBytes = 256ull * 1024ull * 1024ull;

NSError *icb_error(NSInteger code, NSString *detail) {
    return gm::native::mtl::make_native_objc_error(code, detail);
}

uint64_t align_bytes(uint64_t v, uint64_t a) { return (v + a - 1ull) & ~(a - 1ull); }

bool is_tess_pipeline(GarnetNativeRenderPipelineState *pso) {
    gm::native::mtl::TessPipelineMeta meta;
    return gm::native::mtl::get_tess_pipeline_meta(pso, meta);
}

} // namespace

/* What a CPU-recorded command needs beyond its slot to be replayed. */
__attribute__((visibility("hidden")))
@interface GarnetNativeIcbRecordedDraw : NSObject {
@public
    id factorBuffer, patchIndexBuffer, indexBuffer;
    NSUInteger factorOffset, factorStride, patchIndexOffset, indexOffset;
    NSUInteger controlPoints, patchStart, patchCount, instances, baseInstance;
}
@end

@implementation GarnetNativeIcbRecordedDraw
@end

@interface GarnetNativeRenderCommandEncoder (IndirectReplayDependencies)
- (NSArray *)gmSaveTessFactorBinding;
- (void)gmRestoreTessFactorBinding:(NSArray *)saved;
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before;
@end

/* The IB chain and stage tables of one execution, freed when the pass is done. */
__attribute__((visibility("hidden")))
@interface GarnetNativeIcbExecBuffers : NSObject {
@public
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core;
    gm::native::NativeBuffer ib;
    gm::native::NativeBuffer stages;
    gm::native::NativeBuffer upload; /* the expander reads it when the pass runs */
}
@end

@implementation GarnetNativeIcbExecBuffers
- (void)dealloc {
    if (!core) return;
    if (ib.gpu_va != 0ull) gm::native::mtl::retire_or_defer_buffer(*core, ib);
    if (stages.gpu_va != 0ull) gm::native::mtl::retire_or_defer_buffer(*core, stages);
    if (upload.gpu_va != 0ull) gm::native::mtl::retire_or_defer_buffer(*core, upload);
}
@end

namespace gm::native::mtl {

uint32_t register_render_icb_pipeline(GarnetDeviceCore &core,
                                      GarnetNativeRenderPipelineState *pipeline,
                                      uint64_t *outHandleVA) {
    if (outHandleVA) *outHandleVA = 0ull;
    if (!pipeline) return UINT32_MAX;
    RenderIcbRegistry &reg = core.renderIcb;
    std::lock_guard<std::mutex> lock(reg.mutex);
    if (reg.handles.gpu_va == 0ull) {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        std::string err;
        const uint64_t bytes = uint64_t(kNativeIcbMaxPsoCount) * kHandleRecordBytes;
        if (!core.runner || !core.runner->alloc_buffer(bytes, false, reg.handles, err) ||
            !reg.handles.cpu) {
            return UINT32_MAX;
        }
        std::memset(reg.handles.cpu, 0, static_cast<size_t>(bytes));
    }
    uint32_t id = UINT32_MAX;
    for (uint32_t i = 0u; i < reg.pipelines.size(); ++i) {
        GarnetNativeRenderPipelineState *live = reg.pipelines[i];
        if (live == pipeline) {
            id = i;
            break;
        }
        if (!live && id == UINT32_MAX) id = i;
    }
    if (id == UINT32_MAX) {
        if (reg.pipelines.size() >= kNativeIcbMaxPsoCount) return UINT32_MAX;
        id = static_cast<uint32_t>(reg.pipelines.size());
        reg.pipelines.push_back(pipeline);
    } else {
        reg.pipelines[id] = pipeline;
    }
    auto *record = static_cast<uint32_t *>(reg.handles.cpu) + id * (kHandleRecordBytes / 4u);
    record[15] = id;
    std::atomic_thread_fence(std::memory_order_release);
    if (outHandleVA) *outHandleVA = reg.handles.gpu_va + uint64_t(id) * kHandleRecordBytes;
    return id;
}

uint32_t render_icb_max_scratch(GarnetDeviceCore &core) {
    std::lock_guard<std::mutex> lock(core.renderIcb.mutex);
    uint32_t most = 0u;
    for (GarnetNativeRenderPipelineState *pso : core.renderIcb.pipelines) {
        if (pso) most = std::max(most, [pso gmMaxScratchBytesPerWave]);
    }
    return most;
}

uint32_t render_icb_color_fetch_mask(GarnetDeviceCore &core) {
    std::lock_guard<std::mutex> lock(core.renderIcb.mutex);
    uint32_t mask = 0u;
    for (GarnetNativeRenderPipelineState *pso : core.renderIcb.pipelines) {
        if (pso) mask |= [pso gmGfxPipelineState].ps_color_fetch_mask;
    }
    return mask;
}

bool render_icb_writes_memory(GarnetDeviceCore &core) {
    std::lock_guard<std::mutex> lock(core.renderIcb.mutex);
    for (GarnetNativeRenderPipelineState *pso : core.renderIcb.pipelines) {
        if (pso && gm_native_gfx_pipeline_writes_memory(&[pso gmGfxPipelineState])) return true;
    }
    return false;
}

} // namespace gm::native::mtl

namespace {

using gm::native::mtl::GarnetDeviceCore;
using gm::native::mtl::RenderIcbExec;
using gm::native::render_detail::RecordedDraw;

/* The targets behind [[color(n)]] for one view of one execution. */
struct ColorFetch {
    const gm::native::mtl::ColorTargetList &colors;
    uint32_t binding;
    uint32_t layerOff;
};

/* What one pipeline contributes to the upload buffer. */
struct PipelineBlock {
    NativeIcbRenderPsoMirror entry;
    std::vector<uint32_t> state;
    std::vector<uint8_t> vsTemplate, psTemplate;
};

/* The stage binding table a command starts from: zero page or inherited buffers,
 * no textures, the pipeline's inline samplers. Only the used prefix is kept. */
std::vector<uint8_t> stage_template(GarnetNativeRenderPipelineState *pso, const RecordedDraw &draw,
                                    bool fragment, bool inherit, uint64_t zeroPageVA, uint64_t logVA,
                                    uint32_t ampId, const ColorFetch &fetch, std::string &error) {
    using namespace gm::native::render_detail;
    static const uint64_t noVAs[gm::native::mtl::kMaxBufferBindings] = {};
    static const uint32_t noLens[gm::native::mtl::kMaxBufferBindings] = {};
    std::vector<uint8_t> table(kStageTableAllocBytes, 0u);
    populate_stage_table(table.data(), zeroPageVA, logVA,
                         inherit ? (fragment ? draw.fsBufVAs : draw.vsBufVAs) : noVAs,
                         inherit ? (fragment ? draw.fsBufLens : draw.vsBufLens) : noLens,
                         nullptr, 0u, nullptr, 0u);
    if (!fragment)
        std::memcpy(table.data() + kStVtxStrideBase, draw.vsStrides, sizeof(draw.vsStrides));
    [pso gmWriteInlineSamplers:table.data() fragment:fragment ? YES : NO];
    std::memcpy(table.data() + gm::native::mtl::kStageTableAmplificationIdOffset, &ampId, sizeof(ampId));
    static_assert(gm::native::mtl::kStageTableAmplificationIdOffset + sizeof(uint32_t) <= kTemplateMinBytes);
    size_t keep = kTemplateMinBytes;
    const uint32_t mask = fragment ? [pso gmGfxPipelineState].ps_color_fetch_mask : 0u;
    if (mask != 0u) {
        if (!write_color_inputs(table.data(), mask, fetch.colors, fetch.binding, fetch.layerOff)) {
            error = "a color target cannot be read by the fragment function";
            return {};
        }
        /* Unbound descriptors read as 0, so their zeros are part of the used prefix. */
        keep = std::max<size_t>(keep, nm::air::kNmStageTableColorFetchBase +
                                          32u * static_cast<uint32_t>(32 - __builtin_clz(mask)));
    }
    size_t used = table.size();
    while (used > keep && table[used - 1u] == 0u) --used;
    table.resize(align_bytes(used, 16u));
    return table;
}

bool build_pipeline_block(const gm_native_gfx_encoder_t &enc, GarnetNativeRenderPipelineState *pso,
                          const RecordedDraw &draw, const RenderIcbExec &exec, uint32_t colorMask,
                          uint32_t passColorEnableMask, uint32_t colorMap,
                          const gm::native::mtl::GfxColorTargetList &passTargets,
                          uint64_t heapVA, uint64_t zeroPageVA, uint32_t ampId,
                          const ColorFetch &fetch, PipelineBlock &out,
                          std::string &error) {
    using namespace gm::native;
    const auto &state = [pso gmGfxPipelineState];
    const bool embeddedColorMap = ![exec.icb gmInheritPipelineState] && colorMap != kColorMapIdentity;
    uint32_t psoBinding = fetch.binding;
    uint32_t psoColorMask = colorMask;
    gm_native_gfx_color_target_t mappedTargets[mtl::kGfx12MaxColorTargets] = {};
    const gm_native_gfx_color_target_t *rebindTargets = nullptr;
    if (embeddedColorMap) {
        const uint32_t declared = gm::native::render_detail::pipeline_color_map_declared(pso);
        uint32_t conflict = 0u;
        if (!color_map_binding(colorMap, declared, passColorEnableMask, psoBinding, conflict)) {
            error = "the color attachment map gives logical attachment " +
                    std::to_string(conflict) + " an attachment another output already writes";
            return false;
        }
        psoColorMask = color_binding_mask(psoBinding, passColorEnableMask);
        for (uint32_t slot = 0u; slot < mtl::kGfx12MaxColorTargets; ++slot) {
            if (((psoColorMask >> slot) & 1u) == 0u) continue;
            const uint32_t phys = color_map_get(psoBinding, slot);
            mappedTargets[slot] = passTargets[phys];
            mappedTargets[slot].blend = [pso gmBlendForAttachment:slot];
            if (fetch.layerOff != 0u) {
                if (fetch.layerOff > UINT32_MAX - mappedTargets[slot].slice_start ||
                    mappedTargets[slot].slice_start + fetch.layerOff > mappedTargets[slot].slice_max) {
                    error = "indirect command buffer: renderTargetArrayIndexOffset out of bounds";
                    return false;
                }
                mappedTargets[slot].slice_start += fetch.layerOff;
            }
        }
        rebindTargets = mappedTargets;
    }

    gm_native_gfx_raster_state_t raster = draw.raster;
    raster.linked_vs_out_cntl = state.pa_cl_vs_out_cntl;
    raster.point_sprite_enable = state.fs_uses_point_coord;
    raster.vs_writes_point_size = state.vs_writes_point_size;
    gm_native_gfx_depth_stencil_state_t ds = draw.depthStencil;
    gm_native_gfx_ds_from_pipeline(&ds, &state);
    ds.alpha_to_coverage = [pso gmAlphaToCoverage] ? true : false;
    ds.alpha_to_one = [pso gmAlphaToOne] ? true : false;
    gm_native_gfx_blend_state_t blends[mtl::kGfx12MaxColorTargets] = {};
    for (uint32_t i = 0u; i < mtl::kGfx12MaxColorTargets; ++i) {
        if ((psoColorMask & (1u << i)) != 0u) blends[i] = [pso gmBlendForAttachment:i];
    }
    GfxIcbStateBlock block;
    if (!build_gfx_icb_state_block(enc, state, &[pso gmBakedPipelinePm4], raster, ds, blends,
                                   block, rebindTargets,
                                   rebindTargets ? mtl::kGfx12MaxColorTargets : 0u)) {
        error = "indirect command buffer: pipeline state encode failed";
        return false;
    }
    if (block.barrier_dw + block.state_dw > kNativeIcbMaxStateDwords) {
        error = "indirect command buffer: pipeline state block too large";
        return false;
    }

    const ColorFetch psoFetch{fetch.colors, psoBinding, fetch.layerOff};
    const bool inherit = [exec.icb gmInheritBuffers];
    const bool hasPs = [pso gmHasFragmentStage];
    NativeIcbRenderPsoMirror &e = out.entry;
    out.state = std::move(block.dwords);
    e.barrier_dw = block.barrier_dw;
    e.state_dw = block.state_dw;
    e.flags = NATIVE_ICB_RPSO_VALID | (hasPs ? NATIVE_ICB_RPSO_HAS_PS : 0u) |
              (block.post_draw_bop ? NATIVE_ICB_RPSO_POST_DRAW_BOP : 0u);
    if (exec.restartOverride)
        e.flags |= exec.restartEnabled ? NATIVE_ICB_RPSO_RESTART_FORCE_ON
                                       : NATIVE_ICB_RPSO_RESTART_FORCE_OFF;
    e.restart_index = exec.restartOverride ? exec.restartIndex : 0xFFFFFFFFu;
    if ([pso gmVsUsesStageTable]) {
        e.flags |= NATIVE_ICB_RPSO_VS_STAGE_TABLE;
        out.vsTemplate = stage_template(pso, draw, false, inherit, zeroPageVA, exec.logVA, ampId, psoFetch, error);
        if (out.vsTemplate.empty()) return false;
    }
    if (hasPs && [pso gmFsUsesStageTable]) {
        e.flags |= NATIVE_ICB_RPSO_PS_STAGE_TABLE;
        out.psTemplate = stage_template(pso, draw, true, inherit, zeroPageVA, exec.logVA, ampId, psoFetch, error);
        if (out.psTemplate.empty()) return false;
    }

    /* The user SGPRs of a normal draw; the expander patches the per-command ones. */
    auto put = [](uint32_t *dst, uint64_t v) {
        dst[0] = static_cast<uint32_t>(v);
        dst[1] = static_cast<uint32_t>(v >> 32);
    };
    const uint32_t vsInline = std::min<uint32_t>([pso gmVsInlineCount], 4u);
    put(&e.vs_ud[0], zeroPageVA);
    put(&e.vs_ud[2], heapVA);
    e.vs_ud_count = 8u + 2u * vsInline;
    for (uint32_t k = 0u; k < vsInline; ++k) {
        const uint8_t slot = [pso gmVsInlineSlot:static_cast<uint8_t>(k)];
        e.vs_inline_slot[k] = slot;
        const uint64_t va = slot < mtl::kMaxBufferBindings ? draw.vsBufVAs[slot] : 0ull;
        put(&e.vs_ud[8u + 2u * k], va ? va : zeroPageVA);
    }
    if (hasPs) {
        const uint32_t fsInline = std::min<uint32_t>([pso gmFsInlineCount], 5u);
        put(&e.ps_ud[0], zeroPageVA);
        put(&e.ps_ud[2], heapVA);
        e.ps_ud_count = 4u + 2u * fsInline;
        for (uint32_t k = 0u; k < fsInline; ++k) {
            const uint8_t slot = [pso gmFsInlineSlot:static_cast<uint8_t>(k)];
            e.ps_inline_slot[k] = slot;
            const uint64_t va = slot < mtl::kMaxBufferBindings ? draw.fsBufVAs[slot] : 0ull;
            put(&e.ps_ud[4u + 2u * k], va ? va : zeroPageVA);
        }
    }
    return true;
}

/* Builds the execution tables and the expander dispatch that the pass runs in front of
 * the output. Nothing here waits for the GPU. */
bool expand_render_icb(const std::shared_ptr<GarnetDeviceCore> &core,
                       const gm_native_gfx_encoder_t &enc, const RecordedDraw &draw,
                       const RenderIcbExec &exec, uint32_t colorMask, uint32_t passColorEnableMask,
                       uint32_t colorMap, const gm::native::mtl::GfxColorTargetList &passTargets,
                       uint64_t heapVA, uint64_t zeroPageVA, uint32_t ampId,
                       const ColorFetch &fetch, NSMutableArray *keep,
                       gm::native::NativeGfxIcbExpansion &out, std::string &error) {
    using namespace gm::native;
    out = {};
    GarnetNativeIndirectCommandBuffer *icb = exec.icb;
    std::vector<GarnetNativeRenderPipelineState *> pipelines;
    {
        std::lock_guard<std::mutex> lock(core->renderIcb.mutex);
        for (GarnetNativeRenderPipelineState *pso : core->renderIcb.pipelines)
            pipelines.push_back(pso);
    }
    if (pipelines.empty()) return true; /* no command can name a pipeline */

    std::vector<PipelineBlock> blocks(pipelines.size());
    uint32_t templateMax = 0u;
    for (size_t i = 0; i < pipelines.size(); ++i) {
        GarnetNativeRenderPipelineState *pso = pipelines[i];
        if (!pso || is_tess_pipeline(pso)) continue;
        if (!build_pipeline_block(enc, pso, draw, exec, colorMask, passColorEnableMask, colorMap,
                                  passTargets, heapVA, zeroPageVA, ampId, fetch, blocks[i], error))
            return false;
        templateMax = std::max({templateMax, static_cast<uint32_t>(blocks[i].vsTemplate.size()),
                                static_cast<uint32_t>(blocks[i].psTemplate.size())});
    }

    const bool sparse = [icb gmIsSparse];
    const bool indirect = exec.indirectRangeVA != 0ull;
    const uint32_t maxCommands = sparse ? exec.length : [icb gmMaxCommandCount];
    const uint32_t slotCount = indirect ? maxCommands : exec.length;
    if (slotCount == 0u) return true;

    /* One upload buffer: params, entry table, state blocks, templates, sparse commands. */
    uint64_t at = align_bytes(sizeof(NativeIcbRangeParams), 256u);
    const uint64_t tableAt = at;
    at = align_bytes(at + blocks.size() * sizeof(NativeIcbRenderPsoMirror), 256u);
    std::vector<uint64_t> stateAt(blocks.size()), vsAt(blocks.size()), psAt(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        stateAt[i] = at;
        at = align_bytes(at + blocks[i].state.size() * 4ull, 16u);
        vsAt[i] = at;
        at += blocks[i].vsTemplate.size();
        psAt[i] = at;
        at += blocks[i].psTemplate.size();
    }
    const uint64_t slotsAt = align_bytes(at, 256u);
    const uint64_t tableOfExpanderAt = align_bytes(
        slotsAt + (sparse ? uint64_t(exec.length) * sizeof(NativeIcbDrawSlot) : 0ull), 256u);
    const uint64_t uploadBytes = tableOfExpanderAt + GM_NATIVE_STAGE_TABLE_TOTAL_BYTES;

    const uint32_t perIb = std::max(kNativeIcbDefaultMaxCmdsPerIb,
                                    (slotCount + kNativeIcbMaxIbChunks - 1u) / kNativeIcbMaxIbChunks);
    const uint32_t chunks = (slotCount + perIb - 1u) / perIb;
    const uint64_t ibBytes =
        uint64_t(chunks) * align_bytes((uint64_t(std::min(perIb, slotCount)) *
                                            kNativeIcbDrawSlotPm4Dwords +
                                        kNativeIcbChainTailDwords) * 4ull,
                                       kNativeIcbIbChunkAlignBytes);
    const uint32_t stageStride =
        static_cast<uint32_t>(align_bytes(std::max(templateMax, kTemplateMinBytes), 256u));
    const uint64_t stageBytes = uint64_t(slotCount) * 2ull * stageStride;
    if (ibBytes > kNativeIcbMaxTotalIbBytes || stageBytes > kMaxStageTableBytes) {
        error = "indirect command buffer range exceeds the expansion memory budget";
        return false;
    }

    GarnetNativeIcbExecBuffers *buffers = [[GarnetNativeIcbExecBuffers alloc] init];
    buffers->core = core;
    NativeBuffer &upload = buffers->upload;
    std::unique_lock<std::mutex> runLock(core->runnerMutex);
    if (!core->runner || !core->runner->is_initialized()) {
        error = "compute runner not initialized";
        return false;
    }
    NativeComputeRunner &runner = *core->runner;
    if (!core->renderIcb.expanderReady) {
        if (!runner.compile_meta_icb_expand(true, core->renderIcb.expander, error)) return false;
        core->renderIcb.expanderReady = true;
    }
    std::string err;
    if (!runner.alloc_exec_buffer(ibBytes, false, buffers->ib, err) ||
        !runner.alloc_buffer(stageBytes, false, buffers->stages, err) ||
        !runner.alloc_buffer(uploadBytes, false, upload, err) || !upload.cpu) {
        error = "indirect command buffer allocation failed: " + err;
        runLock.unlock(); /* buffers frees under runnerMutex */
        return false;
    }

    auto *bytes = static_cast<uint8_t *>(upload.cpu);
    std::memset(bytes, 0, static_cast<size_t>(uploadBytes));
    for (size_t i = 0; i < blocks.size(); ++i) {
        PipelineBlock &b = blocks[i];
        if ((b.entry.flags & NATIVE_ICB_RPSO_VALID) == 0u) continue;
        b.entry.state_va = upload.gpu_va + stateAt[i];
        std::memcpy(bytes + stateAt[i], b.state.data(), b.state.size() * 4u);
        if (!b.vsTemplate.empty()) {
            b.entry.vs_template_va = upload.gpu_va + vsAt[i];
            b.entry.vs_template_bytes = static_cast<uint32_t>(b.vsTemplate.size());
            std::memcpy(bytes + vsAt[i], b.vsTemplate.data(), b.vsTemplate.size());
        }
        if (!b.psTemplate.empty()) {
            b.entry.ps_template_va = upload.gpu_va + psAt[i];
            b.entry.ps_template_bytes = static_cast<uint32_t>(b.psTemplate.size());
            std::memcpy(bytes + psAt[i], b.psTemplate.data(), b.psTemplate.size());
        }
        std::memcpy(bytes + tableAt + i * sizeof(NativeIcbRenderPsoMirror), &b.entry,
                    sizeof(b.entry));
    }
    if (sparse) [icb gmCopySparseSlots:NSMakeRange(exec.location, exec.length) to:bytes + slotsAt];

    NativeIcbExpandPlanRequest req{};
    req.flags = ([icb gmInheritPipelineState] ? NATIVE_ICB_FLAG_INHERIT_PIPELINE : 0u) |
                ([icb gmInheritBuffers] ? NATIVE_ICB_FLAG_INHERIT_BUFFERS : 0u) |
                (indirect ? NATIVE_ICB_FLAG_USE_INDIRECT_RANGE : 0u);
    req.direct_location = sparse ? 0u : exec.location;
    req.direct_length = indirect ? 0u : exec.length;
    req.max_commands = maxCommands;
    req.max_commands_per_ib = perIb;
    req.pso_table_count = static_cast<uint32_t>(blocks.size());
    req.parent_pso_id = exec.parentId;
    req.allowed_cmd_mask = [icb gmCommandTypes] & NATIVE_ICB_CMD_MASK_RENDER;
    if (req.allowed_cmd_mask == 0u) { /* a patch-only buffer without patch commands */
        runLock.unlock();
        return true;
    }
    req.icb_slots_va = sparse ? upload.gpu_va + slotsAt : [icb gmGpuAddress];
    req.icb_slots_bytes = uint64_t(maxCommands) * sizeof(NativeIcbDrawSlot);
    req.pso_table_va = upload.gpu_va + tableAt;
    req.pso_table_bytes = blocks.size() * sizeof(NativeIcbRenderPsoMirror);
    req.indirect_range_va = exec.indirectRangeVA;
    req.indirect_range_bytes = indirect ? sizeof(NativeIcbIndirectRange) : 0ull;
    req.out_ib_base_va = buffers->ib.gpu_va;
    req.out_ib_budget_bytes = ibBytes;
    req.out_stage_table_base_va = buffers->stages.gpu_va;
    req.out_stage_table_bytes = stageBytes;
    req.draw_stage_stride_bytes = stageStride;
    req.zero_page_va = zeroPageVA;
    req.zero_page_bytes = 4096ull;
    NativeIcbExpandDispatchPlan plan{};
    const auto status = native_icb_plan_draw_expand(runner.gpu_profile(), req, plan);
    if (status != NativeIcbStatus::Ok) {
        error = std::string("indirect command buffer expansion plan failed: ") +
                native_icb_status_name(status);
        runLock.unlock();
        return false;
    }
    std::memcpy(bytes, &plan.params, sizeof(plan.params));

    const NativeCompiledKernel &kernel = core->renderIcb.expander;
    const uint64_t tableVA = upload.gpu_va + tableOfExpanderAt;
    const uint64_t buffer = upload.gpu_va;
    uint32_t grid[3];
    for (uint32_t i = 0u; i < 3u; ++i) grid[i] = plan.threads[i] * plan.groups[i];
    gm_native_compute_dispatch_t &dispatch = out.expander;
    uint32_t sgprs = 0u;
    if (kernel.scratch_bytes_per_wave != 0u ||
        !gm_native_build_stage_table(bytes + tableOfExpanderAt, &buffer, 1u, zeroPageVA, grid) ||
        !gm_native_pack_inline_user_sgprs(tableVA, tableVA + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE,
                                          kernel.inline_buffer_mask, &buffer, 1u, zeroPageVA,
                                          dispatch.user_data, &sgprs)) {
        error = "indirect command buffer expander setup failed";
        runLock.unlock(); /* buffers frees under runnerMutex */
        return false;
    }
    std::memcpy(bytes + tableOfExpanderAt + GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE, plan.groups,
                sizeof(plan.groups));
    std::memcpy(bytes + tableOfExpanderAt + GM_NATIVE_STAGE_TABLE_LOCAL_SIZE_BASE, plan.threads,
                sizeof(plan.threads));
    dispatch.code_va = kernel.code_va;
    dispatch.rsrc1 = kernel.rsrc1;
    dispatch.rsrc2 = kernel.rsrc2;
    dispatch.rsrc3 = kernel.rsrc3;
    dispatch.wave_size = kernel.wave_size;
    dispatch.num_user_sgprs = std::max(kernel.num_user_sgprs, sgprs);
    for (uint32_t i = 0u; i < 3u; ++i) {
        dispatch.threads[i] = plan.threads[i];
        dispatch.groups[i] = plan.groups[i];
    }
    dispatch.compute_resource_limits = gm_native_derive_compute_resource_limits(
        &runner.gpu_profile(), (plan.threads[0] + kernel.wave_size - 1u) / kernel.wave_size, 0u);
    std::atomic_thread_fence(std::memory_order_release);
    runLock.unlock();
    [keep addObject:buffers];
    out.ib_va = buffers->ib.gpu_va;
    out.ib_dw = std::min(plan.commands_per_ib, plan.output_slot_count) * kNativeIcbDrawSlotPm4Dwords +
                (plan.ib_chunk_count > 1u ? kNativeIcbChainTailDwords : 0u);
    return true;
}

} // namespace

namespace gm::native::mtl {

void bind_render_icb_prepare(std::shared_ptr<GarnetDeviceCore> core, const RecordedDraw &draw,
                             uint32_t colorEnableMask, uint32_t passColorEnableMask,
                             uint32_t colorMap, const GfxColorTargetList &passTargets,
                             uint64_t heapVA, uint64_t zeroPageVA,
                             uint32_t ampId, const ColorTargetList &colors, uint32_t colorBinding,
                             uint32_t layerOff, NSMutableArray *keep,
                             gm::native::NativeGfxDrawCall &call) {
    /* draw outlives the pass encode that calls this. */
    const RecordedDraw *recorded = &draw;
    call.icb_prepare = [core, recorded, colorEnableMask, passColorEnableMask, colorMap, passTargets,
                        heapVA, zeroPageVA, ampId, colors, colorBinding, layerOff, keep](
                           const gm_native_gfx_encoder_t &enc,
                           gm::native::NativeGfxIcbExpansion &out, std::string &error) {
        return expand_render_icb(core, enc, *recorded, *recorded->icb, colorEnableMask,
                                 passColorEnableMask, colorMap, passTargets, heapVA, zeroPageVA,
                                 ampId, {colors, colorBinding, layerOff}, keep, out, error);
    };
}

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * Encoder: executeCommandsInBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderCommandEncoder (IndirectCommands)

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer withRange:(NSRange)range {
    [self gmExecuteRenderIcb:indirectCommandBuffer
                    location:range.location
                      length:range.length
                     rangeVA:0ull
                 rangeBuffer:nil];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer
                 indirectBuffer:(id)indirectBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended) return;
    GarnetNativeBuffer *range = [indirectBuffer isKindOfClass:[GarnetNativeBuffer class]]
                                    ? static_cast<GarnetNativeBuffer *>(indirectBuffer) : nil;
    if (!range || (indirectBufferOffset & 3u) != 0u || range.length < 8u ||
        indirectBufferOffset > range.length - 8u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"executeCommandsInBuffer: invalid indirect range buffer or offset")];
        return;
    }
    [self gmExecuteRenderIcb:indirectCommandBuffer
                    location:0u
                      length:0u
                     rangeVA:[range gmBaseGpuVA] + indirectBufferOffset
                 rangeBuffer:range];
}

- (void)gmExecuteRenderIcb:(id)object
                  location:(NSUInteger)location
                    length:(NSUInteger)length
                   rangeVA:(uint64_t)rangeVA
               rangeBuffer:(nullable GarnetNativeBuffer *)rangeBuffer {
    if (_ended) return;
    auto reject = [&](NSString *why) { [_cmdBuf gmRecordEncodeError:icb_error(5, why)]; };
    if (![object isKindOfClass:[GarnetNativeIndirectCommandBuffer class]])
        return reject(@"executeCommandsInBuffer: not an indirect command buffer");
    GarnetNativeIndirectCommandBuffer *icb = object;
    constexpr uint32_t renderTypes =
        gm::native::NATIVE_ICB_CMD_MASK_RENDER | gm::native::NATIVE_ICB_CMD_MASK_PATCHES;
    if (icb.device != self.device || ([icb gmCommandTypes] & renderTypes) == 0u)
        return reject(@"executeCommandsInBuffer: not a render indirect command buffer of this device");
    if (!rangeVA) {
        if (location > [icb gmMaxCommandCount] || length > [icb gmMaxCommandCount] - location)
            return reject(@"executeCommandsInBuffer: range exceeds maxCommandCount");
        if (length > gm::native::kNativeIcbMaxExecuteRange)
            return reject(@"executeCommandsInBuffer: range-mac2-limit (at most 16384 commands)");
        if (length == 0u) return;
    } else if ([icb gmIsSparse]) {
        return reject(@"executeCommandsInBuffer: indirect ranges are unsupported above 65536 commands");
    }
    if (NSError *deferred = [icb gmDeferredError]) {
        [_cmdBuf gmRecordEncodeError:deferred];
        return;
    }

    /* Patch draws need compute prepasses the expander cannot emit, so a range
     * holding one is replayed through the encoder. */
    if ([icb gmHasRecordedPatches]) {
        if (rangeVA)
            return reject(@"executeCommandsInBuffer: indirect ranges are unsupported for patch commands");
        for (NSUInteger i = 0; i < length; ++i) {
            const auto *slot = static_cast<const NativeIcbDrawSlot *>(
                [icb gmCpuSlotAtIndex:location + i]);
            if (slot && slot->kind == kSlotKindPatches)
                return [self gmReplayIcb:icb range:NSMakeRange(location, length)];
        }
    }

    auto exec = std::make_shared<gm::native::mtl::RenderIcbExec>();
    exec->logVA = _cmdBuf->_logVA;
    exec->icb = icb;
    exec->location = static_cast<uint32_t>(location);
    exec->length = static_cast<uint32_t>(length);
    exec->indirectRangeVA = rangeVA;
    exec->restartOverride = _restartOverride;
    exec->restartEnabled = _restartEnabled;
    exec->restartIndex = _restartIndex;
    if ([icb gmInheritPipelineState]) {
        if (!_pipeline || is_tess_pipeline(_pipeline))
            return reject(@"executeCommandsInBuffer: inherited pipeline must be a vertex render pipeline");
        exec->parentId =
            gm::native::mtl::register_render_icb_pipeline(*_core, _pipeline, nullptr);
        if (exec->parentId == UINT32_MAX)
            return reject(@"executeCommandsInBuffer: pipeline registration failed");
    }

    if (![self gmValidateAmpWithPipelineMax:[icb gmInheritPipelineState]
                                                ? [_pipeline gmMaxVertexAmplificationCount]
                                                : gm::native::mtl::native_vertex_amp_max_count()])
        return;
    [self gmEnsureOcclusionBeginEmitted];
    _pools->draws.emplace_back();
    gm::native::render_detail::RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::ExecuteIcb;
    [self gmSnapshotDraw:d extraRetain:rangeBuffer];
    d.meshPipeline = nil;
    d.icb = exec;
    [_cmdBuf gmRetainInFlight:icb];
}

- (void)gmReplayIcb:(GarnetNativeIndirectCommandBuffer *)icb range:(NSRange)range {
    using gm::native::render_detail::StageBindSlot;
    constexpr uint32_t kBindings = gm::native::mtl::kMaxBufferBindings;
    GarnetNativeRenderPipelineState *parent = _pipeline;
    const uint32_t savedVsBufMask = _vsBufMask;
    const uint32_t savedFsBufMask = _fsBufMask;
    std::vector<StageBindSlot> vs(_vsBuffers, _vsBuffers + kBindings);
    std::vector<StageBindSlot> fs(_fsBuffers, _fsBuffers + kBindings);
    NSArray *factors = [self gmSaveTessFactorBinding];
    [_cmdBuf gmRetainInFlight:icb];

    for (NSUInteger i = 0; i < range.length; ++i) {
        const auto *cpu =
            static_cast<const NativeIcbDrawSlot *>([icb gmCpuSlotAtIndex:range.location + i]);
        if (!cpu) continue;
        const NativeIcbDrawSlot slot = *cpu;
        if (slot.kind == 0u || (slot.flags & (gm::native::NATIVE_ICB_SLOT_FLAG_DISABLED |
                                              gm::native::NATIVE_ICB_SLOT_FLAG_INVALID)) != 0u)
            continue;
        GarnetNativeRenderPipelineState *pso = parent;
        if (![icb gmInheritPipelineState]) {
            pso = nil;
            std::lock_guard<std::mutex> lock(_core->renderIcb.mutex);
            if ((slot.flags & gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                slot.pso_id < _core->renderIcb.pipelines.size())
                pso = _core->renderIcb.pipelines[slot.pso_id];
        }
        if (!pso) continue;
        [self setRenderPipelineState:pso];
        if (![icb gmInheritBuffers]) {
            auto bind = [](StageBindSlot *table, const uint64_t *vas, uint32_t mask, uint32_t &outMask) {
                uint32_t active = 0u;
                for (uint32_t b = 0; b < kBindings; ++b) {
                    table[b] = StageBindSlot{};
                    if ((mask & (1u << b)) == 0u || !vas[b]) continue;
                    table[b].baseVA = table[b].effectiveVA = vas[b];
                    table[b].length = gm::native::kNativeIcbBoundBufferLength;
                    active |= (1u << b);
                }
                outMask = active;
            };
            bind(_vsBuffers, slot.vertex_buffer_vas, slot.vertex_bind_mask, _vsBufMask);
            bind(_fsBuffers, slot.fragment_buffer_vas, slot.fragment_bind_mask, _fsBufMask);
            ++_vsBindVer;
            ++_fsBindVer;
        }
        if ((slot.flags & gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER) != 0u)
            [self memoryBarrierWithScope:MTLBarrierScopeBuffers
                             afterStages:MTLRenderStageVertex
                            beforeStages:MTLRenderStageVertex];
        GarnetNativeIcbRecordedDraw *rec = [icb gmRecordedDrawAtIndex:range.location + i];
        const auto prim = static_cast<MTLPrimitiveType>(slot.primitive_type);
        if (slot.kind == static_cast<uint32_t>(NativeIcbDrawKind::Draw)) {
            [self drawPrimitives:prim
                     vertexStart:slot.first_vertex_or_index
                     vertexCount:slot.vertex_or_index_count
                   instanceCount:slot.instance_count
                    baseInstance:slot.base_instance];
        } else if (slot.kind == static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed)) {
            if (!rec || !rec->indexBuffer) {
                [_cmdBuf gmRecordEncodeError:icb_error(
                    5, @"executeCommandsInBuffer: GPU-encoded indexed draw next to patch commands")];
                break;
            }
            [self drawIndexedPrimitives:prim
                             indexCount:slot.vertex_or_index_count
                              indexType:static_cast<MTLIndexType>(slot.index_type)
                            indexBuffer:rec->indexBuffer
                      indexBufferOffset:rec->indexOffset
                          instanceCount:slot.instance_count
                             baseVertex:slot.base_vertex
                           baseInstance:slot.base_instance];
        } else if (slot.kind == kSlotKindPatches && rec) {
            [self setTessellationFactorBuffer:rec->factorBuffer
                                       offset:rec->factorOffset
                               instanceStride:rec->factorStride];
            if (rec->indexBuffer) {
                [self drawIndexedPatches:rec->controlPoints
                              patchStart:rec->patchStart
                              patchCount:rec->patchCount
                        patchIndexBuffer:rec->patchIndexBuffer
                  patchIndexBufferOffset:rec->patchIndexOffset
                 controlPointIndexBuffer:rec->indexBuffer
           controlPointIndexBufferOffset:rec->indexOffset
                           instanceCount:rec->instances
                            baseInstance:rec->baseInstance];
            } else {
                [self drawPatches:rec->controlPoints
                       patchStart:rec->patchStart
                       patchCount:rec->patchCount
                 patchIndexBuffer:rec->patchIndexBuffer
           patchIndexBufferOffset:rec->patchIndexOffset
                    instanceCount:rec->instances
                     baseInstance:rec->baseInstance];
            }
        }
    }

    _pipeline = parent;
    [self gmRefreshPipelineSnapshot];
    std::copy(vs.begin(), vs.end(), _vsBuffers);
    std::copy(fs.begin(), fs.end(), _fsBuffers);
    _vsBufMask = savedVsBufMask;
    _fsBufMask = savedFsBufMask;
    ++_vsBindVer;
    ++_fsBindVer;
    [self gmRestoreTessFactorBinding:factors];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeIndirectRenderCommand (CPU recording)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeIndirectRenderCommand {
    GarnetNativeIndirectCommandBuffer *_icb;
    NSUInteger _index;
}

- (instancetype)initWithCommandBuffer:(GarnetNativeIndirectCommandBuffer *)icb
                                index:(NSUInteger)index {
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (void)gmReject:(NSString *)why {
    [_icb gmRecordDeferredError:icb_error(5, why)];
}

- (nullable NativeIcbDrawSlot *)gmSlot {
    if (_index >= [_icb gmMaxCommandCount]) {
        [self gmReject:@"indirect render command index out of bounds"];
        return nullptr;
    }
    return static_cast<NativeIcbDrawSlot *>([_icb gmCpuSlotAtIndex:_index]);
}

- (void)reset {
    if (NativeIcbDrawSlot *slot = [self gmSlot]) std::memset(slot, 0, sizeof(*slot));
    [_icb gmSetRecordedDraw:nil atIndex:_index];
}

- (BOOL)gmAllows:(uint32_t)commandType {
    if (([_icb gmCommandTypes] & commandType) != 0u) return YES;
    [self gmReject:@"draw type is not in the command buffer's commandTypes"];
    return NO;
}

- (void)setRenderPipelineState:(nullable id)pipelineState {
    NativeIcbDrawSlot *slot = [self gmSlot];
    if (!slot) return;
    GarnetNativeRenderPipelineState *pso =
        [pipelineState isKindOfClass:[GarnetNativeRenderPipelineState class]] ? pipelineState : nil;
    uint32_t id = UINT32_MAX;
    if (pso && pso.device == _icb.device && pso.supportIndirectCommandBuffers &&
        ![_icb gmInheritPipelineState]) {
        id = gm::native::mtl::register_render_icb_pipeline(*[_icb gmCore], pso, nullptr);
    }
    if (id == UINT32_MAX) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [self gmReject:@"render pipeline does not support indirect command buffers, "
                        "or the buffer inherits its pipeline"];
        return;
    }
    slot->pso_id = id;
    slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
}

- (void)gmSetBuffer:(nullable id)buffer
             offset:(NSUInteger)offset
            atIndex:(NSUInteger)index
           fragment:(BOOL)fragment {
    NativeIcbDrawSlot *slot = [self gmSlot];
    if (!slot) return;
    const uint32_t limit =
        fragment ? [_icb gmMaxFragmentBufferBindCount] : [_icb gmMaxVertexBufferBindCount];
    if (index >= limit || [_icb gmInheritBuffers])
        return [self gmReject:@"ICB buffer index exceeds the descriptor limit, or buffers are inherited"];
    uint64_t va = 0ull;
    if (buffer) {
        GarnetNativeBuffer *bound =
            [buffer isKindOfClass:[GarnetNativeBuffer class]] ? buffer : nil;
        if (!bound || bound.device != _icb.device || [bound isAliasable] || offset > bound.length)
            return [self gmReject:@"invalid ICB buffer, device or offset"];
        [bound gmPinManagedBda:gm::native::BdaPinSite::IndirectCommandBuffer];
        va = [bound gmBaseGpuVA] + offset;
    }
    (fragment ? slot->fragment_buffer_vas : slot->vertex_buffer_vas)[index] = va;
    (fragment ? slot->fragment_bind_mask : slot->vertex_bind_mask) |= 1u << index;
}

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetBuffer:buffer offset:offset atIndex:index fragment:NO];
}

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetBuffer:buffer offset:offset atIndex:index fragment:YES];
}

- (void)setVertexBuffer:(nullable id)buffer
                 offset:(NSUInteger)offset
        attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index {
    (void)stride;
    [self gmReject:@"per-command attribute strides are unsupported"];
    [self gmSetBuffer:buffer offset:offset atIndex:index fragment:NO];
}

- (void)drawPrimitives:(MTLPrimitiveType)type
           vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
          baseInstance:(NSUInteger)baseInstance {
    NativeIcbDrawSlot *slot = [self gmSlot];
    if (!slot || ![self gmAllows:gm::native::NATIVE_ICB_CMD_BIT_DRAW]) return;
    if (type > MTLPrimitiveTypeTriangleStrip || start > UINT32_MAX || count > UINT32_MAX ||
        instances > UINT32_MAX || baseInstance > UINT32_MAX)
        return [self gmReject:@"invalid ICB draw arguments"];
    slot->primitive_type = static_cast<uint32_t>(type);
    slot->first_vertex_or_index = static_cast<uint32_t>(start);
    slot->vertex_or_index_count = static_cast<uint32_t>(count);
    slot->instance_count = static_cast<uint32_t>(instances);
    slot->base_instance = static_cast<uint32_t>(baseInstance);
    slot->base_vertex = 0;
    slot->kind = static_cast<uint32_t>(NativeIcbDrawKind::Draw);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)count
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)offset
                instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    NativeIcbDrawSlot *slot = [self gmSlot];
    if (!slot || ![self gmAllows:gm::native::NATIVE_ICB_CMD_BIT_DRAW_INDEXED]) return;
    const NSUInteger elem = indexType == MTLIndexTypeUInt32 ? 4u : 2u;
    GarnetNativeBuffer *indices =
        [indexBuffer isKindOfClass:[GarnetNativeBuffer class]] ? indexBuffer : nil;
    if (type > MTLPrimitiveTypeTriangleStrip || indexType > MTLIndexTypeUInt32 || !indices ||
        indices.device != _icb.device || (offset % elem) != 0u || offset > indices.length ||
        count > (indices.length - offset) / elem || count > UINT32_MAX || instances > UINT32_MAX ||
        baseInstance > UINT32_MAX || baseVertex < INT32_MIN || baseVertex > INT32_MAX) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        return [self gmReject:@"invalid ICB indexed draw arguments"];
    }
    [indices gmPinManagedBda:gm::native::BdaPinSite::IndirectCommandBuffer];
    slot->primitive_type = static_cast<uint32_t>(type);
    slot->index_type = static_cast<uint32_t>(indexType);
    slot->index_buffer_va = [indices gmBaseGpuVA] + offset;
    slot->max_index_count =
        static_cast<uint32_t>(std::min<NSUInteger>((indices.length - offset) / elem, UINT32_MAX));
    slot->first_vertex_or_index = 0u;
    slot->vertex_or_index_count = static_cast<uint32_t>(count);
    slot->instance_count = static_cast<uint32_t>(instances);
    slot->base_vertex = static_cast<int32_t>(baseVertex);
    slot->base_instance = static_cast<uint32_t>(baseInstance);
    slot->kind = static_cast<uint32_t>(NativeIcbDrawKind::DrawIndexed);
    if ([_icb gmHasRecordedPatches]) {
        GarnetNativeIcbRecordedDraw *rec = [[GarnetNativeIcbRecordedDraw alloc] init];
        rec->indexBuffer = indices;
        rec->indexOffset = offset;
        [_icb gmSetRecordedDraw:rec atIndex:_index];
    }
}

- (void)setBarrier {
    if (NativeIcbDrawSlot *slot = [self gmSlot])
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER;
}

- (void)clearBarrier {
    if (NativeIcbDrawSlot *slot = [self gmSlot])
        slot->flags &= ~gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER;
}

/* Command kinds and per-command state the expander does not produce. */
#define GM_UNSUPPORTED(what) \
    { [self gmReject:@"unsupported in native indirect render commands: " what]; }

- (void)gmRecordPatches:(GarnetNativeIcbRecordedDraw *)rec type:(uint32_t)commandType {
    NativeIcbDrawSlot *slot = [self gmSlot];
    if (!slot || ![self gmAllows:commandType]) return;
    [_icb gmSetRecordedDraw:rec atIndex:_index];
    slot->kind = kSlotKindPatches;
}

- (void)drawPatches:(NSUInteger)points patchStart:(NSUInteger)start patchCount:(NSUInteger)count
    patchIndexBuffer:(nullable id)indices patchIndexBufferOffset:(NSUInteger)offset
       instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
    tessellationFactorBuffer:(id)factors tessellationFactorBufferOffset:(NSUInteger)factorOffset
    tessellationFactorBufferInstanceStride:(NSUInteger)stride {
    GarnetNativeIcbRecordedDraw *rec = [[GarnetNativeIcbRecordedDraw alloc] init];
    rec->controlPoints = points;
    rec->patchStart = start;
    rec->patchCount = count;
    rec->patchIndexBuffer = indices;
    rec->patchIndexOffset = offset;
    rec->instances = instances;
    rec->baseInstance = baseInstance;
    rec->factorBuffer = factors;
    rec->factorOffset = factorOffset;
    rec->factorStride = stride;
    [self gmRecordPatches:rec type:gm::native::NATIVE_ICB_CMD_BIT_DRAW_PATCHES];
}

- (void)drawIndexedPatches:(NSUInteger)points patchStart:(NSUInteger)start
                patchCount:(NSUInteger)count patchIndexBuffer:(nullable id)indices
    patchIndexBufferOffset:(NSUInteger)offset controlPointIndexBuffer:(id)controlPoints
    controlPointIndexBufferOffset:(NSUInteger)controlOffset instanceCount:(NSUInteger)instances
              baseInstance:(NSUInteger)baseInstance tessellationFactorBuffer:(id)factors
    tessellationFactorBufferOffset:(NSUInteger)factorOffset
    tessellationFactorBufferInstanceStride:(NSUInteger)stride {
    if (!controlPoints) return [self gmReject:@"drawIndexedPatches needs a control point index buffer"];
    GarnetNativeIcbRecordedDraw *rec = [[GarnetNativeIcbRecordedDraw alloc] init];
    rec->controlPoints = points;
    rec->patchStart = start;
    rec->patchCount = count;
    rec->patchIndexBuffer = indices;
    rec->patchIndexOffset = offset;
    rec->indexBuffer = controlPoints;
    rec->indexOffset = controlOffset;
    rec->instances = instances;
    rec->baseInstance = baseInstance;
    rec->factorBuffer = factors;
    rec->factorOffset = factorOffset;
    rec->factorStride = stride;
    [self gmRecordPatches:rec type:gm::native::NATIVE_ICB_CMD_BIT_DRAW_INDEXED_PATCHES];
}
- (void)drawMeshThreadgroups:(MTLSize)grid
    threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh
    GM_UNSUPPORTED("mesh draws")
- (void)drawMeshThreads:(MTLSize)grid
    threadsPerObjectThreadgroup:(MTLSize)object threadsPerMeshThreadgroup:(MTLSize)mesh
    GM_UNSUPPORTED("mesh draws")
- (void)setObjectBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
    GM_UNSUPPORTED("object buffers")
- (void)setMeshBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
    GM_UNSUPPORTED("mesh buffers")
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
    GM_UNSUPPORTED("object threadgroup memory")
- (void)setCullMode:(MTLCullMode)mode GM_UNSUPPORTED("per-command cull mode")
- (void)setFrontFacingWinding:(MTLWinding)winding GM_UNSUPPORTED("per-command winding")
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode GM_UNSUPPORTED("per-command fill mode")
- (void)setDepthClipMode:(MTLDepthClipMode)mode GM_UNSUPPORTED("per-command depth clip mode")
- (void)setDepthStencilState:(nullable id)state GM_UNSUPPORTED("per-command depth stencil state")
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp
    GM_UNSUPPORTED("per-command depth bias")
#undef GM_UNSUPPORTED

@end
