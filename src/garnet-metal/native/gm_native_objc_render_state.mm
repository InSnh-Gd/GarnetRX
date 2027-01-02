/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_state.mm - Render encoder range setters, dynamic
 * state, store actions, barriers, residency and debug groups.
 */
#import "gm_native_objc_render_encoder_internal.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_vft.h"

#include "gm_native_objc_mtl4_barrier_pure.h"

static_assert(MTLBarrierScopeBuffers == gm::native::mtl::kMtlBarrierScopeBuffers &&
              MTLBarrierScopeTextures == gm::native::mtl::kMtlBarrierScopeTextures &&
              MTLBarrierScopeRenderTargets == gm::native::mtl::kMtlBarrierScopeRenderTargets,
              "MTLBarrierScope ABI mismatch");
static_assert(MTLRenderStageVertex == gm::native::mtl::kMtlRenderStageVertex &&
              MTLRenderStageFragment == gm::native::mtl::kMtlRenderStageFragment &&
              MTLRenderStageTile == gm::native::mtl::kMtlRenderStageTile &&
              MTLRenderStageObject == gm::native::mtl::kMtlRenderStageObject &&
              MTLRenderStageMesh == gm::native::mtl::kMtlRenderStageMesh,
              "MTLRenderStages ABI mismatch");

using gm::native::mtl::make_native_objc_error;
using gm::native::mtl::kMaxBufferBindings;
using gm::native::render_detail::RecordedDraw;

@implementation GarnetNativeRenderCommandEncoder (State)

- (void)gmFail:(NSString *)reason {
    [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, reason)];
}

- (BOOL)gmValidRange:(NSRange)range limit:(NSUInteger)limit {
    if (range.location <= limit && range.length <= limit - range.location) return YES;
    [self gmFail:@"render binding range out of bounds"];
    return NO;
}

- (void)setTileVisibleFunctionTable:(id)table atBufferIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTable:table ofClass:GarnetNativeVisibleFunctionTable.class atIndex:index];
}
- (void)setTileIntersectionFunctionTable:(id)table atBufferIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTable:table ofClass:GarnetNativeIntersectionFunctionTable.class atIndex:index];
}
- (void)setTileAccelerationStructure:(id)structure atBufferIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTable:structure ofClass:GarnetNativeAccelerationStructure.class atIndex:index];
}

/* ---- Range setters ---- */

#define GM_BUFFER_RANGE(SEL_NAME, SINGLE)                                                     \
    -(void)SEL_NAME:(const id __unsafe_unretained *)buffers                                  \
            offsets:(const NSUInteger *)offsets withRange:(NSRange)range {                    \
        if (_ended || ![self gmValidRange:range limit:kMaxBufferBindings]) return;            \
        for (NSUInteger i = 0; i < range.length; ++i)                                         \
            [self SINGLE:buffers ? buffers[i] : nil                                           \
                  offset:offsets ? offsets[i] : 0 atIndex:range.location + i];                \
    }
GM_BUFFER_RANGE(setVertexBuffers, setVertexBuffer)
GM_BUFFER_RANGE(setFragmentBuffers, setFragmentBuffer)
GM_BUFFER_RANGE(setTileBuffers, setTileBuffer)
#undef GM_BUFFER_RANGE

#define GM_OBJECT_RANGE(SEL_NAME, SINGLE, LIMIT)                                              \
    -(void)SEL_NAME:(const id __unsafe_unretained *)objects withRange:(NSRange)range {        \
        if (_ended || ![self gmValidRange:range limit:LIMIT]) return;                         \
        for (NSUInteger i = 0; i < range.length; ++i)                                         \
            [self SINGLE:objects ? objects[i] : nil atIndex:range.location + i];              \
    }
