/*
 * garnet_compute_blit_encoder.m - Production RDNA4ComputeEncoder (real ABI v4
 * _v4Plan binding, non-uniform dispatchThreads region splitting, specialized
 * rdna4V4PipelineForLocal: dispatch, WMMA Conv2D & gm_wmma_dispatch_hook fast
 * paths, RT triangle trace dispatch, O(1) buffer-only residency fast path, Private
 * indirect dispatch, serial dispatch barriers, counter sampling, ICB execute)
 * and RDNA4BlitEncoder (full buffer/texture copies with blit options & multi-slice/mip,
 * mipmap generation chain, real VRAM->GTT synchronizeResource:, counter sampling &
 * GPU resolveCounters:, and fail-closed read-only NoCopy destination rejection).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_mlx_wmma.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_mps_wmma_spv.h"
#include "pm4/gm_pm4_blit.h"
#include "core/gm_dispatch_split.h"
#include "garnet_indirect_fold_spv.h"
#include <string.h>

#ifndef GARNET_PM4_BLIT_CB_CAT_DECL
#define GARNET_PM4_BLIT_CB_CAT_DECL 1
@interface RDNA4CommandBuffer (GarnetPM4BlitCrossTU)
- (gm_pm4_status_t)rdna4NotePM4BlitEnter:(gm_pm4_blit_encoder_t *)enc;
- (void)rdna4NotePM4BlitWrite;
- (gm_pm4_status_t)rdna4LeavePM4Blit:(gm_pm4_blit_encoder_t *)enc;
- (void)rdna4FlushPM4BlitPostBarrierIfNeeded;
@end
#endif

#ifndef GARNET_SEG_DIRTY_COMPUTE
#define GARNET_SEG_DIRTY_COMPUTE    (1u << 0)
#endif

@interface RDNA4CommandBuffer (GarnetComputeBlitCrossTU)
- (uint64_t)rdna4LogBufferAddress;
@end

@interface RDNA4Texture (GarnetLinearCheck)
- (BOOL)rdna4BufLinear;
@end

@protocol GarnetComputeICBExecInternal <NSObject>
- (BOOL)rdna4IsComputeICB;
- (BOOL)rdna4UseGPUExecution;
- (NSUInteger)rdna4ExecuteComputeOnEncoder:(id)encoderObj range:(NSRange)range reason:(NSString **)reason;
- (void)rdna4ExecuteComputeGPUOnEncoder:(id)encoder
                            directRange:(NSRange)range
                         indirectBuffer:(id)indirectBuf
                         indirectOffset:(NSUInteger)indirectOff
                            useIndirect:(BOOL)useIndirect;
@end

static inline uint64_t gm_cb_log_buffer_addr(RDNA4CommandBuffer *cb) {
    if (cb && [cb respondsToSelector:@selector(rdna4LogBufferAddress)]) {
        return [cb rdna4LogBufferAddress];
    }
    return 0ull;
}

static inline void gm_cb_attach_shadow_tex_wait(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                                VkPipelineStageFlags stage) {
    if (!cb || !t) return;
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (root && root->_shadowWaitSem != VK_NULL_HANDLE && root->_shadowWaitVal != 0ull) {
        [cb rdna4Retain:root];
        [cb rdna4AddExternalTimelineWait:root->_shadowWaitSem
                                   value:root->_shadowWaitVal
                                   stage:stage];
    }
}

static inline BOOL gm_tex_is_buf_linear(RDNA4Texture *t) {
    return (t && [t respondsToSelector:@selector(rdna4BufLinear)] && [t rdna4BufLinear]) ? YES : NO;
}

static inline BOOL gm_tex_incompatible_with_async_compute(RDNA4Texture *t) {
    if (!t) return NO;
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root) return NO;
    if (root->_ios != NULL || root->_vsOwned || root->_iosLinear || root->_memoryless)
        return YES;
    const int inAtt = garnet_radv_v021_tex_has_gfx_attachment_hazard(
        RDNA4R.unifiedLayouts ? 1 : 0, (uint32_t)root->_layout,
        [root rdna4LastWriterWasGfxAttachment] ? 1 : 0);
    return !garnet_async_compute_texture_ok(
        [root rdna4IsIOS] ? 1 : 0,
        [root rdna4IsDS] ? 1 : 0,
        inAtt) ? YES : NO;
}

static inline BOOL gm_enc_fallback_to_gfx_if_compute(RDNA4CommandBuffer *cb, VkCommandBuffer *vkCmdOut) {
    if (!cb || !vkCmdOut) return NO;
    if (![cb rdna4CurrentSegmentIsCompute]) return (*vkCmdOut != VK_NULL_HANDLE);
    [cb rdna4EnsureGfxSegment];
    if (![cb rdna4EnsureRecording]) return NO;
    *vkCmdOut = [cb vk];
    return (*vkCmdOut != VK_NULL_HANDLE);
}

static inline BOOL gm_counter_index_ok(RDNA4CounterSampleBuffer *csb, NSUInteger idx) {
    return (idx == MTLCounterDontSample || idx < (NSUInteger)csb->_state.sample_count) ? YES : NO;
}

static inline NSNumber *gm_comp_own_key(uint32_t kind, BOOL fragment, NSUInteger index) {
    return @(((uint64_t)kind << 24) | ((uint64_t)(fragment ? 1u : 0u) << 16) | (uint64_t)(index & 0xFFFFu));
}

static void gm_compute_fill_buf_residuals(const rdna4x_v4_bind_plan_t *plan,
                                          const gm_stage_slots_t *slots,
                                          uint32_t outRes[31]) {
    memset(outRes, 0, 31u * sizeof(uint32_t));
    if (!plan || !slots) return;
    const uint64_t minUboAlign  = RDNA4R.lim.minUniformBufferOffsetAlignment ?: 16ull;
    const uint64_t minSsboAlign = RDNA4R.lim.minStorageBufferOffsetAlignment ?: 16ull;
    const uint64_t maxUboRange  = RDNA4R.lim.maxUniformBufferRange ?: 0ull;
    const uint64_t maxSsboRange = RDNA4R.lim.maxStorageBufferRange ?: 0ull;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        if (b->slot_stage != RDNA4X_V4_STAGE_KERNEL || b->slot_index >= 31u) continue;
        if (b->vk_type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER &&
            b->vk_type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) continue;
        uint32_t residual = 0u;
        if (((slots->buf_mask >> b->slot_index) & 1u) && slots->bufs[b->slot_index].gpu_va != 0ull) {
            const uint64_t align = (b->vk_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? minUboAlign : minSsboAlign;
            const uint64_t maxR  = (b->vk_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) ? maxUboRange : maxSsboRange;
            gm_storage_buf_rebase_t reb;
            if (gm_storage_buf_rebase(slots->bufs[b->slot_index].vk_offset,
                                      slots->bufs[b->slot_index].offset,
                                      slots->bufs[b->slot_index].length,
                                      align, maxR, &reb) && !reb.use_null_page) {
                residual = reb.bias_bytes;
            }
        }
        outRes[b->slot_index] = residual;
    }
}

/* Ragged dispatchThreads: lowering is handled natively by metal2vulkan-runtime
 * (gm2vrt_plan_compute_threads: single-dispatch partial-TG / grid_tile lowering).
 * Legacy 8-region grid decomposition is retired. */

/* ---- Native GFX12 WMMA Conv2D pipeline cache (fail-closed, opt-in via GARNET_MPS_WMMA) ---- */
typedef struct {
    pthread_mutex_t mu;
    VkDevice dev;
    VkShaderModule sm;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipes[2][3][GARNET_MPS_EPI_COUNT];
    BOOL failed;
} GMConvWmmaCache;

static GMConvWmmaCache g_convWmma = { .mu = PTHREAD_MUTEX_INITIALIZER };

static VkPipeline gm_conv_wmma_pipeline(uint32_t splitBf16, uint32_t convPath,
                                        uint32_t epilogue, VkPipelineLayout *layoutOut) {
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || splitBf16 >= 2u || convPath >= 3u || epilogue >= GARNET_MPS_EPI_COUNT)
        return VK_NULL_HANDLE;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_shader_module || !vk->create_descriptor_set_layout ||
        !vk->create_pipeline_layout || !vk->create_compute_pipelines)
        return VK_NULL_HANDLE;

    pthread_mutex_lock(&g_convWmma.mu);
    if (g_convWmma.dev != RDNA4R.dev) {
        memset(g_convWmma.pipes, 0, sizeof(g_convWmma.pipes));
        g_convWmma.sm = VK_NULL_HANDLE;
        g_convWmma.dsl = VK_NULL_HANDLE;
        g_convWmma.pl = VK_NULL_HANDLE;
        g_convWmma.dev = VK_NULL_HANDLE;
        g_convWmma.failed = NO;
    }
    if (!g_convWmma.failed && g_convWmma.pl == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(garnet_mps_conv2d_wmma_spv),
            .pCode = garnet_mps_conv2d_wmma_spv,
        };
        VkDescriptorSetLayoutBinding bnds[5];
        for (uint32_t i = 0u; i < 5u; ++i) {
            bnds[i] = (VkDescriptorSetLayoutBinding){
                .binding = i,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1u,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            };
        }
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = 5u,
            .pBindings = bnds,
        };
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0u,
            .size = (uint32_t)sizeof(garnet_mps_wmma_push_t),
        };
        if (vk->create_shader_module(RDNA4R.dev, &smci, NULL, &g_convWmma.sm) == VK_SUCCESS &&
            vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &g_convWmma.dsl) == VK_SUCCESS) {
            VkPipelineLayoutCreateInfo lci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1u,
                .pSetLayouts = &g_convWmma.dsl,
                .pushConstantRangeCount = 1u,
                .pPushConstantRanges = &pcr,
            };
            if (vk->create_pipeline_layout(RDNA4R.dev, &lci, NULL, &g_convWmma.pl) == VK_SUCCESS) {
                g_convWmma.dev = RDNA4R.dev;
            } else {
                g_convWmma.failed = YES;
            }
        } else {
            g_convWmma.failed = YES;
        }
    }

    VkPipeline pipe = VK_NULL_HANDLE;
    if (!g_convWmma.failed && g_convWmma.pl != VK_NULL_HANDLE) {
        pipe = g_convWmma.pipes[splitBf16][convPath][epilogue];
        if (pipe == VK_NULL_HANDLE) {
            const uint32_t vals[3] = { splitBf16, convPath, epilogue };
            const VkSpecializationMapEntry ents[3] = {
                { 0u, 0u, 4u }, { 1u, 4u, 4u }, { 2u, 8u, 4u },
            };
            const VkSpecializationInfo si = { 3u, ents, sizeof(vals), vals };
            VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                .requiredSubgroupSize = 32u,
            };
            VkComputePipelineCreateInfo ci = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = &sgCi,
                    .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = g_convWmma.sm,
                    .pName = "main",
                    .pSpecializationInfo = &si,
                },
                .layout = g_convWmma.pl,
            };
            if (vk->create_compute_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &ci, NULL, &pipe) == VK_SUCCESS) {
                g_convWmma.pipes[splitBf16][convPath][epilogue] = pipe;
            } else {
                pipe = VK_NULL_HANDLE;
            }
        }
        if (layoutOut) *layoutOut = g_convWmma.pl;
    }
    pthread_mutex_unlock(&g_convWmma.mu);
    return pipe;
}

static inline BOOL gm_bufs_may_alias(RDNA4Buffer *a, RDNA4Buffer *b) {
    if (!a || !b) return NO;
    if (a == b) return YES;
    if (a->_hpHeap == nil || a->_hpHeap != b->_hpHeap) return NO;
    const uint64_t a0 = (uint64_t)a->_hpOff;
    const uint64_t b0 = (uint64_t)b->_hpOff;
    const uint64_t al = (uint64_t)a->_len;
    const uint64_t bl = (uint64_t)b->_len;
    if (al == 0ull || bl == 0ull || a0 > UINT64_MAX - al || b0 > UINT64_MAX - bl) return YES;
    return !(a0 + al <= b0 || b0 + bl <= a0) ? YES : NO;
}

static BOOL gm_try_mps_conv_wmma(const garnet_mps_wmma_kernel_info_t *kinfo,
                                 const RDNA4StageState *st, id dev,
                                 VkCommandBuffer cmd, const uint32_t grid[3], BOOL exact) {
    if (!kinfo || !kinfo->eligible || exact || !st || cmd == VK_NULL_HANDLE) return NO;
    const gm_wmma_policy_t *pol = &RDNA4R.pipeMgr.wmma_policy;
    const garnet_mps_wmma_mode_t mode = pol->conv_fp32_mode;
    if (!pol->enabled || pol->is_ws || mode == GARNET_MPS_WMMA_OFF) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.feats.cooperative_matrix ||
        !RDNA4R.pushDescExt || RDNA4R.maxPushDesc < 5u ||
        !RDNA4R.coreDev.vk.cmd_push_descriptor_set ||
        !RDNA4R.coreDev.vk.cmd_push_constants || !RDNA4R.coreDev.vk.cmd_bind_pipeline ||
        !RDNA4R.coreDev.vk.cmd_dispatch)
        return NO;

    const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
    if (!garnet_mps_wmma_device_caps_ok(mcaps, RDNA4R.subgroupSizeControl ? 1 : 0,
                                        RDNA4R.computeFullSubgroups ? 1 : 0,
                                        RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
                                        RDNA4R.shaderFloat16 ? 1 : 0,
                                        RDNA4R.lim.maxComputeWorkGroupInvocations))
        return NO;

    if (!((st->bufMask >> 26u) & 1u) || !st->buf[26].b) return NO;
    if (st->buf[26].b->_hasManaged && st->buf[26].b->_managed.vram_dirty_for_host) return NO;
    const uint8_t *p26 = (const uint8_t *)[st->buf[26].b contents];
    if (!p26 || st->buf[26].off > st->buf[26].len || st->buf[26].len - st->buf[26].off < 176ull) return NO;

    const uint8_t *p23 = NULL;
    size_t len23 = 0u;
    if (kinfo->has_buf23) {
        if (!((st->bufMask >> 23u) & 1u) || !st->buf[23].b) return NO;
        if (st->buf[23].b->_hasManaged && st->buf[23].b->_managed.vram_dirty_for_host) return NO;
        p23 = (const uint8_t *)[st->buf[23].b contents];
        if (!p23 || st->buf[23].off > st->buf[23].len || st->buf[23].len - st->buf[23].off < kinfo->buf23_min_bytes)
            return NO;
        p23 += st->buf[23].off;
        len23 = (size_t)(st->buf[23].len - st->buf[23].off);
    }

    int sIdx = kinfo->src_slot, wIdx = kinfo->wt_slot, oIdx = kinfo->out_slot;
    int bIdx = kinfo->bias_slot, rIdx = kinfo->res_slot;
    if (sIdx < 0 || sIdx >= 31 || !((st->bufMask >> sIdx) & 1u) || !st->buf[sIdx].b || st->buf[sIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (wIdx < 0 || wIdx >= 31 || !((st->bufMask >> wIdx) & 1u) || !st->buf[wIdx].b || st->buf[wIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (oIdx < 0 || oIdx >= 31 || !((st->bufMask >> oIdx) & 1u) || !st->buf[oIdx].b || st->buf[oIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (st->buf[oIdx].b->_hostReadOnly) return NO;
    if (gm_bufs_may_alias(st->buf[oIdx].b, st->buf[sIdx].b) ||
        gm_bufs_may_alias(st->buf[oIdx].b, st->buf[wIdx].b)) return NO;
    if (bIdx >= 0) {
        if (bIdx >= 31 || !((st->bufMask >> bIdx) & 1u) || !st->buf[bIdx].b || st->buf[bIdx].vkBuf == VK_NULL_HANDLE) return NO;
        if (gm_bufs_may_alias(st->buf[oIdx].b, st->buf[bIdx].b)) return NO;
    }
    if (rIdx >= 0) {
        if (rIdx >= 31 || !((st->bufMask >> rIdx) & 1u) || !st->buf[rIdx].b || st->buf[rIdx].vkBuf == VK_NULL_HANDLE) return NO;
        if (st->buf[rIdx].b != st->buf[oIdx].b && gm_bufs_may_alias(st->buf[oIdx].b, st->buf[rIdx].b)) return NO;
    }

    uint32_t align = (uint32_t)(RDNA4R.lim.minStorageBufferOffsetAlignment > 4u
        ? RDNA4R.lim.minStorageBufferOffsetAlignment : 16u);
    if ((align & (align - 1u)) != 0u) return NO;
    const uint64_t srcVkOff  = (uint64_t)[st->buf[sIdx].b rdna4VkOffset];
    const uint64_t wtVkOff   = (uint64_t)[st->buf[wIdx].b rdna4VkOffset];
    const uint64_t outVkOff  = (uint64_t)[st->buf[oIdx].b rdna4VkOffset];
    const uint64_t biasVkOff = bIdx >= 0 ? (uint64_t)[st->buf[bIdx].b rdna4VkOffset] : 0ull;
    const uint64_t resVkOff  = rIdx >= 0 ? (uint64_t)[st->buf[rIdx].b rdna4VkOffset] : 0ull;
    if (((srcVkOff | wtVkOff | outVkOff | biasVkOff | resVkOff) & ((uint64_t)align - 1ull)) != 0ull)
        return NO;
    garnet_mps_wmma_dispatch_in_t din = {
        .buf26 = p26 + st->buf[26].off,
        .buf26_len = (size_t)(st->buf[26].len - st->buf[26].off),
        .buf23 = p23, .buf23_len = len23,
        .orig_grid_y = grid[1], .orig_grid_z = grid[2],
        .src_off = st->buf[sIdx].off, .src_len = st->buf[sIdx].len,
        .wt_off = st->buf[wIdx].off, .wt_len = st->buf[wIdx].len,
        .out_off = st->buf[oIdx].off, .out_len = st->buf[oIdx].len,
        .bias_off = bIdx >= 0 ? st->buf[bIdx].off : 0ull, .bias_len = bIdx >= 0 ? st->buf[bIdx].len : 0ull,
        .res_off = rIdx >= 0 ? st->buf[rIdx].off : 0ull, .res_len = rIdx >= 0 ? st->buf[rIdx].len : 0ull,
        .src_id = (uintptr_t)(__bridge void *)st->buf[sIdx].b,
        .wt_id = (uintptr_t)(__bridge void *)st->buf[wIdx].b,
        .out_id = (uintptr_t)(__bridge void *)st->buf[oIdx].b,
        .bias_id = bIdx >= 0 ? (uintptr_t)(__bridge void *)st->buf[bIdx].b : 0u,
        .res_id = rIdx >= 0 ? (uintptr_t)(__bridge void *)st->buf[rIdx].b : 0u,
        .min_ssbo_align = align,
    };
    garnet_mps_wmma_dispatch_out_t dout;
    if (!garnet_mps_wmma_prepare_dispatch(kinfo, mode, &din, &dout)) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    RDNA4Buffer *zeroBuf = rdna4_dummy_buffer(dev);
    if ((!zeroBuf || [zeroBuf vkBuffer] == VK_NULL_HANDLE) && (bIdx < 0 || rIdx < 0)) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = gm_conv_wmma_pipeline(dout.spec_split_bf16, dout.spec_conv_path, dout.spec_epilogue, &pl);
    if (pipe == VK_NULL_HANDLE || pl == VK_NULL_HANDLE) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    VkDescriptorBufferInfo dbi[5] = {
        { st->buf[sIdx].vkBuf, srcVkOff + dout.src_desc_off, st->buf[sIdx].len - dout.src_desc_off },
        { st->buf[wIdx].vkBuf, wtVkOff + dout.wt_desc_off, st->buf[wIdx].len - dout.wt_desc_off },
        { st->buf[oIdx].vkBuf, outVkOff + dout.out_desc_off, st->buf[oIdx].len - dout.out_desc_off },
        { bIdx >= 0 ? st->buf[bIdx].vkBuf : [zeroBuf vkBuffer],
          bIdx >= 0 ? (biasVkOff + dout.bias_desc_off) : [zeroBuf rdna4VkOffset],
          bIdx >= 0 ? (st->buf[bIdx].len - dout.bias_desc_off) : (VkDeviceSize)zeroBuf->_len },
        { rIdx >= 0 ? st->buf[rIdx].vkBuf : [zeroBuf vkBuffer],
          rIdx >= 0 ? (resVkOff + dout.res_desc_off) : [zeroBuf rdna4VkOffset],
          rIdx >= 0 ? (st->buf[rIdx].len - dout.res_desc_off) : (VkDeviceSize)zeroBuf->_len },
    };
    VkWriteDescriptorSet writes[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = i,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi[i],
        };
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    vk->cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vk->cmd_push_descriptor_set(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 5u, writes);
    vk->cmd_push_constants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(dout.pc), &dout.pc);
    vk->cmd_dispatch(cmd, dout.grid_x, dout.grid_y, dout.grid_z);
    RDNA4R.pipeMgr.wmma_dispatches++;
    return YES;
}

@implementation RDNA4ComputeEncoder {
    RDNA4RTStageSlots _rt;
    NSMutableDictionary<NSNumber *, id> *_ownedRes;
    BOOL _resSnapDirty;
    RDNA4CounterSampleBuffer *_csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    NSUInteger _csbEndIdx[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    uint32_t _nCsbEnd;
    VkPipelineLayout _boundSet0Layout;
    VkDescriptorSetLayout _boundSet0Dsl;
    const rdna4x_v4_bind_plan_t *_boundSet0Plan;
    /* The last written Set-0 slice; reusable until a binding changes (_set0Dirty). */
    const rdna4x_v4_bind_plan_t *_set0SlicePlan;
    const rdna4x_v4_bind_plan_t *_set0AltPlan; /* another plan known to accept that slice */
    VkDescriptorSetLayout _set0SliceDsl, _set0AltDsl;
    VkDeviceSize _set0SliceOffset;
    uint32_t _set0SliceBuf;
    uint32_t _cachedBufResidual[31];
    uint8_t _lastPushBytes[RDNA4X_V4_MAX_PUSH_BYTES];
    uint32_t _lastPushOff;
    uint32_t _lastPushSize;
    VkPipelineLayout _lastPushLayout;
    BOOL _lastPushValid;
    uint64_t _zeroAddr;
    /* Native PM4 per-encoder steady-state caches (reused when bindings/payload unchanged
     * so COMPUTE_USER_DATA dirty-state elision hits and avoids per-dispatch ring churn). */
    BOOL _pm4ExportCacheValid;
    RDNA4ComputePipelineState *_pm4ExportPso;
    uint32_t _pm4ExportLocal[3];
    uint32_t _pm4ExportTgCount;
    uint32_t _pm4ExportTgLen[32];
    radv_darwin_compute_pm4_v1 _pm4ExportInfo;
    BOOL _pm4Set0CacheValid;
    VkDescriptorSetLayout _pm4Set0Dsl;
    const rdna4x_v4_bind_plan_t *_pm4Set0Plan;
    uint64_t _pm4Set0Va;
    uint32_t _pm4Set0Residual[31];
    BOOL _pm4IndDescCacheValid;
    uint32_t _pm4IndDescMask;
    uint64_t _pm4IndDescSet0Va;
    uint64_t _pm4IndDescVa;
    BOOL _pm4PcCacheValid;
    uint32_t _pm4PcSize;
    uint64_t _pm4PcVa;
    uint8_t _pm4PcBytes[RDNA4X_V4_MAX_PUSH_BYTES];
    BOOL _pm4GridCacheValid;
    uint32_t _pm4GridVal[3];
    uint64_t _pm4GridVa;
    BOOL _pm4NeedsIndirectWb;
}

+ (void)load {
    const char *n[] = { "MTLComputeCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4ComputeEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    return [self initWithCommandBuffer:cb dispatchType:MTLDispatchTypeSerial];
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb dispatchType:(MTLDispatchType)dispatchType {
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _dispatchType = dispatchType;
    _set0Dirty = YES;
    _resSnapDirty = YES;
    _pendingSerialBarrier = NO;
    gm_draw_dirty_init(&_dd);
    if (cb && [cb rdna4EnsureRecording]) _vkCmd = [cb vk];
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLComputePassDescriptor *)d {
    MTLDispatchType dt = (d && [d respondsToSelector:@selector(dispatchType)]) ? d.dispatchType : MTLDispatchTypeSerial;
    self = [self initWithCommandBuffer:cb dispatchType:dt];
    if (!self || !d) return self;
    if ([d respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLComputePassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLComputePassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = [att.sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class]
                ? (RDNA4CounterSampleBuffer *)att.sampleBuffer : nil;
            if (!csb || csb->_dev != _dev ||
                !gm_counter_index_ok(csb, att.startOfEncoderSampleIndex) ||
                !gm_counter_index_ok(csb, att.endOfEncoderSampleIndex)) {
                RDNA4LOG_WARN("compute pass: sampleBufferAttachments[%lu] invalid; refused", (unsigned long)k);
                _ended = YES;
                [super endEncoding];
                return nil;
            }
        }
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLComputePassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = (RDNA4CounterSampleBuffer *)att.sampleBuffer;
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample && _vkCmd != VK_NULL_HANDLE) {
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:att.startOfEncoderSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                            who:"compute-pass-start"];
            }
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample && _nCsbEnd < RDNA4CNT_MAX_PASS_ATTACHMENTS) {
                _csbEnd[_nCsbEnd] = csb;
                _csbEndIdx[_nCsbEnd] = att.endOfEncoderSampleIndex;
                _nCsbEnd++;
            }
        }
    }
    return self;
}

- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index {
    NSNumber *key = gm_comp_own_key(kind, fragment, index);
    if (object) {
        if (!_ownedRes) _ownedRes = [NSMutableDictionary dictionary];
        _ownedRes[key] = object;
        [_cb rdna4RetainEncoded:object];
    } else if (_ownedRes) {
        [_ownedRes removeObjectForKey:key];
    }
    _resSnapDirty = YES;
}

- (void)rdna4SnapshotResources {
    if (!_cb || !_resSnapDirty) return;
    if (_pso) [_cb rdna4RetainEncoded:_pso];
    for (uint32_t i = 0u; i < 31u; ++i) {
        if (_st.buf[i].b) [_cb rdna4RetainEncoded:_st.buf[i].b];
        if (_rt.as[i]) [_cb rdna4RetainEncoded:_rt.as[i]];
        if (_rt.ift[i]) [_cb rdna4RetainEncoded:_rt.ift[i]];
    }
    for (uint32_t i = 0u; i < GM_STAGE_MAX_TEXS && i < 128u; ++i) {
        if (_st.tex[i]) [_cb rdna4RetainEncoded:_st.tex[i]];
    }
    for (uint32_t i = 0u; i < GM_STAGE_MAX_SAMPS && i < 16u; ++i) {
        if (_st.smp[i]) [_cb rdna4RetainEncoded:_st.smp[i]];
    }
    if (_ownedRes) {
        for (id obj in [_ownedRes allValues]) {
            [_cb rdna4RetainEncoded:obj];
        }
    }
    _resSnapDirty = NO;
}

- (void)rdna4ResetComputeCache {
    _set0Dirty = YES;
    [self rdna4ResetComputeBinds];
}

/* Everything must be bound again, but the bindings themselves are unchanged. */
- (void)rdna4ResetComputeBinds GM_OBJC_DIRECT {
    _boundPipe = VK_NULL_HANDLE;
    _boundSet0Layout = VK_NULL_HANDLE;
    _boundSet0Dsl = VK_NULL_HANDLE;
    _boundSet0Plan = NULL;
    _lastPushValid = NO;
    _resSnapDirty = YES;
    _pm4ExportCacheValid = NO;
    _pm4ExportPso = nil;
    _pm4Set0CacheValid = NO;
    _pm4IndDescCacheValid = NO;
    _pm4PcCacheValid = NO;
    _pm4GridCacheValid = NO;
    gm_draw_dirty_on_subcb_rollover(&_dd);
}

- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args {
    if (!args) return;
    for (uint32_t i = 0; i < args->buffers && i < GM_STAGE_MAX_BUFS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &bnd)) continue;
        if (bnd.value != 0ull &&
            (bnd.kind == RDNA4MTL4_ADDRESS || bnd.kind == RDNA4MTL4_ADDRESS_STRIDED || bnd.kind == RDNA4MTL4_BUFFER_RESOURCE)) {
            VkDeviceSize off = 0u;
            RDNA4Buffer *resolved = rdna4_mtl4_lookup_buffer(_dev, bnd.value, 1ull, &off);
            if (resolved) {
                if (bnd.kind == RDNA4MTL4_ADDRESS_STRIDED) {
                    [self setBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off
                    attributeStride:(NSUInteger)bnd.stride atIndex:i];
                } else {
                    if (i < 31u) _bufStrides[i] = 0u;
                    [self setBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off atIndex:i];
                }
            } else {
                [self setBuffer:nil offset:0 atIndex:i];
                if (i < 31u) _bufStrides[i] = (bnd.kind == RDNA4MTL4_ADDRESS_STRIDED) ? (uint32_t)bnd.stride : 0u;
                _slots.bufs[i].gpu_va = bnd.value;
                _slots.bufs[i].offset = 0ull;
                _slots.buf_mask |= (1u << i);
                _set0Dirty = YES;
            }
        } else {
            if (i < 31u) _bufStrides[i] = 0u;
            [self setBuffer:nil offset:0 atIndex:i];
        }
    }
    for (uint32_t i = 0; i < args->textures && i < GM_STAGE_MAX_TEXS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &bnd)) continue;
        RDNA4Texture *t = (bnd.kind == RDNA4MTL4_TEXTURE && bnd.value != 0ull)
            ? rdna4_v4_lookup_texture(bnd.value, _dev) : nil;
        [self setTexture:(id<MTLTexture>)t atIndex:i];
    }
    for (uint32_t i = 0; i < args->samplers && i < GM_STAGE_MAX_SAMPS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (!rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &bnd)) continue;
        RDNA4SamplerState *s = (bnd.kind == RDNA4MTL4_SAMPLER && bnd.value != 0ull)
            ? rdna4_v4_lookup_sampler(bnd.value, _dev) : nil;
        [self setSamplerState:(id<MTLSamplerState>)s atIndex:i];
    }
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (MTLDispatchType)dispatchType { return _dispatchType; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pso {
    RDNA4ComputePipelineState *next = [pso isKindOfClass:RDNA4ComputePipelineState.class]
                                    ? (RDNA4ComputePipelineState *)pso : nil;
    if (next != _pso) {
        _set0Dirty = YES;
        _boundPipe = VK_NULL_HANDLE;
        _boundSet0Layout = VK_NULL_HANDLE;
        _boundSet0Dsl = VK_NULL_HANDLE;
        _boundSet0Plan = NULL;
        _lastPushValid = NO;
        VkPipelineLayout nextLayout = next ? ([next layout] ?: [next vkLayout]) : VK_NULL_HANDLE;
        gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, nextLayout);
    }
    _pso = next;
    if (_pso) [_cb rdna4Retain:_pso];
    _resSnapDirty = YES;
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx >= 31u) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute setBuffer: index %lu out of range (max 30)", (unsigned long)idx]];
        return;
    }
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b && !b->_isRingChunk) {
        /* If an earlier dispatch in this encoder wrote a non-linear buffer-backed 2D texture backed by b,
         * flush image -> parentBuf before b is read/written directly as a compute buffer. */
        if (_bufTexDirty.count && _vkCmd != VK_NULL_HANDLE) {
            NSMutableArray *flushed = nil;
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf == b && bt->_gpuDirty && !gm_tex_is_buf_linear(bt)) {
                    if (_dispatchedAny && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier pre = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &pre, 0u, NULL, 0u, NULL);
                    }
                    (void)rdna4_ios_writeback_for_queue(_vkCmd, bt, YES, [_cb rdna4CurrentSegmentIsCompute]);
                    if (!flushed) flushed = [NSMutableArray array];
                    [flushed addObject:bt];
                }
            }
            if (flushed) [_bufTexDirty removeObjectsInArray:flushed];
        }
        if (b != _st.buf[idx].b) [_cb rdna4Retain:b];
        if (!b->_hasManaged) {
            [b rdna4NotePreEncodeWrite:YES optimalTex:NO];
        }
        /* Defer Managed pre-encode write/read evaluation and rdna4TouchManaged: until
         * rdna4RecordComputeGrid: before descriptor/VA baking so first-dispatch promotion
         * is not blocked by in_encode_segment/encode_refs and read-only slots stay clean. */
    }
    if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        _rt.as[idx] = nil;
        _rt.ift[idx] = nil;
        _rt.iftMask &= ~(1u << idx);
    }
    rdna4_stage_set_buf(&_slots, (uint32_t)idx, b, (uint64_t)off);
    if (idx < 31u) {
        if (b) {
            _st.buf[idx].b = b;
            _st.buf[idx].buf = [b vkBuffer];
            _st.buf[idx].vkBuf = [b vkBuffer];
            _st.buf[idx].off = (uint64_t)off;
            _st.buf[idx].len = (uint64_t)b->_len;
            _st.buf[idx].va = [b rdna4InternalGpuAddress];
            _st.buf[idx].gen = [b rdna4BackingGen];
            _st.buf[idx].ro = b->_hostReadOnly;
            _st.bufMask |= (1u << idx);
            if (b->_hostReadOnly) _st.roBufMask |= (1u << idx);
            else _st.roBufMask &= ~(1u << idx);
        } else {
            memset(&_st.buf[idx], 0, sizeof(_st.buf[idx]));
            _st.bufMask &= ~(1u << idx);
            _st.roBufMask &= ~(1u << idx);
        }
    }
    _set0Dirty = YES;
    _resSnapDirty = YES;
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) {
        _bufStrides[idx] = (uint32_t)stride;
        _lastPushValid = NO;
    }
    [self setBuffer:buf offset:off atIndex:idx];
}

