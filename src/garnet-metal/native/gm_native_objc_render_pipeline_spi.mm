/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render_pipeline_spi.mm - Queries common to vertex, mesh and tile render pipelines,
 * and new pipelines made by adding binary functions to one.
 */
#import "gm_native_objc_render_pipeline_spi.h"
#import "gm_native_objc_icb_render.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_vft.h"

#import <objc/message.h>
#import <objc/runtime.h>

using gm::native::mtl::make_native_objc_error;

namespace {

char kLimitsKey, kExtensibleKey, kSpecializationKey;

struct ThreadLimits {
    MTLSize tile, object, mesh;
    NSUInteger meshGrid;
};

ThreadLimits limits_of(id pipeline) {
    ThreadLimits l = {};
    [(NSValue *)objc_getAssociatedObject(pipeline, &kLimitsKey) getValue:&l size:sizeof(l)];
    return l;
}

/* The device limit for mesh threadgroups of one grid. */
constexpr NSUInteger kMaxMeshThreadgroupsPerGrid = 1024;

NSArray *functions_of(NSArray *added) {
    NSMutableArray *out = [NSMutableArray array];
    for (id f in added) {
        const bool wrapped = [f respondsToSelector:@selector(gmFunction)];
        [out addObject:wrapped ? ((id (*)(id, SEL))objc_msgSend)(f, @selector(gmFunction)) : f];
    }
    return out;
}

MTLLinkedFunctions *linked_with(MTLLinkedFunctions *base, NSArray *added) {
    MTLLinkedFunctions *l = base ? [base copy] : [MTLLinkedFunctions new];
    l.binaryFunctions = [(l.binaryFunctions ?: @[]) arrayByAddingObjectsFromArray:functions_of(added)];
    return l;
}

/* `added` has arrays of functions per stage; each stage that gets some must have been made extensible. */
id extended_pipeline(id pipeline, GarnetDevice *device, NSArray *vertex, NSArray *fragment, NSArray *tile,
                     NSArray *others, NSError **error) {
    if (error) *error = nil;
    auto fail = [&](NSString *why) -> id {
        if (error) *error = make_native_objc_error(5, why);
        return nil;
    };
    id base = objc_getAssociatedObject(pipeline, &kExtensibleKey);
    if (!base || !device) return fail(@"the pipeline was not created to accept more binary functions");
    if (others.count) return fail(@"mesh pipelines do not accept binary functions");
    if ([base isKindOfClass:MTLTileRenderPipelineDescriptor.class]) {
        if (vertex.count || fragment.count) return fail(@"a tile pipeline has no vertex or fragment stage");
        MTLTileRenderPipelineDescriptor *d = [base copy];
        d.linkedFunctions = linked_with(d.linkedFunctions, tile);
        return [(id<MTLDevice>)device newRenderPipelineStateWithTileDescriptor:d options:MTLPipelineOptionNone
                                                                    reflection:nil error:error];
    }
    MTLRenderPipelineDescriptor *d = [base copy];
    if (tile.count || (vertex.count && !d.supportAddingVertexBinaryFunctions) ||
        (fragment.count && !d.supportAddingFragmentBinaryFunctions))
        return fail(@"this stage of the pipeline does not accept more binary functions");
    if (vertex.count) d.vertexLinkedFunctions = linked_with(d.vertexLinkedFunctions, vertex);
    if (fragment.count) d.fragmentLinkedFunctions = linked_with(d.fragmentLinkedFunctions, fragment);
    return [(id<MTLDevice>)device newRenderPipelineStateWithDescriptor:d error:error];
}

/* State that OpenGL and other system frameworks set through private descriptor properties. */
void apply_private_state(GarnetNativeRenderPipelineState *pipeline, MTLRenderPipelineDescriptor *d) {
    auto number = [&](const char *name, NSUInteger fallback) -> NSUInteger {
        const SEL sel = sel_registerName(name);
        return [d respondsToSelector:sel] ? ((NSUInteger (*)(id, SEL))objc_msgSend)(d, sel) : fallback;
    };
    auto flag = [&](const char *name) -> bool {
        const SEL sel = sel_registerName(name);
        return [d respondsToSelector:sel] && ((BOOL (*)(id, SEL))objc_msgSend)(d, sel);
    };
    uint8_t rasterOp = flag("isLogicOperationEnabled") ? 1u + (number("logicOperation", 2u) & 0xFu) : 0u;
    for (NSUInteger i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        const auto *t = gm::native::mtl::lookup_mtl_format_traits((uint32_t)d.colorAttachments[i].pixelFormat);
        /* Logic operations are defined on integers and plain normalized formats only. */
        if (t && (t->is_float || t->is_srgb)) rasterOp = 0u;
    }
    const SEL coverageSel = sel_registerName("sampleCoverage");
    const float coverage =
        [d respondsToSelector:coverageSel] ? ((float (*)(id, SEL))objc_msgSend)(d, coverageSel) : 1.0f;
    const uint32_t samples = (uint32_t)std::max<NSUInteger>(d.rasterSampleCount, 1u);
    const uint32_t covered = gm::native::mtl::covered_samples(samples, number("sampleMask", NSUIntegerMax), coverage,
                                                              flag("sampleCoverageInvert"));
    [pipeline gmSetRasterOp:rasterOp
                 samplesOff:~covered & ((1u << samples) - 1u)
         depthStencilWrites:!flag("isDepthStencilWriteDisabled")];
}

} // namespace

