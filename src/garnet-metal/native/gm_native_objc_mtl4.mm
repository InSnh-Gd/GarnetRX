/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_mtl4.mm - Pure-native Metal 4 core implementation over
 * gm_native_mtl4.*, gm_native_ai_wmma.*, and NativeComputeRunner (MES 12.1 UMQ).
 */
#import "gm_native_objc_log.h"
#import "gm_native_objc_mtl4_internal.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_residency.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_sparse.h"

#include "gm_native_mtl_apps_state.h"
#include "gm_native_objc_mtl4_barrier_pure.h"
#include "garnet_tensor_pure.h"

#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

/* Hidden sparse resource-state helpers implemented in gm_native_objc_sparse.mm. */
@interface GarnetNativeCommandBuffer (GarnetMtl4SparseMapping)
- (nullable id)resourceStateCommandEncoder;
@end

@interface GarnetNativeResourceStateEncoder : NSObject
- (void)updateTextureMappings:(id)texture
                         mode:(MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions
                    mipLevels:(const NSUInteger *)levels
                       slices:(const NSUInteger *)slices
                   numRegions:(NSUInteger)count;
- (void)endEncoding;
@end

namespace {

static constexpr uint64_t kDefaultAllocatorBytes = 4ull * 1024ull * 1024ull; /* 4 MiB ring */
static constexpr uint64_t kMaxArgTableBindings   = gm::native::kNativeMtl4MaxBindings;

/* Keyed by the tensor's resource ID, the GPU address of its descriptor. */
static std::mutex g_tensorRegistryMutex;
static std::unordered_map<uint64_t, __weak GarnetNativeTensor *> g_tensorRegistry;

static GarnetNativeTensor * _Nullable lookup_tensor(uint64_t rid) {
    std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
    auto it = g_tensorRegistry.find(rid);
    if (it == g_tensorRegistry.end()) {
        return nil;
    }
    GarnetNativeTensor *t = it->second;
    if (!t) {
        g_tensorRegistry.erase(it);
    }
    return t;
}

static MTLResourceID image_id(GarnetDevice *device, id object) {
    MTLResourceID value = {};
    value._impl = gm::native::mtl::resource_heap_id([device gmDeviceCore], object);
    return value;
}

static id lookup_image(GarnetDevice *device, uint64_t rid) {
    auto core = [device gmDeviceCore];
    return core ? gm::native::mtl::resource_heap_object(*core, rid) : nil;
}

static NSInteger get_int_prop(id obj, const char *selName, NSInteger fallback = 0) {
    if (!obj) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static NSUInteger get_uint_prop(id obj, const char *selName, NSUInteger fallback = 0) {
    if (!obj) return fallback;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return fallback;
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

static id _Nullable get_obj_prop(id obj, const char *selName) {
    if (!obj) return nil;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, s);
}

static NSInteger get_extent_value(id extentsObj, NSUInteger dimIndex) {
    if (!extentsObj) return 0;
    SEL s = sel_registerName("extentAtDimensionIndex:");
    if ([extentsObj respondsToSelector:s]) {
        return ((NSInteger (*)(id, SEL, NSUInteger))objc_msgSend)(extentsObj, s, dimIndex);
    }
    SEL s2 = sel_registerName("objectAtIndexedSubscript:");
    if ([extentsObj respondsToSelector:s2]) {
        id n = ((id (*)(id, SEL, NSUInteger))objc_msgSend)(extentsObj, s2, dimIndex);
        if ([n isKindOfClass:[NSNumber class]]) {
            return static_cast<NSNumber *>(n).integerValue;
        }
    }
    return 0;
}

static BOOL parse_tensor_descriptor(id descriptor,
                                    gm::native::mtl::Mtl4TensorCreateInput &in,
                                    NSInteger &outDataType,
                                    NSUInteger &outUsage,
                                    std::string &outError) {
    if (!descriptor) {
        outError = "MTLTensorDescriptor is nil";
        return NO;
    }
    outDataType = get_int_prop(descriptor, "dataType", 0);
    outUsage = get_uint_prop(descriptor, "usage", 0);
    id dimsObj = get_obj_prop(descriptor, "dimensions");
    if (!dimsObj) {
        outError = "MTLTensorDescriptor.dimensions is nil";
        return NO;
    }
    const NSUInteger rank = get_uint_prop(dimsObj, "rank", 0);
    if (rank == 0 || rank > gm::native::kNativeMtl4TensorMaxRank) {
        outError = "MTLTensorDescriptor rank must be in [1, 16]";
        return NO;
    }

    in.rank = static_cast<uint32_t>(rank);
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260400
    static_assert(MTLTensorDataTypeInt4 == 143 && MTLTensorDataTypeUInt4 == 144);
#endif
    in.mtl_data_type = outDataType;
    for (NSUInteger i = 0; i < rank; ++i) {
        const NSInteger ext = get_extent_value(dimsObj, i);
        if (ext <= 0) {
            outError = "MTLTensorDescriptor extent must be > 0";
            return NO;
        }
        in.extents[i] = static_cast<uint64_t>(ext);
    }

    id stridesObj = get_obj_prop(descriptor, "strides");
    if (stridesObj) {
        const NSUInteger sRank = get_uint_prop(stridesObj, "rank", 0);
        if (sRank != rank) {
            outError = "MTLTensorDescriptor strides rank must match dimensions rank";
            return NO;
        }
        in.has_strides = true;
        for (NSUInteger i = 0; i < rank; ++i) {
            const NSInteger st = get_extent_value(stridesObj, i);
            if (st <= 0) {
                outError = "MTLTensorDescriptor stride must be > 0";
                return NO;
            }
            in.elem_strides[i] = static_cast<uint64_t>(st);
        }
    }

    return YES;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CommitFeedback (hidden)
 * ------------------------------------------------------------------------- */

__attribute__((visibility("hidden")))
@interface GarnetNativeMTL4CommitFeedback : NSObject
@property (nonatomic, readonly, nullable) NSError *error;
@property (nonatomic, readonly) CFTimeInterval GPUStartTime;
@property (nonatomic, readonly) CFTimeInterval GPUEndTime;
- (instancetype)initWithError:(nullable NSError *)error
                    startTime:(CFTimeInterval)startTime
                      endTime:(CFTimeInterval)endTime;
@end

@implementation GarnetNativeMTL4CommitFeedback
- (instancetype)initWithError:(nullable NSError *)error
                    startTime:(CFTimeInterval)startTime
                      endTime:(CFTimeInterval)endTime {
    self = [super init];
    if (self) {
        _error = error;
        _GPUStartTime = startTime;
        _GPUEndTime = endTime;
    }
    return self;
}
@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ComputePipelineState (hidden)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4ComputePipelineState {
    GarnetNativeComputePipelineState *_wrapped;
    gm::native::NativeCompiledKernel _wmmaKernel;
    gm::native::NativeMlxWmmaCompileDesc _wmmaSpec;
    BOOL _isWmmaGemm;
}

- (instancetype)initWithWrappedPipeline:(GarnetNativeComputePipelineState *)wrapped {
    self = [super init];
    if (self) {
        _wrapped = wrapped;
        _device = wrapped.device;
        _isWmmaGemm = NO;
        _label = wrapped.label;
    }
    return self;
}

- (instancetype)initWithWmmaKernel:(const gm::native::NativeCompiledKernel &)kernel
                              spec:(const gm::native::NativeMlxWmmaCompileDesc &)spec
                            device:(GarnetDevice *)device
                             label:(NSString *)label {
    self = [super init];
    if (self) {
        _wmmaKernel = kernel;
        _wmmaSpec = spec;
        _device = device;
        _isWmmaGemm = YES;
        _label = [label copy];
    }
    return self;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup {
    if (_isWmmaGemm) return 256;
    return _wrapped ? _wrapped.maxTotalThreadsPerThreadgroup : 1024;
}

- (NSUInteger)threadExecutionWidth {
    if (_isWmmaGemm) return _wmmaKernel.wave_size ? _wmmaKernel.wave_size : 32;
    return _wrapped ? _wrapped.threadExecutionWidth : 64;
}

- (NSUInteger)staticThreadgroupMemoryLength {
    if (_isWmmaGemm) return std::max<NSUInteger>(_wmmaKernel.lds_bytes, _gmAlignedVariant.staticThreadgroupMemoryLength);
    return _wrapped ? _wrapped.staticThreadgroupMemoryLength : 0;
}

- (BOOL)isWmmaGemm {
    return _isWmmaGemm;
}

- (nullable GarnetNativeComputePipelineState *)gmWrapped {
    return _wrapped;
}

- (const gm::native::NativeCompiledKernel &)gmWmmaKernel {
    return _wmmaKernel;
}

- (const gm::native::NativeMlxWmmaCompileDesc &)gmWmmaSpec {
    return _wmmaSpec;
}

- (NSString *)rdna4MatmulPath {
    if (_gmMatmulGrid.simdgroups) return @"mpp_wmma_gfx12";
    return _isWmmaGemm ? @"wmma_native_gfx12" : @"air_nir_aco";
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeTensor
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeTensor {
    GarnetNativeBuffer *_buffer;
    NSUInteger _offset;
    NSInteger _dataType;
    NSUInteger _usage;
    BOOL _standalone; /* owns its backing, which Metal does not expose */
    gm::native::NativeTensorGpuDescriptor _desc;
    GarnetNativeBuffer *_descriptorBuffer; /* GPU copy of _desc, made by the first -gpuResourceID */
}

- (nullable instancetype)initWithBuffer:(GarnetNativeBuffer *)buffer
                                 offset:(NSUInteger)offset
                             descriptor:(id)descriptor
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!buffer) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"tensor backing buffer is nil");
        }
        return nil;
    }

    std::string err;
    gm::native::mtl::Mtl4TensorCreateInput in{};
    in.base_gpu_va = [buffer gmBaseGpuVA];
    in.buffer_bytes = buffer.length;
    in.offset_bytes = offset;
    uint64_t effectiveOffset;
    if (!parse_tensor_descriptor(descriptor, in, _dataType, _usage, err) ||
        !gm::native::mtl::validate_mtl4_tensor_create(in, _desc, effectiveOffset, err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _buffer = buffer;
    _offset = effectiveOffset;
    return self;
}

- (void)dealloc {
    if (!_descriptorBuffer) return;
    std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
    g_tensorRegistry.erase(_descriptorBuffer.gpuAddress);
}

- (nullable GarnetNativeBuffer *)buffer { return _standalone ? nil : _buffer; }
- (GarnetNativeBuffer *)gmBacking { return _buffer; }
- (void)gmSetStandalone { _standalone = YES; }
- (NSUInteger)offset { return _offset; }
- (NSInteger)dataType { return _dataType; }
- (NSUInteger)usage { return _usage; }
- (NSUInteger)rank { return _desc.rank; }
- (uint64_t)gpuAddress { return _desc.address; }

/* Shaders load this value from an argument buffer and read the descriptor behind it. */
- (MTLResourceID)gpuResourceID {
    @synchronized (self) {
        if (_descriptorBuffer) return MTLResourceID{._impl = _descriptorBuffer.gpuAddress};
        GarnetNativeBuffer *copy = [(GarnetDevice *)_buffer.device newBufferWithLength:sizeof(_desc)
                                                                             options:MTLResourceStorageModeShared];
        if (!copy.contents || !copy.gpuAddress) return MTLResourceID{};
        std::memcpy(copy.contents, &_desc, sizeof(_desc));
        _descriptorBuffer = copy;
        std::lock_guard<std::mutex> lock(g_tensorRegistryMutex);
        g_tensorRegistry[copy.gpuAddress] = self;
        return MTLResourceID{._impl = copy.gpuAddress};
    }
}

- (GarnetNativeBuffer *)gmDescriptorBuffer {
    return [self gpuResourceID]._impl ? _descriptorBuffer : nil;
}

- (const gm::native::NativeTensorGpuDescriptor &)gmTensorDescriptor {
    return _desc;
}

- (NSUInteger)gmExtentAtDimension:(NSUInteger)dim {
    return (dim < _desc.rank) ? static_cast<NSUInteger>(_desc.extents[_desc.rank - 1 - dim]) : 0;
}

- (NSUInteger)gmStrideElementsAtDimension:(NSUInteger)dim {
    if (dim >= _desc.rank) return 0;
    const uint64_t byte_stride = _desc.byte_strides[_desc.rank - 1 - dim];
    if (_desc.element_bytes == 0u) {
        // Packed 4-bit tensors: innermost dimension is unit-stride nibbles;
        // outer dimensions store byte strides, two elements per byte.
        return dim == 0 ? 1u : static_cast<NSUInteger>(byte_stride * 2u);
    }
    return static_cast<NSUInteger>(byte_stride / _desc.element_bytes);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ArgumentTable
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeTexture (Metal4ImageID)
- (MTLResourceID)gpuResourceID { return image_id(self.device, self); }
@end

@implementation GarnetNativeSamplerState (Metal4ImageID)
- (MTLResourceID)gpuResourceID { return image_id(self.device, self); }
@end

@implementation GarnetNativeMTL4ArgumentTable {
    gm::native::NativeMtl4ArgumentTable _table;
    NSUInteger _bufferLimit, _textureLimit, _samplerLimit;
    uint64_t _texIDs[gm::native::kNativeComputeTexDescLimit];
    uint64_t _sampIDs[gm::native::kNativeComputeSampDescLimit];
    __weak GarnetNativeBuffer *_buffers[gm::native::kNativeMtl4MaxBindings];
    GarnetNativeTensor *_tensors[gm::native::kNativeMtl4MaxBindings];
    NSUInteger _strides[gm::native::kNativeMtl4MaxBindings];
    __weak id _structures[gm::native::kNativeMtl4MaxBindings];
    BOOL _attributeStrides;
}

- (instancetype)initWithDevice:(GarnetDevice *)device
                     descriptor:(MTL4ArgumentTableDescriptor *)desc API_AVAILABLE(macos(26.0)) {
    self = [super init];
    if (self) {
        _device = device;
        _label = [desc.label copy];
        _bufferLimit = desc.maxBufferBindCount;
        _textureLimit = desc.maxTextureBindCount;
        _samplerLimit = desc.maxSamplerStateBindCount;
        _attributeStrides = desc.supportAttributeStrides;
        for (auto &stride : _strides) stride = MTLAttributeStrideStatic;
    }
    return self;
}

- (void)setAddress:(uint64_t)gpuAddress atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= _bufferLimit)
        [NSException raise:NSInvalidArgumentException format:@"invalid Metal 4 buffer binding"];
    _table.set_address(static_cast<uint32_t>(bindingIndex), gpuAddress);
    _strides[bindingIndex] = MTLAttributeStrideStatic;
    _structures[bindingIndex] = nil;
    _tensors[bindingIndex] = nil;
    _buffers[bindingIndex] = nil;
    if (!gpuAddress) return;
    auto core = [_device gmDeviceCore];
    if (!core) return;
    // Capture identity at setAddress time. A later VA reuse must not rebind the slot.
    GarnetNativeBuffer *owner = nil;
    {
        std::lock_guard<std::mutex> guard(core->bufferMutex);
        auto it = core->buffers.upper_bound(gpuAddress);
        if (it != core->buffers.begin()) owner = (--it)->second.buffer;
    }
    if (owner && gpuAddress - owner.gpuAddress < owner.length)
        _buffers[bindingIndex] = owner;
}

- (void)setAddress:(uint64_t)gpuAddress attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (!_attributeStrides)
        [NSException raise:NSInvalidArgumentException format:@"table was created without attribute strides"];
    [self setAddress:gpuAddress atIndex:index];
    _strides[index] = stride;
}

- (NSUInteger)gmStrideAtIndex:(NSUInteger)index {
    return index < kMaxArgTableBindings && _attributeStrides ? _strides[index] : MTLAttributeStrideStatic;
}
- (BOOL)gmUsesAttributeStrides { return _attributeStrides; }
- (nullable id)gmStructureAtIndex:(NSUInteger)index {
    return index < kMaxArgTableBindings ? _structures[index] : nil;
}

- (nullable GarnetNativeBuffer *)gmBufferAtIndex:(NSUInteger)index {
    return index < kMaxArgTableBindings ? _buffers[index] : nil;
}

- (void)setResource:(MTLResourceID)resourceID atBufferIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= _bufferLimit)
        [NSException raise:NSInvalidArgumentException format:@"invalid Metal 4 buffer binding"];
    _buffers[bindingIndex] = nil;
    _structures[bindingIndex] = gm_mtl4_structure_for_id(_device, resourceID._impl);
    GarnetNativeTensor *t = lookup_tensor(resourceID._impl);
    if (t) {
        _tensors[bindingIndex] = t;
        _table.set_address(static_cast<uint32_t>(bindingIndex), t.gpuAddress);
    } else {
        _tensors[bindingIndex] = nil;
        _table.set_address(static_cast<uint32_t>(bindingIndex), resourceID._impl);
    }
}