GM_OBJECT_RANGE(setVertexTextures, setVertexTexture, gm::native::mtl::kGfx12MaxTexBindings)
GM_OBJECT_RANGE(setFragmentTextures, setFragmentTexture, gm::native::mtl::kGfx12MaxTexBindings)
GM_OBJECT_RANGE(setVertexSamplerStates, setVertexSamplerState, gm::native::mtl::kGfx12MaxSamplerBindings)
GM_OBJECT_RANGE(setFragmentSamplerStates, setFragmentSamplerState, gm::native::mtl::kGfx12MaxSamplerBindings)
GM_OBJECT_RANGE(setTileTextures, setTileTexture, gm::native::mtl::kGfx12MaxTexBindings)
GM_OBJECT_RANGE(setTileSamplerStates, setTileSamplerState, gm::native::mtl::kGfx12MaxSamplerBindings)
#undef GM_OBJECT_RANGE

#define GM_TABLE_RANGE(SEL_NAME, SINGLE)                                                      \
    -(void)SEL_NAME:(const id __unsafe_unretained *)tables withBufferRange:(NSRange)range {   \
        if (_ended || ![self gmValidRange:range limit:kMaxBufferBindings]) return;            \
        for (NSUInteger i = 0; i < range.length; ++i)                                         \
            [self SINGLE:tables ? tables[i] : nil atBufferIndex:range.location + i];          \
    }
GM_TABLE_RANGE(setObjectVisibleFunctionTables, setObjectVisibleFunctionTable)
GM_TABLE_RANGE(setObjectIntersectionFunctionTables, setObjectIntersectionFunctionTable)
GM_TABLE_RANGE(setMeshVisibleFunctionTables, setMeshVisibleFunctionTable)
GM_TABLE_RANGE(setMeshIntersectionFunctionTables, setMeshIntersectionFunctionTable)
GM_TABLE_RANGE(setTileVisibleFunctionTables, setTileVisibleFunctionTable)
GM_TABLE_RANGE(setTileIntersectionFunctionTables, setTileIntersectionFunctionTable)
#undef GM_TABLE_RANGE

/* ---- Sampler LOD clamp and bias ---- */

#define GM_SAMPLER_LOD(STAGE)                                                                 \
    -(void)set##STAGE##SamplerState:(id)sampler lodMinClamp:(float)lodMin                     \
                        lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index {                 \
        [self set##STAGE##SamplerState:gm_sampler_with_lod(sampler, lodMin, lodMax, nullptr)  \
                               atIndex:index];                                                \
    }                                                                                         \
    -(void)set##STAGE##SamplerStates:(const id __unsafe_unretained *)samplers                 \
                       lodMinClamps:(const float *)mins lodMaxClamps:(const float *)maxs      \
                          withRange:(NSRange)range {                                          \
        if (_ended || ![self gmValidRange:range limit:gm::native::mtl::kGfx12MaxSamplerBindings]) \
            return;                                                                           \
        for (NSUInteger i = 0; i < range.length; ++i)                                         \
            [self set##STAGE##SamplerState:samplers ? samplers[i] : nil                       \
                               lodMinClamp:mins ? mins[i] : 0.0f                              \
                               lodMaxClamp:maxs ? maxs[i] : FLT_MAX                           \
                                   atIndex:range.location + i];                               \
    }
GM_SAMPLER_LOD(Vertex)
GM_SAMPLER_LOD(Fragment)
GM_SAMPLER_LOD(Object)
GM_SAMPLER_LOD(Mesh)
GM_SAMPLER_LOD(Tile)
#undef GM_SAMPLER_LOD

- (void)setVertexSamplerState:(id)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
                      lodBias:(float)bias atIndex:(NSUInteger)index {
    [self setVertexSamplerState:gm_sampler_with_lod(sampler, lodMin, lodMax, &bias) atIndex:index];
}
- (void)setFragmentSamplerState:(id)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
                        lodBias:(float)bias atIndex:(NSUInteger)index {
    [self setFragmentSamplerState:gm_sampler_with_lod(sampler, lodMin, lodMax, &bias) atIndex:index];
}

