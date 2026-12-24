/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_compiler_mtl4.mm - MTL4Compiler, compiler tasks, binary functions,
 * archives and the pipeline data set serializer. Metal 4 descriptors are translated to
 * the MTL descriptors the native pipeline paths already validate.
 */
#import "gm_native_mtl4_ml.h"
#import "gm_native_objc_render_pipeline_spi.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_binary_archive.h"
#import "gm_native_objc_color_map.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_shell.h"

#import <objc/runtime.h>

using gm::native::mtl::make_native_objc_error;

@interface GarnetDevice (GarnetMetal4CompilerUses)
- (nullable id)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                          error:(NSError **)error;
@end

namespace {
static char kBaseDescriptorKey;

id fail4(NSError **error, NSString *message) {
    if (error && !*error) *error = make_native_objc_error(5, message);
    return nil;
}
} // namespace

__attribute__((visibility("hidden")))
@interface GarnetNativeBinaryFunction : NSObject
@property (nonatomic, readonly, copy) NSString *name;
@property (nonatomic, readonly) id<MTLFunction> gmFunction;
- (instancetype)initWithName:(NSString *)name function:(id<MTLFunction>)function;
@end

@implementation GarnetNativeBinaryFunction
- (instancetype)initWithName:(NSString *)name function:(id<MTLFunction>)function {
    if ((self = [super init])) {
        _name = [name copy];
        _gmFunction = function;
    }
    return self;
}
- (MTLFunctionType)functionType { return _gmFunction.functionType; }
@end

/* Binary functions are linked by their underlying function, so handles resolve through it. */
@implementation GarnetDevice (BinaryFunctionHandles)
- (nullable id)functionHandleWithBinaryFunction:(id)function {
    if (![function isKindOfClass:GarnetNativeBinaryFunction.class]) return nil;
    return [(id)self functionHandleWithFunction:[(GarnetNativeBinaryFunction *)function gmFunction]];
}
@end

@implementation GarnetNativeComputePipelineState (BinaryFunctionHandles)
- (nullable id)functionHandleWithBinaryFunction:(id)function {
    if (![function isKindOfClass:GarnetNativeBinaryFunction.class]) return nil;
    return [self functionHandleWithFunction:[(GarnetNativeBinaryFunction *)function gmFunction]];
}
@end

@implementation GarnetNativeRenderPipelineState (BinaryFunctionHandles)
- (nullable id)functionHandleWithBinaryFunction:(id)function stage:(MTLRenderStages)stage {
    if (![function isKindOfClass:GarnetNativeBinaryFunction.class]) return nil;
    return [self functionHandleWithFunction:[(GarnetNativeBinaryFunction *)function gmFunction] stage:stage];
}
@end

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(26.0))
@interface GarnetNativeMTL4CompilerTask : NSObject
@property (nonatomic, readonly) id compiler;
- (instancetype)initWithCompiler:(id)compiler
                           queue:(dispatch_queue_t)queue
                           build:(id (^)(NSError **))build
                      completion:(void (^)(id, NSError *))completion;
@end

@implementation GarnetNativeMTL4CompilerTask {
    std::atomic<NSInteger> _status;
    dispatch_group_t _group;
}
- (instancetype)initWithCompiler:(id)compiler
                           queue:(dispatch_queue_t)queue
                           build:(id (^)(NSError **))build
                      completion:(void (^)(id, NSError *))completion {
    if (!(self = [super init])) return nil;
    _compiler = compiler;
    _group = dispatch_group_create();
    _status.store(MTL4CompilerTaskStatusScheduled);
    dispatch_group_enter(_group);
    dispatch_async(queue, ^{
        self->_status.store(MTL4CompilerTaskStatusCompiling);
        NSError *error = nil;
        id result = build(&error);
        self->_status.store(MTL4CompilerTaskStatusFinished);
        dispatch_group_leave(self->_group);
        if (completion)
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ completion(result, error); });
    });
    return self;
}
- (MTL4CompilerTaskStatus)status { return (MTL4CompilerTaskStatus)_status.load(); }
- (void)waitUntilCompleted { dispatch_group_wait(_group, DISPATCH_TIME_FOREVER); }
@end

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(26.0))
@interface GarnetNativeMTL4PipelineDataSetSerializer : NSObject
@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly, weak) GarnetDevice *device;
@property (nonatomic, readonly) GarnetNativeBinaryArchive *archive;
- (nullable instancetype)initWithDevice:(GarnetDevice *)device error:(NSError **)error;
@end