- (void)setBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs
  attributeStrides:(const NSUInteger *)strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        NSUInteger slot = range.location + i;
        if (strides && slot < 31u) {
            _bufStrides[slot] = (uint32_t)strides[i];
            _lastPushValid = NO;
        }
        [self setBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:slot];
    }
}

- (void)setBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < GM_STAGE_MAX_BUFS) {
        if (_slots.bufs[idx].offset != (uint64_t)off) {
            _slots.bufs[idx].offset = (uint64_t)off;
            _st.buf[idx].off = (uint64_t)off;
            _set0Dirty = YES;
        }
    }
}

- (void)setBufferOffset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) {
        _bufStrides[idx] = (uint32_t)stride;
        _lastPushValid = NO;
    }
    [self setBufferOffset:off atIndex:idx];
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    if (idx >= 31u) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute setBytes: index %lu out of range (max 30)", (unsigned long)idx]];
        return;
    }
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setBuffer:(id<MTLBuffer>)b offset:off atIndex:idx];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) {
        _bufStrides[idx] = (uint32_t)stride;
        _lastPushValid = NO;
    }
    [self setBytes:bytes length:len atIndex:idx];
}

- (BOOL)rdna4EnsureGfxForCompute GM_OBJC_DIRECT {
    if (!_cb || ![_cb rdna4CurrentSegmentIsCompute]) return (_vkCmd != VK_NULL_HANDLE);
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
    }
    [_cb rdna4EnsureGfxSegment];
    if (![_cb rdna4EnsureRecording]) return NO;
    _vkCmd = [_cb vk];
    [self rdna4ResetComputeCache];
    return (_vkCmd != VK_NULL_HANDLE);
}

- (void)setTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_TEXS) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute setTexture: index %lu out of range (max %u)",
                        (unsigned long)idx, (unsigned)(GM_STAGE_MAX_TEXS - 1u)]];
        return;
    }
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (t) {
        [_cb rdna4Retain:t];
        [_cb rdna4TouchLinearTexture:t];
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root && root->_shadowWaitSem != VK_NULL_HANDLE && root->_shadowWaitVal != 0ull) {
            [_cb rdna4AddExternalTimelineWait:root->_shadowWaitSem
                                        value:root->_shadowWaitVal
                                        stage:VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                              VK_PIPELINE_STAGE_TRANSFER_BIT];
            if (_pm4Active) {
                (void)[self rdna4FlushNativePM4Compute];
                _pm4Fallback = YES;
            }
        }
        if (root && gm_tex_parent_buf_should_touch_managed(root->_parentBuf != nil)) {
            [_cb rdna4TouchManaged:root->_parentBuf];
        }
        if (gm_tex_incompatible_with_async_compute(t)) {
            if (![self rdna4EnsureGfxForCompute]) return;
        }
        const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
        rdna4_cb_sync_texture_upload(_cb, _vkCmd, t, isCompQ, _cb ? _cb->_core.cb_id : 0ull);
        const BOOL isStorage = rdna4_texture_shader_writable(t);
        const VkImageLayout semLay = isStorage
            ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        const VkImageLayout wantLay = root ? rdna4_use_layout(root, semLay) : semLay;
        if (root) {
            rdna4_ioaccel_vram_sync_tex_state(root);
            rdna4_vs_sync_tex_state(root);
        }
        /* Read-after-read fast-path only: never bypass transitions or _writtenDirty/_gpuDirty
         * or _hicHostDirty tracking for writable storage textures or host/GPU-written textures. */
        if (!isStorage && root && ![root rdna4IsTexel] && root->_img != VK_NULL_HANDLE &&
            root->_layout == wantLay && !root->_writtenDirty &&
            !atomic_load_explicit(&root->_hicHostDirty, memory_order_acquire) &&
            root->_layoutTracker.last_use == GM_LAYOUT_USE_SHADER_READ) {
            t->_layout = wantLay;
        } else if (isCompQ) {
            rdna4_tex_to_compute(_vkCmd, t, semLay);
        } else {
            rdna4_tex_to(_vkCmd, t, semLay);
        }
    }
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    const uint64_t bit = UINT64_C(1) << (idx % 64);
    if (t && t->_hasStorageUsage && t->_fmt && (t->_fmt->flags & RDNA4F_A8)) _slots.storage_alpha_mask[idx / 64] |= bit;
    else _slots.storage_alpha_mask[idx / 64] &= ~bit;
    _slots.tex_res_ids[idx] = rid;
    if (t) {
        const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
        _slots.tex_meta[idx] = (gm_stage_tex_meta_t){
            .levels       = (uint32_t)(t->_mips ?: 1),
            .level_base   = rdna4_v4_texture_level_base(t),
            .int_channels = rdna4x_v4_query_int_channels(xl, (uint32_t)t->_pf),
            .bicubic      = rdna4x_v4_query_bicubic_texels(xl, (uint32_t)t->_pf, t->_swizzlePacked),
        };
    } else {
        memset(&_slots.tex_meta[idx], 0, sizeof(_slots.tex_meta[idx]));
    }
    _st.tex[idx] = t;
    if (idx < 64u) {
        if (rid) { _slots.tex_mask_lo |= (1ull << idx); _st.texMaskLo |= (1ull << idx); }
        else { _slots.tex_mask_lo &= ~(1ull << idx); _st.texMaskLo &= ~(1ull << idx); }
    } else {
        if (rid) { _slots.tex_mask_hi |= (1ull << (idx - 64u)); _st.texMaskHi |= (1ull << (idx - 64u)); }
        else { _slots.tex_mask_hi &= ~(1ull << (idx - 64u)); _st.texMaskHi &= ~(1ull << (idx - 64u)); }
    }
    _set0Dirty = YES;
    _resSnapDirty = YES;
}

- (void)setTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_SAMPS) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute setSamplerState: index %lu out of range (max %u)",
                        (unsigned long)idx, (unsigned)(GM_STAGE_MAX_SAMPS - 1u)]];
        return;
    }
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? [s rdna4ResourceId] : 0ull;
    _slots.samp_res_ids[idx] = rid;
    _st.smp[idx] = s;
    if (rid) { _slots.samp_mask |= (1u << idx); _st.smpMask |= (1u << idx); }
    else { _slots.samp_mask &= ~(1u << idx); _st.smpMask &= ~(1u << idx); }
    _set0Dirty = YES;
    _resSnapDirty = YES;
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax error:NULL] ?: s;
    [self setSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samps lodMinClamps:(const float *)lodMins
            lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        float mn = lodMins ? lodMins[i] : 0.0f;
        float mx = lodMaxs ? lodMaxs[i] : 1000.0f;
        [self setSamplerState:samps ? samps[i] : nil lodMinClamp:mn lodMaxClamp:mx atIndex:range.location + i];
    }
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)vft atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    if (vft) {
        (void)[self rdna4EnsureGfxForCompute];
        [_cb rdna4Retain:vft];
        [_cb rdna4MarkIndirectArgbufOrRT];
        if ([vft respondsToSelector:@selector(rdna4BackingBuffer)]) {
            id buf = ((id (*)(id, SEL))objc_msgSend)(vft, @selector(rdna4BackingBuffer));
            [self setBuffer:buf offset:0 atIndex:idx];
            return;
        }
    }
    [self setBuffer:nil offset:0 atIndex:idx];
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)vfts withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVisibleFunctionTable:vfts ? vfts[i] : nil atBufferIndex:range.location + i];
    }
}

- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)ift atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    if (ift) (void)[self rdna4EnsureGfxForCompute];
    RDNA4Buffer *backing = nil;
    if (!rdna4_rt_encoder_bind_ift(_cb, _dev, "compute", &_rt, ift, idx, &backing)) return;
    [self setBuffer:(id<MTLBuffer>)backing offset:0 atIndex:idx];
    if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
        _rt.ift[idx] = ift;
        if (ift) {
            _rt.iftMask |= (1u << idx);
            [_cb rdna4MarkIndirectArgbufOrRT];
        } else {
            _rt.iftMask &= ~(1u << idx);
        }
        [self rdna4OwnResource:ift kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
    }
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained *)ifts withBufferRange:(NSRange)range {
    if ([_cb rdna4Error]) return;
    if (ifts && range.length > 0u) (void)[self rdna4EnsureGfxForCompute];
    (void)rdna4_rt_encoder_bind_ifts(_cb, _dev, "compute", &_rt, ifts, range,
                                     ^(RDNA4Buffer *buf, NSUInteger idx) {
                                         [self setBuffer:(id<MTLBuffer>)buf offset:0 atIndex:idx];
                                         id tbl = ifts[idx - range.location];
                                         if (idx < RDNA4RTR_MAX_BUFFER_SLOTS) {
                                             self->_rt.ift[idx] = tbl;
                                             if (tbl) {
                                                 self->_rt.iftMask |= (1u << idx);
                                                 [self->_cb rdna4MarkIndirectArgbufOrRT];
                                             } else {
                                                 self->_rt.iftMask &= ~(1u << idx);
                                             }
                                             [self rdna4OwnResource:tbl kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
                                         }
                                     });
}

- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)idx {
    if ([_cb rdna4Error]) return;
    if (as) (void)[self rdna4EnsureGfxForCompute];
    if (!rdna4_rt_encoder_bind_accel(_cb, _dev, "compute", &_rt, as, idx)) return;
    rdna4_stage_set_buf(&_slots, (uint32_t)idx, nil, 0ull);
    if (idx < 31u) {
        memset(&_st.buf[idx], 0, sizeof(_st.buf[idx]));
        _st.bufMask &= ~(1u << idx);
        _st.roBufMask &= ~(1u << idx);
    }
    if (as) {
        [_cb rdna4MarkIndirectArgbufOrRT];
        [_cb rdna4UseResource:as usage:MTLResourceUsageRead];
    }
    [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_BUFFER fragment:NO index:idx];
    [self rdna4OwnResource:as kind:RDNA4_RESOURCE_ACCEL fragment:NO index:idx];
    _set0Dirty = YES;
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (idx < 32u) {
        _tgMemLen[idx] = (uint32_t)length;
        _tgMemLengths[idx] = length;
        _slots.tg_lengths[idx] = (uint32_t)length;
        if (idx + 1u > _slots.tg_count) _slots.tg_count = (uint32_t)(idx + 1u);
    }
}

- (void)setStageInRegion:(MTLRegion)region {
    _stageInRegion = region;
    _hasStageInRegion = YES;
    _lastPushValid = NO;
}

- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                      indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:RDNA4Buffer.class]) {
        _hasStageInRegion = NO;
        _lastPushValid = NO;
        return;
    }
    RDNA4Buffer *b = (RDNA4Buffer *)indirectBuffer;
    [_cb rdna4Retain:b];
    [_cb rdna4TouchManaged:b];
    const void *ptr = [b contents];
    if (ptr && indirectBufferOffset <= b->_len &&
        b->_len - indirectBufferOffset >= 6u * sizeof(uint32_t)) {
        uint32_t args[6];
        memcpy(args, (const uint8_t *)ptr + indirectBufferOffset, sizeof(args));
        _stageInRegion = MTLRegionMake3D(args[0], args[1], args[2], args[3], args[4], args[5]);
        _hasStageInRegion = YES;
    } else {
        RDNA4_ONCE("setStageInRegionWithIndirectBuffer: private or out-of-range indirect buffer ignored");
        _hasStageInRegion = NO;
    }
    _lastPushValid = NO;
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class] || !_cb || _vkCmd == VK_NULL_HANDLE) return;
    [(RDNA4CounterSampleBuffer *)sampleBuffer rdna4SampleOnCommandBuffer:_cb
                                                         vkCommandBuffer:_vkCmd
                                                             sampleIndex:sampleIndex
                                                                 barrier:barrier
                                                              stageFlags:VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                                                     who:"compute"];
}

- (BOOL)rdna4FlushNativePM4Compute GM_OBJC_DIRECT {
    if (!_pm4Active) return NO;
    /* Finalize the PM4 IB and enqueue it into the CB's ordered segment list so
     * execution happens strictly at [cb commit] in Metal encoder order (never during encoding). */
    BOOL queued = NO;
    if (_cb && gm_pm4_compute_encoder_finalize(&_pm4Enc) == GM_PM4_OK) {
        queued = [_cb rdna4QueuePM4IB:_pm4Enc.buf length:_pm4Enc.len_dw
                                 hwIp:RDNA4N_HW_IP_COMPUTE ctxId:RDNA4R.pm4CtxId isKgq:NO];
    }
    if (!queued && _cb && _pm4Enc.len_dw > 0u) {
        [_cb rdna4Fail:rdna4_err(52, @"native PM4 compute segment enqueue failed")];
    }
    gm_pm4_compute_encoder_destroy(&_pm4Enc);
    _pm4Active = NO;
    _pm4ExportCacheValid = NO;
    _pm4ExportPso = nil;
    _pm4Set0CacheValid = NO;
    _pm4IndDescCacheValid = NO;
    _pm4PcCacheValid = NO;
    _pm4GridCacheValid = NO;
    _pm4NeedsIndirectWb = NO;
    return queued;
}

static void gm_compute_sparse_masks(const rdna4x_v4_bind_plan_t *plan, const RDNA4StageState *st,
                                    uint64_t *loOut, uint64_t *hiOut) {
    uint64_t lo = 0ull, hi = 0ull;
    const rdna4x_v4_stage_plan_t *spKernel = plan ? rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL) : NULL;
    if (spKernel && spKernel->nspec > 0u && st && (st->texMaskLo || st->texMaskHi)) {
        for (uint32_t si = 0u; si < spKernel->nspec; ++si) {
            if (spKernel->spec[si].kind == RDNA4X_V4_SPEC_SPARSE_TEXTURE) {
                const uint32_t idx = spKernel->spec[si].index;
                if (idx < 128u && st->tex[idx] && [st->tex[idx] isSparse]) {
                    if (idx < 64u) lo |= (1ull << idx);
                    else hi |= (1ull << (idx - 64u));
                }
            }
        }
    }
    *loOut = lo;
    *hiOut = hi;
}