/* ---- Depth bounds and attachment mapping ---- */

- (void)setDepthTestMinBound:(float)minBound maxBound:(float)maxBound {
    if (_ended) return;
    if (!(minBound >= 0.0f && minBound <= maxBound && maxBound <= 1.0f)) {
        [self gmFail:@"depth test bounds must satisfy 0 <= min <= max <= 1"];
        return;
    }
    _depthBoundsOn = minBound != 0.0f || maxBound != 1.0f;
    _depthBounds[0] = minBound;
    _depthBounds[1] = maxBound;
}

- (void)setColorAttachmentMap:(id)map {
    if (_ended) return;
    uint32_t packed = gm::native::kColorMapIdentity;
    if (!gm::native::render_detail::read_color_map(map, packed))
        return [self gmFail:@"setColorAttachmentMap: needs a color attachment map with indices below 8"];
    _colorMapDelta = packed ^ gm::native::kColorMapIdentity;
}

/* Earlier passes of the queue are already ordered before this pass starts via
 * cross-engine waits and GFX ring FIFO; within the pass, preserve caller stage
 * masks at the exact draw position (failing closed on unknown stage bits). */
- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    if (_ended) return;
    if (!after || !before) {
        [self gmFail:@"a barrier needs stages on both sides"];
        return;
    }
    const auto plan = gm::native::mtl::plan_stage_barrier_for_render(
        gm::native::mtl::Mtl4BarrierKind::AfterQueue, after, before, 0u, false);
    if (plan.emit_in_pass) {
        [(id<MTLRenderCommandEncoder>)self memoryBarrierWithScope:static_cast<MTLBarrierScope>(plan.scope)
                                                      afterStages:static_cast<MTLRenderStages>(plan.after_render_stages)
                                                     beforeStages:static_cast<MTLRenderStages>(plan.before_render_stages)];
    }
}

/* ---- Tile stage bindings, kept by the tile state ---- */

- (GarnetNativeTileEncoderState *)gmEnsureTileState {
    if (!_tileState) {
        _tileState = [[GarnetNativeTileEncoderState alloc] initWithCommandBuffer:_cmdBuf device:self.device];
    }
    return _tileState;
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (!_ended) [[self gmEnsureTileState] setImageblockWidth:width height:height];
}
- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBuffer:buffer offset:offset atIndex:index];
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBytes:bytes length:length atIndex:index];
}
- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileTexture:texture atIndex:index];
}
- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileSamplerState:sampler atIndex:index];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    if (!_ended) [[self gmEnsureTileState] dispatchThreadsPerTile:threadsPerTile encoder:self];
}
- (NSUInteger)tileWidth { return [[self gmEnsureTileState] tileWidth]; }
- (NSUInteger)tileHeight { return [[self gmEnsureTileState] tileHeight]; }

- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setThreadgroupMemoryLength:length offset:offset atIndex:index];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_ended) [[self gmEnsureTileState] setTileBufferOffset:offset atIndex:index];
}
/* ---- Dynamic vertex strides ---- */