@implementation GarnetNativeMTL4PipelineDataSetSerializer
- (nullable instancetype)initWithDevice:(GarnetDevice *)device error:(NSError **)error {
    if (!(self = [super init])) return nil;
    _device = device;
    _archive = [(id<MTLDevice>)device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new]
                                                               error:error];
    return _archive ? self : nil;
}
- (BOOL)serializeAsArchiveAndFlushToURL:(NSURL *)url error:(NSError **)error {
    return [_archive serializeToURL:url error:error];
}
- (nullable NSData *)serializeAsPipelinesScriptWithError:(NSError **)error {
    if (error) *error = nil;
    return [_archive gmPipelinesScriptWithError:error];
}
@end

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(26.0))
@interface GarnetNativeMTL4Archive : NSObject
@property (nonatomic, copy, nullable) NSString *label;
@property (nonatomic, readonly) GarnetDevice *gmDevice;
@property (nonatomic, readonly) GarnetNativeBinaryArchive *archive;
- (nullable instancetype)initWithDevice:(GarnetDevice *)device url:(NSURL *)url error:(NSError **)error;
@end

namespace {
API_AVAILABLE(macos(26.0))
id<MTLFunction> resolve_function(GarnetDevice *device, MTL4FunctionDescriptor *descriptor, NSError **error) {
    MTL4SpecializedFunctionDescriptor *specialized =
        [descriptor isKindOfClass:MTL4SpecializedFunctionDescriptor.class]
            ? (MTL4SpecializedFunctionDescriptor *)descriptor : nil;
    MTL4FunctionDescriptor *base = specialized ? specialized.functionDescriptor : descriptor;
    id<MTLLibrary> library = nil;
    NSString *name = nil;
    if ([base isKindOfClass:MTL4StitchedFunctionDescriptor.class]) {
        auto *stitched = (MTL4StitchedFunctionDescriptor *)base;
        name = stitched.functionGraph.functionName;
        if (!name.length) return fail4(error, @"stitched function requires a named function graph");
        NSMutableArray<id<MTLFunction>> *sources = [NSMutableArray array];
        for (MTL4FunctionDescriptor *source in stitched.functionDescriptors) {
            id<MTLFunction> function = resolve_function(device, source, error);
            if (!function) return nil;
            [sources addObject:function];
        }
        MTLStitchedLibraryDescriptor *stitch = [MTLStitchedLibraryDescriptor new];
        stitch.functionGraphs = @[ stitched.functionGraph ];
        stitch.functions = sources;
        library = [device newLibraryWithStitchedDescriptor:stitch error:error];
        if (!library) return nil;
    } else if ([base isKindOfClass:MTL4LibraryFunctionDescriptor.class]) {
        auto *fd = (MTL4LibraryFunctionDescriptor *)base;
        library = fd.library;
        name = fd.name;
        if (![(id)library isKindOfClass:GarnetNativeLibrary.class] || (id)library.device != device || !name.length)
            return fail4(error, @"function requires a named entry of a library on this device");
    } else {
        return fail4(error, @"expected a library or stitched function descriptor");
    }
    if (specialized) {
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = name;
        fd.specializedName = specialized.specializedName;
        fd.constantValues = specialized.constantValues;
        return [library newFunctionWithDescriptor:fd error:error];
    }
    id<MTLFunction> function = [library newFunctionWithName:name];
    return function ?: fail4(error, [NSString stringWithFormat:@"function '%@' was not found", name]);
}

API_AVAILABLE(macos(26.0))
bool resolve_functions(GarnetDevice *device, NSArray<MTL4FunctionDescriptor *> *descriptors,
                       NSMutableArray<id<MTLFunction>> *out, NSError **error) {
    for (MTL4FunctionDescriptor *descriptor in descriptors) {
        id<MTLFunction> function = resolve_function(device, descriptor, error);
        if (!function) return false;
        [out addObject:function];
    }
    return true;
}

struct StageLinking {
    MTLLinkedFunctions *linked = nil;
    NSArray<id<MTLDynamicLibrary>> *preloaded = nil;
    NSUInteger maxCallStackDepth = 0;
    BOOL binary = NO;
};

API_AVAILABLE(macos(26.0))
bool resolve_linking(GarnetDevice *device, MTL4StaticLinkingDescriptor *fixed,
                     MTL4PipelineStageDynamicLinkingDescriptor *dynamic, StageLinking &out, NSError **error) {
    NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray array];
    NSMutableArray<id<MTLFunction>> *privates = [NSMutableArray array];
    NSMutableArray<id<MTLFunction>> *binaries = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSArray<id<MTLFunction>> *> *groups = [NSMutableDictionary dictionary];
    if (!resolve_functions(device, fixed.functionDescriptors, functions, error) ||
        !resolve_functions(device, fixed.privateFunctionDescriptors, privates, error))
        return false;
    for (NSString *group in fixed.groups) {
        NSMutableArray<id<MTLFunction>> *members = [NSMutableArray array];
        if (!resolve_functions(device, fixed.groups[group], members, error)) return false;
        groups[group] = members;
    }
    for (id binary in dynamic.binaryLinkedFunctions) {
        if (![binary isKindOfClass:GarnetNativeBinaryFunction.class] ||
            (id)[(GarnetNativeBinaryFunction *)binary gmFunction].device != device) {
            fail4(error, @"binaryLinkedFunctions must be binary functions of this device");
            return false;
        }
        [binaries addObject:[(GarnetNativeBinaryFunction *)binary gmFunction]];
    }
    out.preloaded = dynamic.preloadedLibraries.count ? dynamic.preloadedLibraries : nil;
    out.maxCallStackDepth = dynamic ? dynamic.maxCallStackDepth : 0;
    out.binary = binaries.count > 0;
    if (functions.count || privates.count || binaries.count || groups.count) {
        out.linked = [MTLLinkedFunctions linkedFunctions];
        if (functions.count) out.linked.functions = functions;
        if (privates.count) out.linked.privateFunctions = privates;
        if (binaries.count) out.linked.binaryFunctions = binaries;
        if (groups.count) out.linked.groups = groups;
    }
    return true;
}