/* Emit Set-0 descriptors only when bindings/layout/plan are dirty; always push updated
 * stage constants (e.g. multi-region dispatch_region) while deduplicating identical pushes. */
- (BOOL)rdna4BindComputeV4Layout:(VkPipelineLayout)layout
                             dsl:(VkDescriptorSetLayout)dsl
                         usePush:(BOOL)usePush
                            plan:(const rdna4x_v4_bind_plan_t *)plan
                          inputs:(rdna4x_v4_stage_inputs_t *)cin GM_OBJC_DIRECT {
    if (_set0Dirty) _set0SlicePlan = _set0AltPlan = NULL;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    const BOOL needSet0 = (_set0Dirty ||
                           layout != _boundSet0Layout ||
                           dsl != _boundSet0Dsl ||
                           plan != _boundSet0Plan ||
                           (sp && sp->argument_table_size > 0u));
    if (needSet0 && sp && sp->argument_table_size == 0u && [self rdna4BindSet0Slice:layout dsl:dsl plan:plan inputs:cin]) {
        _boundSet0Layout = layout;
        _boundSet0Dsl = dsl;
        _boundSet0Plan = plan;
        _set0Dirty = NO;
        _lastPushValid = NO;
        gm_compute_fill_buf_residuals(plan, &_slots, _cachedBufResidual);
    } else if (needSet0) {
        if (!gm_v4_bind_stage_set0_dirty(_cb, _dev, _vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                         RDNA4X_V4_STAGE_KERNEL, layout, dsl, usePush,
                                         plan, &_slots, cin, _rt.as, &_dd)) {
            return NO;
        }
        _boundSet0Layout = layout;
        _boundSet0Dsl = dsl;
        _boundSet0Plan = plan;
        _set0Dirty = NO;
        _lastPushValid = NO;
        if (plan->nset0 > 0u) {
            gm_compute_fill_buf_residuals(plan, &_slots, _cachedBufResidual);
        } else {
            memset(_cachedBufResidual, 0, sizeof(_cachedBufResidual));
        }
        return YES;
    }

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (sp && (sp->npush > 0u || sp->has_tail_word) && plan->push_range_size > 0u && vk->cmd_push_constants) {
        /* In place: the inputs are close to 5 KB, too much to copy for each dispatch. */
        memcpy(cin->buf_desc_residual, _cachedBufResidual, sizeof(cin->buf_desc_residual));
        uint8_t pbuf[RDNA4X_V4_MAX_PUSH_BYTES];
        memset(pbuf, 0, sizeof(pbuf));
        if (rdna4x_v4_pack_stage_push(sp, cin, pbuf, sizeof(pbuf), NULL, 0u) == 0) {
            VkShaderStageFlags sf = plan->push_stage_mask
                ? (VkShaderStageFlags)plan->push_stage_mask : VK_SHADER_STAGE_COMPUTE_BIT;
            uint32_t off = plan->push_range_offset;
            uint32_t sz = plan->push_range_size;
            if (off + sz <= sizeof(pbuf) &&
                (!_lastPushValid || _lastPushLayout != layout || _lastPushOff != off || _lastPushSize != sz ||
                 memcmp(_lastPushBytes + off, pbuf + off, sz) != 0)) {
                vk->cmd_push_constants(_vkCmd, layout, sf, off, sz, pbuf + off);
                memcpy(_lastPushBytes + off, pbuf + off, sz);
                _lastPushOff = off;
                _lastPushSize = sz;
                _lastPushLayout = layout;
                _lastPushValid = YES;
            }
        }
    }
    return YES;
}

/* Bind the slice written for the current bindings, or write one. A folded kernel and its plain form
 * declare the same bindings, so one slice serves both. Leaves the push constants to the caller. */
- (BOOL)rdna4BindSet0Slice:(VkPipelineLayout)layout dsl:(VkDescriptorSetLayout)dsl
                      plan:(const rdna4x_v4_bind_plan_t *)plan inputs:(rdna4x_v4_stage_inputs_t *)cin GM_OBJC_DIRECT {
    const rdna4x_v4_bind_plan_t *have = _set0SlicePlan;
    const BOOL known = have && ((have == plan && _set0SliceDsl == dsl) || (_set0AltPlan == plan && _set0AltDsl == dsl));
    if (!known) {
        if (!gm_v4_dsl_uses_desc_buf(dsl, plan) || plan->private_arena_slot_bytes > 0u) return NO;
        if (have && gm_v4_plan_desc_buf_kind(plan) == GM_DB_SET_RESOURCE_ONLY && have->nset0 == plan->nset0 &&
            memcmp(have->set0, plan->set0, plan->nset0 * sizeof(plan->set0[0])) == 0) {
            _set0AltPlan = plan;
            _set0AltDsl = dsl;
        } else {
            gm_db_slice_t slice;
            uint32_t bufIdx = 0u;
            if (!gm_v4_fill_set0_desc_buf_slice(_dev, dsl, plan, NULL, NULL, &_slots, NULL, NULL, cin, &slice, &bufIdx)) return NO;
            _set0SlicePlan = plan;
            _set0SliceDsl = dsl;
            _set0SliceOffset = slice.offset;
            _set0SliceBuf = bufIdx;
            _set0AltPlan = NULL;
        }
    }
    return gm_v4_bind_set0_slice(_cb, _vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, _set0SliceBuf, _set0SliceOffset);
}

static BOOL gm_compute_dispatch_split_on(void) {
    static BOOL s_on = NO;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        s_on = gm_dispatch_split_env_enabled(garnet_getenv("GARNET_DISPATCH_SPLIT")) ? YES : NO;
    });
    return s_on;
}

static BOOL gm_compute_indirect_fold_on(void) {
    static BOOL s_on = NO;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        s_on = gm_indirect_fold_env_enabled(garnet_getenv("GARNET_INDIRECT_FOLD")) &&
               vk->radv_cmd_begin_dispatch_overflow_v1 && vk->radv_cmd_end_dispatch_overflow_v1 &&
               RDNA4R.cmdPipelineBarrier2 && RDNA4R.bufferAddress;
    });
    return s_on;
}

static BOOL gm_indirect_fold_pipe(VkPipelineLayout *outLayout, VkPipeline *outPipe) {
    static VkPipelineLayout s_layout = VK_NULL_HANDLE;
    static VkPipeline s_pipe = VK_NULL_HANDLE;
    static dispatch_once_t s_once;
    dispatch_once(&s_once, ^{
        const VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(gm_indirect_fold_spv), .pCode = gm_indirect_fold_spv,
        };
        const VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(gm_indirect_fold_pc_t) };
        const VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .pushConstantRangeCount = 1u, .pPushConstantRanges = &pcr,
        };
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(RDNA4R.dev, &smci, NULL, &mod) != VK_SUCCESS) return;
        if (vkCreatePipelineLayout(RDNA4R.dev, &plci, NULL, &s_layout) == VK_SUCCESS) {
            const VkComputePipelineCreateInfo cpci = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                           .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main" },
                .layout = s_layout,
            };
            if (vkCreateComputePipelines(RDNA4R.dev, RDNA4R.pc, 1u, &cpci, NULL, &s_pipe) != VK_SUCCESS)
                s_pipe = VK_NULL_HANDLE;
        }
        vkDestroyShaderModule(RDNA4R.dev, mod, NULL);
    });
    *outLayout = s_layout;
    *outPipe = s_pipe;
    return s_pipe != VK_NULL_HANDLE;
}

/* The group counts of an indirect dispatch are GPU data, so a Y or Z count above the 16-bit
 * workgroup ID range cannot be split here. Record the over-range form ahead of the plain dispatch:
 * the CP runs exactly one of the two. The over-range form folds the counts into X and runs the
 * kernel's folded_groups variant, which recovers Metal's threadgroup position from the X index.
 * Returns NO only when the command buffer failed; a kernel the translator cannot fold keeps the
 * plain dispatch alone. */
- (BOOL)rdna4RecordIndirectOverflow:(RDNA4ComputePipelineState *)plainPso
                           emulSimd:(BOOL)emulSimd
                              local:(const uint32_t *)local
                             buffer:(RDNA4Buffer *)indBuf
                             offset:(NSUInteger)indOff
                             inputs:(rdna4x_v4_stage_inputs_t *)cin GM_OBJC_DIRECT {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const uint64_t base = [indBuf rdna4InternalGpuAddress];
    if (base == 0ull || (indOff & 3u) || indOff > indBuf->_len || 12u > indBuf->_len - indOff) return YES;
    const rdna4x_v5_runtime_facts_t *facts = [plainPso rdna4V5Facts];
    if (!facts || !rdna4x_v5_variants_enabled(garnet_getenv("GARNET_M2V_VARIANTS"))) return YES;
    RDNA4ComputePipelineState *folded = plainPso;
    if (facts->mask == 0ull) {
        folded = [plainPso rdna4FoldedPlainVariant];
    } else {
        NSData *vj = rdna4x_v5_build_compute_variant_json(facts, &_slots, &_st, _dev, NO, emulSimd, YES);
        if (vj.length) folded = [plainPso rdna4V5VariantForJson:vj];
    }
    if (folded == plainPso || ![folded rdna4IsV4]) return YES;
    const rdna4x_v4_bind_plan_t *plan = [folded rdna4V4Plan];
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    VkPipelineLayout helperLayout = VK_NULL_HANDLE;
    VkPipeline helperPipe = VK_NULL_HANDLE;
    if (!rdna4x_v4_stage_has_push(sp, RDNA4X_V4_PF_REPLAY_REGION_ADDR) ||
        !gm_indirect_fold_pipe(&helperLayout, &helperPipe)) return YES;

    const BOOL storageAlpha = !folded->_indirectStorageImages &&
        ((folded->_storageSlots[0] & _slots.storage_alpha_mask[0]) ||
         (folded->_storageSlots[1] & _slots.storage_alpha_mask[1]));
    uint64_t sparseLo = 0ull, sparseHi = 0ull;
    gm_compute_sparse_masks(plan, &_st, &sparseLo, &sparseHi);
    VkPipeline pipe = [folded rdna4V4PipelineForLocal:local multiRegion:YES tgLengths:_tgMemLen
                                              tgCount:_slots.tg_count sparseLo:sparseLo sparseHi:sparseHi
                                         storageAlpha:storageAlpha];
    if (pipe == VK_NULL_HANDLE) return YES;

    const uint32_t hostArgs = indBuf->_mem.devLocal ? 0u : 1u;
    const gm_indirect_fold_record_t zero = { { 0u }, { 0u }, 0u };
    RDNA4Buffer *recBuf = nil;
    NSUInteger recOff = 0;
    if (![_cb rdna4Bytes:&zero length:sizeof(zero) buffer:&recBuf offset:&recOff] || ![recBuf rdna4InternalGpuAddress]) {
        [_cb rdna4Fail:rdna4_err(63, @"cannot allocate the indirect dispatch region record")];
        return NO;
    }
    const uint64_t rec = [recBuf rdna4InternalGpuAddress] + (uint64_t)recOff;

    if (vk->radv_cmd_begin_dispatch_overflow_v1(_vkCmd, base + (uint64_t)indOff, hostArgs) != 0) return YES;
    const gm_indirect_fold_pc_t pc = {
        .src_addr = base + (uint64_t)indOff, .dst_addr = rec,
        .local = { local[0], local[1], local[2] }, .max_yz = 65535u,
    };
    vkCmdBindPipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, helperPipe);
    vkCmdPushConstants(_vkCmd, helperLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(pc), &pc);
    vkCmdDispatch(_vkCmd, 1u, 1u, 1u);
    const VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
    };
    const VkDependencyInfo dep = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                   .memoryBarrierCount = 1u, .pMemoryBarriers = &mb };
    RDNA4R.cmdPipelineBarrier2(_vkCmd, &dep);
    [self rdna4ResetComputeBinds];
    /* Lend the folded kernel the caller's inputs, which are close to 5 KB, and put them back. */
    uint32_t plainSamplers[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS];
    const uint64_t plainRegion = cin->replay_region_addr;
    const uint32_t *cIdx = [folded rdna4V4ConstexprIndices];
    memcpy(plainSamplers, cin->constexpr_samp_idx, sizeof(plainSamplers));
    if (cIdx) memcpy(cin->constexpr_samp_idx, cIdx, sizeof(plainSamplers));
    cin->replay_region_addr = rec;
    const BOOL bound = [self rdna4BindComputeV4Layout:([folded layout] ?: [folded vkLayout]) dsl:[folded dsl]
                                              usePush:[folded pushDesc] plan:plan inputs:cin];
    memcpy(cin->constexpr_samp_idx, plainSamplers, sizeof(plainSamplers));
    cin->replay_region_addr = plainRegion;
    if (bound) {
        vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk->cmd_dispatch_indirect(_vkCmd, [recBuf vkBuffer],
                                  [recBuf rdna4VkOffset] + recOff + offsetof(gm_indirect_fold_record_t, groups));
    }
    const int rc = vk->radv_cmd_end_dispatch_overflow_v1(_vkCmd);
    [self rdna4ResetComputeBinds];
    if (!bound || rc != 0) [_cb rdna4Fail:rdna4_err(63, @"cannot record the over-range indirect dispatch")];
    return bound && rc == 0;
}

/* Record a direct dispatch of `groups` with the pipeline and the zero-based DispatchRegion of
 * `cin` already bound. Above maxComputeWorkGroupCount each further piece pushes its own base;
 * no barrier separates the pieces because Metal orders nothing within one dispatch. */
- (BOOL)rdna4RecordDirectGroups:(const uint32_t *)groups
                        nominal:(const uint32_t *)nominal
                        threads:(const uint32_t *)threads
                          flags:(uint32_t)flags
                         layout:(VkPipelineLayout)layout
                            dsl:(VkDescriptorSetLayout)dsl
                        usePush:(BOOL)usePush
                           plan:(const rdna4x_v4_bind_plan_t *)plan
                         inputs:(const rdna4x_v4_stage_inputs_t *)cin GM_OBJC_DIRECT {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->cmd_dispatch) return YES;
    const uint32_t *limit = RDNA4R.lim.maxComputeWorkGroupCount;
    if (!gm_compute_dispatch_split_on() || !gm_dispatch_needs_split(groups, limit)) {
        vk->cmd_dispatch(_vkCmd, groups[0], groups[1], groups[2]);
        return YES;
    }
    const uint32_t pieces = gm_dispatch_piece_count(groups, limit);
    if (pieces == 0u) {
        [_cb rdna4Fail:rdna4_err(63, @"compute dispatch needs too many partitions for the device limit")];
        return NO;
    }
    for (uint32_t i = 0u; i < pieces; ++i) {
        gm_dispatch_piece_t piece;
        if (!gm_dispatch_piece_at(groups, limit, i, &piece)) return NO;
        if (i > 0u) {
            rdna4x_v4_stage_inputs_t pin = *cin;
            rdna4x_v4_pack_dispatch_region(pin.dispatch_region, piece.base, nominal, threads, flags);
            if (![self rdna4BindComputeV4Layout:layout dsl:dsl usePush:usePush plan:plan inputs:&pin]) return NO;
        }
        vk->cmd_dispatch(_vkCmd, piece.count[0], piece.count[1], piece.count[2]);
    }
    return YES;
}

/* Build the per-dispatch resource access list for gm_hazard_tracker_t.
 * Falls back conservatively to wild_read/wild_write when the ABI v4 bind plan is
 * unavailable or argument buffers / indirect BDA / RT / WMMA may alias arbitrary memory. */
static void gm_compute_build_hazard_dispatch(RDNA4CommandBuffer *cb,
                                             RDNA4ComputePipelineState *realPso,
                                             const rdna4x_v4_bind_plan_t *plan,
                                             const RDNA4StageState *st,
                                             const gm_stage_slots_t *slots,
                                             const uint64_t storageMask[2],
                                             uint32_t readonlySlots,
                                             BOOL hasArgRes,
                                             BOOL indirect,
                                             RDNA4Buffer *indBuf,
                                             NSUInteger indOff,
                                             gm_hazard_access_t *outAccesses,
                                             uint32_t maxAccesses,
                                             gm_hazard_dispatch_t *outDisp) {
    memset(outDisp, 0, sizeof(*outDisp));
    outDisp->accesses = outAccesses;
    outDisp->indirect = indirect ? true : false;

    const rdna4x_v4_stage_plan_t *sp = plan ? rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL) : NULL;
    const BOOL planReady = (plan != NULL && realPso != nil && [realPso rdna4IsV4] && sp != NULL);
    const BOOL mpsWmmaEligible = (realPso != nil && [realPso rdna4MpsWmmaInfo]->eligible);
    const BOOL mayAliasWild =
        !planReady ||
        realPso->_icb ||
        realPso->_tracePipeline ||
        realPso->_tensorMatrix ||
        realPso->_indirectStorageImages ||
        realPso->_hasAddressRegistry ||
        realPso->_fast.wmma.eligible ||
        mpsWmmaEligible ||
        (cb != nil && cb->_core.uses_indirect_argbuf_or_rt) ||
        hasArgRes ||
        (sp != NULL && sp->argument_table_size > 0u);
    if (mayAliasWild) {
        outDisp->wild_read = true;
        outDisp->wild_write = true;
    }

    uint32_t n = 0u;
    if (indirect) {
        if (indBuf && n < maxAccesses) {
            RDNA4Heap *hp = [indBuf->_hpHeap isKindOfClass:RDNA4Heap.class] ? (RDNA4Heap *)indBuf->_hpHeap : nil;
            const BOOL useManagedVram = (indBuf->_mem.mem == VK_NULL_HANDLE && indBuf->_hasManaged &&
                                         indBuf->_managed.vram_mem.mem != VK_NULL_HANDLE);
            const VkDeviceMemory rawMem = useManagedVram ? indBuf->_managed.vram_mem.mem : indBuf->_mem.mem;
            const uint64_t memId = rawMem != VK_NULL_HANDLE ? (uint64_t)(uintptr_t)rawMem : 0ull;
            const uint64_t allocOff = useManagedVram ? (uint64_t)indBuf->_managed.vram_mem.offset : (uint64_t)indBuf->_mem.off;
            const uint64_t memOff = memId ? (allocOff + (uint64_t)indBuf->_vkoff + (uint64_t)indOff) : 0ull;
            outAccesses[n++] = (gm_hazard_access_t){
                .res_id = indBuf->_resUid ? indBuf->_resUid : (uint64_t)(uintptr_t)indBuf,
                .mem_id = memId,
                .mem_offset = memOff,
                .mem_size = memId ? 12ull : 0ull,
                .heap_id = hp ? (uint64_t)(uintptr_t)hp : 0ull,
                .heap_offset = hp ? (uint64_t)indBuf->_hpOff : 0ull,
                .heap_size = hp ? (uint64_t)(indBuf->_hpSize ? indBuf->_hpSize : indBuf->_len) : 0ull,
                .hazard_mode = (uint8_t)indBuf->_hz,
                .heap_mode = hp ? (uint8_t)hp->_hz : (uint8_t)GM_HAZARD_DEFAULT,
                .is_write = false,
                .aliasable = (indBuf->_aliasable || indBuf->_hpAl) ? true : false,
                .is_indirect = true,
            };
        } else {
            outDisp->wild_read = true;
        }
    }

    bool truncated = false;
    for (uint32_t bm = slots->buf_mask; bm; bm &= bm - 1u) {
        if (n >= maxAccesses) { truncated = true; break; }
        const uint32_t i = (uint32_t)__builtin_ctz(bm);
        RDNA4Buffer *b = st->buf[i].b;
        if (!b) continue;
        RDNA4Heap *hp = [b->_hpHeap isKindOfClass:RDNA4Heap.class] ? (RDNA4Heap *)b->_hpHeap : nil;
        const BOOL useManagedVram = (b->_mem.mem == VK_NULL_HANDLE && b->_hasManaged &&
                                     b->_managed.vram_mem.mem != VK_NULL_HANDLE);
        const VkDeviceMemory rawMem = useManagedVram ? b->_managed.vram_mem.mem : b->_mem.mem;
        const uint64_t memId = rawMem != VK_NULL_HANDLE ? (uint64_t)(uintptr_t)rawMem : 0ull;
        const uint64_t allocOff = useManagedVram ? (uint64_t)b->_managed.vram_mem.offset : (uint64_t)b->_mem.off;
        const uint64_t allocSz  = useManagedVram ? (uint64_t)b->_managed.vram_mem.size : (uint64_t)b->_mem.size;
        const uint64_t bindOff = st->buf[i].off;
        const uint64_t remLen = (st->buf[i].len > bindOff) ? (st->buf[i].len - bindOff) : 0ull;
        const uint64_t memOff = memId ? (allocOff + (uint64_t)b->_vkoff + bindOff) : 0ull;
        const uint64_t memSz  = memId ? (remLen ? remLen : allocSz) : 0ull;
        const bool isWrite = (((readonlySlots >> i) & 1u) == 0u) && !b->_hostReadOnly;
        outAccesses[n++] = (gm_hazard_access_t){
            .res_id = b->_resUid ? b->_resUid : (uint64_t)(uintptr_t)b,
            .mem_id = memId,
            .mem_offset = memOff,
            .mem_size = memSz,
            .heap_id = hp ? (uint64_t)(uintptr_t)hp : 0ull,
            .heap_offset = hp ? (uint64_t)b->_hpOff : 0ull,
            .heap_size = hp ? (uint64_t)(b->_hpSize ? b->_hpSize : b->_len) : 0ull,
            .hazard_mode = (uint8_t)b->_hz,
            .heap_mode = hp ? (uint8_t)hp->_hz : (uint8_t)GM_HAZARD_DEFAULT,
            .is_write = isWrite,
            .aliasable = (b->_aliasable || b->_hpAl) ? true : false,
        };
    }

    const uint64_t texMasks[2] = { st->texMaskLo, st->texMaskHi };
    for (uint32_t w = 0u; w < 2u && !truncated; ++w) {
        for (uint64_t tm = texMasks[w]; tm; tm &= tm - 1ull) {
            if (n >= maxAccesses) { truncated = true; break; }
            const uint32_t idx = w * 64u + (uint32_t)__builtin_ctzll(tm);
            RDNA4Texture *t = st->tex[idx];
            if (!t) continue;
            RDNA4Texture *root = t;
            while (root->_parentTex) root = root->_parentTex;
            const bool isWrite = (((storageMask[w] >> (idx % 64u)) & 1ull) != 0ull) &&
                                 rdna4_texture_shader_writable(t);
            if (root->_parentBuf) {
                RDNA4Buffer *pb = root->_parentBuf;
                RDNA4Heap *hp = [pb->_hpHeap isKindOfClass:RDNA4Heap.class] ? (RDNA4Heap *)pb->_hpHeap : nil;
                const BOOL useManagedVram = (pb->_mem.mem == VK_NULL_HANDLE && pb->_hasManaged &&
                                             pb->_managed.vram_mem.mem != VK_NULL_HANDLE);
                const VkDeviceMemory rawMem = useManagedVram ? pb->_managed.vram_mem.mem : pb->_mem.mem;
                const uint64_t memId = rawMem != VK_NULL_HANDLE ? (uint64_t)(uintptr_t)rawMem : 0ull;
                const uint64_t allocOff = useManagedVram ? (uint64_t)pb->_managed.vram_mem.offset : (uint64_t)pb->_mem.off;
                const uint64_t allocSz  = useManagedVram ? (uint64_t)pb->_managed.vram_mem.size : (uint64_t)pb->_mem.size;
                outAccesses[n++] = (gm_hazard_access_t){
                    .res_id = pb->_resUid ? pb->_resUid : (uint64_t)(uintptr_t)pb,
                    .mem_id = memId,
                    .mem_offset = memId ? (allocOff + (uint64_t)pb->_vkoff + (uint64_t)root->_bufOff) : 0ull,
                    .mem_size = memId ? (uint64_t)(pb->_len > root->_bufOff ? (pb->_len - root->_bufOff) : allocSz) : 0ull,
                    .heap_id = hp ? (uint64_t)(uintptr_t)hp : 0ull,
                    .heap_offset = hp ? (uint64_t)pb->_hpOff : 0ull,
                    .heap_size = hp ? (uint64_t)(pb->_hpSize ? pb->_hpSize : pb->_len) : 0ull,
                    .hazard_mode = (uint8_t)pb->_hz,
                    .heap_mode = hp ? (uint8_t)hp->_hz : (uint8_t)GM_HAZARD_DEFAULT,
                    .is_write = isWrite,
                    .aliasable = (pb->_aliasable || pb->_hpAl) ? true : false,
                };
            } else {
                RDNA4Heap *hp = [root->_hpHeap isKindOfClass:RDNA4Heap.class] ? (RDNA4Heap *)root->_hpHeap : nil;
                const uint64_t memId = root->_mem.mem ? (uint64_t)(uintptr_t)root->_mem.mem : 0ull;
                outAccesses[n++] = (gm_hazard_access_t){
                    .res_id = root->_resUid ? root->_resUid : (uint64_t)(uintptr_t)root,
                    .mem_id = memId,
                    .mem_offset = memId ? (uint64_t)root->_mem.off : 0ull,
                    .mem_size = memId ? (uint64_t)root->_mem.size : 0ull,
                    .heap_id = hp ? (uint64_t)(uintptr_t)hp : 0ull,
                    .heap_offset = hp ? (uint64_t)root->_hpOff : 0ull,
                    .heap_size = hp ? (uint64_t)(root->_hpSize ? root->_hpSize : root->_mem.size) : 0ull,
                    .hazard_mode = (uint8_t)((root->_opts >> 8) & 0x3u),
                    .heap_mode = hp ? (uint8_t)hp->_hz : (uint8_t)GM_HAZARD_DEFAULT,
                    .is_write = isWrite,
                    .aliasable = (root->_aliasable || root->_hpAl) ? true : false,
                };
            }
        }
    }
    if (truncated) {
        outDisp->wild_read = true;
        outDisp->wild_write = true;
    }
    outDisp->count = n;
}