- (void)setTexture:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= _textureLimit)
        [NSException raise:NSInvalidArgumentException format:@"invalid texture binding"];
    _texIDs[bindingIndex] = resourceID._impl;
}

- (void)setSamplerState:(MTLResourceID)resourceID atIndex:(NSUInteger)bindingIndex {
    if (bindingIndex >= _samplerLimit)
        [NSException raise:NSInvalidArgumentException format:@"invalid sampler binding"];
    _sampIDs[bindingIndex] = resourceID._impl;
}

- (const gm::native::NativeMtl4ArgumentTable &)gmTable { return _table; }

- (uint64_t)gmTextureIDAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < gm::native::kNativeComputeTexDescLimit) ? _texIDs[bindingIndex] : 0ull;
}

- (uint64_t)gmSamplerIDAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < gm::native::kNativeComputeSampDescLimit) ? _sampIDs[bindingIndex] : 0ull;
}

- (id)gmTextureAtIndex:(NSUInteger)index {
    id obj = lookup_image(_device, [self gmTextureIDAtIndex:index]);
    if (![obj isKindOfClass:GarnetNativeTexture.class]) return nil;
    return obj;
}

- (id)gmSamplerAtIndex:(NSUInteger)index {
    id obj = lookup_image(_device, [self gmSamplerIDAtIndex:index]);
    return [obj isKindOfClass:GarnetNativeSamplerState.class] ? obj : nil;
}