API_AVAILABLE(macos(26.0))
bool pipeline_options(MTL4PipelineOptions *options, MTLPipelineOption &out, NSError **error) {
    out = MTLPipelineOptionNone;
    if (!options) return true;
    if (options.shaderValidation == MTLShaderValidationEnabled) {
        fail4(error, @"shader validation is not supported");
        return false;
    }
    if (options.shaderReflection & MTL4ShaderReflectionBindingInfo) out |= MTLPipelineOptionBindingInfo;
    if (options.shaderReflection & MTL4ShaderReflectionBufferTypeInfo) out |= MTLPipelineOptionBufferTypeInfo;
    return true;
}

API_AVAILABLE(macos(26.0))
bool lookup_archives(GarnetDevice *device, MTL4CompilerTaskOptions *options,
                     NSArray<id<MTLBinaryArchive>> *__strong &out, NSError **error) {
    out = nil;
    if (!options.lookupArchives.count) return true;
    NSMutableArray<id<MTLBinaryArchive>> *archives = [NSMutableArray array];
    for (id archive in options.lookupArchives) {
        if (![archive isKindOfClass:GarnetNativeMTL4Archive.class] ||
            [(GarnetNativeMTL4Archive *)archive gmDevice] != device) {
            fail4(error, @"lookupArchives must be archives of this device");
            return false;
        }
        [archives addObject:(id<MTLBinaryArchive>)[(GarnetNativeMTL4Archive *)archive archive]];
    }
    out = archives;
    return true;
}

API_AVAILABLE(macos(26.0))
void copy_color(MTL4RenderPipelineColorAttachmentDescriptor *src, MTLRenderPipelineColorAttachmentDescriptor *dst) {
    dst.pixelFormat = src.pixelFormat;
    dst.writeMask = src.writeMask;
    dst.blendingEnabled = src.blendingState == MTL4BlendStateEnabled;
    dst.sourceRGBBlendFactor = src.sourceRGBBlendFactor;
    dst.destinationRGBBlendFactor = src.destinationRGBBlendFactor;
    dst.rgbBlendOperation = src.rgbBlendOperation;
    dst.sourceAlphaBlendFactor = src.sourceAlphaBlendFactor;
    dst.destinationAlphaBlendFactor = src.destinationAlphaBlendFactor;
    dst.alphaBlendOperation = src.alphaBlendOperation;
}
} // namespace

@implementation GarnetNativeMTL4Compiler {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    dispatch_queue_t _queue;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device {
    if ((self = [super init])) {
        _core = std::move(core);
        _device = device;
        _queue = dispatch_queue_create("garnet.metal4.compiler", DISPATCH_QUEUE_SERIAL);
    }
    return self;
}

- (nullable id)pipelineDataSetSerializer { return self.gmSerializer; }

- (nullable id)newLibraryWithDescriptor:(id)descriptor error:(NSError **)error {
    if (error) *error = nil;
    GarnetDevice *dev = self.device;
    if (!dev || ![descriptor isKindOfClass:MTL4LibraryDescriptor.class])
        return fail4(error, @"invalid MTL4LibraryDescriptor");
    auto *d = (MTL4LibraryDescriptor *)descriptor;
    if (!d.source.length) return fail4(error, @"MTL4LibraryDescriptor has no source");
    id<MTLLibrary> library = [(id<MTLDevice>)dev newLibraryWithSource:d.source options:d.options error:error];
    if (d.name) library.label = d.name;
    return library;
}
- (nullable id)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error {
    return [(id<MTLDevice>)self.device newDynamicLibrary:library error:error];
}
- (nullable id)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error {
    return [(id<MTLDevice>)self.device newDynamicLibraryWithURL:url error:error];
}

- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                                 compilerTaskOptions:(nullable id)options
                                               error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                   compilerTaskOptions:options error:error];
}

- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                            dynamicLinkingDescriptor:(nullable id)link
                                 compilerTaskOptions:(nullable id)options
                                               error:(NSError **)error {
    if (error) *error = nil;
    if (@available(macOS 26.0, *)) {
        GarnetDevice *dev = self.device;
        if (!dev || ![descriptor isKindOfClass:MTL4ComputePipelineDescriptor.class])
            return fail4(error, @"invalid MTL4ComputePipelineDescriptor");
        auto *d = (MTL4ComputePipelineDescriptor *)descriptor;
        MTLPipelineOption legacyOptions;
        NSArray<id<MTLBinaryArchive>> *archives = nil;
        StageLinking stage;
        if (!pipeline_options(d.options, legacyOptions, error) || !lookup_archives(dev, options, archives, error) ||
            !resolve_linking(dev, d.staticLinkingDescriptor, link, stage, error))
            return nil;
        id<MTLFunction> function = resolve_function(dev, d.computeFunctionDescriptor, error);
        if (!function) return nil;
        /* Recognized matmul kernels keep their cooperative-matrix pipeline. */
        if (!link && !stage.linked) {
            NSError *wmmaError = nil;
            id wmma = [dev gmNewMtl4WmmaPipelineForFunction:function error:&wmmaError];
            if (wmma) return wmma;
            if (wmmaError) {
                if (error) *error = wmmaError;
                return nil;
            }
        }
        MTLComputePipelineDescriptor *p = [MTLComputePipelineDescriptor new];
        if (d.label) p.label = d.label;
        p.computeFunction = function;
        p.threadGroupSizeIsMultipleOfThreadExecutionWidth = d.threadGroupSizeIsMultipleOfThreadExecutionWidth;
        p.maxTotalThreadsPerThreadgroup = d.maxTotalThreadsPerThreadgroup;
        p.requiredThreadsPerThreadgroup = d.requiredThreadsPerThreadgroup;
        p.supportIndirectCommandBuffers =
            d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        p.supportAddingBinaryFunctions = d.supportBinaryLinking || stage.binary;
        if (stage.linked) p.linkedFunctions = stage.linked;
        if (stage.preloaded) p.preloadedLibraries = stage.preloaded;
        if (stage.maxCallStackDepth) p.maxCallStackDepth = stage.maxCallStackDepth;
        if (archives) p.binaryArchives = archives;
        id pso = [(id<MTLDevice>)dev newComputePipelineStateWithDescriptor:p options:legacyOptions
                                                                reflection:nil error:error];
        if (pso && d.label) [pso setLabel:d.label];
        if (pso && self.gmSerializer)
            [((GarnetNativeMTL4PipelineDataSetSerializer *)self.gmSerializer).archive
                addComputePipelineFunctionsWithDescriptor:p error:nil];
        return pso;
    }
    return fail4(error, @"Metal 4 requires macOS 26");
}

- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                                compilerTaskOptions:(nullable id)options
                                              error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                  compilerTaskOptions:options error:error];
}

- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                           dynamicLinkingDescriptor:(nullable MTL4RenderPipelineDynamicLinkingDescriptor *)link
                                compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
                                              error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    GarnetDevice *dev = self.device;
    if (!dev || ![descriptor isKindOfClass:MTL4PipelineDescriptor.class])
        return fail4(error, @"invalid Metal 4 render pipeline descriptor");
    MTLPipelineOption legacyOptions;
    NSArray<id<MTLBinaryArchive>> *archives = nil;
    if (!pipeline_options(((MTL4PipelineDescriptor *)descriptor).options, legacyOptions, error) ||
        !lookup_archives(dev, options, archives, error))
        return nil;

    if ([descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class]) {
        auto *d = (MTL4RenderPipelineDescriptor *)descriptor;
        StageLinking vs, fs;
        if (!resolve_linking(dev, d.vertexStaticLinkingDescriptor, link.vertexLinkingDescriptor, vs, error) ||
            !resolve_linking(dev, d.fragmentStaticLinkingDescriptor, link.fragmentLinkingDescriptor, fs, error))
            return nil;
        MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = resolve_function(dev, d.vertexFunctionDescriptor, error);
        if (!p.vertexFunction) return nil;
        if (d.fragmentFunctionDescriptor) {
            p.fragmentFunction = resolve_function(dev, d.fragmentFunctionDescriptor, error);
            if (!p.fragmentFunction) return nil;
        }
        if (d.label) p.label = d.label;
        p.vertexDescriptor = d.vertexDescriptor;
        p.rasterSampleCount = d.rasterSampleCount ?: 1;
        p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
        p.rasterizationEnabled = d.rasterizationEnabled;
        p.maxVertexAmplificationCount = d.maxVertexAmplificationCount ?: 1;
        p.inputPrimitiveTopology = d.inputPrimitiveTopology;
        p.supportIndirectCommandBuffers =
            d.supportIndirectCommandBuffers == MTL4IndirectCommandBufferSupportStateEnabled;
        p.supportAddingVertexBinaryFunctions = d.supportVertexBinaryLinking || vs.binary;
        p.supportAddingFragmentBinaryFunctions = d.supportFragmentBinaryLinking || fs.binary;
        if (vs.linked) p.vertexLinkedFunctions = vs.linked;
        if (fs.linked) p.fragmentLinkedFunctions = fs.linked;
        if (vs.preloaded) p.vertexPreloadedLibraries = vs.preloaded;
        if (fs.preloaded) p.fragmentPreloadedLibraries = fs.preloaded;
        if (vs.maxCallStackDepth) p.maxVertexCallStackDepth = vs.maxCallStackDepth;
        if (fs.maxCallStackDepth) p.maxFragmentCallStackDepth = fs.maxCallStackDepth;
        if (archives) p.binaryArchives = archives;
        for (NSUInteger i = 0; i < 8; ++i) copy_color(d.colorAttachments[i], p.colorAttachments[i]);
        id pso = [(id<MTLDevice>)dev newRenderPipelineStateWithDescriptor:p options:legacyOptions
                                                               reflection:nil error:error];
        if (pso) {
            objc_setAssociatedObject(pso, &kBaseDescriptorKey, [p copy], OBJC_ASSOCIATION_RETAIN);
            [pso gmSetSpecializationDescriptor:d];
            if (d.colorAttachmentMappingState)
                gm::native::render_detail::set_pipeline_inherits_color_map(pso, p.colorAttachments);
            if (self.gmSerializer)
                [((GarnetNativeMTL4PipelineDataSetSerializer *)self.gmSerializer).archive
                    addRenderPipelineFunctionsWithDescriptor:p error:nil];
        }
        return pso;
    }
    if ([descriptor isKindOfClass:MTL4MeshRenderPipelineDescriptor.class]) {
        auto *d = (MTL4MeshRenderPipelineDescriptor *)descriptor;
        StageLinking object, mesh, fs;
        if (!resolve_linking(dev, d.objectStaticLinkingDescriptor, link.objectLinkingDescriptor, object, error) ||
            !resolve_linking(dev, d.meshStaticLinkingDescriptor, link.meshLinkingDescriptor, mesh, error) ||
            !resolve_linking(dev, d.fragmentStaticLinkingDescriptor, link.fragmentLinkingDescriptor, fs, error))
            return nil;
        MTLMeshRenderPipelineDescriptor *p = [MTLMeshRenderPipelineDescriptor new];
        p.meshFunction = resolve_function(dev, d.meshFunctionDescriptor, error);
        if (!p.meshFunction) return nil;
        if (d.objectFunctionDescriptor) {
            p.objectFunction = resolve_function(dev, d.objectFunctionDescriptor, error);
            if (!p.objectFunction) return nil;
        }
        if (d.fragmentFunctionDescriptor) {
            p.fragmentFunction = resolve_function(dev, d.fragmentFunctionDescriptor, error);
            if (!p.fragmentFunction) return nil;
        }
        if (d.label) p.label = d.label;
        p.maxTotalThreadsPerObjectThreadgroup = d.maxTotalThreadsPerObjectThreadgroup;
        p.maxTotalThreadsPerMeshThreadgroup = d.maxTotalThreadsPerMeshThreadgroup;
        p.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth = d.objectThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        p.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth = d.meshThreadgroupSizeIsMultipleOfThreadExecutionWidth;
        p.payloadMemoryLength = d.payloadMemoryLength;
        p.maxTotalThreadgroupsPerMeshGrid = d.maxTotalThreadgroupsPerMeshGrid;
        p.requiredThreadsPerObjectThreadgroup = d.requiredThreadsPerObjectThreadgroup;
        p.requiredThreadsPerMeshThreadgroup = d.requiredThreadsPerMeshThreadgroup;
        p.rasterSampleCount = d.rasterSampleCount ?: 1;
        p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
        p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
        p.rasterizationEnabled = d.rasterizationEnabled;
        p.maxVertexAmplificationCount = d.maxVertexAmplificationCount ?: 1;
        if (object.linked) p.objectLinkedFunctions = object.linked;
        if (mesh.linked) p.meshLinkedFunctions = mesh.linked;
        if (fs.linked) p.fragmentLinkedFunctions = fs.linked;
        if (archives) p.binaryArchives = archives;
        for (NSUInteger i = 0; i < 8; ++i) copy_color(d.colorAttachments[i], p.colorAttachments[i]);
        id pso = [(id<MTLDevice>)dev newRenderPipelineStateWithMeshDescriptor:p options:legacyOptions
                                                                   reflection:nil error:error];
        [pso gmSetSpecializationDescriptor:d];
        if (d.colorAttachmentMappingState)
            gm::native::render_detail::set_pipeline_inherits_color_map(pso, p.colorAttachments);
        return pso;
    }
    if ([descriptor isKindOfClass:MTL4TileRenderPipelineDescriptor.class]) {
        auto *d = (MTL4TileRenderPipelineDescriptor *)descriptor;
        StageLinking tile;
        if (!resolve_linking(dev, d.staticLinkingDescriptor, link.tileLinkingDescriptor, tile, error)) return nil;
        MTLTileRenderPipelineDescriptor *p = [MTLTileRenderPipelineDescriptor new];
        p.tileFunction = resolve_function(dev, d.tileFunctionDescriptor, error);
        if (!p.tileFunction) return nil;
        if (d.label) p.label = d.label;
        p.rasterSampleCount = d.rasterSampleCount ?: 1;
        p.threadgroupSizeMatchesTileSize = d.threadgroupSizeMatchesTileSize;
        p.maxTotalThreadsPerThreadgroup = d.maxTotalThreadsPerThreadgroup;
        p.requiredThreadsPerThreadgroup = d.requiredThreadsPerThreadgroup;
        p.supportAddingBinaryFunctions = d.supportBinaryLinking || tile.binary;
        if (tile.linked) p.linkedFunctions = tile.linked;
        if (archives) p.binaryArchives = archives;
        for (NSUInteger i = 0; i < 8; ++i) p.colorAttachments[i].pixelFormat = d.colorAttachments[i].pixelFormat;
        id pso = [(id<MTLDevice>)dev newRenderPipelineStateWithTileDescriptor:p options:legacyOptions
                                                                   reflection:nil error:error];
        [pso gmSetSpecializationDescriptor:d];
        return pso;
    }
    return fail4(error, @"unsupported Metal 4 pipeline descriptor");
}