- (BOOL)gmSetVertexStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (_ended || ![self gmValidStageBufferIndex:index]) return NO;
    if (stride == MTLAttributeStrideStatic) stride = 0;
    if (stride > UINT32_MAX) {
        [self gmFail:@"vertex attribute stride out of range"];
        return NO;
    }
    _vsStrides[index] = static_cast<uint32_t>(stride);
    if (stride != 0u) _vsStrideMask |= (1u << static_cast<uint32_t>(index));
    else _vsStrideMask &= ~(1u << static_cast<uint32_t>(index));
    ++_vsBindVer;
    return YES;
}
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride
                atIndex:(NSUInteger)index {
    if ([self gmSetVertexStride:stride atIndex:index])
        [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride
                      atIndex:(NSUInteger)index {
    if ([self gmSetVertexStride:stride atIndex:index])
        [self setVertexBufferOffset:offset atIndex:index];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length
       attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if ([self gmSetVertexStride:stride atIndex:index])
        [self setVertexBytes:bytes length:length atIndex:index];
}
- (void)setVertexBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets
        attributeStrides:(const NSUInteger *)strides withRange:(NSRange)range {
    if (_ended || ![self gmValidRange:range limit:kMaxBufferBindings]) return;
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setVertexBuffer:buffers ? buffers[i] : nil offset:offsets ? offsets[i] : 0
              attributeStride:strides ? strides[i] : 0 atIndex:range.location + i];
}

/* ---- Rasterizer state ---- */

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    if (_ended) return;
    _raster.depth_bias_constant = depthBias;
    _raster.depth_bias_slope = slopeScale;
    _raster.depth_bias_clamp = clamp;
    _raster.depth_bias_enable = depthBias != 0.0f || slopeScale != 0.0f;
}
- (void)setClipMode:(NSUInteger)mode { [self setDepthClipMode:(MTLDepthClipMode)mode]; }
- (void)setDepthClipModeSPI:(NSUInteger)mode { [self setDepthClipMode:(MTLDepthClipMode)mode]; }
- (void)setTriangleFrontFillMode:(MTLTriangleFillMode)front backFillMode:(MTLTriangleFillMode)back {
    if (_ended) return;
    [self setTriangleFillMode:front];
    _raster.split_fill_mode = true;
    _raster.fill_mode_back = static_cast<gm_native_fill_mode_t>(back);
}
- (void)setLineWidth:(float)width {
    if (_ended) return;
    _raster.line_width_px = width > 0.0f ? std::min(width, 8191.0f) : 1.0f;
}
- (void)setPointSize:(float)size {
    if (_ended) return;
    _raster.point_size_px = size > 0.0f ? std::min(size, GM_NATIVE_MAX_POINT_SIZE_PX) : 1.0f;
}
- (void)setProvokingVertexMode:(NSUInteger)mode {
    if (_ended) return;
    _raster.provoking_vertex = mode ? GM_NATIVE_PROVOKING_LAST : GM_NATIVE_PROVOKING_FIRST;
}
- (void)setViewportTransformEnabled:(BOOL)enabled {
    if (_ended) return;
    _raster.viewport_transform_disabled = !enabled;
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled {
    if (_ended) return;
    _restartOverride = true;
    _restartEnabled = enabled;
    _restartIndexOverride = false;
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index {
    if (_ended) return;
    _restartOverride = true;
    _restartEnabled = enabled;
    _restartIndexOverride = true;
    _restartIndex = static_cast<uint32_t>(index);
}

/* SPI hints with no rendering effect (the older backend ignores them as well). */
- (NSUInteger)getType { return 0; }
- (void)enableNullBufferBinds:(BOOL)enable { (void)enable; }
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)setAlphaTestReferenceValue:(float)value { (void)value; }

/* ---- Barriers ---- */

- (void)gmRecordBarrierFlushCb:(BOOL)flushCb flushDb:(BOOL)flushDb syncPfp:(BOOL)syncPfp {
    if (_ended) return;
    _pools->draws.emplace_back();
    RecordedDraw &d = _pools->draws.back();
    d.retainedBuffers = _pools->bufPool.begin_slice();
    d.call.kind = gm::native::NativeGfxDrawKind::Barrier;
    d.call.barrier_flush_cb = (flushCb != NO);
    d.call.barrier_flush_db = (flushDb != NO);
    d.call.barrier_sync_pfp = (syncPfp != NO);
}
- (void)gmRecordBarrier { [self gmRecordBarrierFlushCb:YES flushDb:YES syncPfp:YES]; }
- (void)textureBarrier { [self gmRecordBarrierFlushCb:YES flushDb:YES syncPfp:NO]; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after
                  beforeStages:(MTLRenderStages)before {
    const auto plan = gm::native::mtl::plan_render_memory_barrier(scope, after, before);
    [self gmRecordBarrierFlushCb:plan.flush_cb flushDb:plan.flush_db syncPfp:plan.sync_pfp];
}
- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    if (count && !resources) {
        [self gmFail:@"memoryBarrierWithResources NULL array"];
        return;
    }
    if (count == 0u) return;
    MTLBarrierScope scope = 0;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([resources[i] isKindOfClass:[GarnetNativeBuffer class]]) scope |= MTLBarrierScopeBuffers;
        else scope |= MTLBarrierScopeTextures;
    }
    const auto plan = gm::native::mtl::plan_render_memory_barrier(scope, after, before);
    [self gmRecordBarrierFlushCb:plan.flush_cb flushDb:plan.flush_db syncPfp:plan.sync_pfp];
}