- (nullable GarnetNativeTensor *)gmTensorAtIndex:(NSUInteger)bindingIndex {
    return (bindingIndex < kMaxArgTableBindings) ? _tensors[bindingIndex] : nil;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CommandAllocator
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4CommandAllocator {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    gm::native::NativeMtl4CommandAllocator _alloc;
    std::mutex _mutex;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                        capacityBytes:(uint64_t)capacityBytes
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!core) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"device core null");
        return nil;
    }

    const uint64_t cap = capacityBytes ? capacityBytes : kDefaultAllocatorBytes;
    std::string err;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized() ||
            !core->runner->alloc_buffer(cap, false, _bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"MTL4CommandAllocator alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    if (!_alloc.init(_bo.gpu_va, _bo.size)) {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        core->runner->free_buffer(_bo);
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"NativeMtl4CommandAllocator init failed");
        }
        return nil;
    }
    _core = std::move(core);
    _device = device;
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        gm::native::mtl::retire_or_defer_buffer(*_core, _bo);
    }
}

- (uint64_t)allocatedSize {
    std::lock_guard<std::mutex> lock(_mutex);
    return _alloc.capacity_bytes();
}

- (uint64_t)gmUsedBytes {
    std::lock_guard<std::mutex> lock(_mutex);
    return _alloc.used_bytes();
}

- (void)reset {
    std::lock_guard<std::mutex> lock(_mutex);
    _alloc.reset();
}

- (BOOL)gmAllocateBytes:(const void *)bytes
                 length:(uint64_t)length
              alignment:(uint64_t)alignment
               outGpuVA:(uint64_t &)outGpuVA
                  error:(NSError * _Nullable * _Nullable)error {
    outGpuVA = 0ull;
    std::lock_guard<std::mutex> lock(_mutex);
    uint64_t off = 0ull;
    if (!_alloc.allocate(length, alignment, outGpuVA, off)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, @"MTL4CommandAllocator ring exhausted");
        }
        return NO;
    }
    if (bytes && _bo.cpu) {
        std::memcpy(static_cast<uint8_t *>(_bo.cpu) + off, bytes, static_cast<size_t>(length));
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    return YES;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4CounterHeap
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4CounterHeap {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeBuffer *_buffer;
    NSUInteger _count;
    NSUInteger _type;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;
    if (!core || !descriptor) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid counter heap descriptor");
        return nil;
    }

    gm::native::mtl::Mtl4CounterHeapSpec spec{};
    spec.type = static_cast<uint64_t>(get_uint_prop(descriptor, "type", 0));
    spec.count = static_cast<uint64_t>(get_uint_prop(descriptor, "count", 0));

    uint64_t byteSize = 0ull;
    std::string err;
    if (!gm::native::mtl::validate_mtl4_counter_heap(spec, byteSize, err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _buffer = (GarnetNativeBuffer *)[(id<MTLDevice>)device
        newBufferWithLength:static_cast<NSUInteger>(byteSize) options:MTLResourceStorageModeShared];
    const uint64_t baseGpuVA = _buffer ? [_buffer gmBaseGpuVA] : 0ull;
    if (!_buffer || !_buffer.contents || baseGpuVA == 0ull || (baseGpuVA & 7ull) != 0ull) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"counter heap alloc failed");
        return nil;
    }
    std::memset(_buffer.contents, 0, static_cast<size_t>(byteSize));

    _core = std::move(core);
    _device = device;
    _count = static_cast<NSUInteger>(spec.count);
    _type = static_cast<NSUInteger>(spec.type);
    return self;
}