- (nullable id)newRenderPipelineStateBySpecializationWithDescriptor:(id)descriptor
                                                           pipeline:(id)pipeline
                                                              error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    GarnetDevice *dev = self.device;
    MTLRenderPipelineDescriptor *base = pipeline ? objc_getAssociatedObject(pipeline, &kBaseDescriptorKey) : nil;
    if (!dev || !base || (id)((id<MTLRenderPipelineState>)pipeline).device != dev)
        return fail4(error, @"specialization requires a render pipeline built by a Metal 4 compiler of this device");
    if (![descriptor isKindOfClass:MTL4RenderPipelineDescriptor.class])
        return fail4(error, @"only render pipelines can be specialized");
    auto *d = (MTL4RenderPipelineDescriptor *)descriptor;
    MTLPipelineOption legacyOptions;
    if (!pipeline_options(d.options, legacyOptions, error)) return nil;
    MTLRenderPipelineDescriptor *p = [base copy];
    if (d.label) p.label = d.label;
    if (d.vertexFunctionDescriptor) {
        p.vertexFunction = resolve_function(dev, d.vertexFunctionDescriptor, error);
        if (!p.vertexFunction) return nil;
    }
    if (d.fragmentFunctionDescriptor) {
        p.fragmentFunction = resolve_function(dev, d.fragmentFunctionDescriptor, error);
        if (!p.fragmentFunction) return nil;
    }
    if (d.vertexDescriptor) p.vertexDescriptor = d.vertexDescriptor;
    if (d.rasterSampleCount) p.rasterSampleCount = d.rasterSampleCount;
    p.alphaToCoverageEnabled = d.alphaToCoverageState == MTL4AlphaToCoverageStateEnabled;
    p.alphaToOneEnabled = d.alphaToOneState == MTL4AlphaToOneStateEnabled;
    p.rasterizationEnabled = d.rasterizationEnabled;
    if (d.maxVertexAmplificationCount) p.maxVertexAmplificationCount = d.maxVertexAmplificationCount;
    if (d.inputPrimitiveTopology != MTLPrimitiveTopologyClassUnspecified)
        p.inputPrimitiveTopology = d.inputPrimitiveTopology;
    for (NSUInteger i = 0; i < 8; ++i) {
        MTL4RenderPipelineColorAttachmentDescriptor *src = d.colorAttachments[i];
        MTLRenderPipelineColorAttachmentDescriptor *dst = p.colorAttachments[i];
        if (src.pixelFormat != MTLPixelFormatInvalid) copy_color(src, dst);
    }
    id pso = [(id<MTLDevice>)dev newRenderPipelineStateWithDescriptor:p options:legacyOptions
                                                           reflection:nil error:error];
    if (pso && d.colorAttachmentMappingState)
        gm::native::render_detail::set_pipeline_inherits_color_map(pso, p.colorAttachments);
    return pso;
}