/* Core ABI v4 compute dispatch engine (handles native GFX12 compute PM4 on dedicated
 * compute queue with per-pass RADV fallback, uniform/non-uniform dispatchThreads:,
 * indirect dispatch, RT triangle trace, TensorMatrix WMMA, and MPS Conv2D WMMA). */
- (void)rdna4RecordComputeGrid:(const uint32_t[3])g local:(const uint32_t[3])l
                         exact:(BOOL)exact indirect:(BOOL)indirect
                   indirectBuf:(RDNA4Buffer *)indBuf indirectOff:(NSUInteger)indOff GM_OBJC_DIRECT {
    if (!_pso || !_cb || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    RDNA4ComputePipelineState *realPso = [_pso rdna4Real] ?: _pso;
    if ([realPso noop]) return;
    RDNA4ComputePipelineState *plainPso = realPso;
    BOOL emulSimd = NO;

    const rdna4x_v5_runtime_facts_t *cf5 = [realPso rdna4V5Facts];
    if (cf5 && cf5->mask != 0ull) {
        const uint32_t lx = l[0] ?: 1u, ly = l[1] ?: 1u, lz = l[2] ?: 1u;
        const uint64_t lprod = (uint64_t)lx * (uint64_t)ly * (uint64_t)lz;
        const uint32_t sg = RDNA4R.coreDev.subgroup_size ?: 32u;
        const BOOL wantEmulSimd = ((cf5->mask & RDNA4X_V5_FACT_SIMDGROUP_EMULATION) != 0ull) &&
                                  ((lprod % (uint64_t)sg) != 0ull);
        emulSimd = wantEmulSimd;
        NSData *vj = rdna4x_v5_build_compute_variant_json(
            cf5, &_slots, &_st, _dev, NO, wantEmulSimd, NO);
        if (vj.length) {
            RDNA4ComputePipelineState *vpso = [realPso rdna4V5VariantForJson:vj];
            if (vpso && vpso != realPso) {
                realPso = vpso;
                [_cb rdna4Retain:realPso];
            }
        }
    }

    const rdna4x_v4_bind_plan_t *plan = [realPso rdna4IsV4]
        ? [realPso rdna4V4Plan]
        : (realPso->_bind ? &realPso->_bind->_plan : NULL);
    VkPipelineLayout layout = [realPso layout] ?: [realPso vkLayout];
    VkDescriptorSetLayout dsl = [realPso dsl];
    BOOL usePush = [realPso pushDesc];
    if (!plan || layout == VK_NULL_HANDLE) return;
    const uint64_t logAddr = plan->uses_shader_log ? gm_cb_log_buffer_addr(_cb) : 0ull;

    /* O(1) zero-allocation skip when residency sets hold only buffers or buffer-only heaps. */
    if ([_cb rdna4ResidencyNeedsPerDispatchScan]) {
        if ([_cb rdna4CurrentSegmentIsCompute]) {
            __block BOOL needGfx = NO;
            [_cb rdna4EnumerateResidencyTextures:^(RDNA4Texture *tex, BOOL *stop) {
                if (gm_tex_incompatible_with_async_compute(tex)) {
                    needGfx = YES;
                    *stop = YES;
                }
            }];
            if (needGfx && ![self rdna4EnsureGfxForCompute]) return;
        }
        const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
        [_cb rdna4EnumerateResidencyTextures:^(RDNA4Texture *tex, BOOL *stop) {
            (void)stop;
            gm_cb_attach_shadow_tex_wait(_cb, tex,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            if (isCompQ) rdna4_tex_to_compute(_vkCmd, tex, VK_IMAGE_LAYOUT_GENERAL);
            else rdna4_tex_to(_vkCmd, tex, VK_IMAGE_LAYOUT_GENERAL);
        }];
    }
    BOOL hasRtAs = NO;
    for (uint32_t i = 0u; i < 31u; ++i) {
        if (_rt.as[i]) { hasRtAs = YES; break; }
    }
    if ((realPso->_tracePipeline || hasRtAs || _rt.iftMask) && [_cb rdna4CurrentSegmentIsCompute]) {
        if (![self rdna4EnsureGfxForCompute]) return;
    }

    /* Enforce fail-closed read-only NoCopy buffer write checks against ABI v4 Set-0 plan. */
    uint32_t writeMask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        if (plan->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            plan->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
            writeMask |= (1u << plan->set0[i].slot_index);
        }
    }
    uint32_t roMask = 0u;
    for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS; ++i) {
        if (((_slots.buf_mask >> i) & 1u) && _slots.bufs[i].read_only) roMask |= (1u << i);
    }
    if (rdna4nc_stage_writes(writeMask, roMask)) {
        if (gm_stage_has_readonly_write(&_slots, writeMask)) {
            [_cb rdna4Fail:rdna4_err(62, @"read-only NoCopy compute buffer write rejected")];
            return;
        }
    }

    if ([realPso rdna4IsTensorMatrix] &&
        ![realPso rdna4ValidateTensorMatrixBindings:&_st cb:_cb dev:_dev]) {
        return;
    }

    const uint32_t planRoSlots = plan ? (plan->ro_slots | realPso->_readonlyBufferSlots) : 0u;
    const uint32_t readonlySlots = (realPso->_icb || realPso->_tracePipeline || realPso->_tensorMatrix ||
                                    [realPso rdna4MpsWmmaInfo]->eligible || realPso->_fast.wmma.eligible ||
                                    _cb->_core.uses_indirect_argbuf_or_rt) ? 0u : planRoSlots;
    for (uint32_t slots = _slots.buf_mask & ~readonlySlots; slots; slots &= slots - 1u) {
        RDNA4Buffer *b = _st.buf[__builtin_ctz(slots)].b;
        if (b && b->_hasManaged)
            [b rdna4NotePreEncodeWrite:YES optimalTex:NO];
    }
    for (uint32_t slots = _slots.buf_mask & readonlySlots; slots; slots &= slots - 1u) {
        RDNA4Buffer *b = _st.buf[__builtin_ctz(slots)].b;
        if (b && b->_hasManaged && !b->_managed.managed_dual)
            [b rdna4NotePreEncodeComputeRead];
    }
    if (indirect && indBuf && indBuf->_hasManaged && !indBuf->_managed.managed_dual) {
        [indBuf rdna4NotePreEncodeComputeRead];
    }
    for (uint32_t slots = _slots.buf_mask; slots; slots &= slots - 1u) {
        RDNA4Buffer *b = _st.buf[__builtin_ctz(slots)].b;
        if (b && b->_hasManaged)
            [_cb rdna4TouchManaged:b];
    }
    if (indirect && indBuf && indBuf->_hasManaged) {
        [_cb rdna4TouchManaged:indBuf];
    }

    if (gm_stage_sync_backing_gen(&_slots, NULL, 0u)) {
        for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS; ++i) {
            if ((_slots.buf_mask >> i) & 1u) {
                _st.buf[i].vkBuf = _slots.bufs[i].vk_buf;
                _st.buf[i].buf = _slots.bufs[i].vk_buf;
                _st.buf[i].va = _slots.bufs[i].gpu_va;
                _st.buf[i].gen = _slots.bufs[i].backing_gen;
            }
        }
        _set0Dirty = YES;
    }

    /* Mark only textures bound to actual storage-image/texel slots (or all writable slots when
     * the kernel uses indirect storage images) so sampled-only ShaderWrite IOSurfaces never trigger writeback. */
    uint64_t storageMask[2] = { 0ull, 0ull };
    if (_st.texMaskLo || _st.texMaskHi) {
        storageMask[0] = realPso->_storageSlots[0];
        storageMask[1] = realPso->_storageSlots[1];
        if (realPso->_indirectStorageImages) {
            storageMask[0] = _st.texMaskLo;
            storageMask[1] = _st.texMaskHi;
        } else {
            for (uint32_t i = 0u; i < plan->nset0; ++i) {
                const VkDescriptorType ty = (VkDescriptorType)plan->set0[i].vk_type;
                const uint32_t idx = plan->set0[i].slot_index;
                if ((ty == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                     ty == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) &&
                    idx < GM_STAGE_MAX_TEXS) {
                    storageMask[idx / 64u] |= (UINT64_C(1) << (idx % 64u));
                }
            }
            storageMask[0] &= _st.texMaskLo;
            storageMask[1] &= _st.texMaskHi;
        }
        for (uint32_t w = 0u; w < 2u; ++w) {
            for (uint64_t m = storageMask[w]; m; m &= m - 1ull) {
                const uint32_t idx = w * 64u + (uint32_t)__builtin_ctzll(m);
                RDNA4Texture *t = _st.tex[idx];
                if (!t || !rdna4_texture_shader_writable(t)) continue;
                [_cb rdna4IOWritten:t];
                RDNA4Texture *root = t;
                while (root && root->_parentTex) root = root->_parentTex;
                if (root && root->_parentBuf) {
                    const BOOL parentRo = root->_hostReadOnly || root->_parentBuf->_hostReadOnly;
                    const gm_buf_tex_write_action_t wa = gm_tex_parent_buf_write_action(
                        true,
                        gm_tex_is_buf_linear(root) ? true : false,
                        [root rdna4IsTexel] ? true : false,
                        parentRo ? true : false);
                    if (wa == GM_BUF_TEX_WRITE_DIRECT_BUF) {
                        [root->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
                        [_cb rdna4TouchManaged:root->_parentBuf];
                    } else if (wa == GM_BUF_TEX_WRITE_STAGE_IMG) {
                        if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
                        if (![_bufTexDirty containsObject:root]) [_bufTexDirty addObject:root];
                    }
                }
                rdna4_cb_mark_texture_written(_cb, t);
            }
        }
    }

    /* Evaluate per-CB resource hazards for serial compute encoders (default-ON;
     * GARNET_HAZARD_TRACK=0 falls back to conservative _pendingSerialBarrier). */
    gm_hazard_access_t hzAccesses[GM_HAZARD_MAX_INLINE_ACCESS];
    gm_hazard_dispatch_t hzDisp;
    gm_compute_build_hazard_dispatch(_cb, realPso, plan, &_st, &_slots, storageMask,
                                     readonlySlots,
                                     (_argumentResources.count > 0u || _argumentWritable.count > 0u),
                                     indirect, indBuf, indOff,
                                     hzAccesses, GM_HAZARD_MAX_INLINE_ACCESS, &hzDisp);
    const BOOL needSerialHazard = (_dispatchType == MTLDispatchTypeSerial) &&
        (_cb->_hazard.enabled
            ? (gm_hazard_needs_barrier(&_cb->_hazard, &hzDisp) ? YES : NO)
            : (_pendingSerialBarrier || (indirect && gm_hazard_needs_barrier(&_cb->_hazard, &hzDisp))));

    /* 0. Try native GFX12 compute PM4 fast path using Mesa 27 ACO ISA export on dedicated
     * async compute KCQ (GARNET_NATIVE_PM4=0 kill-switch, ICB/RT, or any unsupported SGPR/VA
     * fails closed silently back to Modern RADV). */
    if (!_pm4Fallback && RDNA4R.hotpathRouter.pm4_compute_enabled &&
        RDNA4R.hotpathRouter.dedicated_compute_queue_ok &&
        _cb->_eventSegments.count == 0u &&
        (![_cb rdna4CurrentSegmentIsCompute] || _cb->_core.segment_work_mask == 0u) &&
        !_cb->_core.uses_indirect_argbuf_or_rt &&
        _cb->_core.ext_wait_count == 0u &&
        [realPso rdna4IsV4] && !realPso->_icb && !realPso->_tracePipeline &&
        !realPso->_tensorMatrix && ![realPso rdna4MpsWmmaInfo]->eligible &&
        !realPso->_fast.wmma.eligible && !plan->uses_bindless_heap &&
        (plan->nset0 == 0u || gm_v4_plan_uses_desc_buf(plan))) {
        uint32_t effLocal[3] = { l[0] ?: 1u, l[1] ?: 1u, l[2] ?: 1u };
        if ([realPso mode] == 0) {
            const uint32_t *fixed = [realPso nominalLocal];
            if (fixed && fixed[0] && fixed[1] && fixed[2]) {
                effLocal[0] = fixed[0]; effLocal[1] = fixed[1]; effLocal[2] = fixed[2];
            }
        }
        uint32_t pm4Groups[3] = { g[0], g[1], g[2] };
        uint32_t pm4Threads[3] = { 0u, 0u, 0u };
        BOOL gridEligible = YES;
        if (!indirect) {
            for (uint32_t d = 0u; d < 3u; ++d) {
                if (exact) {
                    if (g[d] == 0u || (g[d] % effLocal[d]) != 0u) {
                        gridEligible = NO;
                        break;
                    }
                    pm4Threads[d] = g[d];
                    pm4Groups[d] = g[d] / effLocal[d];
                } else {
                    if (g[d] == 0u || __builtin_mul_overflow(g[d], effLocal[d], &pm4Threads[d])) {
                        gridEligible = NO;
                        break;
                    }
                    pm4Groups[d] = g[d];
                }
            }
        }
        const rdna4x_v4_stage_plan_t *spPm4 = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
        if (spPm4 && spPm4->argument_table_size > 0u) gridEligible = NO;
        /* DISPATCH_DIRECT has the same Y/Z range; only the RADV path below splits. */
        if (!indirect && gm_compute_dispatch_split_on() &&
            gm_dispatch_needs_split(pm4Groups, RDNA4R.lim.maxComputeWorkGroupCount)) {
            gridEligible = NO;
        }
        if (indirect && gm_compute_indirect_fold_on() &&
            rdna4x_v4_stage_has_push(spPm4, RDNA4X_V4_PF_DISPATCH_REGION)) {
            gridEligible = NO;
        }

        radv_darwin_compute_pm4_v1 pm4Info;
        uint32_t tgBytes = 0u;
        const uint32_t tgCount = (_slots.tg_count < 32u) ? _slots.tg_count : 32u;
        for (uint32_t i = 0u; i < tgCount; ++i) tgBytes += _tgMemLen[i];
        BOOL havePm4Export = NO;
        if (gridEligible) {
            if (_pm4ExportCacheValid && _pm4ExportPso == realPso &&
                _pm4ExportLocal[0] == effLocal[0] && _pm4ExportLocal[1] == effLocal[1] &&
                _pm4ExportLocal[2] == effLocal[2] && _pm4ExportTgCount == tgCount &&
                (tgCount == 0u || memcmp(_pm4ExportTgLen, _tgMemLen, tgCount * sizeof(uint32_t)) == 0)) {
                pm4Info = _pm4ExportInfo;
                havePm4Export = YES;
            } else if ([realPso rdna4V4PM4ExportForLocal:effLocal multiRegion:NO tgLengths:_tgMemLen tgCount:_slots.tg_count outInfo:&pm4Info]) {
                _pm4ExportInfo = pm4Info;
                _pm4ExportPso = realPso;
                _pm4ExportLocal[0] = effLocal[0];
                _pm4ExportLocal[1] = effLocal[1];
                _pm4ExportLocal[2] = effLocal[2];
                _pm4ExportTgCount = tgCount;
                if (tgCount > 0u) memcpy(_pm4ExportTgLen, _tgMemLen, tgCount * sizeof(uint32_t));
                _pm4ExportCacheValid = YES;
                havePm4Export = YES;
            }
        }
        if (havePm4Export &&
            gm_hotpath_select_compute_aco_route(&RDNA4R.hotpathRouter, &pm4Info, tgBytes, NULL) == GM_ROUTE_PM4_COMPUTE) {
            BOOL acoReady = YES;
            if (_zeroAddr == 0ull) {
                RDNA4Buffer *zbInit = rdna4_dummy_buffer(_dev);
                _zeroAddr = zbInit ? [zbInit rdna4InternalGpuAddress] : 0ull;
            }
            rdna4x_v4_stage_inputs_t cinPm4;
            gm_pack_v4_stage_inputs(&_slots, _zeroAddr, 0ull, 0ull, &cinPm4);
            cinPm4.log_buffer_addr = logAddr;
            const uint32_t *cIdxPm4 = [realPso rdna4V4ConstexprIndices];
            if (cIdxPm4) memcpy(cinPm4.constexpr_samp_idx, cIdxPm4, sizeof(cinPm4.constexpr_samp_idx));
            memcpy(cinPm4.vbuf_stride, _bufStrides, sizeof(cinPm4.vbuf_stride));
            if (_hasStageInRegion) {
                rdna4x_v4_pack_stage_in_region(cinPm4.stage_in_region,
                                               (uint32_t)_stageInRegion.origin.x, (uint32_t)_stageInRegion.origin.y, (uint32_t)_stageInRegion.origin.z,
                                               (uint32_t)_stageInRegion.size.width, (uint32_t)_stageInRegion.size.height, (uint32_t)_stageInRegion.size.depth);
            }
            const uint32_t z3Pm4[3] = { 0u, 0u, 0u };
            rdna4x_v4_pack_dispatch_region(cinPm4.dispatch_region, z3Pm4, effLocal, indirect ? z3Pm4 : pm4Threads, 0u);

            gm_pm4_aco_bindings_t acoBinds;
            memset(&acoBinds, 0, sizeof(acoBinds));
            acoBinds.is_indirect_dispatch = indirect ? true : false;
            acoBinds.is_compute_queue = true;
            acoBinds.grid_size[0] = pm4Groups[0];
            acoBinds.grid_size[1] = pm4Groups[1];
            acoBinds.grid_size[2] = pm4Groups[2];

            if (plan->nset0 > 0u) {
                if (!_set0Dirty && _pm4Set0CacheValid && _pm4Set0Dsl == dsl && _pm4Set0Plan == plan &&
                    _pm4Set0Va != 0ull && ((uint32_t)(_pm4Set0Va >> 32) == pm4Info.address32_hi)) {
                    acoBinds.set_vas[0] = _pm4Set0Va;
                    acoBinds.set_valid_mask = 1u;
                    memcpy(cinPm4.buf_desc_residual, _pm4Set0Residual, sizeof(_pm4Set0Residual));
                } else {
                    gm_db_slice_t set0Slice;
                    uint32_t set0BufIdx = 0u;
                    if (!gm_v4_fill_set0_desc_buf_slice(_dev, dsl, plan, NULL, NULL, &_slots,
                                                        NULL, NULL, &cinPm4, &set0Slice, &set0BufIdx) ||
                        !gm_db_slice_va_matches_hi(&set0Slice, pm4Info.address32_hi)) {
                        acoReady = NO;
                    } else {
                        acoBinds.set_vas[0] = (uint64_t)set0Slice.gpu_va;
                        acoBinds.set_valid_mask = 1u;
                        _pm4Set0Va = (uint64_t)set0Slice.gpu_va;
                        _pm4Set0Dsl = dsl;
                        _pm4Set0Plan = plan;
                        memcpy(_pm4Set0Residual, cinPm4.buf_desc_residual, sizeof(_pm4Set0Residual));
                        _pm4Set0CacheValid = YES;
                    }
                }
            }

            if (acoReady && pm4Info.user_sgpr_locs.indirect_descriptors.sgpr_idx >= 0) {
                const uint32_t dsMask = pm4Info.user_sgpr_locs.descriptor_sets_enabled;
                if (_pm4IndDescCacheValid && dsMask == _pm4IndDescMask &&
                    ((dsMask & ~1u) == 0u) && acoBinds.set_vas[0] == _pm4IndDescSet0Va &&
                    _pm4IndDescVa != 0ull && ((uint32_t)(_pm4IndDescVa >> 32) == pm4Info.address32_hi)) {
                    acoBinds.indirect_desc_va = _pm4IndDescVa;
                } else {
                    gm_db_slice_t indDescSlice;
                    uint32_t ptrTbl[RADV_DARWIN_COMPUTE_MAX_SETS];
                    memset(ptrTbl, 0, sizeof(ptrTbl));
                    for (uint32_t s = 0u; s < RADV_DARWIN_COMPUTE_MAX_SETS; ++s) {
                        if ((dsMask & (1u << s)) == 0u) continue;
                        if (((acoBinds.set_valid_mask >> s) & 1u) == 0u ||
                            acoBinds.set_vas[s] == 0ull ||
                            (uint32_t)(acoBinds.set_vas[s] >> 32) != pm4Info.address32_hi) {
                            acoReady = NO;
                            break;
                        }
                        ptrTbl[s] = (uint32_t)(acoBinds.set_vas[s] & 0xFFFFFFFFull);
                    }
                    if (acoReady &&
                        gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, sizeof(ptrTbl), &indDescSlice) &&
                        gm_db_slice_va_matches_hi(&indDescSlice, pm4Info.address32_hi) &&
                        indDescSlice.cpu_ptr != NULL) {
                        memcpy(indDescSlice.cpu_ptr, ptrTbl, sizeof(ptrTbl));
                        acoBinds.indirect_desc_va = (uint64_t)indDescSlice.gpu_va;
                        if ((dsMask & ~1u) == 0u) {
                            _pm4IndDescMask = dsMask;
                            _pm4IndDescSet0Va = acoBinds.set_vas[0];
                            _pm4IndDescVa = (uint64_t)indDescSlice.gpu_va;
                            _pm4IndDescCacheValid = YES;
                        } else {
                            _pm4IndDescCacheValid = NO;
                        }
                    } else {
                        acoReady = NO;
                    }
                }
            }

            uint8_t pbufPm4[RDNA4X_V4_MAX_PUSH_BYTES];
            memset(pbufPm4, 0, sizeof(pbufPm4));
            if (acoReady && spPm4 && (spPm4->npush > 0u || spPm4->has_tail_word)) {
                if (rdna4x_v4_pack_stage_push(spPm4, &cinPm4, pbufPm4, sizeof(pbufPm4), NULL, 0u) != 0) {
                    acoReady = NO;
                }
            }
            acoBinds.push_data = pbufPm4;
            acoBinds.push_data_size = (uint32_t)sizeof(pbufPm4);

            if (acoReady && pm4Info.user_sgpr_locs.push_constants.sgpr_idx >= 0) {
                uint32_t pcBytes = pm4Info.push_constant_size
                    ? pm4Info.push_constant_size
                    : (plan->push_range_offset + plan->push_range_size);
                if (pcBytes == 0u) pcBytes = 16u;
                if (pcBytes > sizeof(pbufPm4)) {
                    acoReady = NO;
                } else if (_pm4PcCacheValid && _pm4PcSize == pcBytes &&
                           _pm4PcVa != 0ull && ((uint32_t)(_pm4PcVa >> 32) == pm4Info.address32_hi) &&
                           memcmp(_pm4PcBytes, pbufPm4, pcBytes) == 0) {
                    acoBinds.push_const_va = _pm4PcVa;
                } else {
                    gm_db_slice_t pcSlice;
                    if (gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, pcBytes, &pcSlice) &&
                        gm_db_slice_va_matches_hi(&pcSlice, pm4Info.address32_hi) &&
                        pcSlice.cpu_ptr != NULL) {
                        memcpy(pcSlice.cpu_ptr, pbufPm4, pcBytes);
                        acoBinds.push_const_va = (uint64_t)pcSlice.gpu_va;
                        memcpy(_pm4PcBytes, pbufPm4, pcBytes);
                        _pm4PcSize = pcBytes;
                        _pm4PcVa = (uint64_t)pcSlice.gpu_va;
                        _pm4PcCacheValid = YES;
                    } else {
                        acoReady = NO;
                    }
                }
            }

            if (acoReady && pm4Info.user_sgpr_locs.cs_grid_size.sgpr_idx >= 0 &&
                (pm4Info.flags & RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR) == 0u) {
                if (indirect) {
                    uint64_t indVa = indBuf ? ([indBuf rdna4InternalGpuAddress] + (uint64_t)indOff) : 0ull;
                    if (indVa == 0ull || (indVa & 3ull) != 0ull) acoReady = NO;
                    else acoBinds.grid_size_va = indVa;
                } else if (_pm4GridCacheValid && _pm4GridVa != 0ull &&
                           _pm4GridVal[0] == pm4Groups[0] && _pm4GridVal[1] == pm4Groups[1] &&
                           _pm4GridVal[2] == pm4Groups[2]) {
                    acoBinds.grid_size_va = _pm4GridVa;
                } else {
                    gm_db_slice_t gsSlice;
                    if (gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, 16u, &gsSlice) &&
                        gsSlice.cpu_ptr != NULL && gsSlice.gpu_va != 0ull) {
                        memcpy(gsSlice.cpu_ptr, pm4Groups, sizeof(pm4Groups));
                        acoBinds.grid_size_va = (uint64_t)gsSlice.gpu_va;
                        _pm4GridVal[0] = pm4Groups[0];
                        _pm4GridVal[1] = pm4Groups[1];
                        _pm4GridVal[2] = pm4Groups[2];
                        _pm4GridVa = (uint64_t)gsSlice.gpu_va;
                        _pm4GridCacheValid = YES;
                    } else {
                        acoReady = NO;
                    }
                }
            }

            if (acoReady) {
                if (!_pm4Active) {
                    if (gm_pm4_compute_encoder_init_growable(
                            &_pm4Enc, RDNA4R.hotpathRouter.gc_version, 256u, 65536u) == GM_PM4_OK) {
                        _pm4Active = YES;
                    }
                }
                if (_pm4Active) {
                    if (indirect && (needSerialHazard || _pm4NeedsIndirectWb)) {
                        /* CP MEC indirect dispatch fetch reads via system scope: write back dirty
                         * GL2 lines (GL2_WB=1, GL2_INV=0) without evicting clean GL2 lines. */
                        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_INDIRECT);
                        gm_hazard_on_barrier(&_cb->_hazard, true);
                        _pendingSerialBarrier = NO;
                        _pm4NeedsIndirectWb = NO;
                    } else if (needSerialHazard) {
                        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
                        gm_hazard_on_barrier(&_cb->_hazard, false);
                        _pendingSerialBarrier = NO;
                    }
                    gm_pm4_status_t pst = gm_pm4_compute_set_aco_shader(&_pm4Enc, &pm4Info);
                    if (pst == GM_PM4_OK) {
                        pst = gm_pm4_compute_encode_aco_user_sgprs(&_pm4Enc, &pm4Info, &acoBinds, NULL);
                    }
                    if (pst == GM_PM4_OK) {
                        if (indirect && indBuf && [indBuf rdna4InternalGpuAddress] != 0ull) {
                            pst = gm_pm4_compute_dispatch_indirect(
                                &_pm4Enc, [indBuf rdna4InternalGpuAddress] + (uint64_t)indOff, false);
                        } else if (!indirect) {
                            pst = gm_pm4_compute_dispatch_direct(
                                &_pm4Enc, pm4Groups[0], pm4Groups[1], pm4Groups[2], false);
                        } else {
                            pst = GM_PM4_FALLBACK_RADV;
                        }
                    }
                    if (pst == GM_PM4_OK) {
                        [_cb rdna4Retain:realPso];
                        if (_set0Dirty) _set0SlicePlan = _set0AltPlan = NULL;
                        _set0Dirty = NO;
                        _pm4NeedsIndirectWb = YES;
                        gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
                        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
                        return;
                    }
                }
            }
            atomic_fetch_add_explicit(&RDNA4R.hotpathRouter.pm4_compute_fallbacks, 1ull, memory_order_relaxed);
        }
    }
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
        /* Ensure subsequent RADV dispatches record into a fresh post-PM4 sub-CB. */
        if (_cb && [_cb rdna4EnsureRecording]) {
            _vkCmd = [_cb vk];
            [self rdna4ResetComputeCache];
        }
    }

    /* Flush pending barriers from prior encoders (always strictly ordered in Metal, even for
     * MTLDispatchTypeConcurrent) plus intra-encoder serial dispatch hazards in a single barrier. */
    {
        [_cb rdna4FlushPendingBarrierForCompute:_vkCmd
                                   forceCompute:needSerialHazard
                                     concurrent:NO
                                       indirect:indirect
                                    indirectBuf:indBuf
                                    indirectOff:indOff];
        _pendingSerialBarrier = NO;
    }

    /* 1a. Try MLX Metal 3 dense FP16/BF16 GEMM (`steel_gemm_fused_*`) native GFX12 WMMA fast path. */
    if (!indirect && !exact && RDNA4R.coreDev.feats.cooperative_matrix && !RDNA4R.coreDev.is_ws) {
        const gm_mlx_wmma_kernel_info_t *mlxInfo = [realPso rdna4MlxWmmaInfo];
        if (gm_try_mlx_gemm_wmma(mlxInfo, &_st, _vkCmd, g, exact)) {
            [self rdna4ResetComputeCache];
            _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
            _dispatchedAny = YES;
            gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
            _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
            return;
        }
    }

    /* 1b. Try native GFX12 WMMA fast path (MPS Conv2D or dedicated WMMA kernel) when eligible. */
    if (!indirect && !exact && RDNA4R.coreDev.feats.cooperative_matrix &&
        RDNA4R.pipeMgr.wmma_policy.enabled && !RDNA4R.pipeMgr.wmma_policy.is_ws) {
        const garnet_mps_wmma_kernel_info_t *convInfo =
            (realPso->_fast.wmma.eligible && realPso->_fast.wmma.op_kind == GM_WMMA_OP_CONV_NHWC_FP32)
                ? &realPso->_fast.wmma.conv_info
                : [realPso rdna4MpsWmmaInfo];
        if (gm_try_mps_conv_wmma(convInfo, &_st, _dev, _vkCmd, g, exact)) {
            [self rdna4ResetComputeCache];
            _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
            _dispatchedAny = YES;
            gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
            _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
            return;
        }
        /* Only enter gm_wmma_dispatch_hook when a dedicated WMMA shader pipeline exists for the classified op;
         * GEMM / NCHW / FP16-NHWC ops without an embedded SPIR-V kernel fall back cleanly to the original shader. */
        if (realPso->_fast.wmma.eligible &&
            realPso->_fast.wmma.op_kind != GM_WMMA_OP_CONV_NHWC_FP32 &&
            realPso->_fast.base_pipeline != VK_NULL_HANDLE &&
            realPso->_fast.layout != VK_NULL_HANDLE) {
            gm_wmma_dispatch_req_t wreq;
            memset(&wreq, 0, sizeof(wreq));
            for (uint32_t i = 0u; i < 5u; ++i) {
                if ((_slots.buf_mask >> i) & 1u) {
                    wreq.bufs[i] = _slots.bufs[i].vk_buf;
                    wreq.offsets[i] = _slots.bufs[i].offset;
                    wreq.lengths[i] = _slots.bufs[i].length;
                    wreq.ids[i] = _slots.bufs[i].buf_id;
                }
            }
            if ((_st.bufMask >> 4u) & 1u && _st.buf[4].b &&
                !(_st.buf[4].b->_hasManaged && _st.buf[4].b->_managed.vram_dirty_for_host) &&
                [_st.buf[4].b contents]) {
                wreq.params_ptr = (const uint8_t *)[_st.buf[4].b contents] + _st.buf[4].off;
                wreq.params_len = (size_t)(_st.buf[4].len > _st.buf[4].off ? (_st.buf[4].len - _st.buf[4].off) : 0ull);
            }
            wreq.grid[0] = g[0]; wreq.grid[1] = g[1]; wreq.grid[2] = g[2];
            wreq.batch = g[2];
            const uint32_t outSlot = gm_wmma_op_is_gemm(realPso->_fast.wmma.op_kind) ? 3u : 2u;
            wreq.d_read_only = ((_slots.buf_mask >> outSlot) & 1u) ? _slots.bufs[outSlot].read_only : false;
            if (gm_wmma_dispatch_hook(&RDNA4R.pipeMgr, &realPso->_fast, &wreq, _vkCmd,
                                      realPso->_fast.base_pipeline, realPso->_fast.layout, NULL)) {
                [self rdna4ResetComputeCache];
                _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
                _dispatchedAny = YES;
                gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
                _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
                return;
            }
        }
    }

    uint32_t nom[3] = { l[0] ?: 1u, l[1] ?: 1u, l[2] ?: 1u };
    _local[0] = nom[0]; _local[1] = nom[1]; _local[2] = nom[2];

    if (_zeroAddr == 0ull) {
        RDNA4Buffer *zbInit = rdna4_dummy_buffer(_dev);
        _zeroAddr = zbInit ? [zbInit rdna4InternalGpuAddress] : 0ull;
    }
    rdna4x_v4_stage_inputs_t cin;
    gm_pack_v4_stage_inputs(&_slots, _zeroAddr, 0ull, 0ull, &cin);
    cin.log_buffer_addr = logAddr;
    const uint32_t *cIdx = [realPso rdna4V4ConstexprIndices];
    if (cIdx) memcpy(cin.constexpr_samp_idx, cIdx, sizeof(cin.constexpr_samp_idx));
    memcpy(cin.vbuf_stride, _bufStrides, sizeof(cin.vbuf_stride));
    if (_hasStageInRegion) {
        rdna4x_v4_pack_stage_in_region(cin.stage_in_region,
                                       (uint32_t)_stageInRegion.origin.x, (uint32_t)_stageInRegion.origin.y, (uint32_t)_stageInRegion.origin.z,
                                       (uint32_t)_stageInRegion.size.width, (uint32_t)_stageInRegion.size.height, (uint32_t)_stageInRegion.size.depth);
    }

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    const BOOL storageAlpha = !realPso->_indirectStorageImages &&
        ((realPso->_storageSlots[0] & _slots.storage_alpha_mask[0]) ||
         (realPso->_storageSlots[1] & _slots.storage_alpha_mask[1]));
    /* Specialize OpImageSparse* residency arms for bound sparse textures. */
    uint64_t sparseLo = 0ull, sparseHi = 0ull;
    gm_compute_sparse_masks(plan, &_st, &sparseLo, &sparseHi);

    /* 2. Indirect dispatch or fixed-local-size kernel (e.g., cooperative-matrix WMMA matmul2d). */
    if (indirect || [realPso mode] == 0) {
        const uint32_t z3[3] = { 0u, 0u, 0u };
        uint32_t effLocal[3] = { nom[0], nom[1], nom[2] };
        if ([realPso mode] == 0) {
            const uint32_t *fixed = [realPso nominalLocal];
            if (fixed && fixed[0] && fixed[1] && fixed[2]) {
                effLocal[0] = fixed[0]; effLocal[1] = fixed[1]; effLocal[2] = fixed[2];
            }
        }
        uint32_t groups[3] = { 0u, 0u, 0u }, wholeGrid[3] = { 0u, 0u, 0u };
        const rdna4x_v4_stage_plan_t *spFixed = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
        const BOOL takesRegion = rdna4x_v4_stage_has_push(spFixed, RDNA4X_V4_PF_DISPATCH_REGION) != 0;
        if (!indirect) {
            for (uint32_t d = 0u; d < 3u; ++d) groups[d] = exact ? (g[d] / effLocal[d] ?: 1u) : g[d];
            if (gm_compute_dispatch_split_on() &&
                gm_dispatch_needs_split(groups, RDNA4R.lim.maxComputeWorkGroupCount)) {
                /* A prebuilt kernel that reads WorkgroupId without a region cannot be offset. */
                if (!takesRegion) {
                    [_cb rdna4Fail:rdna4_err(63, @"fixed-size kernel cannot run more threadgroups than the device limit")];
                    return;
                }
                for (uint32_t d = 0u; d < 3u; ++d) {
                    if (__builtin_mul_overflow(groups[d], effLocal[d], &wholeGrid[d])) {
                        [_cb rdna4Fail:rdna4_err(63, @"compute dispatch thread count overflow")];
                        return;
                    }
                }
            }
        }
        /* A kernel that never reads its position has nothing to wrap. */
        if (indirect && takesRegion && gm_compute_indirect_fold_on() &&
            ![self rdna4RecordIndirectOverflow:plainPso emulSimd:emulSimd local:effLocal
                                        buffer:indBuf offset:indOff inputs:&cin]) {
            return;
        }
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, effLocal, wholeGrid, 0u);
        if (![self rdna4BindComputeV4Layout:layout dsl:dsl usePush:usePush plan:plan inputs:&cin]) {
            /* RADV makes the next dispatch conditional after an overflow span; do not submit an unrelated one. */
            if (indirect) [_cb rdna4Fail:rdna4_err(63, @"cannot bind the indirect dispatch")];
            return;
        }
        VkPipeline pipe = [realPso rdna4V4PipelineForLocal:effLocal multiRegion:NO tgLengths:_tgMemLen tgCount:_slots.tg_count
                                                  sparseLo:sparseLo sparseHi:sparseHi storageAlpha:storageAlpha];
        if (pipe == VK_NULL_HANDLE) {
            [_cb rdna4Fail:rdna4_err(63, @"failed to compile ABI v4 compute pipeline variant")];
            return;
        }
        if (pipe != _boundPipe && vk->cmd_bind_pipeline) {
            vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            _boundPipe = pipe;
        }
        _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
        if (indirect) {
            const uint64_t indVkBase = (uint64_t)[indBuf rdna4VkOffset];
            gm_compute_record_indirect_dispatch(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                                [indBuf vkBuffer], indVkBase + (uint64_t)indOff,
                                                indVkBase + (uint64_t)indBuf->_len,
                                                indBuf->_sm == MTLStorageModePrivate);
        } else if (vk->cmd_dispatch) {
            if (![self rdna4RecordDirectGroups:groups nominal:effLocal threads:wholeGrid flags:0u
                                        layout:layout dsl:dsl usePush:usePush plan:plan inputs:&cin]) {
                return;
            }
            _cb->_core.segment_work_mask |= GM_SEG_WORK_COMPUTE;
        }
        _dispatchedAny = YES;
        gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
        return;
    }

    /* 3. RT triangle trace pipeline fast path (when eligible). */
    uint32_t traceExtent[3] = { 0u, 0u, 0u };
    if (!storageAlpha && [realPso rdna4TraceExtent:g local:nom exact:exact extent:traceExtent]) {
        if ([_cb rdna4CurrentSegmentIsCompute] && ![self rdna4EnsureGfxForCompute]) return;
        const uint32_t z3[3] = { 0u, 0u, 0u };
        const uint32_t one3[3] = { 1u, 1u, 1u };
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, one3, traceExtent, 0u);
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
        uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
        memset(pushBuf, 0, sizeof(pushBuf));
        if (sp && rdna4x_v4_pack_stage_push(sp, &cin, pushBuf, sizeof(pushBuf), NULL, 0u) == 0 &&
            [realPso rdna4V4TraceCommand:_vkCmd cb:_cb dev:_dev stageState:&_st pushBuf:pushBuf extent:traceExtent]) {
            [self rdna4ResetComputeCache];
            _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
            _dispatchedAny = YES;
            gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
            _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
            return;
        }
    }

    /* 4. metal2vulkan-runtime compute dispatch (uniform or single-dispatch partial-TG / grid_tile). */
    uint32_t threads[3];
    for (uint32_t d = 0u; d < 3u; ++d) {
        if (exact) {
            threads[d] = g[d];
        } else if (__builtin_mul_overflow(g[d], nom[d], &threads[d])) {
            [_cb rdna4Fail:rdna4_err(63, @"compute dispatch thread count overflow")];
            return;
        }
    }
    if (threads[0] == 0u || threads[1] == 0u || threads[2] == 0u) return;

    const BOOL isRagged = exact &&
        ((threads[0] % nom[0]) != 0u || (threads[1] % nom[1]) != 0u || (threads[2] % nom[2]) != 0u);
    if (isRagged) {
        const rdna4x_v4_bind_plan_t *ptgPlan = NULL;
        VkPipelineLayout ptgLayout = VK_NULL_HANDLE;
        VkDescriptorSetLayout ptgDsl = VK_NULL_HANDLE;
        BOOL ptgPushDesc = NO;
        BOOL ptgIndirectStorage = NO;
        const uint64_t *ptgStorageSlots = NULL;
        const uint32_t *ptgCIdx = NULL;
        if (![realPso rdna4IsV4] ||
            ![realPso rdna4V4PreparePartialPlan:&ptgPlan layout:&ptgLayout dsl:&ptgDsl
                                       pushDesc:&ptgPushDesc indirectStorage:&ptgIndirectStorage
                                   storageSlots:&ptgStorageSlots constexprIndices:&ptgCIdx]) {
            [_cb rdna4Fail:rdna4_err(63, @"failed to prepare partial-threadgroup compute plan")];
            return;
        }
        gm2vrt_compute_dispatch_plan_t dplan;
        if (gm2vrt_plan_compute_threads(&RDNA4R.m2vrt.api, threads, nom,
                                        ptgPlan->uses_grid_tiles ? 0u : 1u, &dplan) != GM2VRT_OK) {
            [_cb rdna4Fail:rdna4_err(63, @"invalid ragged compute dispatch grid")];
            return;
        }
        const uint32_t *ptgNom = ptgPlan->uses_grid_tiles ? dplan.grid_tile : nom;
        const BOOL ptgStorageAlpha = !ptgIndirectStorage && ptgStorageSlots &&
            ((ptgStorageSlots[0] & _slots.storage_alpha_mask[0]) ||
             (ptgStorageSlots[1] & _slots.storage_alpha_mask[1]));
        uint64_t ptgSparseLo = 0ull, ptgSparseHi = 0ull;
        gm_compute_sparse_masks(ptgPlan, &_st, &ptgSparseLo, &ptgSparseHi);
        VkPipeline ptgPipe = [realPso rdna4V4PartialPipelineForLocal:dplan.workgroup_size multiRegion:YES
                                                           tgLengths:_tgMemLen tgCount:_slots.tg_count
                                                            sparseLo:ptgSparseLo sparseHi:ptgSparseHi
                                                        storageAlpha:ptgStorageAlpha];
        if (ptgPipe == VK_NULL_HANDLE) {
            [_cb rdna4Fail:rdna4_err(63, @"failed to compile partial-threadgroup compute pipeline")];
            return;
        }
        const uint32_t z3[3] = { 0u, 0u, 0u };
        if (ptgCIdx) memcpy(cin.constexpr_samp_idx, ptgCIdx, sizeof(cin.constexpr_samp_idx));
        else memset(cin.constexpr_samp_idx, 0, sizeof(cin.constexpr_samp_idx));
        cin.log_buffer_addr = ptgPlan->uses_shader_log ? gm_cb_log_buffer_addr(_cb) : 0ull;
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, ptgNom, threads, 1u);
        if (![self rdna4BindComputeV4Layout:ptgLayout dsl:ptgDsl usePush:ptgPushDesc plan:ptgPlan inputs:&cin]) {
            return;
        }
        if (ptgPipe != _boundPipe && vk->cmd_bind_pipeline) {
            vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, ptgPipe);
            _boundPipe = ptgPipe;
        }
        if (![self rdna4RecordDirectGroups:dplan.group_count nominal:ptgNom threads:threads flags:1u
                                    layout:ptgLayout dsl:ptgDsl usePush:ptgPushDesc plan:ptgPlan inputs:&cin]) {
            return;
        }
        _dispatchedAny = YES;
        _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
        gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
        return;
    }

    const uint32_t z3[3] = { 0u, 0u, 0u };
    const uint32_t groups[3] = {
        threads[0] / (nom[0] ?: 1u),
        threads[1] / (nom[1] ?: 1u),
        threads[2] / (nom[2] ?: 1u),
    };
    rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, nom, threads, 0u);
    if (![self rdna4BindComputeV4Layout:layout dsl:dsl usePush:usePush plan:plan inputs:&cin]) {
        return;
    }
    VkPipeline pipe = [realPso rdna4V4PipelineForLocal:nom multiRegion:NO
                                             tgLengths:_tgMemLen tgCount:_slots.tg_count
                                              sparseLo:sparseLo sparseHi:sparseHi storageAlpha:storageAlpha];
    if (pipe == VK_NULL_HANDLE) {
        [_cb rdna4Fail:rdna4_err(63, @"failed to compile compute pipeline variant")];
        return;
    }
    if (pipe != _boundPipe && vk->cmd_bind_pipeline) {
        vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        _boundPipe = pipe;
    }
    if (![self rdna4RecordDirectGroups:groups nominal:nom threads:threads flags:0u
                                layout:layout dsl:dsl usePush:usePush plan:plan inputs:&cin]) {
        return;
    }
    _dispatchedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
    gm_hazard_record_dispatch(&_cb->_hazard, &hzDisp);
    _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
}

- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    if (!grid.width || !grid.height || !grid.depth) return;
    uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:g local:l exact:NO indirect:NO indirectBuf:nil indirectOff:0];
}

- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)local {
    if (!threads.width || !threads.height || !threads.depth) return;
    uint32_t t[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:t local:l exact:YES indirect:NO indirectBuf:nil indirectOff:0];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)local {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib) return;
    [_cb rdna4Retain:ib];
    uint32_t g[3] = { 1u, 1u, 1u };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:g local:l exact:NO indirect:YES indirectBuf:ib indirectOff:indirectBufferOffset];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (_pm4Active) {
        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
        if (_cb) gm_hazard_on_barrier(&_cb->_hazard, false);
        _pendingSerialBarrier = NO;
        return;
    }
    [self rdna4ICBComputeBarrier];
    if (_cb) {
        if (_dispatchedAny) _cb->_pendingIndirectBarrierMask |= GARNET_SEG_DIRTY_COMPUTE;
        gm_hazard_on_barrier(&_cb->_hazard, false);
    }
    _pendingSerialBarrier = NO;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {
    (void)resources; (void)count;
    if (_pm4Active) {
        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
        if (_cb) gm_hazard_on_barrier(&_cb->_hazard, false);
        _pendingSerialBarrier = NO;
        return;
    }
    [self rdna4ICBComputeBarrier];
    if (_cb) {
        if (_dispatchedAny) _cb->_pendingIndirectBarrierMask |= GARNET_SEG_DIRTY_COMPUTE;
        gm_hazard_on_barrier(&_cb->_hazard, false);
    }
    _pendingSerialBarrier = NO;
}