@implementation NSObject (GmRenderPipelineDescription)
- (void)gmSetPipelineDescriptor:(id)descriptor {
    ThreadLimits l = {};
    bool extensible = false;
    if ([descriptor isKindOfClass:MTLRenderPipelineDescriptor.class]) {
        auto *d = static_cast<MTLRenderPipelineDescriptor *>(descriptor);
        extensible = d.supportAddingVertexBinaryFunctions || d.supportAddingFragmentBinaryFunctions;
        if ([self isKindOfClass:GarnetNativeRenderPipelineState.class])
            apply_private_state((GarnetNativeRenderPipelineState *)self, d);
    } else if ([descriptor isKindOfClass:MTLTileRenderPipelineDescriptor.class]) {
        auto *d = static_cast<MTLTileRenderPipelineDescriptor *>(descriptor);
        extensible = d.supportAddingBinaryFunctions;
        if (@available(macOS 26.0, *)) l.tile = d.requiredThreadsPerThreadgroup;
    } else if (@available(macOS 13.0, *)) {
        if ([descriptor isKindOfClass:MTLMeshRenderPipelineDescriptor.class]) {
            auto *d = static_cast<MTLMeshRenderPipelineDescriptor *>(descriptor);
            l.meshGrid = d.maxTotalThreadgroupsPerMeshGrid ?: kMaxMeshThreadgroupsPerGrid;
            if (@available(macOS 26.0, *)) {
                l.object = d.requiredThreadsPerObjectThreadgroup;
                l.mesh = d.requiredThreadsPerMeshThreadgroup;
            }
        }
    }
    static const ThreadLimits kNone = {};
    if (memcmp(&l, &kNone, sizeof(l)))
        objc_setAssociatedObject(self, &kLimitsKey, [NSValue valueWithBytes:&l objCType:@encode(ThreadLimits)],
                                 OBJC_ASSOCIATION_RETAIN);
    if (extensible) objc_setAssociatedObject(self, &kExtensibleKey, [descriptor copy], OBJC_ASSOCIATION_RETAIN);
}
- (void)gmSetSpecializationDescriptor:(id)descriptor {
    objc_setAssociatedObject(self, &kSpecializationKey, [descriptor copy], OBJC_ASSOCIATION_RETAIN);
}
@end

/* Only pipelines for indirect command buffers have a record that shaders can use. */
static uint64_t pipeline_record(id pipeline) {
    if (![pipeline isKindOfClass:GarnetNativeRenderPipelineState.class]) return 0ull;
    auto *pso = static_cast<GarnetNativeRenderPipelineState *>(pipeline);
    if (!pso.supportIndirectCommandBuffers) return 0ull;
    uint64_t va = 0ull;
    gm::native::mtl::register_render_icb_pipeline(*[pso gmCore], pso, &va);
    return va;
}