- (NSUInteger)count { return _count; }
- (NSUInteger)type { return _type; }

- (void)invalidateCounterRange:(NSRange)range {
    if (!_buffer || !_buffer.contents || range.location >= _count) return;
    const NSUInteger n = std::min<NSUInteger>(range.length, _count - range.location);
    std::memset(static_cast<uint64_t *>(_buffer.contents) + range.location, 0, n * sizeof(uint64_t));
}

/* Raw GPU ticks written by GFX12 RELEASE_MEM(BOTTOM_OF_PIPE_TS), matching queryTimestampFrequency. */
- (nullable NSData *)resolveCounterRange:(NSRange)range {
    if (!_buffer || !_buffer.contents ||
        range.location >= _count || !range.length || range.length > _count - range.location) return nil;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    const auto *raw = static_cast<const uint64_t *>(_buffer.contents) + range.location;
    return [NSData dataWithBytes:raw length:range.length * sizeof(uint64_t)];
}

- (uint64_t)gmSlotGpuVA:(NSUInteger)index {
    if (!_buffer) return 0ull;
    return gm::native::mtl::mtl4_counter_heap_slot_va([_buffer gmBaseGpuVA], _count, index);
}

- (GarnetNativeBuffer *)gmBuffer { return _buffer; }

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeMTL4Compiler
 * ------------------------------------------------------------------------- */