- (nullable id)newBinaryFunctionWithDescriptor:(MTL4BinaryFunctionDescriptor *)descriptor
                           compilerTaskOptions:(nullable MTL4CompilerTaskOptions *)options
                                         error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    GarnetDevice *dev = self.device;
    if (!dev || !descriptor.name.length ||
        (descriptor.options & ~MTL4BinaryFunctionOptionPipelineIndependent) != 0)
        return fail4(error, @"binary function requires a name and supported options");
    NSArray<id<MTLBinaryArchive>> *archives = nil;
    if (!lookup_archives(dev, options, archives, error)) return nil;
    id<MTLFunction> function = resolve_function(dev, descriptor.functionDescriptor, error);
    if (!function) return nil;
    if (self.gmSerializer && [descriptor.functionDescriptor isKindOfClass:MTL4LibraryFunctionDescriptor.class]) {
        auto *source = (MTL4LibraryFunctionDescriptor *)descriptor.functionDescriptor;
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        fd.name = source.name;
        [((GarnetNativeMTL4PipelineDataSetSerializer *)self.gmSerializer).archive
            addFunctionWithDescriptor:fd library:source.library error:nil];
    }
    return [[GarnetNativeBinaryFunction alloc] initWithName:descriptor.name function:function];
}

- (nullable id)newMachineLearningPipelineStateWithDescriptor:(id)descriptor
                                                       error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (error) *error = nil;
    return gm_native_ml_pipeline((id<MTLDevice>)self.device, descriptor, error);
}

#define GM_MTL4_TASK(expression)                                                                      \
    return [[GarnetNativeMTL4CompilerTask alloc] initWithCompiler:self queue:_queue                   \
        build:^id(NSError **error) { return (expression); }                                           \
        completion:(void (^)(id, NSError *))completion]

- (id)newLibraryWithDescriptor:(id)descriptor completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    id snapshot = [descriptor copy];
    GM_MTL4_TASK([self newLibraryWithDescriptor:snapshot error:error]);
}
- (id)newDynamicLibrary:(id<MTLLibrary>)library completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    GM_MTL4_TASK([self newDynamicLibrary:library error:error]);
}
- (id)newDynamicLibraryWithURL:(NSURL *)url completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    GM_MTL4_TASK([self newDynamicLibraryWithURL:url error:error]);
}
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
                        compilerTaskOptions:(id)options
                          completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                   compilerTaskOptions:options completionHandler:completion];
}
- (id)newComputePipelineStateWithDescriptor:(id)descriptor
                   dynamicLinkingDescriptor:(id)link
                        compilerTaskOptions:(id)options
                          completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    id snapshot = [descriptor copy], linkCopy = [link copy], optionsCopy = [options copy];
    GM_MTL4_TASK([self newComputePipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:linkCopy
                                         compilerTaskOptions:optionsCopy error:error]);
}
- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
                       compilerTaskOptions:(id)options
                         completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil
                                  compilerTaskOptions:options completionHandler:completion];
}
- (id)newRenderPipelineStateWithDescriptor:(id)descriptor
                  dynamicLinkingDescriptor:(id)link
                       compilerTaskOptions:(id)options
                         completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    id snapshot = [descriptor copy], linkCopy = [link copy], optionsCopy = [options copy];
    GM_MTL4_TASK([self newRenderPipelineStateWithDescriptor:snapshot dynamicLinkingDescriptor:linkCopy
                                        compilerTaskOptions:optionsCopy error:error]);
}
- (id)newRenderPipelineStateBySpecializationWithDescriptor:(id)descriptor
                                                  pipeline:(id)pipeline
                                         completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    id snapshot = [descriptor copy];
    GM_MTL4_TASK([self newRenderPipelineStateBySpecializationWithDescriptor:snapshot pipeline:pipeline
                                                                      error:error]);
}
- (id)newBinaryFunctionWithDescriptor:(id)descriptor
                  compilerTaskOptions:(id)options
                    completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    id snapshot = [descriptor copy], optionsCopy = [options copy];
    GM_MTL4_TASK([self newBinaryFunctionWithDescriptor:snapshot compilerTaskOptions:optionsCopy error:error]);
}
- (id)newMachineLearningPipelineStateWithDescriptor:(id)descriptor
                                  completionHandler:(id)completion API_AVAILABLE(macos(26.0)) {
    GM_MTL4_TASK([self newMachineLearningPipelineStateWithDescriptor:descriptor error:error]);
}
#undef GM_MTL4_TASK
@end

