/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_argument_encoder.mm - MTLArgumentEncoder. Buffers are stored as
 * GPU addresses, textures and samplers as resource heap IDs.
 */
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_icb.h"
#import "gm_native_objc_icb_render.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_reflection.h"
#import "gm_native_objc_resource_heap.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_vft.h"

#include <initializer_list>

using gm::native::mtl::ArgumentLayout;

static void bad_argument(NSString *reason) {
    [NSException raise:NSInvalidArgumentException format:@"%@", reason];
}

@implementation GarnetNativeArgumentEncoder {
    GarnetDevice *_device;
    std::shared_ptr<const ArgumentLayout> _layout;
    GarnetNativeBuffer *_buffer;
    NSUInteger _offset;
    NSString *_label;
}

- (nullable instancetype)initWithLayout:(std::shared_ptr<const ArgumentLayout>)layout device:(GarnetDevice *)device {
    if (!layout || !device || !(self = [super init])) return nil;
    _layout = std::move(layout);
    _device = device;
    return self;
}

- (GarnetDevice *)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)encodedLength { return _layout->length; }
- (NSUInteger)alignment { return _layout->alignment; }

- (void)setArgumentBuffer:(nullable id)buffer offset:(NSUInteger)offset {
    _buffer = nil;
    _offset = 0;
    if (!buffer) return;
    GarnetNativeBuffer *b = buffer;
    if (![buffer isKindOfClass:GarnetNativeBuffer.class] || b.device != _device || !b.contents ||
        offset % _layout->alignment || offset > b.length || _layout->length > b.length - offset)
        bad_argument(@"argument buffer destination is unmapped, misaligned or too small");
    [b gmPinManagedBda:gm::native::BdaPinSite::ArgumentBuffer];
    _buffer = b;
    _offset = offset;
}

- (void)setArgumentBuffer:(nullable id)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element {
    if (element > (NSUIntegerMax - start) / _layout->length) bad_argument(@"argument buffer array offset overflows");
    [self setArgumentBuffer:buffer offset:start + element * _layout->length];
}

- (const ArgumentLayout::Field &)gmFieldAtIndex:(NSUInteger)index {
    const auto it = _layout->fields.find(index);
    if (!_buffer || it == _layout->fields.end())
        bad_argument([NSString stringWithFormat:@"argument ID %lu has no destination", (unsigned long)index]);
    return it->second;
}

- (void)gmStore:(uint64_t)value atIndex:(NSUInteger)index types:(std::initializer_list<MTLDataType>)types {
    const auto &field = [self gmFieldAtIndex:index];
    for (MTLDataType type : types) {
        if (field.type != type) continue;
        std::memcpy(static_cast<uint8_t *>(_buffer.contents) + _offset + field.offset, &value, sizeof(value));
        if ([_buffer gmIsManagedDualCopy])
            [_buffer didModifyRange:NSMakeRange(_offset + field.offset, sizeof(value))];
        return;
    }
    bad_argument([NSString stringWithFormat:@"argument ID %lu has another type", (unsigned long)index]);
}

/* nil encodes as 0. */
- (BOOL)gmCheck:(nullable id)object isKind:(std::initializer_list<Class>)classes {
    if (!object) return NO;
    for (Class cls : classes) {
        if ([object isKindOfClass:cls] && [object device] == _device) return YES;
    }
    bad_argument(@"argument resource belongs to another device or has the wrong type");
    return NO;
}