/* -------------------------------------------------------------------------
 * GarnetNativeMTL4ComputeCommandEncoder & GarnetNativeMTL4CommandBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeMTL4ComputeCommandEncoder

- (instancetype)initWithMTL4CommandBuffer:(GarnetNativeMTL4CommandBuffer *)cmdBuf
                              innerCmdBuf:(GarnetNativeCommandBuffer *)innerCB
                                allocator:(GarnetNativeMTL4CommandAllocator *)allocator
                                   device:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _cmdBuf = cmdBuf;
        _innerCB = innerCB;
        _allocator = allocator;
        _device = device;
    }
    return self;
}

- (void)setComputePipelineState:(id)pipelineState {
    if (_ended) return;
    if ([pipelineState isKindOfClass:[GarnetNativeMTL4ComputePipelineState class]]) {
        _pipeline = static_cast<GarnetNativeMTL4ComputePipelineState *>(pipelineState);
    } else if ([pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]]) {
        _pipeline = [[GarnetNativeMTL4ComputePipelineState alloc]
            initWithWrappedPipeline:static_cast<GarnetNativeComputePipelineState *>(pipelineState)];
    } else {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"unsupported MTL4 compute pipeline state class")];
    }
}

- (void)setArgumentTable:(nullable id)argumentTable {
    if (_ended) return;
    if ([argumentTable isKindOfClass:GarnetNativeMTL4ArgumentTable.class] &&
        [(GarnetNativeMTL4ArgumentTable *)argumentTable device] == _device) {
        _argTable = static_cast<GarnetNativeMTL4ArgumentTable *>(argumentTable);
    } else {
        _argTable = nil;
    }
}

- (BOOL)gmBindComputePipeline {
    GarnetNativeComputePipelineState *wrapped = [_pipeline gmWrapped];
    if (!wrapped) return NO;
    if (!_innerCompute) {
        _boundBufferMask = 0;
        _innerCompute = [_innerCB computeCommandEncoder];
    }
    if (!_innerCompute) return NO;
    [_innerCompute setComputePipelineState:wrapped];
    for (const auto &[index, length] : _tgLengths)
        [_innerCompute setThreadgroupMemoryLength:length atIndex:index];
    /* A kernel without bindings needs no table. */
    static const gm::native::NativeMtl4ArgumentTable none;
    const auto &tbl = _argTable ? [_argTable gmTable] : none;
    const uint32_t mask = tbl.bound_mask();
    const auto resources = [wrapped gmFunction].gmComputeResources;
    if (resources.unsupported || (mask & resources.tensors.mask) != resources.tensors.mask) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"unsupported resource layout or missing tensor binding")];
        return NO;
    }
    for (uint32_t i = 0u; i < gm::native::kNativeMtl4MaxBindings; ++i) {
        if ((mask & (1u << i)) == 0u) {
            if (_boundBufferMask & (1u << i))
                [_innerCompute setBuffer:nil offset:0 atIndex:i];
            continue;
        }
        if (id structure = [_argTable gmStructureAtIndex:i]) {
            [_innerCompute setAccelerationStructure:structure atBufferIndex:i];
            continue;
        }
        GarnetNativeTensor *t = [_argTable gmTensorAtIndex:i];
        GarnetNativeBuffer *buffer = t ? (GarnetNativeBuffer *)t.gmBacking : [_argTable gmBufferAtIndex:i];
        if (!buffer || buffer.device != _device) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"unresolved Metal 4 buffer binding")];
            return NO;
        }
        NSUInteger offset = t ? t.offset : tbl.address_at(i) - buffer.gpuAddress;
        [_innerCompute setBuffer:buffer offset:offset atIndex:i];
        if (resources.tensors.mask & (1u << i)) {
            if (!t || !(t.usage & MTLTensorUsageCompute)) {
                [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"tensor argument requires a compute tensor")];
                return NO;
            }
            if (![_innerCompute gmBindTensor:[t gmTensorDescriptor] dataType:t.dataType atIndex:i])
                return NO;
        }
    }
    _boundBufferMask = mask;
    if (const auto &bindings = [wrapped gmBindings]) {
        /* An empty ID leaves the slot unbound; an ID that names no live resource is an error. */
        for (const auto &image : bindings->images) {
            id texture = [_argTable gmTextureAtIndex:image.slot];
            if (!texture && [_argTable gmTextureIDAtIndex:image.slot]) {
                [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"unresolved Metal 4 texture binding")];
                return NO;
            }
            [_innerCompute setTexture:texture atIndex:image.slot];
        }
        for (size_t i = 0; i < gm::native::kNativeComputeSampDescLimit; ++i) {
            if (!(bindings->sampler_mask & (1u << i))) continue;
            id sampler = [_argTable gmSamplerAtIndex:i];
            if (!sampler && [_argTable gmSamplerIDAtIndex:i]) {
                [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"unresolved Metal 4 sampler binding")];
                return NO;
            }
            [_innerCompute setSamplerState:sampler atIndex:i];
        }
    }
    return YES;
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended || !_pipeline || (_pipeline.isWmmaGemm && !_argTable)) {
        if (!_ended) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                4, @"MTL4 dispatchThreadgroups missing pipeline or argumentTable")];
        }
        return;
    }

    if (_pipeline.isWmmaGemm) {
        GarnetNativeTensor *tA = [_argTable gmTensorAtIndex:0];
        GarnetNativeTensor *tB = [_argTable gmTensorAtIndex:1];
        GarnetNativeTensor *tC = [_argTable gmTensorAtIndex:2];
        if (!tA || !tB || !tC || tA.gmBacking.device != _device ||
            tB.gmBacking.device != _device || tC.gmBacking.device != _device) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"MTL4 WMMA GEMM requires 3 MTLTensor bindings at argumentTable slots 0, 1, 2")];
            return;
        }
        const auto &dA = [tA gmTensorDescriptor];
        const auto &dB = [tB gmTensorDescriptor];
        const auto &dC = [tC gmTensorDescriptor];
        gm::native::NativeWmmaPushParams push{};
        uint32_t threads;
        const auto grid = _pipeline.gmMatmulGrid;
        auto plan = [&](GarnetNativeMTL4ComputePipelineState *variant) {
            return gm::native::mtl::plan_mtl4_wmma([variant gmWmmaSpec], dA, dB, dC,
                                                    tA.dataType, tB.dataType, tC.dataType, push, threads);
        };
        GarnetNativeMTL4ComputePipelineState *variant = _pipeline.gmAlignedVariant;
        if (!variant || !plan(variant)) {
            variant = _pipeline;
            if (!plan(variant)) {
                [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"MTL4 tensors do not match the WMMA kernel")];
                return;
            }
        }
        if (!grid.matches(push, threads, threadgroupsPerGrid.width, threadgroupsPerGrid.height,
                          threadsPerThreadgroup.width) || threadgroupsPerGrid.depth != 1 ||
            threadsPerThreadgroup.height != 1 || threadsPerThreadgroup.depth != 1) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"MTL4 dispatch dimensions do not match the WMMA kernel")];
            return;
        }

        uint64_t pushVA = 0ull;
        NSError *allocErr = nil;
        const BOOL allocOk = _allocator
            ? [_allocator gmAllocateBytes:&push length:sizeof(push) alignment:16ull outGpuVA:pushVA error:&allocErr]
            : [_innerCB gmAllocateTransientBytes:&push length:sizeof(push) outGpuVA:pushVA error:&allocErr];
        if (!allocOk) {
            [_innerCB gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
                4, @"MTL4 WMMA push parameter allocation failed")];
            return;
        }

        const uint32_t local[3] = {threads, 1, 1};
        const uint32_t groups[3] = {push.tiles_n, push.tiles_m, 1};
        std::vector<uint64_t> vas = {dA.address, dB.address, dC.address, pushVA};
        std::vector<gm::native::mtl::BindingRef> refs = {
            {[tA.gmBacking gmBaseGpuVA], tA.offset, tA.gmBacking.length},
            {[tB.gmBacking gmBaseGpuVA], tB.offset, tB.gmBacking.length},
            {[tC.gmBacking gmBaseGpuVA], tC.offset, tC.gmBacking.length},
            {pushVA, 0ull, sizeof(push)},
        };
        std::vector<GarnetNativeBuffer *> ret;
        if (tA.gmBacking) ret.push_back(tA.gmBacking);
        if (tB.gmBacking) ret.push_back(tB.gmBacking);
        if (tC.gmBacking) ret.push_back(tC.gmBacking);
        [_innerCB gmAppendPrebuiltKernelDispatch:[variant gmWmmaKernel]
                                           local:local
                                          groups:groups
                                       bufferVAs:vas
                                     bindingRefs:refs
                                 retainedBuffers:ret
                                        usedWmma:YES];
        return;
    }

    if ([self gmBindComputePipeline])
        [_innerCompute dispatchThreadgroups:threadgroupsPerGrid threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (!threadsPerThreadgroup.width || !threadsPerThreadgroup.height || !threadsPerThreadgroup.depth ||
        (_pipeline.isWmmaGemm && (threadsPerGrid.width % threadsPerThreadgroup.width ||
                                  threadsPerGrid.height % threadsPerThreadgroup.height ||
                                  threadsPerGrid.depth % threadsPerThreadgroup.depth))) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"Invalid threadgroup size or partial WMMA workgroup")];
        return;
    }
    if (_ended) return;
    if (!_pipeline || (_pipeline.isWmmaGemm && !_argTable)) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"MTL4 dispatchThreads missing pipeline or argumentTable")];
        return;
    }
    if (!_pipeline.isWmmaGemm) {
        if ([self gmBindComputePipeline])
            [_innerCompute dispatchThreads:threadsPerGrid threadsPerThreadgroup:threadsPerThreadgroup];
        return;
    }
    const MTLSize groups = MTLSizeMake(threadsPerGrid.width / threadsPerThreadgroup.width,
                                       threadsPerGrid.height / threadsPerThreadgroup.height,
                                       threadsPerGrid.depth / threadsPerThreadgroup.depth);
    [self dispatchThreadgroups:groups threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) return;
    if (!_pipeline) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"MTL4 dispatchThreadgroupsWithIndirectBuffer missing pipeline")];
        return;
    }
    if (!indirectBuffer || ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"MTL4 indirect buffer must be a valid GarnetNativeBuffer")];
        return;
    }
    GarnetNativeBuffer *nb = static_cast<GarnetNativeBuffer *>(indirectBuffer);
    if (nb.device != _device) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"MTL4 indirect buffer device mismatch")];
        return;
    }
    const gm::native::Mtl4IndirectStatus st =
        gm::native::native_mtl4_validate_indirect_dispatch_args(
            nb.gpuAddress,
            static_cast<uint64_t>(nb.length),
            static_cast<uint64_t>(indirectBufferOffset),
            sizeof(gm::native::NativeGfx12DispatchIndirectCmd),
            4ull);
    if (st != gm::native::Mtl4IndirectStatus::Ok) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"MTL4 indirect dispatch rejected: %s",
                                          gm::native::native_mtl4_indirect_status_name(st)])];
        return;
    }
    if (!threadsPerThreadgroup.width || !threadsPerThreadgroup.height || !threadsPerThreadgroup.depth) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"MTL4 indirect dispatch threadsPerThreadgroup must be non-zero")];
        return;
    }
    if (_pipeline.isWmmaGemm) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: indirect dispatch not supported for WMMA GEMM pipelines")];
        return;
    }
    if (![self gmBindComputePipeline]) return;
    if ([_innerCompute respondsToSelector:_cmd]) {
        ((void (*)(id, SEL, id, NSUInteger, MTLSize))objc_msgSend)(
            _innerCompute, _cmd, indirectBuffer, indirectBufferOffset, threadsPerThreadgroup);
    } else {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: compute encoder lacks indirect dispatch execution path")];
    }
}

- (void)copyFromTensor:(id)sourceTensor
          sourceOrigin:(id)sourceOrigin
      sourceDimensions:(id)sourceDimensions
              toTensor:(id)destinationTensor
     destinationOrigin:(id)destinationOrigin
 destinationDimensions:(id)destinationDimensions {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTensor:sourceTensor sourceOrigin:sourceOrigin sourceDimensions:sourceDimensions
                toTensor:destinationTensor destinationOrigin:destinationOrigin
   destinationDimensions:destinationDimensions];
}

- (void)copyFromTensor:(id)sourceTensor
           sourceSlice:(GmTensorSlice)sourceSlice
              toTensor:(id)destinationTensor
      destinationSlice:(GmTensorSlice)destinationSlice {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit copyFromTensor:sourceTensor sourceSlice:sourceSlice toTensor:destinationTensor
        destinationSlice:destinationSlice];
}

- (void)fillBuffer:(id)buffer range:(NSRange)range pattern4:(uint32_t)pattern {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit fillBuffer:buffer range:range pattern4:pattern];
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              bytes:(const void *)bytes length:(NSUInteger)length {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit fillTexture:texture level:level slice:slice region:region bytes:bytes length:length];
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit fillTexture:texture level:level slice:slice region:region color:color];
}