/* ---- Residency ---- */

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    if (!_ended) [_cmdBuf useResidencySets:residencySets count:count];
}

- (void)useHeap:(id)heap {
    if (_ended || !heap) return;
    if ((![heap isKindOfClass:GarnetNativeHeap.class] &&
         ![heap isKindOfClass:GarnetNativeSparseHeap.class]) || [heap device] != (id)self.device) {
        [self gmFail:@"useHeap requires a heap of this device"];
        return;
    }
    if (_pools) _pools->usesUndeclaredTextures = true;
    [_cmdBuf gmRetainInFlight:heap];
    if ([heap isKindOfClass:GarnetNativeHeap.class])
        [_cmdBuf gmRetainInFlight:[static_cast<GarnetNativeHeap *>(heap) gmBeginUse]];
}
- (void)useHeap:(id)heap stages:(MTLRenderStages)stages { (void)stages; [self useHeap:heap]; }
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count {
    if (count && !heaps) {
        [self gmFail:@"useHeaps NULL array"];
        return;
    }
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}
- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count
          stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeaps:heaps count:count];
}
- (void)useResource:(id)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResource:resource usage:usage];
}
- (void)useResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count
               usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResources:resources count:count usage:usage];
}

/* ---- Deferred store actions and late resolve targets ---- */

- (void)gmUpdateColorResolve:(NSUInteger)index {
    RecordedColorTarget &c = _colors[index];
    c.needsResolve = c.resolveTexture &&
                     (c.storeAction == MTLStoreActionMultisampleResolve ||
                      c.storeAction == MTLStoreActionStoreAndMultisampleResolve);
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxColorTargets || !_colors[index].enabled ||
        action > MTLStoreActionCustomSampleDepthStore) {
        [self gmFail:@"setColorStoreAction needs a bound colour attachment and a valid action"];
        return;
    }
    const bool resolveAction = action == MTLStoreActionMultisampleResolve ||
                               action == MTLStoreActionStoreAndMultisampleResolve;
    if (resolveAction && (!_colors[index].resolveTexture || _colors[index].texture.sampleCount <= 1u)) {
        [self gmFail:@"setColorStoreAction resolve requires a multisample source and resolveTexture"];
        return;
    }
    _colors[index].storeAction = action;
    [self gmUpdateColorResolve:index];
}
- (void)setDepthStoreAction:(MTLStoreAction)action {
    if (_ended) return;
    if (!_depthTex) {
        [self gmFail:@"setDepthStoreAction needs a depth attachment"];
        return;
    }
    if (action > MTLStoreActionStoreAndMultisampleResolve ||
        ((action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) &&
         (!_depthResolve.texture || _depthTex.sampleCount <= 1u))) {
        [self gmFail:@"setDepthStoreAction resolve requires a multisample source and resolveTexture"];
        return;
    }
    _depthStore = action;
}
- (void)setStencilStoreAction:(MTLStoreAction)action {
    if (_ended) return;
    if (!_stencilTex) {
        [self gmFail:@"setStencilStoreAction needs a stencil attachment"];
        return;
    }
    if (action > MTLStoreActionStoreAndMultisampleResolve ||
        ((action == MTLStoreActionMultisampleResolve || action == MTLStoreActionStoreAndMultisampleResolve) &&
         (!_stencilResolve.texture || _stencilTex.sampleCount <= 1u))) {
        [self gmFail:@"setStencilStoreAction resolve requires a multisample source and resolveTexture"];
        return;
    }
    _stencilStore = action;
}
/* The only option is custom sample positions for depth, which the store already preserves. */
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index {
    (void)options; (void)index;
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }

- (void)setColorResolveTexture:(id)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level yInvert:(BOOL)yInvert atIndex:(NSUInteger)index {
    (void)plane;
    if (_ended) return;
    if (index >= gm::native::mtl::kGfx12MaxColorTargets || !_colors[index].enabled) {
        [self gmFail:@"setColorResolveTexture needs a bound colour attachment"];
        return;
    }
    RecordedColorTarget &c = _colors[index];
    if (texture && ![self gmValidResolveTarget:texture level:level slice:slice source:c.texture])
        return;
    c.resolveTexture = static_cast<GarnetNativeTexture *>(texture);
    c.resolveLevel = level;
    c.resolveSlice = slice;
    _colorResolveYInvert[index] = yInvert;
    /* Setting a target on a merged pass is how GL blits request the resolve. */
    if (texture && c.storeAction == MTLStoreActionStore)
        c.storeAction = MTLStoreActionStoreAndMultisampleResolve;
    else if (texture && c.storeAction == MTLStoreActionDontCare)
        c.storeAction = MTLStoreActionMultisampleResolve;
    [self gmUpdateColorResolve:index];
}
- (void)setColorResolveTexture:(id)texture slice:(NSUInteger)slice depthPlane:(NSUInteger)plane
                         level:(NSUInteger)level atIndex:(NSUInteger)index {
    [self setColorResolveTexture:texture slice:slice depthPlane:plane level:level yInvert:NO
                         atIndex:index];
}

#define GM_DS_RESOLVE(NAME, SOURCE, RESOLVE, STORE)                                           \
    -(void)set##NAME##ResolveTexture:(id)texture slice:(NSUInteger)slice                      \
                          depthPlane:(NSUInteger)plane level:(NSUInteger)level                \
                             yInvert:(BOOL)yInvert {                                          \
        (void)plane;                                                                          \
        if (_ended) return;                                                                   \
        if (!SOURCE) {                                                                        \
            [self gmFail:@"resolve texture set without a matching attachment"];               \
            return;                                                                           \
        }                                                                                     \
        if (texture && ![self gmValidResolveTarget:texture level:level slice:slice source:SOURCE]) \
            return;                                                                           \
        RESOLVE.texture = static_cast<GarnetNativeTexture *>(texture);                        \
        RESOLVE.level = level;                                                                \
        RESOLVE.slice = slice;                                                                \
        RESOLVE.yInvert = yInvert;                                                            \
        if (texture && STORE == MTLStoreActionStore) STORE = MTLStoreActionStoreAndMultisampleResolve; \
        else if (texture && STORE == MTLStoreActionDontCare) STORE = MTLStoreActionMultisampleResolve; \
    }                                                                                         \
    -(void)set##NAME##ResolveTexture:(id)texture slice:(NSUInteger)slice                      \
                          depthPlane:(NSUInteger)plane level:(NSUInteger)level {              \
        [self set##NAME##ResolveTexture:texture slice:slice depthPlane:plane level:level yInvert:NO]; \
    }
GM_DS_RESOLVE(Depth, _depthTex, _depthResolve, _depthStore)
GM_DS_RESOLVE(Stencil, _stencilTex, _stencilResolve, _stencilStore)
#undef GM_DS_RESOLVE

/* Debug groups only label captures; there is no GPU capture consumer. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

@end