@implementation GarnetNativeMTL4Archive
- (nullable instancetype)initWithDevice:(GarnetDevice *)device url:(NSURL *)url error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!url.isFileURL || !url.path.length) {
        if (error)
            *error = [GarnetNativeBinaryArchive gmBinaryArchiveError:MTLBinaryArchiveErrorInvalidFile
                                                              detail:@"archive requires a local file URL"];
        return nil;
    }
    MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new];
    d.url = url;
    _gmDevice = device;
    _archive = [(id<MTLDevice>)device newBinaryArchiveWithDescriptor:d error:error];
    return _archive ? self : nil;
}
- (GarnetNativeMTL4Compiler *)gmCompiler {
    return [(id<MTLDevice>)_gmDevice newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:nil];
}
- (MTL4CompilerTaskOptions *)gmLookup {
    MTL4CompilerTaskOptions *options = [MTL4CompilerTaskOptions new];
    options.lookupArchives = @[ (id<MTL4Archive>)self ];
    return options;
}
- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil error:error];
}
- (nullable id)newComputePipelineStateWithDescriptor:(id)descriptor
                            dynamicLinkingDescriptor:(id)link
                                               error:(NSError **)error {
    return [[self gmCompiler] newComputePipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:link
                                                compilerTaskOptions:[self gmLookup] error:error];
}
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:descriptor dynamicLinkingDescriptor:nil error:error];
}
- (nullable id)newRenderPipelineStateWithDescriptor:(id)descriptor
                           dynamicLinkingDescriptor:(id)link
                                              error:(NSError **)error {
    return [(id<MTL4Compiler>)[self gmCompiler] newRenderPipelineStateWithDescriptor:descriptor
                                                           dynamicLinkingDescriptor:link
                                                                compilerTaskOptions:[self gmLookup]
                                                                              error:error];
}
- (nullable id)newBinaryFunctionWithDescriptor:(id)descriptor error:(NSError **)error {
    return [(id<MTL4Compiler>)[self gmCompiler] newBinaryFunctionWithDescriptor:descriptor
                                                            compilerTaskOptions:[self gmLookup]
                                                                          error:error];
}
@end

@implementation GarnetDevice (NativeMetal4Compiler)
- (nullable id)newCompilerWithDescriptor:(nullable id)descriptor error:(NSError **)error {
    if (error) *error = nil;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return fail4(error, @"GarnetDevice not ready");
    GarnetNativeMTL4Compiler *compiler = [[GarnetNativeMTL4Compiler alloc] initWithCore:core device:self];
    if (@available(macOS 26.0, *)) {
        if ([descriptor isKindOfClass:MTL4CompilerDescriptor.class]) {
            auto *d = (MTL4CompilerDescriptor *)descriptor;
            compiler.label = d.label;
            id serializer = d.pipelineDataSetSerializer;
            if (serializer && (![serializer isKindOfClass:GarnetNativeMTL4PipelineDataSetSerializer.class] ||
                               [(GarnetNativeMTL4PipelineDataSetSerializer *)serializer device] != self))
                return fail4(error, @"pipeline data set serializer belongs to another device");
            compiler.gmSerializer = serializer;
        }
    }
    return compiler;
}
- (nullable id)newPipelineDataSetSerializerWithDescriptor:(id)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) *error = nil;
    if (@available(macOS 26.0, *))
        return [[GarnetNativeMTL4PipelineDataSetSerializer alloc] initWithDevice:self error:error];
    return fail4(error, @"Metal 4 requires macOS 26");
}
- (nullable id)newPipelineDataSetSerializerWithDescriptor:(id)descriptor {
    return [self newPipelineDataSetSerializerWithDescriptor:descriptor error:nil];
}
- (nullable id)newArchiveWithURL:(NSURL *)url error:(NSError **)error {
    if (error) *error = nil;
    if (@available(macOS 26.0, *))
        return [[GarnetNativeMTL4Archive alloc] initWithDevice:self url:url error:error];
    return fail4(error, @"Metal 4 requires macOS 26");
}
@end