- (void)fillTexture:(id)texture level:(NSUInteger)level slice:(NSUInteger)slice region:(MTLRegion)region
              color:(MTLClearColor)color pixelFormat:(MTLPixelFormat)format {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit fillTexture:texture level:level slice:slice region:region color:color pixelFormat:format];
}

/* Lazily creates an inline blit recorder bound directly to _innerCB without tearing
 * down _innerCompute or mutating _innerCB's active encoder slot. */
- (nullable GarnetNativeBlitCommandEncoder *)gmInlineBlit {
    if (_ended || !_innerCB) return nil;
    if (!_innerBlit) {
        _innerBlit = [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:_innerCB
                                                                           device:self.device];
        if (!_innerBlit) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                4, @"cannot initialize Metal 4 inline blit helper")];
        }
    }
    return _innerBlit;
}

- (nullable GarnetNativeBlitCommandEncoder *)gmBlitFrom:(id)source to:(id)destination {
    if (_ended) return nil;
    for (id obj : {source, destination}) {
        if ((![obj isKindOfClass:GarnetNativeBuffer.class] && ![obj isKindOfClass:GarnetNativeTexture.class]) ||
            [obj device] != (id)_device) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"invalid Metal 4 blit resource or device")];
            return nil;
        }
    }
    return [self gmInlineBlit];
}