- (void)updateFence:(id<MTLFence>)fence {
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
    }
    [_cb rdna4UpdateFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
    }
    [_cb rdna4WaitForFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_cb rdna4UseResource:resource usage:usage];
    if ([resource isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *t = (RDNA4Texture *)resource;
        gm_cb_attach_shadow_tex_wait(_cb, t,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        if (_cb->_core.ext_wait_count > 0u && _pm4Active) {
            (void)[self rdna4FlushNativePM4Compute];
            _pm4Fallback = YES;
        }
        if (gm_tex_incompatible_with_async_compute(t)) {
            if (![self rdna4EnsureGfxForCompute]) return;
        }
        const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
        rdna4_cb_sync_texture_upload(_cb, _vkCmd, t, isCompQ, _cb ? _cb->_core.cb_id : 0ull);
        const BOOL writable = ((usage & MTLResourceUsageWrite) != 0u) && rdna4_texture_shader_writable(t);
        if (writable) {
            [_cb rdna4IOWritten:t];
        }
        const VkImageLayout semLay = writable
            ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (_vkCmd != VK_NULL_HANDLE && ![t rdna4IsTexel] && t->_img != VK_NULL_HANDLE) {
            if (isCompQ) {
                rdna4_tex_to_compute(_vkCmd, t, semLay);
            } else {
                rdna4_tex_to(_vkCmd, t, semLay);
            }
        }
        if (writable) {
            rdna4_cb_mark_texture_written(_cb, t);
        }
    }
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [self useResource:resources[i] usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (heap) [_cb rdna4UseHeap:heap];
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}

- (void)rdna4ICBComputeBarrier {
    if (_vkCmd == VK_NULL_HANDLE || !RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange {
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer after endEncoding or after an earlier encode error"];
        return;
    }
    if (!indirectCommandBuffer || ![indirectCommandBuffer respondsToSelector:@selector(rdna4IsComputeICB)]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    id<GarnetComputeICBExecInternal> icb = (id<GarnetComputeICBExecInternal>)indirectCommandBuffer;
    if (![icb rdna4IsComputeICB]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer cannot execute a render indirect command buffer"];
        return;
    }
    [_cb rdna4MarkIndirectArgbufOrRT];
    if (![self rdna4EnsureGfxForCompute]) return;
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
        if ([_cb rdna4EnsureRecording]) _vkCmd = [_cb vk];
    }
    if ([_cb rdna4Error]) return;
    const gm_hazard_dispatch_t icbHz = { .wild_read = true, .wild_write = true, .indirect = true };
    const BOOL needIcbSerial = (_dispatchType == MTLDispatchTypeSerial) &&
        (_cb->_hazard.enabled
            ? (gm_hazard_needs_barrier(&_cb->_hazard, &icbHz) ? YES : NO)
            : (_pendingSerialBarrier || gm_hazard_needs_barrier(&_cb->_hazard, &icbHz)));
    [_cb rdna4FlushPendingBarrierForCompute:_vkCmd
                               forceCompute:needIcbSerial
                                 concurrent:NO
                                   indirect:YES];
    if ([icb rdna4UseGPUExecution]) {
        [self rdna4ResetComputeCache];
        _pendingSerialBarrier = NO;
        [icb rdna4ExecuteComputeGPUOnEncoder:self
                                 directRange:executionRange
                              indirectBuffer:nil
                              indirectOffset:0
                                 useIndirect:NO];
        _dispatchedAny = YES;
        gm_hazard_record_dispatch(&_cb->_hazard, &icbHz);
        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
        return;
    }
    NSString *problem = nil;
    RDNA4ComputePipelineState *parentPipeline = _pso;
    id parentReflection = _roReflection;
    RDNA4StageState parentState = _st;
    gm_stage_slots_t parentSlots = _slots;
    RDNA4RTStageSlots parentRt = _rt;
    NSUInteger parentTgBytes = _threadgroupBytes;
    NSUInteger parentTgLengths[32];
    uint32_t parentTgLen32[32];
    memcpy(parentTgLengths, _tgMemLengths, sizeof(parentTgLengths));
    memcpy(parentTgLen32, _tgMemLen, sizeof(parentTgLen32));
    MTLRegion parentStageIn = _stageInRegion;
    BOOL parentHasStageIn = _hasStageInRegion;
    [_cb rdna4RetainEncoded:icb];
    NSUInteger replayed = [icb rdna4ExecuteComputeOnEncoder:self range:executionRange reason:&problem];
    _pso = parentPipeline;
    _roReflection = parentReflection;
    _st = parentState;
    _slots = parentSlots;
    _rt = parentRt;
    [self rdna4OwnResource:_pso kind:RDNA4_RESOURCE_PIPELINE fragment:NO index:0];
    for (NSUInteger i = 0; i < 31u; ++i) {
        [self rdna4OwnResource:_st.buf[i].b kind:RDNA4_RESOURCE_BUFFER fragment:NO index:i];
        [self rdna4OwnResource:_rt.as[i] kind:RDNA4_RESOURCE_ACCEL fragment:NO index:i];
    }
    _threadgroupBytes = parentTgBytes;
    memcpy(_tgMemLengths, parentTgLengths, sizeof(_tgMemLengths));
    memcpy(_tgMemLen, parentTgLen32, sizeof(_tgMemLen));
    _stageInRegion = parentStageIn;
    _hasStageInRegion = parentHasStageIn;
    [self rdna4ResetComputeCache];
    if (problem) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"compute executeCommandsInBuffer [%lu,+%lu): %@",
                        (unsigned long)executionRange.location, (unsigned long)executionRange.length, problem]];
        return;
    }
    if (replayed > 0u) {
        _dispatchedAny = YES;
        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
    }
    RDNA4LOGR("compute executeCommandsInBuffer: replayed %lu command(s)", (unsigned long)replayed);
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: after endEncoding or after an earlier encode error"];
        return;
    }
    if (!indirectCommandBuffer || ![indirectCommandBuffer respondsToSelector:@selector(rdna4IsComputeICB)]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    id<GarnetComputeICBExecInternal> icb = (id<GarnetComputeICBExecInternal>)indirectCommandBuffer;
    if (![icb rdna4IsComputeICB]) {
        [_cb rdna4Fail:@"compute executeCommandsInBuffer:indirectBuffer: cannot execute a render indirect command buffer"];
        return;
    }
    [_cb rdna4MarkIndirectArgbufOrRT];
    if (![self rdna4EnsureGfxForCompute]) return;
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
        if ([_cb rdna4EnsureRecording]) _vkCmd = [_cb vk];
    }
    if ([_cb rdna4Error]) return;
    const gm_hazard_dispatch_t icbHz = { .wild_read = true, .wild_write = true, .indirect = true };
    const BOOL needIcbSerial = (_dispatchType == MTLDispatchTypeSerial) &&
        (_cb->_hazard.enabled
            ? (gm_hazard_needs_barrier(&_cb->_hazard, &icbHz) ? YES : NO)
            : (_pendingSerialBarrier || gm_hazard_needs_barrier(&_cb->_hazard, &icbHz)));
    [_cb rdna4FlushPendingBarrierForCompute:_vkCmd
                               forceCompute:needIcbSerial
                                 concurrent:NO
                                   indirect:YES];
    [self rdna4ResetComputeCache];
    _pendingSerialBarrier = NO;
    [icb rdna4ExecuteComputeGPUOnEncoder:self
                             directRange:NSMakeRange(0, 0)
                          indirectBuffer:indirectRangeBuffer
                          indirectOffset:indirectBufferOffset
                             useIndirect:YES];
    _dispatchedAny = YES;
    gm_hazard_record_dispatch(&_cb->_hazard, &icbHz);
    _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
    }
    if (_dispatchedAny) {
        if (_bufTexDirty.count && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
            BOOL needPre = YES;
            BOOL wroteBack = NO;
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf && ![bt rdna4IsTexel] && !gm_tex_is_buf_linear(bt) && !bt->_hostReadOnly) {
                    if (needPre && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier pre = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &pre, 0u, NULL, 0u, NULL);
                        needPre = NO;
                    }
                    (void)rdna4_ios_writeback_for_queue(_vkCmd, bt, YES, [_cb rdna4CurrentSegmentIsCompute]);
                    [_cb rdna4TouchManaged:bt->_parentBuf];
                    wroteBack = YES;
                }
            }
            [_bufTexDirty removeAllObjects];
            if (wroteBack) {
                [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
            }
        }
        [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_COMPUTE];
    }
    _pendingSerialBarrier = NO;
    if (_nCsbEnd) {
        BOOL cbOk = (_cb && ![_cb rdna4Error] && _vkCmd != VK_NULL_HANDLE);
        for (uint32_t k = 0u; k < _nCsbEnd; ++k) {
            if (cbOk && _csbEnd[k] && _csbEndIdx[k] != MTLCounterDontSample) {
                [_csbEnd[k] rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                           sampleIndex:_csbEndIdx[k] barrier:NO
                                            stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                                   who:"compute-pass-end"];
            }
            _csbEnd[k] = nil;
        }
        _nCsbEnd = 0u;
    }
    [_cb rdna4ArgumentCheckpoint];
    _ownedRes = nil;
    [super endEncoding];
}

- (void)dealloc {
    if (_pm4Active) {
        gm_pm4_compute_encoder_destroy(&_pm4Enc);
        _pm4Active = NO;
    }
}

@end

@implementation RDNA4BlitEncoder {
    RDNA4CounterSampleBuffer *_csbEnd[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    NSUInteger _csbEndIdx[RDNA4CNT_MAX_PASS_ATTACHMENTS];
    uint32_t _nCsbEnd;
    gm_pm4_blit_encoder_t _pm4BlitEnc;
    BOOL _pm4BlitActive;
    BOOL _pm4BlitFallback;
    BOOL _hasCounterSampling;
}

+ (void)load {
    const char *n[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4BlitEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    if (cb && [cb rdna4EnsureRecording]) {
        _vkCmd = [cb vk];
        [cb rdna4FlushPendingBarrierForTransferPreserveNative:YES];
    }
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb blit:(BOOL)blit {
    (void)blit;
    return [self initWithCB:cb];
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLBlitPassDescriptor *)d {
    self = [self initWithCB:cb];
    if (!self || !d) return self;
    if ([d respondsToSelector:@selector(sampleBufferAttachments)]) {
        MTLBlitPassSampleBufferAttachmentDescriptorArray *sbas = d.sampleBufferAttachments;
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLBlitPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = [att.sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class]
                ? (RDNA4CounterSampleBuffer *)att.sampleBuffer : nil;
            if (!csb || csb->_dev != _dev ||
                !gm_counter_index_ok(csb, att.startOfEncoderSampleIndex) ||
                !gm_counter_index_ok(csb, att.endOfEncoderSampleIndex)) {
                RDNA4LOG_WARN("blit pass: sampleBufferAttachments[%lu] invalid; refused", (unsigned long)k);
                _ended = YES;
                [super endEncoding];
                return nil;
            }
        }
        for (NSUInteger k = 0; sbas && k < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++k) {
            MTLBlitPassSampleBufferAttachmentDescriptor *att = sbas[k];
            if (!att || !att.sampleBuffer) continue;
            RDNA4CounterSampleBuffer *csb = (RDNA4CounterSampleBuffer *)att.sampleBuffer;
            if (att.startOfEncoderSampleIndex != MTLCounterDontSample && _vkCmd != VK_NULL_HANDLE) {
                _hasCounterSampling = YES;
                [csb rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                    sampleIndex:att.startOfEncoderSampleIndex barrier:NO
                                     stageFlags:VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                            who:"blit-pass-start"];
            }
            if (att.endOfEncoderSampleIndex != MTLCounterDontSample && _nCsbEnd < RDNA4CNT_MAX_PASS_ATTACHMENTS) {
                _hasCounterSampling = YES;
                _csbEnd[_nCsbEnd] = csb;
                _csbEndIdx[_nCsbEnd] = att.endOfEncoderSampleIndex;
                _nCsbEnd++;
            }
        }
    }
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }

static VkImageAspectFlags gm_blit_aspect_tex(RDNA4Texture *tex, const RDNA4Fmt *f, MTLBlitOption options) {
    return gm_tex_blit_copy_aspect(tex ? (uint32_t)tex->_pf : 0u,
                                   f ? f->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT,
                                   (options & MTLBlitOptionDepthFromDepthStencil) != 0u,
                                   (options & MTLBlitOptionStencilFromDepthStencil) != 0u);
}

typedef struct {
    __unsafe_unretained RDNA4CommandBuffer *cb;
    __unsafe_unretained id                  dev;
} gm_blit_ds_scratch_ctx_t;

static bool gm_blit_ds_scratch_alloc(void *ctx, uint64_t size, gm_sdma_scratch_slice_t *out_slice) {
    gm_blit_ds_scratch_ctx_t *sc = (gm_blit_ds_scratch_ctx_t *)ctx;
    if (!sc || !sc->cb || !sc->dev || !out_slice || size == 0ull || size > UINT64_MAX - 3ull) {
        return false;
    }
    const uint64_t alignedSize = (size + 3ull) & ~3ull;
    if (alignedSize > (uint64_t)NSUIntegerMax) return false;
    RDNA4Buffer *tmp = [[RDNA4Buffer alloc] initWithDevice:sc->dev
                                                    length:(NSUInteger)alignedSize
                                                   options:MTLResourceStorageModePrivate
                                                     error:NULL];
    if (!tmp) return false;
    const VkBuffer vkBuf = [tmp vkBuffer];
    const uint64_t vkOff = (uint64_t)[tmp rdna4VkOffset];
    if (vkBuf == VK_NULL_HANDLE || (vkOff & 3ull) != 0ull) return false;
    [sc->cb rdna4Retain:tmp];
    out_slice->buf = vkBuf;
    out_slice->offset = vkOff;
    out_slice->size = alignedSize;
    return true;
}

static BOOL gm_sdma_blit_env_disabled(void) {
    static BOOL s_disabled = YES;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *noAsync = garnet_getenv("GARNET_NO_ASYNC_SDMA");
        if (noAsync && strcmp(noAsync, "1") == 0) {
            s_disabled = YES;
            return;
        }
        const char *v = garnet_getenv("GARNET_SDMA_BLIT");
        const int enabled = garnet_radv_v021_sdma_blit_enabled(
            (rdna4_is_ws() || RDNA4R.coreDev.is_ws) ? 1 : 0,
            RDNA4R.asyncTransferOn ? 1 : 0,
            v);
        s_disabled = enabled ? NO : YES;
    });
    return s_disabled;
}

static BOOL gm_pm4_blit_encoder_can_try(RDNA4CommandBuffer *cb,
                                        BOOL hasCounterSampling,
                                        BOOL pm4Fallback,
                                        NSUInteger bufTexDirtyCount) {
    if (pm4Fallback || hasCounterSampling || bufTexDirtyCount > 0u) return NO;
    if (!cb || cb->_isMetal4 || [cb rdna4Error] != nil) return NO;
    if (cb->_eventSegments.count > 0u || cb->_core.ext_wait_count > 0u ||
        cb->_fenceWaits.count > 0u || cb->_fenceUpdates.count > 0u) return NO;
    if ([cb rdna4CurrentSegmentIsCompute] && (cb->_hasWork || cb->_core.segment_work_mask != 0u)) {
        return NO;
    }
    if (!RDNA4R.ok || !RDNA4R.hotpathRouter.pm4_compute_enabled ||
        !RDNA4R.hotpathRouter.dedicated_compute_queue_ok || RDNA4R.pm4CtxId == 0u) {
        return NO;
    }
    if (!RDNA4R.hotpathRouter.submit_ops.submit_ib_fn &&
        !RDNA4R.hotpathRouter.submit_ops.submit_ib_timeline_fn) {
        return NO;
    }
    return gm_pm4_blit_runtime_enabled("1", garnet_getenv("GARNET_NATIVE_PM4_BLIT")) ? YES : NO;
}