/* Stage sizes and imageblocks are zero for a pipeline without that stage. */
#define GM_RENDER_PIPELINE_QUERIES(CLASS)                                                         \
    @implementation CLASS (ProtocolQueries)                                                       \
    /* The code sits in the device's shader heap, which is always resident. */                    \
    - (NSUInteger)allocatedSize { return 0; }                                                     \
    - (MTLResourceID)gpuResourceID { return MTLResourceID{pipeline_record(self)}; }               \
    - (NSUInteger)maxTotalThreadgroupsPerMeshGrid { return limits_of(self).meshGrid; }            \
    - (MTLSize)requiredThreadsPerTileThreadgroup { return limits_of(self).tile; }                 \
    - (MTLSize)requiredThreadsPerObjectThreadgroup { return limits_of(self).object; }             \
    - (MTLSize)requiredThreadsPerMeshThreadgroup { return limits_of(self).mesh; }                 \
    - (MTLShaderValidation)shaderValidation API_AVAILABLE(macos(15.0)) {                          \
        return MTLShaderValidationDisabled;                                                       \
    }                                                                                             \
    - (id)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)f \
                                                        error:(NSError **)error {                 \
        return extended_pipeline(self, self.device, f.vertexAdditionalBinaryFunctions,            \
                                 f.fragmentAdditionalBinaryFunctions, f.tileAdditionalBinaryFunctions, nil, error); \
    }                                                                                             \
    - (id)newRenderPipelineStateWithBinaryFunctions:(MTL4RenderPipelineBinaryFunctionsDescriptor *)f \
                                              error:(NSError **)error API_AVAILABLE(macos(26.0)) { \
        NSArray *others = [(f.objectAdditionalBinaryFunctions ?: @[])                             \
            arrayByAddingObjectsFromArray:f.meshAdditionalBinaryFunctions ?: @[]];                \
        return extended_pipeline(self, self.device, f.vertexAdditionalBinaryFunctions,            \
                                 f.fragmentAdditionalBinaryFunctions, f.tileAdditionalBinaryFunctions, \
                                 others, error);                                                  \
    }                                                                                             \
    - (id)newRenderPipelineDescriptorForSpecialization API_AVAILABLE(macos(26.0)) {               \
        return [objc_getAssociatedObject(self, &kSpecializationKey) copy];                        \
    }                                                                                             \
    @end
GM_RENDER_PIPELINE_QUERIES(GarnetNativeRenderPipelineState)
GM_RENDER_PIPELINE_QUERIES(GarnetNativeMeshRenderPipelineState)
GM_RENDER_PIPELINE_QUERIES(GarnetNativeTileRenderPipelineState)
#undef GM_RENDER_PIPELINE_QUERIES

@implementation GarnetNativeRenderPipelineState (OtherStages)
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 0; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 0; }
- (NSUInteger)objectThreadExecutionWidth { return 0; }
- (NSUInteger)meshThreadExecutionWidth { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size { (void)size; return 0; }
@end

/* Metal gives mesh pipelines neither function handles nor function tables. */
@implementation GarnetNativeMeshRenderPipelineState (OtherStages)
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size { (void)size; return 0; }
- (nullable id)functionHandleWithFunction:(id)function stage:(MTLRenderStages)stage {
    (void)function; (void)stage;
    return nil;
}
- (nullable id)functionHandleWithBinaryFunction:(id)function stage:(MTLRenderStages)stage {
    (void)function; (void)stage;
    return nil;
}
- (nullable id)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage {
    (void)name; (void)stage;
    return nil;
}
- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    (void)descriptor; (void)stage;
    return nil;
}
- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    (void)descriptor; (void)stage;
    return nil;
}
@end

@implementation GarnetNativeTileRenderPipelineState (OtherStages)
- (NSUInteger)maxTotalThreadsPerObjectThreadgroup { return 0; }
- (NSUInteger)maxTotalThreadsPerMeshThreadgroup { return 0; }
- (NSUInteger)objectThreadExecutionWidth { return 0; }
- (NSUInteger)meshThreadExecutionWidth { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)imageblockSampleLength { return [self gmImageblockLayout].raw_bytes_per_sample; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)size {
    gm::native::TileImageblockLayout l{};
    if (size.width > UINT32_MAX || size.height > UINT32_MAX || size.depth != 1 ||
        gm::native::plan_tile_imageblock_layout(static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height),
                                                [self gmSampleCount], [self gmImageblockLayout].raw_bytes_per_sample,
                                                0u, l, nullptr) != gm::native::TileStatus::Ok)
        return 0;
    return l.tile_imageblock_bytes;
}
/* The tile function runs as a kernel, which also owns its linked functions. */
- (nullable id)functionHandleWithFunction:(id)function stage:(MTLRenderStages)stage {
    return stage == MTLRenderStageTile ? [[self gmComputePipeline] functionHandleWithFunction:function] : nil;
}
- (nullable id)functionHandleWithBinaryFunction:(id)function stage:(MTLRenderStages)stage {
    return stage == MTLRenderStageTile && function
        ? [self functionHandleWithFunction:functions_of(@[ function ]).firstObject stage:stage] : nil;
}
- (nullable id)functionHandleWithName:(NSString *)name stage:(MTLRenderStages)stage {
    return stage == MTLRenderStageTile ? [[self gmComputePipeline] functionHandleWithName:name] : nil;
}
- (nullable id)newVisibleFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    return stage == MTLRenderStageTile ? [[self gmComputePipeline] newVisibleFunctionTableWithDescriptor:descriptor] : nil;
}
- (nullable id)newIntersectionFunctionTableWithDescriptor:(id)descriptor stage:(MTLRenderStages)stage {
    return stage == MTLRenderStageTile
        ? [[self gmComputePipeline] newIntersectionFunctionTableWithDescriptor:descriptor] : nil;
}
@end