- (void)gmFence:(id)fence stages:(NSUInteger)stages update:(BOOL)update {
    if (_ended) return;
    if (![fence isKindOfClass:GarnetNativeFence.class] || [(GarnetNativeFence *)fence device] != _device ||
        !stages || (stages != MTLStageAll && (stages & ~(MTLStageDispatch | MTLStageBlit | MTLStageAccelerationStructure)))) {
        [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid Metal 4 fence or scope")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    if (update) {
        [_innerCB gmAppendSignalFence:gf generation:[gf gmReserveNextGeneration]];
    } else {
        const uint64_t gen = [gf gmPendingGeneration];
        if (gen > 0ull) [_innerCB gmAppendWaitFence:gf generation:gen];
    }
}

- (void)updateFence:(id)fence afterEncoderStages:(NSUInteger)stages {
    [self gmFence:fence stages:stages update:YES];
}

- (void)waitForFence:(id)fence beforeEncoderStages:(NSUInteger)stages {
    [self gmFence:fence stages:stages update:NO];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin {
    GarnetNativeBlitCommandEncoder *blit = [self gmBlitFrom:sourceBuffer to:destinationTexture];
    [blit copyFromBuffer:sourceBuffer sourceOffset:sourceOffset
        sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage
        sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel
        destinationOrigin:destinationOrigin];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage {
    GarnetNativeBlitCommandEncoder *blit = [self gmBlitFrom:sourceTexture to:destinationBuffer];
    [blit copyFromTexture:sourceTexture sourceSlice:sourceSlice
        sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toBuffer:destinationBuffer
        destinationOffset:destinationOffset destinationBytesPerRow:destinationBytesPerRow
        destinationBytesPerImage:destinationBytesPerImage];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    GarnetNativeBlitCommandEncoder *blit = [self gmBlitFrom:sourceTexture to:destinationTexture];
    [blit copyFromTexture:sourceTexture sourceSlice:sourceSlice
        sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel
        destinationOrigin:destinationOrigin];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    GarnetNativeBlitCommandEncoder *blit = [self gmBlitFrom:sourceBuffer to:destinationBuffer];
    [blit copyFromBuffer:sourceBuffer
            sourceOffset:sourceOffset
                toBuffer:destinationBuffer
       destinationOffset:destinationOffset
                    size:size];
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value {
    GarnetNativeBlitCommandEncoder *blit = [self gmInlineBlit];
    [blit fillBuffer:buffer range:range value:value];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_innerCompute) {
        [_innerCompute endEncoding];
        _innerCompute = nil;
    }
    if (_innerBlit) {
        [_innerBlit endEncoding];
        _innerBlit = nil;
    }
    if (_drainAfter) {
        [_innerCB gmAppendBarrier];
        _drainAfter = NO;
    }
}

@end

@implementation GarnetNativeMTL4CommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeMTL4CommandAllocator *_allocator;
    GarnetNativeCommandQueue *_backingQueue;
    GarnetNativeCommandBuffer *_innerCB;
    NSMutableSet<GarnetNativeResidencySet *> *_residency;
    BOOL _recording;
    BOOL _submitted;
    std::vector<NSUInteger> _passOptions; /* render passes in encoding order */
    NSUInteger _segmentCount;
    NSError *_lastError;
    uint32_t _lastWmmaCount;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                backingQueue:(GarnetNativeCommandQueue *)queue {
    self = [super init];
    if (self) {
        _core = std::move(core);
        _device = device;
        _backingQueue = queue;
    }
    return self;
}

- (void)beginCommandBufferWithAllocator:(id)allocator {
    [self beginCommandBufferWithAllocator:allocator options:nil];
}

- (void)beginCommandBufferWithAllocator:(id)allocator options:(nullable id)options {
    if (_recording || ![allocator isKindOfClass:GarnetNativeMTL4CommandAllocator.class] ||
        [(GarnetNativeMTL4CommandAllocator *)allocator device] != _device)
        [NSException raise:NSInvalidArgumentException format:@"invalid Metal 4 allocator or recording state"];
    _allocator = allocator;
    GarnetDevice *dev = self.device;
    if (dev && _backingQueue) {
        _innerCB = [_backingQueue commandBuffer];
        [_innerCB gmRetainInFlight:allocator];
        if ([options respondsToSelector:@selector(logState)] && [options logState])
            [_innerCB gmSetLogState:[options logState]];
    }
    _residency = [NSMutableSet set];
    _recording = YES;
    _submitted = NO;
    _passOptions.clear();
    _segmentCount = 0;
    _lastError = nil;
}

- (nullable id)computeCommandEncoder {
    if (!_recording || !_innerCB || !self.device) return nil;
    _segmentCount += 1;
    return [[GarnetNativeMTL4ComputeCommandEncoder alloc] initWithMTL4CommandBuffer:self
                                                                        innerCmdBuf:_innerCB
                                                                          allocator:_allocator
                                                                             device:self.device];
}

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)sets count:(NSUInteger)count {
    if (!_recording) [NSException raise:NSInternalInconsistencyException format:@"command buffer not recording"];
    gmChangeResidencySets(_residency, _device, sets, count, true);
}

- (BOOL)gmPrepareResidency:(NSSet<GarnetNativeResidencySet *> *)queueSets {
    if (_recording || !_innerCB || _submitted) return NO;
    _submitted = YES;
    NSMutableSet *sets = [_residency mutableCopy];
    [sets unionSet:queueSets];
    for (GarnetNativeResidencySet *set in sets) {
        NSArray *snapshot = [set gmSnapshot];
        if (!snapshot) {
            [_innerCB gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"aliasable allocation in residency set")];
            break;
        }
        if (![_innerCB gmRetainResidencySnapshot:snapshot]) return NO;
    }
    return YES;
}

- (void)endCommandBuffer {
    _recording = NO;
    if (_innerCB) {
        _lastWmmaCount = [_innerCB gmWmmaDispatchCount];
    }
}

- (void)gmNotePassOptions:(NSUInteger)options {
    _passOptions.push_back(options);
}

- (const std::vector<NSUInteger> &)gmPassOptions {
    return _passOptions;
}

- (nullable GarnetNativeCommandBuffer *)gmRecordingBuffer {
    if (!_recording || !_innerCB) return nil;
    ++_segmentCount;
    return _innerCB;
}

- (nullable GarnetNativeCommandBuffer *)gmInnerCommandBuffer {
    return _innerCB;
}

- (void)gmSetLastError:(nullable NSError *)error {
    _lastError = error;
}

- (nullable NSError *)error {
    return _lastError ?: _innerCB.error;
}

- (NSString *)rdna4LastQueueFamily {
    return @"umq_gfx12";
}

- (NSUInteger)rdna4LastSegmentCount {
    return _segmentCount;
}

- (uint32_t)gmLastWmmaDispatchCount {
    return _lastWmmaCount;
}

@end

@implementation GarnetNativeMTL4CommandQueue {
    NSMutableSet<GarnetNativeResidencySet *> *_residency;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeCommandQueue *_backingQueue;
    GarnetNativeCommandBuffer *_last; /* the last one committed */
    dispatch_queue_t _feedbackQueue;  /* nil: handlers run where the GPU completion is handled */
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device {
    self = [super init];
    if (self) {
        _core = core;
        _device = device;
        _residency = [NSMutableSet set];
        _backingQueue = [[GarnetNativeCommandQueue alloc] initWithCore:core
                                                                device:device
                                                 maxCommandBufferCount:64];
    }
    return self;
}

- (void)gmSetFeedbackQueue:(dispatch_queue_t)queue { _feedbackQueue = queue; }

- (GarnetNativeCommandQueue *)gmBackingQueue {
    return _backingQueue;
}

- (void)addResidencySet:(id)set {
    __unsafe_unretained id value = set;
    gmChangeResidencySets(_residency, _device, &value, 1, true);
}
- (void)removeResidencySet:(id)set {
    __unsafe_unretained id value = set;
    gmChangeResidencySets(_residency, _device, &value, 1, false);
}
- (void)addResidencySets:(const id __unsafe_unretained *)sets count:(NSUInteger)count {
    gmChangeResidencySets(_residency, _device, sets, count, true);
}
- (void)removeResidencySets:(const id __unsafe_unretained *)sets count:(NSUInteger)count {
    gmChangeResidencySets(_residency, _device, sets, count, false);
}

- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers count:(NSUInteger)count {
    [self commit:commandBuffers count:count options:nil];
}

- (void)commit:(id _Nonnull const * _Nonnull)commandBuffers
         count:(NSUInteger)count
       options:(nullable id)options {
    NSError *firstErr = nil;
    NSMutableArray<GarnetNativeCommandBuffer *> *committed = [NSMutableArray array];
    NSSet *queueSets;
    @synchronized (_residency) { queueSets = [_residency copy]; }
    /* A suspended render pass must be resumed by the next pass of the same commit. */
    bool suspended = false;
    for (NSUInteger i = 0; i < count; ++i) {
        GarnetNativeMTL4CommandBuffer *m4cb = commandBuffers[i];
        if (![m4cb isKindOfClass:GarnetNativeMTL4CommandBuffer.class]) continue;
        for (const NSUInteger pass : [m4cb gmPassOptions]) {
            if (((pass & MTL4RenderEncoderOptionResuming) != 0) != suspended)
                [NSException raise:NSInvalidArgumentException format:@"unbalanced suspending/resuming render passes"];
            suspended = (pass & MTL4RenderEncoderOptionSuspending) != 0;
        }
    }
    if (suspended)
        [NSException raise:NSInvalidArgumentException format:@"commit ends inside a suspended render pass"];
    for (NSUInteger i = 0; i < count; ++i) {
        GarnetNativeMTL4CommandBuffer *m4cb = commandBuffers[i];
        if (![m4cb isKindOfClass:GarnetNativeMTL4CommandBuffer.class] ||
            m4cb.device != _device || ![m4cb gmPrepareResidency:queueSets]) {
            if (!firstErr) firstErr = gm::native::mtl::make_native_objc_error(5, @"invalid Metal 4 command buffer");
            if ([m4cb isKindOfClass:GarnetNativeMTL4CommandBuffer.class]) [m4cb gmSetLastError:firstErr];
            continue;
        }
        GarnetNativeCommandBuffer *inner = [m4cb gmInnerCommandBuffer];
        [inner gmMoveToQueue:_backingQueue]; /* recorded without knowing which queue would run it */
        [inner commit];
        [committed addObject:inner];
        _last = inner;
    }
    if (!options) return;

    /* The options object may be reused at once: take its handlers now. */
    id dispatcher = nil;
    NSArray *handlers = nil;
    /* MTL4CommitOptions keeps them behind commitFeedbackDispatch. */
    SEL dispSel = sel_registerName("commitFeedbackDispatch");
    SEL execSel = sel_registerName("executeBlocksWithCommitFeedback:");
    SEL listSel = sel_registerName("feedbackHandlers");
    if ([options respondsToSelector:dispSel])
        dispatcher = ((id (*)(id, SEL))objc_msgSend)(options, dispSel);
    else if ([options respondsToSelector:listSel])
        handlers = [((id (*)(id, SEL))objc_msgSend)(options, listSel) copy];
    if (![dispatcher respondsToSelector:execSel]) dispatcher = nil;
    if (!dispatcher && ![handlers isKindOfClass:NSArray.class]) return;
    void (^report)(id) = ^(id) {
        NSError *error = firstErr;
        for (GarnetNativeCommandBuffer *cb in committed) error = error ?: cb.error;
        id fb = [[GarnetNativeMTL4CommitFeedback alloc] initWithError:error
                                                            startTime:[(id<MTLCommandBuffer>)committed.firstObject GPUStartTime]
                                                              endTime:[(id<MTLCommandBuffer>)committed.lastObject GPUEndTime]];
        if (dispatcher) ((void (*)(id, SEL, id))objc_msgSend)(dispatcher, execSel, fb);
        for (void (^handler)(id) in handlers) handler(fb);
    };
    if (dispatch_queue_t queue = _feedbackQueue) {
        void (^run)(id) = report;
        report = ^(id cb) { dispatch_async(queue, ^{ run(cb); }); };
    }
    /* Command buffers of a queue finish in order. */
    if (committed.count) [committed.lastObject addCompletedHandler:report];
    else report(nil);
}

- (GarnetNativeCommandBuffer *)gmCommitQueueOperation:(void (^)(GarnetNativeCommandBuffer *))encode {
    GarnetNativeCommandBuffer *cb = [_backingQueue commandBuffer];
    if (encode) encode(cb);
    [cb commit];
    _last = cb;
    return cb;
}

- (void)gmWaitUntilIdle { [_last waitUntilCompleted]; }

- (void)signalEvent:(id)event value:(uint64_t)value {
    auto *native = static_cast<GarnetNativeEvent *>(event);
    if (![native isKindOfClass:[GarnetNativeEvent class]] || native.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"invalid Metal 4 signal event"];
    [self gmCommitQueueOperation:^(GarnetNativeCommandBuffer *cb) { [cb encodeSignalEvent:event value:value]; }];
}

- (void)waitForEvent:(id)event value:(uint64_t)value {
    auto *native = static_cast<GarnetNativeEvent *>(event);
    if (![native isKindOfClass:[GarnetNativeEvent class]] || native.device != _device)
        [NSException raise:NSInvalidArgumentException format:@"invalid Metal 4 wait event"];
    [self gmCommitQueueOperation:^(GarnetNativeCommandBuffer *cb) { [cb encodeWaitForEvent:event value:value]; }];
}

- (NSString *)rdna4LastSubmittedQueue {
    return @"umq_gfx12";
}

@end

/* -------------------------------------------------------------------------
 * GarnetDevice (GarnetM5Mtl4) & GarnetNativeBuffer (GarnetM5Mtl4)
 * ------------------------------------------------------------------------- */

@implementation GarnetDevice (GarnetM5Mtl4)

- (nullable id)newMTL4CommandQueue {
    return [self newMTL4CommandQueueWithDescriptor:nil error:nil];
}

- (nullable id)newMTL4CommandQueueWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    GarnetNativeMTL4CommandQueue *queue = [[GarnetNativeMTL4CommandQueue alloc] initWithCore:core device:self];
    if (@available(macOS 26.0, *)) {
        MTL4CommandQueueDescriptor *desc = descriptor;
        queue.label = desc.label;
        [queue gmSetFeedbackQueue:desc.feedbackQueue];
    }
    return queue;
}

- (nullable id)newCommandAllocator {
    return [self newCommandAllocatorWithDescriptor:nil error:nil];
}

- (nullable id)newCommandAllocatorWithDescriptor:(nullable id)descriptor
                                           error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    (void)descriptor;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4CommandAllocator alloc] initWithCore:core
                                                           device:self
                                                    capacityBytes:kDefaultAllocatorBytes
                                                            error:error];
}