static void gm_fill_pm4_buf_tex_desc(gm_pm4_blit_tex_dir_t dir,
                                     RDNA4Buffer *buf,
                                     NSUInteger bufOff,
                                     NSUInteger bpr,
                                     NSUInteger bpi,
                                     RDNA4Texture *tex,
                                     const RDNA4Fmt *f,
                                     VkImageAspectFlags copyAspect,
                                     uint32_t bpp,
                                     uint32_t blockDim,
                                     NSUInteger slice,
                                     NSUInteger level,
                                     MTLOrigin origin,
                                     MTLSize size,
                                     MTLBlitOption options,
                                     BOOL dstReadOnly,
                                     gm_pm4_blit_buf_tex_desc_t *outDesc) {
    memset(outDesc, 0, sizeof(*outDesc));
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;

    const BOOL texLinear = (root != nil && gm_tex_is_buf_linear(root) &&
                            root->_parentBuf != nil && ![root rdna4IsTexel] &&
                            !tex->_isView && !root->_isView &&
                            root->_swizzlePacked == 0u &&
                            root->_parentLevel == 0u && root->_parentSlice == 0u);
    /* Fail closed on any tiled, optimal, or shared-VRAM texture to protect GFX12 Inline DCC. */
    const BOOL texHasDcc = (!texLinear || root->_ioAccelSharedVram ||
                            root->_vsOwned || root->_disp);

    uint64_t texVa = 0ull;
    uint64_t texBackingLen = 0ull;
    if (texLinear && root->_parentBuf) {
        const uint64_t pva = [root->_parentBuf rdna4InternalGpuAddress];
        const uint64_t poff = (uint64_t)root->_bufOff;
        if (pva != 0ull && poff <= (uint64_t)root->_parentBuf->_len &&
            poff <= UINT64_MAX - pva) {
            texVa = pva + poff;
            texBackingLen = (uint64_t)root->_parentBuf->_len - poff;
        }
    }

    const BOOL bufHostSync = (buf->_ios != NULL || (buf->_mem.hostImported && !buf->_mem.devLocal));
    const BOOL pbufHostSync = (root && root->_parentBuf &&
                               (root->_parentBuf->_ios != NULL ||
                                (root->_parentBuf->_mem.hostImported && !root->_parentBuf->_mem.devLocal)));
    const BOOL texHostSync = (root &&
                              (atomic_load_explicit(&root->_hicHostDirty, memory_order_acquire) ||
                               [root rdna4LinearNeedsInit] ||
                               root->_shadowWaitSem != VK_NULL_HANDLE));

    outDesc->gc_version             = RDNA4R.hotpathRouter.gc_version;
    outDesc->dir                    = dir;
    outDesc->buf_gpu_va             = [buf rdna4InternalGpuAddress];
    outDesc->buf_offset             = (uint64_t)bufOff;
    outDesc->buf_len                = (uint64_t)buf->_len;
    outDesc->buf_bytes_per_row      = (uint64_t)bpr;
    outDesc->buf_bytes_per_image    = (uint64_t)bpi;
    outDesc->tex_gpu_va             = texVa;
    outDesc->tex_backing_len        = texBackingLen;
    outDesc->tex_bytes_per_row      = root ? (uint64_t)root->_bufBpr : 0ull;
    outDesc->tex_width              = (uint32_t)tex->_w;
    outDesc->tex_height             = (uint32_t)tex->_h;
    outDesc->tex_depth              = (uint32_t)(tex->_d ?: 1u);
    outDesc->mip_level              = (uint32_t)(level + tex->_parentLevel);
    outDesc->array_slice            = (uint32_t)(slice + tex->_parentSlice);
    outDesc->sample_count           = (uint32_t)(tex->_samples ?: 1u);
    outDesc->bpp                    = bpp;
    outDesc->block_dim              = blockDim;
    outDesc->swizzle_mode           = texLinear ? 0u : 1u;
    outDesc->blit_options           = (uint32_t)options;
    outDesc->origin_x               = (uint32_t)origin.x;
    outDesc->origin_y               = (uint32_t)origin.y;
    outDesc->origin_z               = (uint32_t)origin.z;
    outDesc->extent_w               = (uint32_t)size.width;
    outDesc->extent_h               = (uint32_t)size.height;
    outDesc->extent_d               = (uint32_t)(size.depth ?: 1u);
    outDesc->tex_is_linear          = texLinear ? true : false;
    outDesc->tex_has_dcc            = texHasDcc ? true : false;
    outDesc->is_3d                  = (tex->_tt == MTLTextureType3D) ? true : false;
    outDesc->is_compressed          = ([tex isCompressed] || (root && [root isCompressed]) ||
                                       (f && ((f->flags & RDNA4F_BC) != 0u || f->blockDim > 1u))) ? true : false;
    outDesc->is_depth_stencil       = ([tex rdna4IsDS] || (root && [root rdna4IsDS]) ||
                                       tex->_pf == MTLPixelFormatX32_Stencil8 ||
                                       (copyAspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u)
                                          ? true : false;
    outDesc->is_planar_or_yuv       = gm_fmt_is_422((uint32_t)tex->_pf);
    outDesc->is_cross_format        = false;
    outDesc->is_iosurface           = ([tex rdna4IsIOS] || (root && ([root rdna4IsIOS] ||
                                       root->_ios != NULL || root->_iosLinear || root->_ioAccelSharedVram)))
                                          ? true : false;
    outDesc->dst_read_only          = dstReadOnly ? true : false;
    outDesc->needs_host_import_sync = (bufHostSync || pbufHostSync || texHostSync) ? true : false;
    outDesc->global_env_override    = RDNA4R.hotpathRouter.pm4_compute_enabled ? "1" : "0";
    outDesc->blit_env_override      = garnet_getenv("GARNET_NATIVE_PM4_BLIT");
}

- (BOOL)rdna4PM4BlitHasRoomForDwords:(uint32_t)estDw {
    const uint32_t maxDw = 65536u;
    const uint32_t tailDw = 32u; /* preamble + leave GL2 barrier + 8-dw NOP pad */
    if (estDw > maxDw - tailDw) return NO;
    if (_pm4BlitActive && _pm4BlitEnc.len_dw + estDw + tailDw > _pm4BlitEnc.max_dw) {
        return NO;
    }
    return YES;
}

- (BOOL)rdna4EnsurePM4BlitActive {
    if (_pm4BlitActive) return YES;
    if (!_cb || _cb->_eventSegments.count > 0u ||
        ([_cb rdna4CurrentSegmentIsCompute] && _cb->_core.segment_work_mask != 0u)) {
        return NO;
    }
    if (gm_pm4_blit_encoder_init_growable(&_pm4BlitEnc,
                                          RDNA4R.hotpathRouter.gc_version,
                                          GM_PM4_BLIT_QUEUE_COMPUTE,
                                          256u, 65536u) != GM_PM4_OK) {
        return NO;
    }
    if (!_cb || [_cb rdna4NotePM4BlitEnter:&_pm4BlitEnc] != GM_PM4_OK) {
        gm_pm4_blit_encoder_destroy(&_pm4BlitEnc);
        return NO;
    }
    _pm4BlitActive = YES;
    return YES;
}

- (BOOL)rdna4FlushNativePM4BlitForRadvFallback:(BOOL)reopenRadv {
    if (!_pm4BlitActive) return YES;
    if (_pm4BlitEnc.ops_emitted == 0u) {
        gm_pm4_blit_encoder_destroy(&_pm4BlitEnc);
        _pm4BlitActive = NO;
        if (reopenRadv) _pm4BlitFallback = YES;
        return YES;
    }
    BOOL queued = NO;
    if (_cb) {
        if ([_cb rdna4LeavePM4Blit:&_pm4BlitEnc] == GM_PM4_OK &&
            gm_pm4_blit_encoder_finalize(&_pm4BlitEnc) == GM_PM4_OK) {
            const uint32_t hwIp = (_pm4BlitEnc.queue == GM_PM4_BLIT_QUEUE_COMPUTE)
                ? RDNA4N_HW_IP_COMPUTE : RDNA4N_HW_IP_GFX;
            const BOOL isKgq = (_pm4BlitEnc.queue == GM_PM4_BLIT_QUEUE_GFX) ? YES : NO;
            queued = [_cb rdna4QueuePM4IB:_pm4BlitEnc.buf length:_pm4BlitEnc.len_dw
                                     hwIp:hwIp ctxId:RDNA4R.pm4CtxId isKgq:isKgq];
        }
        if (!queued) {
            [_cb rdna4Fail:rdna4_err(52, @"native PM4 blit segment enqueue failed")];
        }
    }
    gm_pm4_blit_encoder_destroy(&_pm4BlitEnc);
    _pm4BlitActive = NO;
    if (queued && reopenRadv && _cb) {
        _pm4BlitFallback = YES;
        if ([_cb rdna4EnsureRecording]) {
            _vkCmd = [_cb vk];
            [_cb rdna4FlushPM4BlitPostBarrierIfNeeded];
        } else {
            _vkCmd = VK_NULL_HANDLE;
            return NO;
        }
    } else if (queued && !reopenRadv) {
        _vkCmd = VK_NULL_HANDLE;
    }
    return queued;
}

- (void)rdna4EmitIntraBlitBarrierIfNeeded {
    if (!_transferWriteDirty || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            _vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 1u, &mb, 0u, NULL, 0u, NULL);
    }
    _transferWriteDirty = NO;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!sb || !db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(63, @"read-only NoCopy blit copy destination rejected")];
        return;
    }
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:db];
    [sb rdna4NotePreEncodeWrite:NO optimalTex:NO];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    if (gm_pm4_blit_encoder_can_try(_cb, _hasCounterSampling, _pm4BlitFallback, _bufTexDirty.count)) {
        const gm_pm4_blit_buf_copy_desc_t pm4Copy = {
            .gc_version             = RDNA4R.hotpathRouter.gc_version,
            .src_gpu_va             = [sb rdna4InternalGpuAddress],
            .src_offset             = (uint64_t)soff,
            .src_buffer_len         = (uint64_t)sb->_len,
            .dst_gpu_va             = [db rdna4InternalGpuAddress],
            .dst_offset             = (uint64_t)doff,
            .dst_buffer_len         = (uint64_t)db->_len,
            .size                   = (uint64_t)size,
            .dst_read_only          = db->_hostReadOnly ? true : false,
            .needs_host_import_sync = (sb->_ios != NULL || db->_ios != NULL ||
                                       (sb->_mem.hostImported && !sb->_mem.devLocal) ||
                                       (db->_mem.hostImported && !db->_mem.devLocal)) ? true : false,
            .global_env_override    = RDNA4R.hotpathRouter.pm4_compute_enabled ? "1" : "0",
            .blit_env_override      = garnet_getenv("GARNET_NATIVE_PM4_BLIT"),
        };
        if (gm_pm4_blit_classify_buf_copy(&pm4Copy) == GM_PM4_BLIT_OK) {
            const uint64_t pkts = ((uint64_t)size + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                                  (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
            const uint32_t estDw = (pkts <= 9000ull) ? (uint32_t)(pkts * GM_PM4_BLIT_DMA_PKT_DWORDS) : UINT32_MAX;
            if ([self rdna4PM4BlitHasRoomForDwords:estDw] &&
                [self rdna4EnsurePM4BlitActive] &&
                gm_pm4_blit_copy_buffer(&_pm4BlitEnc, &pm4Copy, NULL) == GM_PM4_OK) {
                [_cb rdna4NotePM4BlitWrite];
                _blittedAny = YES;
                return;
            }
        }
    }
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    const BOOL envDisabled = gm_sdma_blit_env_disabled();
    const gm_sdma_blit_caps_t sdmaCaps = gm_sdma_blit_caps_from_device(
        &RDNA4R.coreDev, RDNA4R.sdmaRingFlags, envDisabled ? true : false);
    const uint64_t srcVkBase = (uint64_t)[sb rdna4VkOffset];
    const uint64_t dstVkBase = (uint64_t)[db rdna4VkOffset];
    const gm_sdma_copy_req_t copyReq = {
        .src           = [sb vkBuffer],
        .src_off       = srcVkBase + (uint64_t)soff,
        .src_len       = srcVkBase + (uint64_t)sb->_len,
        .dst           = [db vkBuffer],
        .dst_off       = dstVkBase + (uint64_t)doff,
        .dst_len       = dstVkBase + (uint64_t)db->_len,
        .copy_size     = (uint64_t)size,
        .dst_read_only = db->_hostReadOnly ? true : false,
        .src_host_only = (sb->_mem.hostImported && !sb->_mem.devLocal) ? true : false,
        .dst_host_only = (db->_mem.hostImported && !db->_mem.devLocal) ? true : false,
    };
    /* Keep buffer copies pipelined on the CB's Vulkan command buffer (never block CPU mid-encode). */
    [self rdna4EmitIntraBlitBarrierIfNeeded];
    (void)gm_sdma_blit_record_copy(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                   &sdmaCaps, &copyReq, NULL, NULL, NULL, NULL);
    _blittedAny = YES;
    _transferWriteDirty = YES;
}

- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)val {
    RDNA4Buffer *db = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (!db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(64, @"read-only NoCopy blit fill destination rejected")];
        return;
    }
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    if (gm_pm4_blit_encoder_can_try(_cb, _hasCounterSampling, _pm4BlitFallback, _bufTexDirty.count)) {
        const gm_pm4_blit_buf_fill_desc_t pm4Fill = {
            .gc_version             = RDNA4R.hotpathRouter.gc_version,
            .dst_gpu_va             = [db rdna4InternalGpuAddress],
            .dst_offset             = (uint64_t)range.location,
            .dst_buffer_len         = (uint64_t)db->_len,
            .size                   = (uint64_t)range.length,
            .value                  = val,
            .dst_read_only          = db->_hostReadOnly ? true : false,
            .needs_host_import_sync = (db->_ios != NULL ||
                                       (db->_mem.hostImported && !db->_mem.devLocal)) ? true : false,
            .global_env_override    = RDNA4R.hotpathRouter.pm4_compute_enabled ? "1" : "0",
            .blit_env_override      = garnet_getenv("GARNET_NATIVE_PM4_BLIT"),
        };
        if (gm_pm4_blit_classify_buf_fill(&pm4Fill) == GM_PM4_BLIT_OK) {
            const uint64_t pkts = ((uint64_t)range.length + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                                  (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
            const uint32_t estDw = (pkts <= 9000ull) ? (uint32_t)(pkts * GM_PM4_BLIT_DMA_PKT_DWORDS) : UINT32_MAX;
            if ([self rdna4PM4BlitHasRoomForDwords:estDw] &&
                [self rdna4EnsurePM4BlitActive] &&
                gm_pm4_blit_fill_buffer(&_pm4BlitEnc, &pm4Fill, NULL) == GM_PM4_OK) {
                [_cb rdna4NotePM4BlitWrite];
                _blittedAny = YES;
                return;
            }
        }
    }
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    const uint64_t dstVkBase = (uint64_t)[db rdna4VkOffset];
    const uint64_t dstVkOff = dstVkBase + (uint64_t)range.location;
    const uint64_t dstVkLen = dstVkBase + (uint64_t)db->_len;
    if (((dstVkOff & 3u) != 0u || (range.length & 3u) != 0u) && range.length > 0u) {
        uint8_t pat8[8];
        memset(pat8, val, sizeof(pat8));
        RDNA4Buffer *stgBuf = nil;
        NSUInteger stgOff = 0u;
        if ([_cb rdna4Bytes:pat8 length:sizeof(pat8) buffer:&stgBuf offset:&stgOff] && stgBuf) {
            [self rdna4EmitIntraBlitBarrierIfNeeded];
            gm_blit_record_fill_buffer_staged(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                              [db vkBuffer], dstVkOff, dstVkLen,
                                              db->_hostReadOnly ? true : false, (uint64_t)range.length, val,
                                              [stgBuf vkBuffer], (uint64_t)[stgBuf rdna4VkOffset] + (uint64_t)stgOff);
            _blittedAny = YES;
            _transferWriteDirty = YES;
            return;
        }
    }
    [self rdna4EmitIntraBlitBarrierIfNeeded];
    gm_blit_record_fill_buffer(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                               [db vkBuffer], dstVkOff, dstVkLen,
                               db->_hostReadOnly ? true : false, (uint64_t)range.length, val);
    _blittedAny = YES;
    _transferWriteDirty = YES;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!sb || !dt || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(65, @"read-only NoCopy blit texture destination rejected")];
        return;
    }
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:dt];
    [_cb rdna4TouchManaged:sb];
    const RDNA4Fmt *f = dt->_fmt ?: rdna4_fmt(dt->_pf);
    const VkImageAspectFlags copyAspect = gm_blit_aspect_tex(dt, f, options);
    const uint32_t bpp = gm_tex_copy_bpp(f ? f->vk : VK_FORMAT_UNDEFINED, f ? f->bpp : 0u, copyAspect);
    const uint32_t bd = (f && f->blockDim) ? f->blockDim : 1u;
    if (gm_pm4_blit_encoder_can_try(_cb, _hasCounterSampling, _pm4BlitFallback, _bufTexDirty.count)) {
        RDNA4Texture *drootPm4 = dt;
        while (drootPm4 && drootPm4->_parentTex) drootPm4 = drootPm4->_parentTex;
        if (drootPm4 && gm_tex_is_buf_linear(drootPm4) && drootPm4->_parentBuf != nil &&
            !drootPm4->_hostReadOnly && !drootPm4->_parentBuf->_hostReadOnly) {
            gm_pm4_blit_buf_tex_desc_t pm4Bt;
            gm_pm4_blit_buf_tex_plan_t pm4Plan;
            gm_fill_pm4_buf_tex_desc(GM_PM4_BLIT_DIR_BUF_TO_TEX, sb, soff, bpr, bpi,
                                     dt, f, copyAspect, bpp, bd, slice, level, origin, size,
                                     options, dt->_hostReadOnly || drootPm4->_parentBuf->_hostReadOnly,
                                     &pm4Bt);
            if (gm_pm4_blit_classify_buf_tex(&pm4Bt, &pm4Plan) == GM_PM4_BLIT_OK) {
                const uint64_t pkts = pm4Plan.coalesced_1d
                    ? ((pm4Plan.total_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                       (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
                    : (((pm4Plan.row_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                        (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES) * (uint64_t)pm4Plan.row_count);
                const uint32_t estDw = (pkts <= 9000ull) ? (uint32_t)(pkts * GM_PM4_BLIT_DMA_PKT_DWORDS) : UINT32_MAX;
                if ([self rdna4PM4BlitHasRoomForDwords:estDw] &&
                    [self rdna4EnsurePM4BlitActive] &&
                    gm_pm4_blit_copy_buf_tex(&_pm4BlitEnc, &pm4Bt, NULL) == GM_PM4_OK) {
                    [sb rdna4NotePreEncodeWrite:NO optimalTex:NO];
                    [drootPm4->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
                    [_cb rdna4TouchManaged:drootPm4->_parentBuf];
                    [_cb rdna4NotePM4BlitWrite];
                    rdna4_cb_mark_texture_written(_cb, dt);
                    _blittedAny = YES;
                    return;
                }
            }
        }
    }
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    if (gm_tex_incompatible_with_async_compute(dt)) {
        if (!gm_enc_fallback_to_gfx_if_compute(_cb, &_vkCmd)) return;
    }
    [_cb rdna4IOWritten:dt];
    {
        RDNA4Texture *droot = dt;
        while (droot && droot->_parentTex) droot = droot->_parentTex;
        if (droot && droot->_parentBuf && ![droot rdna4IsTexel] && !droot->_hostReadOnly) {
            if (gm_tex_is_buf_linear(droot)) {
                [droot->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
                [_cb rdna4TouchManaged:droot->_parentBuf];
            } else {
                if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
                if (![_bufTexDirty containsObject:droot]) [_bufTexDirty addObject:droot];
            }
        }
    }
    const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
    const BOOL fullLvl0 = (level == 0u && slice == 0u &&
                           origin.x == 0u && origin.y == 0u && origin.z == 0u &&
                           size.width == dt->_w && size.height == dt->_h &&
                           (size.depth ?: 1u) == (dt->_d ?: 1u));
    if (!fullLvl0) {
        rdna4_cb_sync_texture_upload(_cb, _vkCmd, dt, isCompQ, _cb ? _cb->_core.cb_id : 0ull);
    }
    [_cb rdna4TouchLinearTexture:dt];
    VkImageLayout dstLay = rdna4_use_layout(dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (isCompQ) rdna4_tex_to_compute(_vkCmd, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    else rdna4_tex_to(_vkCmd, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    const BOOL envDisabled = gm_sdma_blit_env_disabled();
    const gm_sdma_blit_caps_t sdmaCaps = gm_sdma_blit_caps_from_device(
        &RDNA4R.coreDev, RDNA4R.sdmaRingFlags, envDisabled ? true : false);
    const uint64_t srcVkBase = (uint64_t)[sb rdna4VkOffset];
    uint64_t srcVkOff = 0ull, srcVkLen = 0ull;
    if (__builtin_add_overflow(srcVkBase, (uint64_t)soff, &srcVkOff) ||
        __builtin_add_overflow(srcVkBase, (uint64_t)sb->_len, &srcVkLen)) {
        [_cb rdna4Fail:rdna4_err(70, @"blit buffer-to-texture offset overflow")];
        return;
    }
    gm_blit_ds_scratch_ctx_t dsScratch = { .cb = _cb, .dev = _dev };
    const bool isDS = ([dt rdna4IsDS] || dt->_pf == MTLPixelFormatX32_Stencil8 ||
                       (copyAspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u);
    RDNA4Texture *drootDcc = dt;
    while (drootDcc && drootDcc->_parentTex) drootDcc = drootDcc->_parentTex;
    const bool dstHasDcc = (!drootDcc || !gm_tex_is_buf_linear(drootDcc) ||
                            drootDcc->_ioAccelSharedVram || drootDcc->_vsOwned || drootDcc->_disp);
    const gm_sdma_buf_tex_req_t btReq = {
        .dir              = GM_SDMA_DIR_BUF_TO_TEX,
        .buf              = [sb vkBuffer],
        .buf_off          = srcVkOff,
        .buf_len          = srcVkLen,
        .bytes_per_row    = (uint64_t)bpr,
        .bytes_per_image  = (uint64_t)bpi,
        .img              = dt->_img,
        .img_vk_fmt       = f ? f->vk : VK_FORMAT_UNDEFINED,
        .img_layout       = dstLay,
        .aspect_mask      = copyAspect,
        .mip_level        = (uint32_t)(level + dt->_parentLevel),
        .array_slice      = (uint32_t)(slice + dt->_parentSlice),
        .origin_x         = (int32_t)origin.x,
        .origin_y         = (int32_t)origin.y,
        .origin_z         = (int32_t)origin.z,
        .width            = (uint32_t)(size.width ?: 1),
        .height           = (uint32_t)(size.height ?: 1),
        .depth            = (uint32_t)(size.depth ?: 1),
        .bpp              = bpp,
        .block_dim        = bd,
        .sample_count     = (uint32_t)(dt->_samples ?: 1u),
        .is_3d            = (dt->_tt == MTLTextureType3D) ? true : false,
        .is_depth_stencil = isDS,
        .img_has_dcc      = dstHasDcc,
        .dst_read_only    = dt->_hostReadOnly ? true : false,
        .host_only        = (sb->_mem.hostImported && !sb->_mem.devLocal) ? true : false,
        .scratch_alloc    = gm_blit_ds_scratch_alloc,
        .scratch_ctx      = &dsScratch,
    };
    [self rdna4EmitIntraBlitBarrierIfNeeded];
    gm_sdma_buf_tex_plan_t btPlan = { 0 };
    if (!gm_sdma_blit_record_buf_tex(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                     &sdmaCaps, &btReq, NULL, NULL, NULL, &btPlan)) {
        if (btPlan.needs_ds_align_staging && _cb->_core.error_code == -ENOMEM) {
            [_cb rdna4Fail:rdna4_err(70, @"unaligned depth/stencil staging buffer allocation failed")];
        }
        return;
    }
    rdna4_cb_mark_texture_written(_cb, dt);
    _blittedAny = YES;
    _transferWriteDirty = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:soff sourceBytesPerRow:bpr sourceBytesPerImage:bpi
              sourceSize:size toTexture:dst destinationSlice:slice destinationLevel:level
       destinationOrigin:origin options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!st || !db || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(66, @"read-only NoCopy blit readback buffer destination rejected")];
        return;
    }
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    const RDNA4Fmt *f = st->_fmt ?: rdna4_fmt(st->_pf);
    const VkImageAspectFlags copyAspect = gm_blit_aspect_tex(st, f, options);
    const uint32_t bpp = gm_tex_copy_bpp(f ? f->vk : VK_FORMAT_UNDEFINED, f ? f->bpp : 0u, copyAspect);
    const uint32_t bd = (f && f->blockDim) ? f->blockDim : 1u;
    {
        RDNA4Texture *sroot = st;
        while (sroot && sroot->_parentTex) sroot = sroot->_parentTex;
        if (sroot && gm_tex_parent_buf_should_touch_managed(sroot->_parentBuf != nil)) {
            [_cb rdna4TouchManaged:sroot->_parentBuf];
        }
        if (gm_pm4_blit_encoder_can_try(_cb, _hasCounterSampling, _pm4BlitFallback, _bufTexDirty.count) &&
            sroot && gm_tex_is_buf_linear(sroot) && sroot->_parentBuf != nil) {
            gm_pm4_blit_buf_tex_desc_t pm4Bt;
            gm_pm4_blit_buf_tex_plan_t pm4Plan;
            gm_fill_pm4_buf_tex_desc(GM_PM4_BLIT_DIR_TEX_TO_BUF, db, doff, bpr, bpi,
                                     st, f, copyAspect, bpp, bd, slice, level, origin, size,
                                     options, db->_hostReadOnly, &pm4Bt);
            if (gm_pm4_blit_classify_buf_tex(&pm4Bt, &pm4Plan) == GM_PM4_BLIT_OK) {
                const uint64_t pkts = pm4Plan.coalesced_1d
                    ? ((pm4Plan.total_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                       (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES)
                    : (((pm4Plan.row_bytes + (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES - 1ull) /
                        (uint64_t)GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES) * (uint64_t)pm4Plan.row_count);
                const uint32_t estDw = (pkts <= 9000ull) ? (uint32_t)(pkts * GM_PM4_BLIT_DMA_PKT_DWORDS) : UINT32_MAX;
                if ([self rdna4PM4BlitHasRoomForDwords:estDw] &&
                    [self rdna4EnsurePM4BlitActive] &&
                    gm_pm4_blit_copy_buf_tex(&_pm4BlitEnc, &pm4Bt, NULL) == GM_PM4_OK) {
                    [sroot->_parentBuf rdna4NotePreEncodeWrite:NO optimalTex:NO];
                    [_cb rdna4NotePM4BlitWrite];
                    _blittedAny = YES;
                    return;
                }
            }
        }
    }
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    [_cb rdna4TouchLinearTexture:st];
    gm_cb_attach_shadow_tex_wait(_cb, st,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (gm_tex_incompatible_with_async_compute(st)) {
        if (!gm_enc_fallback_to_gfx_if_compute(_cb, &_vkCmd)) return;
    }
    const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
    rdna4_cb_sync_texture_upload(_cb, _vkCmd, st, isCompQ, _cb ? _cb->_core.cb_id : 0ull);
    VkImageLayout srcLay = rdna4_use_layout(st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    if (isCompQ) rdna4_tex_to_compute(_vkCmd, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    else rdna4_tex_to(_vkCmd, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const BOOL envDisabled = gm_sdma_blit_env_disabled();
    const gm_sdma_blit_caps_t sdmaCaps = gm_sdma_blit_caps_from_device(
        &RDNA4R.coreDev, RDNA4R.sdmaRingFlags, envDisabled ? true : false);
    const uint64_t dstVkBase = (uint64_t)[db rdna4VkOffset];
    uint64_t dstVkOff = 0ull, dstVkLen = 0ull;
    if (__builtin_add_overflow(dstVkBase, (uint64_t)doff, &dstVkOff) ||
        __builtin_add_overflow(dstVkBase, (uint64_t)db->_len, &dstVkLen)) {
        [_cb rdna4Fail:rdna4_err(70, @"blit texture-to-buffer offset overflow")];
        return;
    }
    gm_blit_ds_scratch_ctx_t dsScratch = { .cb = _cb, .dev = _dev };
    const bool isDS = ([st rdna4IsDS] || st->_pf == MTLPixelFormatX32_Stencil8 ||
                       (copyAspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) != 0u);
    RDNA4Texture *srootDcc = st;
    while (srootDcc && srootDcc->_parentTex) srootDcc = srootDcc->_parentTex;
    const bool srcHasDcc = (!srootDcc || !gm_tex_is_buf_linear(srootDcc) ||
                            srootDcc->_ioAccelSharedVram || srootDcc->_vsOwned || srootDcc->_disp);
    const gm_sdma_buf_tex_req_t btReq = {
        .dir              = GM_SDMA_DIR_TEX_TO_BUF,
        .buf              = [db vkBuffer],
        .buf_off          = dstVkOff,
        .buf_len          = dstVkLen,
        .bytes_per_row    = (uint64_t)bpr,
        .bytes_per_image  = (uint64_t)bpi,
        .img              = st->_img,
        .img_vk_fmt       = f ? f->vk : VK_FORMAT_UNDEFINED,
        .img_layout       = srcLay,
        .aspect_mask      = copyAspect,
        .mip_level        = (uint32_t)(level + st->_parentLevel),
        .array_slice      = (uint32_t)(slice + st->_parentSlice),
        .origin_x         = (int32_t)origin.x,
        .origin_y         = (int32_t)origin.y,
        .origin_z         = (int32_t)origin.z,
        .width            = (uint32_t)(size.width ?: 1),
        .height           = (uint32_t)(size.height ?: 1),
        .depth            = (uint32_t)(size.depth ?: 1),
        .bpp              = bpp,
        .block_dim        = bd,
        .sample_count     = (uint32_t)(st->_samples ?: 1u),
        .is_3d            = (st->_tt == MTLTextureType3D) ? true : false,
        .is_depth_stencil = isDS,
        .img_has_dcc      = srcHasDcc,
        .dst_read_only    = db->_hostReadOnly ? true : false,
        .host_only        = (db->_mem.hostImported && !db->_mem.devLocal) ? true : false,
        .scratch_alloc    = gm_blit_ds_scratch_alloc,
        .scratch_ctx      = &dsScratch,
    };
    [self rdna4EmitIntraBlitBarrierIfNeeded];
    gm_sdma_buf_tex_plan_t btPlan = { 0 };
    if (!gm_sdma_blit_record_buf_tex(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                     &sdmaCaps, &btReq, NULL, NULL, NULL, &btPlan)) {
        if (btPlan.needs_ds_align_staging && _cb->_core.error_code == -ENOMEM) {
            [_cb rdna4Fail:rdna4_err(70, @"unaligned depth/stencil staging buffer allocation failed")];
        }
        return;
    }
    _blittedAny = YES;
    _transferWriteDirty = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
                 toBuffer:dst destinationOffset:doff destinationBytesPerRow:bpr
 destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin
                options:(MTLBlitOption)options {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(67, @"read-only NoCopy texture-to-texture destination rejected")];
        return;
    }
    RDNA4Texture *sroot = st;
    while (sroot->_parentTex) sroot = sroot->_parentTex;
    RDNA4Texture *droot = dt;
    while (droot->_parentTex) droot = droot->_parentTex;
    const RDNA4Fmt *sf = st->_fmt ?: rdna4_fmt(st->_pf);
    const RDNA4Fmt *df = dt->_fmt ?: rdna4_fmt(dt->_pf);
    const VkImageAspectFlags srcCopyAspect = gm_blit_aspect_tex(st, sf, options);
    const VkImageAspectFlags dstCopyAspect = gm_blit_aspect_tex(dt, df, options);
    const VkImageAspectFlags srcValidAspects =
        (st->_isView && st->_pf == MTLPixelFormatX32_Stencil8)
            ? VK_IMAGE_ASPECT_STENCIL_BIT
            : (sf ? sf->barrierAspect : st->_aspects);
    const VkImageAspectFlags dstValidAspects =
        (dt->_isView && dt->_pf == MTLPixelFormatX32_Stencil8)
            ? VK_IMAGE_ASPECT_STENCIL_BIT
            : (df ? df->barrierAspect : dt->_aspects);
    const gm_blit_copy_image_params_t cp = {
        .src_has_image       = (st->_img != VK_NULL_HANDLE),
        .dst_has_image       = (dt->_img != VK_NULL_HANDLE),
        .src_is_texel        = ([st rdna4IsTexel] || [sroot rdna4IsTexel]) ? true : false,
        .dst_is_texel        = ([dt rdna4IsTexel] || [droot rdna4IsTexel]) ? true : false,
        .src_vk_fmt          = sf ? sf->vk : VK_FORMAT_UNDEFINED,
        .dst_vk_fmt          = df ? df->vk : VK_FORMAT_UNDEFINED,
        .src_valid_aspects   = srcValidAspects,
        .dst_valid_aspects   = dstValidAspects,
        .src_copy_aspect     = srcCopyAspect,
        .dst_copy_aspect     = dstCopyAspect,
        .src_bytes_per_block = sf ? sf->bpp : 0u,
        .dst_bytes_per_block = df ? df->bpp : 0u,
        .src_block_dim       = (sf && sf->blockDim) ? sf->blockDim : 1u,
        .dst_block_dim       = (df && df->blockDim) ? df->blockDim : 1u,
        .src_samples         = (uint32_t)(st->_samples ?: 1u),
        .dst_samples         = (uint32_t)(dt->_samples ?: 1u),
        .src_width           = (uint32_t)st->_w,
        .src_height          = (uint32_t)st->_h,
        .src_depth           = (uint32_t)st->_d,
        .src_mips            = (uint32_t)st->_mips,
        .src_layers          = (uint32_t)(st->_arr ?: 1u),
        .src_parent_level    = (uint32_t)st->_parentLevel,
        .src_parent_slice    = (uint32_t)st->_parentSlice,
        .src_root_mips       = (uint32_t)sroot->_mips,
        .src_root_layers     = (uint32_t)(sroot->_arr ?: 1u),
        .dst_width           = (uint32_t)dt->_w,
        .dst_height          = (uint32_t)dt->_h,
        .dst_depth           = (uint32_t)dt->_d,
        .dst_mips            = (uint32_t)dt->_mips,
        .dst_layers          = (uint32_t)(dt->_arr ?: 1u),
        .dst_parent_level    = (uint32_t)dt->_parentLevel,
        .dst_parent_slice    = (uint32_t)dt->_parentSlice,
        .dst_root_mips       = (uint32_t)droot->_mips,
        .dst_root_layers     = (uint32_t)(droot->_arr ?: 1u),
        .src_slice           = (uint64_t)sSlice,
        .src_level           = (uint64_t)sLevel,
        .src_ox              = (uint64_t)sOrigin.x,
        .src_oy              = (uint64_t)sOrigin.y,
        .src_oz              = (uint64_t)sOrigin.z,
        .dst_slice           = (uint64_t)dSlice,
        .dst_level           = (uint64_t)dLevel,
        .dst_ox              = (uint64_t)dOrigin.x,
        .dst_oy              = (uint64_t)dOrigin.y,
        .dst_oz              = (uint64_t)dOrigin.z,
        .ext_w               = (uint64_t)size.width,
        .ext_h               = (uint64_t)size.height,
        .ext_d               = (uint64_t)size.depth,
    };
    if (!gm_blit_copy_image_compatible(&cp)) return;
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:dt];
    if (gm_tex_incompatible_with_async_compute(st) || gm_tex_incompatible_with_async_compute(dt)) {
        if (!gm_enc_fallback_to_gfx_if_compute(_cb, &_vkCmd)) return;
    }
    [_cb rdna4IOWritten:dt];
    {
        if (gm_tex_parent_buf_should_touch_managed(sroot->_parentBuf != nil)) {
            [_cb rdna4TouchManaged:sroot->_parentBuf];
        }
        if (droot->_parentBuf) {
            const BOOL dParentRo = droot->_hostReadOnly || droot->_parentBuf->_hostReadOnly;
            const gm_buf_tex_write_action_t wa = gm_tex_parent_buf_write_action(
                true,
                gm_tex_is_buf_linear(droot) ? true : false,
                [droot rdna4IsTexel] ? true : false,
                dParentRo ? true : false);
            if (wa == GM_BUF_TEX_WRITE_DIRECT_BUF) {
                [droot->_parentBuf rdna4NotePreEncodeWrite:YES optimalTex:NO];
                [_cb rdna4TouchManaged:droot->_parentBuf];
            } else if (wa == GM_BUF_TEX_WRITE_STAGE_IMG) {
                if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
                if (![_bufTexDirty containsObject:droot]) [_bufTexDirty addObject:droot];
            }
        }
    }
    [_cb rdna4TouchLinearTexture:st];
    [_cb rdna4TouchLinearTexture:dt];
    gm_cb_attach_shadow_tex_wait(_cb, st,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT);
    const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
    const uint64_t cbId = _cb->_core.cb_id;
    BOOL sameImg = (st->_img == dt->_img);
    rdna4_cb_sync_texture_upload(_cb, _vkCmd, st, isCompQ, cbId);
    const BOOL fullDst = (dLevel + dt->_parentLevel == 0u && dSlice + dt->_parentSlice == 0u &&
                          dOrigin.x == 0u && dOrigin.y == 0u && dOrigin.z == 0u &&
                          size.width == droot->_w && size.height == droot->_h && size.depth == droot->_d);
    if (!sameImg && !fullDst)
        rdna4_cb_sync_texture_upload(_cb, _vkCmd, droot, isCompQ, cbId);
    VkImageLayout srcSem = sameImg ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageLayout dstSem = sameImg ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkImageLayout srcLay = rdna4_use_layout(st, srcSem);
    VkImageLayout dstLay = rdna4_use_layout(dt, dstSem);
    if (isCompQ) {
        rdna4_tex_to_compute(_vkCmd, st, srcSem);
        if (!sameImg) rdna4_tex_to_compute(_vkCmd, dt, dstSem);
    } else {
        rdna4_tex_to(_vkCmd, st, srcSem);
        if (!sameImg) rdna4_tex_to(_vkCmd, dt, dstSem);
    }
    VkImageCopy ic = {
        .srcSubresource = { srcCopyAspect, (uint32_t)(sLevel + st->_parentLevel), (uint32_t)(sSlice + st->_parentSlice), 1u },
        .srcOffset = { (int32_t)sOrigin.x, (int32_t)sOrigin.y, (int32_t)sOrigin.z },
        .dstSubresource = { dstCopyAspect, (uint32_t)(dLevel + dt->_parentLevel), (uint32_t)(dSlice + dt->_parentSlice), 1u },
        .dstOffset = { (int32_t)dOrigin.x, (int32_t)dOrigin.y, (int32_t)dOrigin.z },
        .extent = { (uint32_t)size.width, (uint32_t)size.height, (uint32_t)size.depth },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image) {
        [self rdna4EmitIntraBlitBarrierIfNeeded];
        RDNA4R.coreDev.vk.cmd_copy_image(_vkCmd, st->_img, srcLay, dt->_img, dstLay, 1u, &ic);
    }
    rdna4_cb_mark_texture_written(_cb, dt);
    _blittedAny = YES;
    _transferWriteDirty = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin {
    [self copyFromTexture:src sourceSlice:sSlice sourceLevel:sLevel sourceOrigin:sOrigin sourceSize:size
                toTexture:dst destinationSlice:dSlice destinationLevel:dLevel
        destinationOrigin:dOrigin options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice destinationLevel:(NSUInteger)dLevel
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || st->_img == VK_NULL_HANDLE || dt->_img == VK_NULL_HANDLE) return;
    if (!gm_blit_subresource_range_ok(
            (uint64_t)sSlice, (uint64_t)sLevel, (uint64_t)dSlice, (uint64_t)dLevel,
            (uint64_t)sliceCount, (uint64_t)levelCount,
            (uint32_t)(st->_arr ?: 1u), (uint32_t)st->_mips,
            (uint32_t)(dt->_arr ?: 1u), (uint32_t)dt->_mips)) {
        return;
    }
    for (NSUInteger sl = 0; sl < sliceCount; ++sl) {
        for (NSUInteger lv = 0; lv < levelCount; ++lv) {
            NSUInteger srcMip = sLevel + lv;
            MTLSize sz = MTLSizeMake((srcMip < 32u && (st->_w >> srcMip)) ? (st->_w >> srcMip) : 1u,
                                     (srcMip < 32u && (st->_h >> srcMip)) ? (st->_h >> srcMip) : 1u,
                                     (srcMip < 32u && (st->_d >> srcMip)) ? (st->_d >> srcMip) : 1u);
            [self copyFromTexture:src sourceSlice:(sSlice + sl) sourceLevel:srcMip
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:sz
                        toTexture:dst destinationSlice:(dSlice + sl) destinationLevel:(dLevel + lv)
                destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || st->_img == VK_NULL_HANDLE || dt->_img == VK_NULL_HANDLE) return;
    const RDNA4Fmt *sf = st->_fmt ?: rdna4_fmt(st->_pf);
    const RDNA4Fmt *df = dt->_fmt ?: rdna4_fmt(dt->_pf);
    if (!sf || !df) return;
    gm_blit_whole_copy_plan_t plan;
    if (!gm_blit_whole_copy_plan(
            (uint32_t)st->_w, (uint32_t)st->_h, (uint32_t)st->_d,
            (uint32_t)st->_mips, (uint32_t)(st->_arr ?: 1u), sf->blockDim ?: 1u,
            (uint32_t)dt->_w, (uint32_t)dt->_h, (uint32_t)dt->_d,
            (uint32_t)dt->_mips, (uint32_t)(dt->_arr ?: 1u), df->blockDim ?: 1u,
            &plan)) {
        return;
    }
    [self copyFromTexture:src sourceSlice:0 sourceLevel:plan.src_base_level
                toTexture:dst destinationSlice:0 destinationLevel:plan.dst_base_level
               sliceCount:plan.slice_count levelCount:plan.level_count];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)tex {
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (!t || t->_mips <= 1 || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (!RDNA4R.coreDev.vk.cmd_blit_image || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(68, @"read-only NoCopy mipmap generation rejected")];
        return;
    }
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    /* vkCmdBlitImage requires VK_QUEUE_GRAPHICS_BIT; transition this CB to a GFX segment
     * when running on the async compute queue before recording mipmap blits. */
    if ([_cb rdna4CurrentSegmentIsCompute]) {
        [_cb rdna4EnsureGfxSegment];
        if (![_cb rdna4EnsureRecording]) return;
        _vkCmd = [_cb vk];
        if (_vkCmd == VK_NULL_HANDLE) return;
    }
    [_cb rdna4Retain:t];
    [_cb rdna4TouchLinearTexture:t];
    gm_cb_attach_shadow_tex_wait(_cb, t, VK_PIPELINE_STAGE_TRANSFER_BIT);
    [_cb rdna4IOWritten:t];
    rdna4_cb_sync_texture_upload(_cb, _vkCmd, t, NO, 0ull);
    const RDNA4Fmt *f = rdna4_fmt(t->_pf);
    VkImageAspectFlags asp = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout dstLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageLayout endLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    [self rdna4EmitIntraBlitBarrierIfNeeded];
    rdna4_tex_to(_vkCmd, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    const uint32_t baseLevel = (uint32_t)t->_parentLevel;
    const uint32_t baseSlice = (uint32_t)t->_parentSlice;
    const uint32_t layerCount = (uint32_t)(t->_arr ?: 1);
    const uint32_t mipCount = (uint32_t)t->_mips;
    int32_t mw = (int32_t)(t->_w ?: 1), mh = (int32_t)(t->_h ?: 1), md = (int32_t)(t->_d ?: 1);
    for (uint32_t lv = 1u; lv < mipCount; ++lv) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = dstLay,
            .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = t->_img,
            .subresourceRange = { asp, baseLevel + lv - 1u, 1u, baseSlice, layerCount },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
                                               0u, NULL, 0u, NULL, 1u, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1;
        int32_t nh = mh > 1 ? mh / 2 : 1;
        int32_t nd = md > 1 ? md / 2 : 1;
        VkImageBlit blit = {
            .srcSubresource = { asp, baseLevel + lv - 1u, baseSlice, layerCount },
            .srcOffsets = { { 0, 0, 0 }, { mw, mh, md } },
            .dstSubresource = { asp, baseLevel + lv, baseSlice, layerCount },
            .dstOffsets = { { 0, 0, 0 }, { nw, nh, nd } },
        };
        RDNA4R.coreDev.vk.cmd_blit_image(_vkCmd, t->_img, srcLay,
                                         t->_img, dstLay,
                                         1u, &blit, VK_FILTER_LINEAR);
        mw = nw; mh = nh; md = nd;
    }
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    /* Transition the blitted subrange back to dstLay first if this is a sub-view, then
     * transition the whole root image uniformly to endLay so root->_layout stays exact. */
    VkImageMemoryBarrier prevToEnd = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = srcLay,
        .newLayout = (root && (baseLevel > 0u || baseSlice > 0u || mipCount < root->_mips || layerCount < root->_arr))
                         ? dstLay : endLay,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->_img,
        .subresourceRange = { asp, baseLevel, mipCount - 1u, baseSlice, layerCount },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           0u, 0u, NULL, 0u, NULL, 1u, &prevToEnd);
    if (root && (baseLevel > 0u || baseSlice > 0u || mipCount < root->_mips || layerCount < root->_arr)) {
        root->_layout = dstLay;
        gm_dr_tracker_note_use(&root->_layoutTracker, dstLay, GM_LAYOUT_USE_TRANSFER_DST);
        rdna4_cb_mark_texture_written(_cb, t);
        rdna4_tex_to(_vkCmd, root, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    } else {
        VkImageMemoryBarrier lastToEnd = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = dstLay,
            .newLayout = endLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = t->_img,
            .subresourceRange = { asp, baseLevel + mipCount - 1u, 1u, baseSlice, layerCount },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                               0u, 0u, NULL, 0u, NULL, 1u, &lastToEnd);
        if (root) {
            root->_layout = endLay;
            gm_dr_tracker_note_use(&root->_layoutTracker, endLay, GM_LAYOUT_USE_TRANSFER_DST);
            root->_lastWriterWasGfxAttachment = NO;
        }
        t->_layout = endLay;
    }
    rdna4_cb_mark_texture_written(_cb, t);
    _blittedAny = YES;
    _transferWriteDirty = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)synchronizeResource:(id<MTLResource>)res {
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    RDNA4Buffer *b = nil;
    if ([res isKindOfClass:RDNA4Buffer.class]) {
        b = (RDNA4Buffer *)res;
    } else if ([res isKindOfClass:RDNA4Texture.class]) {
        RDNA4Texture *root = (RDNA4Texture *)res;
        while (root && root->_parentTex) root = root->_parentTex;
        if (gm_tex_incompatible_with_async_compute(root)) {
            if (!gm_enc_fallback_to_gfx_if_compute(_cb, &_vkCmd)) return;
        }
        if (root && root->_parentBuf && [root->_parentBuf isKindOfClass:RDNA4Buffer.class]) {
            if (![root rdna4IsTexel] && !gm_tex_is_buf_linear(root) && root->_gpuDirty &&
                !root->_hostReadOnly && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
                (void)rdna4_ios_writeback_for_queue(_vkCmd, root, YES, [_cb rdna4CurrentSegmentIsCompute]);
                if (_bufTexDirty) [_bufTexDirty removeObject:root];
            }
            b = root->_parentBuf;
        }
    }
    if (b && b->_hasManaged && b->_managed.managed_dual && b->_managed.vram_dirty_for_host) {
        [_cb rdna4Retain:b];
        if (_vkCmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_copy_buffer &&
            b->_managed.vram_buf != VK_NULL_HANDLE && b->_managed.shadow_buf != VK_NULL_HANDLE) {
            /* Coalesced pre-transfer GPU-write -> TRANSFER_READ barrier (prevents stale L2 read). */
            if (!(_cb->_core.segment_work_mask & GARNET_SEG_DIRTY_MANAGED_SYNC)) {
                if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                    const BOOL isCompQ = [_cb rdna4CurrentSegmentIsCompute];
                    VkMemoryBarrier preMb = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = isCompQ
                            ? (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)
                            : (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT),
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    };
                    const VkPipelineStageFlags preSrc = isCompQ
                        ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                        : (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
                    RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                        _vkCmd, preSrc, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0u, 1u, &preMb, 0u, NULL, 0u, NULL);
                }
                _cb->_core.segment_work_mask |= GARNET_SEG_DIRTY_MANAGED_SYNC;
                _hasDirtyManagedSync = YES;
            }
            VkBufferCopy region = { .srcOffset = 0u, .dstOffset = 0u, .size = b->_managed.length };
            RDNA4R.coreDev.vk.cmd_copy_buffer(_vkCmd, b->_managed.vram_buf, b->_managed.shadow_buf, 1u, &region);
            gm_emit_transfer_to_host_barrier(_vkCmd);
            _cb->_core.segment_work_mask |= GM_SEG_WORK_BLIT;
        }
        b->_managed.vram_dirty_for_host = false;
        /* Defer write-then-sync demotion until CB completion so vram_buf stays live through this DMA copy. */
        [_cb rdna4NoteSyncDemote:b];
    }
}

- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice; (void)level;
    [self synchronizeResource:tex];
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    if (![sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class] || !_cb || _vkCmd == VK_NULL_HANDLE) return;
    [(RDNA4CounterSampleBuffer *)sampleBuffer rdna4SampleOnCommandBuffer:_cb
                                                         vkCommandBuffer:_vkCmd
                                                             sampleIndex:sampleIndex
                                                                 barrier:barrier
                                                              stageFlags:VK_PIPELINE_STAGE_TRANSFER_BIT
                                                                     who:"blit"];
}

- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    RDNA4CounterSampleBuffer *csb = [sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class]
        ? (RDNA4CounterSampleBuffer *)sampleBuffer : nil;
    RDNA4Buffer *db = [destinationBuffer isKindOfClass:RDNA4Buffer.class]
        ? (RDNA4Buffer *)destinationBuffer : nil;
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    if (!csb || !db || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(69, @"read-only NoCopy counter resolve destination rejected")];
        return;
    }
    if (!rdna4cnt_range_ok((uint64_t)csb->_state.sample_count, (uint64_t)range.location, (uint64_t)range.length)) {
        [_cb rdna4Fail:rdna4_err(69, @"resolveCounters: range out of bounds")];
        return;
    }
    uint64_t needBytes = (uint64_t)range.length * sizeof(uint64_t);
    if ((uint64_t)destinationOffset > (uint64_t)db->_len ||
        needBytes > (uint64_t)db->_len - (uint64_t)destinationOffset) {
        [_cb rdna4Fail:rdna4_err(69, @"resolveCounters: destination buffer too small")];
        return;
    }
    [_cb rdna4Retain:csb];
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    if (csb->_qp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.cmd_copy_query_pool_results) {
        RDNA4R.coreDev.vk.cmd_copy_query_pool_results(
            _vkCmd, csb->_qp, (uint32_t)range.location, (uint32_t)range.length,
            [db vkBuffer], [db rdna4VkOffset] + (VkDeviceSize)destinationOffset, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}

/* ICB blit selectors (resetCommandsInBuffer:, copyIndirectCommandBuffer:, optimizeIndirectCommandBuffer:)
 * live in RDNA4BlitEncoder (RDNA4IndirectCommands) in garnet_icb_execute.m. */

- (void)updateFence:(id<MTLFence>)fence {
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    [_cb rdna4UpdateFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
    if (_vkCmd != VK_NULL_HANDLE) _transferWriteDirty = NO;
}

- (void)waitForFence:(id<MTLFence>)fence {
    if (_pm4BlitActive && ![self rdna4FlushNativePM4BlitForRadvFallback:YES]) return;
    [_cb rdna4WaitForFence:fence emitBarrier:(_vkCmd != VK_NULL_HANDLE)];
    if (_vkCmd != VK_NULL_HANDLE) _transferWriteDirty = NO;
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_pm4BlitActive) {
        (void)[self rdna4FlushNativePM4BlitForRadvFallback:NO];
    }
    if (_blittedAny) {
        if (_bufTexDirty.count && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok) {
            BOOL needPre = YES;
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf && ![bt rdna4IsTexel] && !gm_tex_is_buf_linear(bt) && !bt->_hostReadOnly) {
                    if (needPre && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier pre = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &pre, 0u, NULL, 0u, NULL);
                        needPre = NO;
                    }
                    (void)rdna4_ios_writeback_for_queue(_vkCmd, bt, YES, [_cb rdna4CurrentSegmentIsCompute]);
                    [_cb rdna4TouchManaged:bt->_parentBuf];
                }
            }
            [_bufTexDirty removeAllObjects];
        }
        [_cb rdna4NotePendingBarrier:GARNET_SEG_DIRTY_TRANSFER];
    }
    if (_nCsbEnd) {
        BOOL cbOk = (_cb && ![_cb rdna4Error] && _vkCmd != VK_NULL_HANDLE);
        for (uint32_t k = 0u; k < _nCsbEnd; ++k) {
            if (cbOk && _csbEnd[k] && _csbEndIdx[k] != MTLCounterDontSample) {
                [_csbEnd[k] rdna4SampleOnCommandBuffer:_cb vkCommandBuffer:_vkCmd
                                           sampleIndex:_csbEndIdx[k] barrier:NO
                                            stageFlags:VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT
                                                   who:"blit-pass-end"];
            }
            _csbEnd[k] = nil;
        }
        _nCsbEnd = 0u;
    }
    [_cb rdna4ArgumentCheckpoint];
    [super endEncoding];
}

- (void)dealloc {
    if (_pm4BlitActive) {
        gm_pm4_blit_encoder_destroy(&_pm4BlitEnc);
        _pm4BlitActive = NO;
    }
}

@end