- (void *)constantDataAtIndex:(NSUInteger)index {
    const auto &field = [self gmFieldAtIndex:index];
    switch (field.type) {
    case MTLDataTypePointer: case MTLDataTypeTexture: case MTLDataTypeSampler: case MTLDataTypeRenderPipeline:
    case MTLDataTypeComputePipeline: case gm::native::mtl::kDataTypeDepthStencilState:
    case MTLDataTypeIndirectCommandBuffer: case MTLDataTypeVisibleFunctionTable:
    case MTLDataTypeIntersectionFunctionTable: case MTLDataTypePrimitiveAccelerationStructure:
    case MTLDataTypeInstanceAccelerationStructure:
        bad_argument([NSString stringWithFormat:@"argument ID %lu is not constant data", (unsigned long)index]);
    default:
        if ([_buffer gmIsManagedDualCopy])
            [_buffer didModifyRange:NSMakeRange(_offset + field.offset, field.size)];
        return static_cast<uint8_t *>(_buffer.contents) + _offset + field.offset;
    }
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    uint64_t va = 0;
    if ([self gmCheck:buffer isKind:{GarnetNativeBuffer.class}]) {
        GarnetNativeBuffer *b = buffer;
        const auto &nested = [self gmFieldAtIndex:index].nested;
        if (offset > b.length || (nested && nested->length > b.length - offset))
            bad_argument(@"argument buffer resource offset is out of range");
        [b gmPinManagedBda:gm::native::BdaPinSite::ArgumentBuffer];
        va = [b gmBaseGpuVA] + offset;
    }
    [self gmStore:va atIndex:index types:{MTLDataTypePointer}];
}

- (void)setTexture:(nullable id)texture atIndex:(NSUInteger)index {
    uint64_t rid = 0;
    if ([self gmCheck:texture isKind:{GarnetNativeTexture.class}]) {
        rid = gm::native::mtl::resource_heap_id([_device gmDeviceCore], texture);
        if (!rid) bad_argument(@"texture cannot be placed in an argument buffer");
    }
    [self gmStore:rid atIndex:index types:{MTLDataTypeTexture}];
}

- (void)setSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    uint64_t rid = 0;
    if ([self gmCheck:sampler isKind:{GarnetNativeSamplerState.class}]) {
        rid = gm::native::mtl::resource_heap_id([_device gmDeviceCore], sampler);
        if (!rid) bad_argument(@"sampler cannot be placed in an argument buffer");
    }
    [self gmStore:rid atIndex:index types:{MTLDataTypeSampler}];
}

- (void)setDepthStencilState:(nullable id)state atIndex:(NSUInteger)index {
    uint64_t rid = 0;
    if ([self gmCheck:state isKind:{GarnetNativeDepthStencilState.class}])
        rid = [static_cast<GarnetNativeDepthStencilState *>(state) gpuResourceID]._impl;
    [self gmStore:rid atIndex:index types:{gm::native::mtl::kDataTypeDepthStencilState}];
}

- (void)setIndirectCommandBuffer:(nullable id)icb atIndex:(NSUInteger)index {
    if ([icb isKindOfClass:GarnetNativeIndirectCommandBuffer.class])
        [(GarnetNativeIndirectCommandBuffer *)icb gmMarkGpuWritable];
    const uint64_t va = [self gmCheck:icb isKind:{GarnetNativeIndirectCommandBuffer.class}]
                            ? [(GarnetNativeIndirectCommandBuffer *)icb gmGpuAddress] : 0;
    [self gmStore:va atIndex:index types:{MTLDataTypeIndirectCommandBuffer}];
}

- (void)setComputePipelineState:(nullable id)pipeline atIndex:(NSUInteger)index {
    const uint64_t va = [self gmCheck:pipeline isKind:{GarnetNativeComputePipelineState.class}]
                            ? [(GarnetNativeComputePipelineState *)pipeline gmEnsureIcbMirrorGpuVA] : 0;
    [self gmStore:va atIndex:index types:{MTLDataTypeComputePipeline}];
}

- (void)setRenderPipelineState:(nullable id)pipeline atIndex:(NSUInteger)index {
    uint64_t va = 0;
    if ([self gmCheck:pipeline isKind:{GarnetNativeRenderPipelineState.class}]) {
        auto *pso = static_cast<GarnetNativeRenderPipelineState *>(pipeline);
        if (pso.supportIndirectCommandBuffers) {
            gm::native::mtl::register_render_icb_pipeline(*[pso gmCore], pso, &va);
        }
    }
    [self gmStore:va atIndex:index types:{MTLDataTypeRenderPipeline}];
}

- (void)setAccelerationStructure:(nullable id)structure atIndex:(NSUInteger)index {
    const uint64_t va = [self gmCheck:structure isKind:{GarnetNativeAccelerationStructure.class}]
                            ? [(GarnetNativeAccelerationStructure *)structure gmBaseGpuVA] : 0;
    [self gmStore:va atIndex:index
            types:{MTLDataTypePrimitiveAccelerationStructure, MTLDataTypeInstanceAccelerationStructure}];
}