- (nullable id)newCommandBuffer {
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return nil;
    GarnetNativeCommandQueue *q =
        [[GarnetNativeCommandQueue alloc] initWithCore:core device:self maxCommandBufferCount:64];
    return [[GarnetNativeMTL4CommandBuffer alloc] initWithCore:core device:self backingQueue:q];
}

- (nullable id)newArgumentTableWithDescriptor:(id)descriptor
                                        error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (@available(macOS 26.0, *)) {
        MTL4ArgumentTableDescriptor *desc = descriptor;
        if ([desc isKindOfClass:MTL4ArgumentTableDescriptor.class] &&
            desc.maxBufferBindCount <= kMaxArgTableBindings &&
            desc.maxTextureBindCount <= gm::native::kNativeComputeTexDescLimit &&
            desc.maxSamplerStateBindCount <= gm::native::kNativeComputeSampDescLimit)
            return [[GarnetNativeMTL4ArgumentTable alloc] initWithDevice:self descriptor:desc];
    }
    if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid or unsupported argument table descriptor");
    return nil;
}

- (nullable id)newTensorWithDescriptor:(id)descriptor
                                 error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady || !descriptor) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"invalid tensor descriptor");
        return nil;
    }
    gm::native::mtl::Mtl4TensorCreateInput in{};
    gm::native::NativeTensorGpuDescriptor layout{};
    NSInteger dt;
    NSUInteger usage;
    uint64_t bytes;
    std::string err;
    if (!parse_tensor_descriptor(descriptor, in, dt, usage, err) ||
        !gm::native::mtl::mtl4_tensor_layout(in, layout, bytes, err)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:err.c_str()]);
        return nil;
    }
    GarnetNativeBuffer *buf = [self newBufferWithLength:static_cast<NSUInteger>(bytes)
                                                options:MTLResourceStorageModeShared];
    if (!buf) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"tensor backing alloc failed");
        return nil;
    }
    GarnetNativeTensor *tensor = [[GarnetNativeTensor alloc] initWithBuffer:buf offset:0 descriptor:descriptor
                                                                     error:error];
    [tensor gmSetStandalone];
    return tensor;
}

- (nullable id)newCounterHeapWithDescriptor:(id)descriptor
                                      error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    return [[GarnetNativeMTL4CounterHeap alloc] initWithCore:core
                                                      device:self
                                                  descriptor:descriptor
                                                       error:error];
}

- (nullable id)gmNewMtl4WmmaPipelineForFunction:(id)function error:(NSError * _Nullable * _Nullable)error {
    if (![function isKindOfClass:[GarnetNativeFunction class]]) return nil;
    GarnetNativeFunction *nativeFn = static_cast<GarnetNativeFunction *>(function);
    const auto grid = nativeFn.gmMatmulGrid;
    if (!grid.simdgroups || nativeFn.device != self || !gm::native::native_ai_wmma_enabled(
            gm::native::mtl::is_current_process_window_server(), std::getenv("GARNET_MLX_WMMA")))
        return nil;
    GarnetNativeMTL4ComputePipelineState *pipeline =
        [self gmNewMtl4WmmaGemmPipelineWithDtypeTag:grid.dtype_tag transA:NO transB:NO
                                   aligned64x64x32:NO tile128x128:NO
                                        outputFp32:grid.output_fp32 error:error];
    if (!pipeline) return nil;
    pipeline.gmMatmulGrid = grid;
    // Tensor sizes and alignment become known only when the table is bound.
    pipeline.gmAlignedVariant =
        [self gmNewMtl4WmmaGemmPipelineWithDtypeTag:grid.dtype_tag transA:NO transB:NO
                                   aligned64x64x32:YES tile128x128:YES
                                        outputFp32:grid.output_fp32 error:nullptr];
    return pipeline;
}

- (nullable id)gmNewMtl4WmmaGemmPipelineWithDtypeTag:(uint8_t)dtypeTag
                                              transA:(BOOL)transA
                                              transB:(BOOL)transB
                                      aligned64x64x32:(BOOL)aligned
                                          tile128x128:(BOOL)tile128
                                           outputFp32:(BOOL)outputFp32
                                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) {
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @"GarnetDevice not ready");
        return nil;
    }
    gm::native::NativeMlxWmmaCompileDesc desc{};
    desc.dtype_tag = dtypeTag;
    desc.trans_a = transA ? true : false;
    desc.trans_b = transB ? true : false;
    desc.aligned_64x64x32 = aligned ? true : false;
    desc.tile_128x128 = tile128 ? true : false;
    desc.output_fp32 = outputFp32 ? true : false;
    desc.name = "mtl4_matmul2d_wmma_gfx12";

    gm::native::NativeCompiledKernel kernel;
    std::string err;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->compile_mlx_gemm_wmma_kernel(desc, kernel, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"MTL4 WMMA GEMM compile failed: %s", err.c_str()]);
            }
            return nil;
        }
    }
    return [[GarnetNativeMTL4ComputePipelineState alloc]
        initWithWmmaKernel:kernel
                      spec:desc
                    device:self
                     label:@"mtl4_matmul2d_wmma_gfx12"];
}

@end

@implementation GarnetNativeBuffer (GarnetM5Mtl4)

- (nullable id)newTensorWithDescriptor:(id)descriptor
                                offset:(NSUInteger)offset
                                 error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    return [[GarnetNativeTensor alloc] initWithBuffer:self
                                               offset:offset
                                           descriptor:descriptor
                                                error:error];
}

@end