- (void)setVisibleFunctionTable:(nullable id)table atIndex:(NSUInteger)index {
    const uint64_t va = [self gmCheck:table isKind:{GarnetNativeVisibleFunctionTable.class}]
                            ? [(GarnetNativeVisibleFunctionTable *)table gpuResourceID]._impl : 0;
    [self gmStore:va atIndex:index types:{MTLDataTypeVisibleFunctionTable}];
}

- (void)setIntersectionFunctionTable:(nullable id)table atIndex:(NSUInteger)index {
    const uint64_t va = [self gmCheck:table isKind:{GarnetNativeIntersectionFunctionTable.class}]
                            ? [(GarnetNativeIntersectionFunctionTable *)table gpuResourceID]._impl : 0;
    [self gmStore:va atIndex:index types:{MTLDataTypeIntersectionFunctionTable}];
}

- (void)setBuffers:(const id __unsafe_unretained *)objects offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:objects[i] offset:offsets[i] atIndex:range.location + i];
}
#define GM_RANGE_SETTER(plural, single)                                                      \
    - (void)plural:(const id __unsafe_unretained *)objects withRange:(NSRange)range {        \
        for (NSUInteger i = 0; i < range.length; ++i) [self single:objects[i] atIndex:range.location + i]; \
    }
GM_RANGE_SETTER(setTextures, setTexture)
GM_RANGE_SETTER(setSamplerStates, setSamplerState)
GM_RANGE_SETTER(setIndirectCommandBuffers, setIndirectCommandBuffer)
GM_RANGE_SETTER(setComputePipelineStates, setComputePipelineState)
GM_RANGE_SETTER(setRenderPipelineStates, setRenderPipelineState)
GM_RANGE_SETTER(setDepthStencilStates, setDepthStencilState)
GM_RANGE_SETTER(setVisibleFunctionTables, setVisibleFunctionTable)
GM_RANGE_SETTER(setIntersectionFunctionTables, setIntersectionFunctionTable)
#undef GM_RANGE_SETTER

- (nullable id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    const auto it = _layout->fields.find(index);
    if (it == _layout->fields.end()) return nil;
    return [[GarnetNativeArgumentEncoder alloc] initWithLayout:it->second.nested device:_device];
}

@end

@implementation GarnetNativeFunction (ArgumentEncoder)

- (nullable id)newArgumentEncoderWithBufferIndex:(NSUInteger)index {
    return [[GarnetNativeArgumentEncoder alloc]
        initWithLayout:ArgumentLayout::from_struct(gm::native::mtl::function_buffer_struct(self, index))
                device:self.device];
}

- (nullable id)newArgumentEncoderWithBufferIndex:(NSUInteger)index
                                      reflection:(MTLAutoreleasedArgument _Nullable * _Nullable)reflection {
    if (reflection) {
        *reflection = nil;
        MTLComputePipelineReflection *r = gm::native::mtl::compute_reflection(
            self.device, self, nil, MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo, nil);
        for (MTLArgument *a in r.arguments) {
            if (a.type == MTLArgumentTypeBuffer && a.index == index) *reflection = a;
        }
    }
    return [self newArgumentEncoderWithBufferIndex:index];
}

/* Private getter clients use to export a function. */
- (NSData *)bitcodeData { return [self gmBitcodeData]; }

@end

@implementation GarnetDevice (ArgumentEncoder)

- (nullable id)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    return [[GarnetNativeArgumentEncoder alloc] initWithLayout:ArgumentLayout::from_descriptors(arguments) device:self];
}

- (nullable id)newArgumentEncoderWithBufferBinding:(id<MTLBufferBinding>)binding API_AVAILABLE(macos(13.0)) {
    return [[GarnetNativeArgumentEncoder alloc] initWithLayout:ArgumentLayout::from_struct(binding.bufferStructType)
                                                        device:self];
}

- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (NSUInteger)maxArgumentBufferSamplerCount {
    return static_cast<NSUInteger>(gm::native::mtl::ResourceHeap::kMaxCount - 1u);
}

@end
