/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_encoders.mm - Pure-native Objective-C++ Metal compute and blit
 * command encoder implementations (incl. Class A GPU compute ICB expansion).
 */
#import "gm_native_objc_objects_internal.h"
#import "gm_native_objc_counters.h"
#import "gm_native_objc_icb.h"
#import "gm_native_objc_ift.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_stencil.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_vft.h"
#import <QuartzCore/QuartzCore.h>

#include "gm_native_objc_mtl4.h"
#include "gm_native_inline_sampler.h"
#include "gm_native_threadgroup_shape.h"
#include "gm_native_resource_sync_pure.h"
#include "nm_air_metadata.h"
#include "nm_air_to_nir.h"
#include "gm_native_icb.h"
#include "gm_native_rt_accel_pure.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace gm::native::mtl {


struct SlotBinding {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t tensorVA = 0ull;
    uint64_t offset = 0ull;
    uint64_t length = 0ull;
    uint64_t backingBaseVA = 0ull;
    uint64_t backingOffset = 0ull;
    uint64_t backingSpan = 0ull;
    bool isTransient = false;
    const uint8_t *cpuPtr = nullptr; /* transient data; buffers are looked up when needed */

    const uint8_t *cpu() const {
        if (cpuPtr) return cpuPtr;
        const auto *base = static_cast<const uint8_t *>([buffer gmCpuAddress]);
        return base ? base + offset : nullptr;
    }
};

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * GarnetNativeComputeCommandEncoder
 * ------------------------------------------------------------------------- */

/* Whether a bound texture allows the access a kernel declares for it. */
static bool gm_compute_texture_fits(id object, uint32_t access) {
    if (!object) return true;
    const NSUInteger required = ((access & 1u) ? MTLTextureUsageShaderRead : 0) |
                                ((access & 2u) ? MTLTextureUsageShaderWrite : 0);
    const NSUInteger usage = [(id<MTLTexture>)object usage];
    if (usage && (usage & required) != required) return false;
    if (![object isKindOfClass:GarnetNativeTexture.class]) return true;
    GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(object);
    return !tex.framebufferOnly && !((access & 2u) && [tex gmIsReadOnly]);
}

@implementation GarnetNativeComputeCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    GarnetNativeComputePipelineState *_pipeline;
    gm::native::mtl::SlotBinding _slots[gm::native::mtl::kMaxBufferBindings];
    GarnetNativeAccelerationStructure *_boundAS[gm::native::mtl::kMaxBufferBindings];
    id _textures[gm::native::kNativeComputeTexDescLimit];
    std::vector<std::pair<GarnetNativeTexture *, bool>> _usedSurfaces; /* IOSurface, written */
    GarnetNativeSamplerState *_samplers[gm::native::kNativeComputeSampDescLimit];
    uint32_t _maxBoundSlotPlusOne;
    int32_t _rtSidecarOwnerSlot;
    uint32_t _tgMemLengths[GM_NATIVE_STAGE_TABLE_MAX_BUFFERS];
    uint32_t _imageblockSize[2];
    uint32_t _attributeStrides[31]; /* MTLAttributeStrideStatic as UINT32_MAX */
    uint32_t _stageInRegion[6];     /* origin, size */
    GarnetNativeBuffer *_stageInRegionArgs;
    NSUInteger _stageInRegionOffset;
    uint32_t _dynamicTgBytes;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    uint64_t _cachedImageTableVA;
    size_t _cachedImageTableBytes;
    uint8_t _cachedImageTableData[gm::native::mtl::ComputeImageTable::fullSizeBytes];
    BOOL _ended;
    MTLDispatchType _dispatchType; /* MTLDispatchTypeConcurrent tags dispatches to suppress implicit auto-hazards; explicit barriers still emit */
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _cmdBuf = cmdBuf;
    _device = device;
    _maxBoundSlotPlusOne = 0u;
    _rtSidecarOwnerSlot = -1;
    std::memset(_tgMemLengths, 0, sizeof(_tgMemLengths));
    _imageblockSize[0] = _imageblockSize[1] = 0u;
    std::fill(std::begin(_attributeStrides), std::end(_attributeStrides), UINT32_MAX);
    std::memset(_stageInRegion, 0, sizeof(_stageInRegion));
    _dynamicTgBytes = 0u;
    _ended = NO;
    return self;
}

- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples {
    _endSampleTimestamps = std::move(endSamples);
}

- (void)setComputePipelineState:(id)pipelineState {
    if (_ended) {
        return;
    }
    if (![pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]] ||
        [(GarnetNativeComputePipelineState *)pipelineState device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setComputePipelineState requires GarnetNativeComputePipelineState")];
        return;
    }
    _pipeline = static_cast<GarnetNativeComputePipelineState *>(pipelineState);
}

- (void)setTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::kNativeComputeTexDescLimit ||
        (texture && (![texture isKindOfClass:GarnetNativeTexture.class] || [(id)texture device] != _device))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute texture or index")];
        return;
    }
    _textures[index] = texture;
}

- (void)setTextures:(const id __unsafe_unretained *)textures withRange:(NSRange)range {
    if (_ended) return;
    if ((!textures && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::kNativeComputeTexDescLimit)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute texture range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended) return;
    if (index >= gm::native::kNativeComputeSampDescLimit ||
        (sampler && (![sampler isKindOfClass:GarnetNativeSamplerState.class] ||
                     [(GarnetNativeSamplerState *)sampler device] != _device))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute sampler or index")];
        return;
    }
    _samplers[index] = sampler;
}

- (void)setSamplerStates:(const id __unsafe_unretained *)samplers withRange:(NSRange)range {
    if (_ended) return;
    if ((!samplers && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::kNativeComputeSampDescLimit)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute sampler range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    if (_ended) return;
    if (!scope || (scope & ~(MTLBarrierScopeBuffers | MTLBarrierScopeTextures))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute barrier scope")];
        return;
    }
    [_cmdBuf gmAppendBarrier];
}

- (void)barrierAfterQueueStages:(NSUInteger)after beforeStages:(NSUInteger)before {
    if (_ended) return;
    if (!after || !before) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"a barrier needs stages on both sides")];
        return;
    }
    [_cmdBuf gmAppendBarrier];
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    /* makeAliasable only lets later heap allocations share the memory; the buffer itself stays usable. */
    if (index >= gm::native::mtl::kMaxBufferBindings ||
        (buffer && (![buffer isKindOfClass:[GarnetNativeBuffer class]] ||
                    [(GarnetNativeBuffer *)buffer device] != _device))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid buffer, device or binding index")];
        return;
    }
    if (index == gm::native::rt::kNativeRtSidecarSlot && _rtSidecarOwnerSlot >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_buffer_binding(
        static_cast<uint32_t>(index),
        gbuf == nil,
        gbuf ? [gbuf gmBaseGpuVA] : 0ull,
        gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull,
        static_cast<uint64_t>(offset),
        effVA,
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    auto &slot = _slots[index];
    _boundAS[index] = nil;
    slot.buffer = gbuf;
    slot.baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    slot.effectiveVA = effVA;
    slot.tensorVA = 0;
    slot.offset = static_cast<uint64_t>(offset);
    slot.length = gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull;
    if (gbuf && gbuf.heap && [gbuf.heap isKindOfClass:[GarnetNativeHeap class]]) {
        auto *parentHeap = static_cast<GarnetNativeHeap *>(gbuf.heap);
        slot.backingBaseVA = [parentHeap gmBackingBO].gpu_va;
        slot.backingOffset = static_cast<uint64_t>(gbuf.heapOffset) + static_cast<uint64_t>(offset);
    } else {
        slot.backingBaseVA = slot.baseVA;
        slot.backingOffset = static_cast<uint64_t>(offset);
    }
    slot.backingSpan = (slot.length > slot.offset) ? (slot.length - slot.offset) : 1ull;
    slot.isTransient = false;
    slot.cpuPtr = nullptr;
    if (index + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(index + 1u);
    }
}

- (BOOL)gmBindTensor:(const gm::native::NativeTensorGpuDescriptor &)desc
            dataType:(NSInteger)type
             atIndex:(NSUInteger)index {
    using namespace gm::native::mtl;
    const auto tensors = [_pipeline gmFunction].gmComputeResources.tensors;
    uint32_t airType = 0, bytes = 0;
    if (type == 143 /* MTLTensorDataTypeInt4 */) airType = ComputeTensorBindings::kInt4;
    else if (type == 144 /* MTLTensorDataTypeUInt4 */) airType = ComputeTensorBindings::kUint4;
    if (_ended || index >= _maxBoundSlotPlusOne || !_slots[index].buffer ||
        _slots[index].effectiveVA != desc.address ||
        (!airType && !mtl_data_type_to_air_fc(type, airType, bytes)) || bytes != desc.element_bytes ||
        !tensors.matches(index, airType & 0xffu, desc)) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, @"invalid tensor backing, rank or type")];
        return NO;
    }

    // Keep the backing range in the slot for hazard tracking and retain it until retirement.
    // Only the address visible to the kernel changes for descriptor consumers.
    uint64_t address = desc.address;
    if (tensors.descriptorMask & (1u << index)) {
        NSError *error = nil;
        if (![_cmdBuf gmAllocateTransientBytes:&desc length:sizeof(desc) outGpuVA:address error:&error]) {
            [_cmdBuf gmRecordEncodeError:error ?: make_native_objc_error(4, @"tensor upload failed")];
            return NO;
        }
    }
    _slots[index].tensorVA = address;
    return YES;
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBufferOffset index exceeds 31")];
        return;
    }
    if (_slots[index].isTransient || !_slots[index].buffer) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBufferOffset called with no buffer bound at index")];
        return;
    }
    [self setBuffer:_slots[index].buffer offset:offset atIndex:index];
}

- (void)setAccelerationStructure:(nullable id)accelerationStructure
                   atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) {
        return;
    }
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setAccelerationStructure index exceeds max buffer bindings")];
        return;
    }
    if (accelerationStructure != nil &&
        (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
         [(GarnetNativeAccelerationStructure *)accelerationStructure device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure or device")];
        return;
    }
    GarnetNativeAccelerationStructure *as =
        static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::rt::native_rt_bind_accel_slot(
            as ? [as gmBaseGpuVA] : 0ull,
            as ? static_cast<uint64_t>(as.size) : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid acceleration structure address, size, or slot")];
        return;
    }

    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.backingBaseVA = outVA;
    slot.backingOffset = 0ull;
    slot.backingSpan = outLen ? outLen : 1ull;
    slot.isTransient = false;
    slot.cpuPtr = nullptr;
    constexpr uint32_t kScSlot = gm::native::rt::kNativeRtSidecarSlot;
    const uint64_t sidecarVA = as ? [as gmSidecarGpuVA] : 0ull;
    if (sidecarVA != 0ull && bufferIndex == kScSlot) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"acceleration structure with sidecar cannot bind directly at slot 30")];
        return;
    }
    if (as) {
        [_cmdBuf gmRetainInFlight:as];
    }
    _boundAS[bufferIndex] = as;
    if (_rtSidecarOwnerSlot == static_cast<int32_t>(bufferIndex) && sidecarVA == 0ull) {
        auto &sc = _slots[kScSlot];
        sc.buffer = nil;
        sc.baseVA = 0ull;
        sc.effectiveVA = 0ull;
        sc.tensorVA = 0ull;
        sc.offset = 0ull;
        sc.length = 0ull;
        sc.backingBaseVA = 0ull;
        sc.backingOffset = 0ull;
        sc.backingSpan = 0ull;
        sc.isTransient = false;
        sc.cpuPtr = nullptr;
        _rtSidecarOwnerSlot = -1;
    } else if (sidecarVA != 0ull) {
        if (_rtSidecarOwnerSlot < 0 && _slots[kScSlot].effectiveVA != 0ull) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 conflicts with existing buffer binding")];
            return;
        }
        if (_rtSidecarOwnerSlot >= 0 && _rtSidecarOwnerSlot != static_cast<int32_t>(bufferIndex) &&
            _slots[kScSlot].effectiveVA != sidecarVA) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"RT sidecar slot 30 is already owned by another acceleration structure")];
            return;
        }
        auto &sc = _slots[kScSlot];
        sc.buffer = nil;
        sc.baseVA = sidecarVA;
        sc.effectiveVA = sidecarVA;
        sc.tensorVA = 0ull;
        sc.offset = 0ull;
        sc.length = static_cast<uint64_t>([as gmSidecarSize]);
        sc.backingBaseVA = sidecarVA;
        sc.backingOffset = 0ull;
        sc.backingSpan = sc.length ? sc.length : 1ull;
        sc.isTransient = false;
        sc.cpuPtr = nullptr;
        _rtSidecarOwnerSlot = static_cast<int32_t>(bufferIndex);
        if (kScSlot + 1u > _maxBoundSlotPlusOne) {
            _maxBoundSlotPlusOne = kScSlot + 1u;
        }
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setVisibleFunctionTable:(nullable id)visibleFunctionTable
                  atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) {
        return;
    }
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setVisibleFunctionTable index exceeds max buffer bindings")];
        return;
    }
    if (visibleFunctionTable != nil &&
        (![visibleFunctionTable isKindOfClass:[GarnetNativeVisibleFunctionTable class]] ||
         [(GarnetNativeVisibleFunctionTable *)visibleFunctionTable device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table or device")];
        return;
    }
    auto *vft = static_cast<GarnetNativeVisibleFunctionTable *>(visibleFunctionTable);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            vft ? [vft gmBaseGpuVA] : 0ull,
            vft ? [vft gmByteSize] : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid visible function table VA, size, or slot")];
        return;
    }
    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.backingBaseVA = outVA;
    slot.backingOffset = 0ull;
    slot.backingSpan = outLen ? outLen : 1ull;
    slot.isTransient = false;
    slot.cpuPtr = nullptr;
    if (vft) {
        [_cmdBuf gmRetainInFlight:vft];
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setVisibleFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)visibleFunctionTables
                 withBufferRange:(NSRange)range {
    if (_ended || !visibleFunctionTables) {
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVisibleFunctionTable:visibleFunctionTables[i]
                        atBufferIndex:(range.location + i)];
    }
}

- (void)setIntersectionFunctionTable:(nullable id)intersectionFunctionTable
                       atBufferIndex:(NSUInteger)bufferIndex {
    if (_ended) return;
    if (bufferIndex >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setIntersectionFunctionTable index exceeds max buffer bindings")];
        return;
    }
    if (intersectionFunctionTable != nil &&
        (![intersectionFunctionTable isKindOfClass:[GarnetNativeIntersectionFunctionTable class]] ||
         [(GarnetNativeIntersectionFunctionTable *)intersectionFunctionTable device] != _device)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table or device")];
        return;
    }
    auto *ift = static_cast<GarnetNativeIntersectionFunctionTable *>(intersectionFunctionTable);
    uint64_t outVA = 0ull;
    uint64_t outLen = 0ull;
    if (!gm::native::vft::validate_vft_bind_slot(
            ift ? [ift gmBaseGpuVA] : 0ull,
            ift ? [ift gmByteSize] : 0ull,
            static_cast<uint32_t>(bufferIndex),
            static_cast<uint32_t>(gm::native::mtl::kMaxBufferBindings),
            outVA,
            outLen)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid intersection function table VA, size, or slot")];
        return;
    }
    auto &slot = _slots[bufferIndex];
    slot.buffer = nil;
    slot.baseVA = outVA;
    slot.effectiveVA = outVA;
    slot.tensorVA = 0ull;
    slot.offset = 0ull;
    slot.length = outLen;
    slot.backingBaseVA = outVA;
    slot.backingOffset = 0ull;
    slot.backingSpan = outLen ? outLen : 1ull;
    slot.isTransient = false;
    slot.cpuPtr = nullptr;
    if (ift) {
        [_cmdBuf gmRetainInFlight:ift];
    }
    if (bufferIndex + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(bufferIndex + 1u);
    }
}

- (void)setIntersectionFunctionTables:(const id _Nullable __unsafe_unretained * _Nullable)intersectionFunctionTables
                      withBufferRange:(NSRange)range {
    if (_ended || !intersectionFunctionTables) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setIntersectionFunctionTable:intersectionFunctionTables[i]
                             atBufferIndex:(range.location + i)];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    std::string err;
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid setBytes index")];
        return;
    }
    if (index == gm::native::rt::kNativeRtSidecarSlot && _rtSidecarOwnerSlot >= 0) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"RT sidecar slot 30 is reserved by the bound acceleration structure")];
        return;
    }
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index),
        bytes != nullptr,
        static_cast<uint64_t>(length),
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    uint64_t gpuVA = 0ull;
    const void *cpuPtr = nullptr;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes
                                    length:static_cast<uint64_t>(length)
                                  outGpuVA:gpuVA
                                 outCpuPtr:&cpuPtr
                                     error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"setBytes transient upload failed")];
        return;
    }

    auto &slot = _slots[index];
    _boundAS[index] = nil;
    slot.buffer = nil;
    slot.baseVA = gpuVA;
    slot.effectiveVA = gpuVA;
    slot.tensorVA = 0;
    slot.offset = 0ull;
    slot.length = static_cast<uint64_t>(length);
    slot.backingBaseVA = gpuVA;
    slot.backingOffset = 0ull;
    slot.backingSpan = length ? static_cast<uint64_t>(length) : 1ull;
    slot.isTransient = true;
    slot.cpuPtr = static_cast<const uint8_t *>(cpuPtr);
    if (index + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(index + 1u);
    }
}

/* Stage tables for the ICB pipelines that read textures or samplers, filled from the
 * encoder's bindings: every command inherits these. */
- (NSError *)gmSnapshotIcbTables:(gm::native::objc_detail::ComputeIcbExecParams &)params
               inheritedPipeline:(BOOL)inherited {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    auto core = [_cmdBuf gmCore];
    if (!core || !core->runner) return make_native_objc_error(2, @"compute runner not initialized");
    std::vector<std::shared_ptr<const NativeKernelBindings>> known;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        known = core->icbPsoBindings;
    }
    mtl::ComputeDispatchItem used;
    auto table = std::make_unique<mtl::ComputeImageTable>();
    const uint32_t one[3] = {1u, 1u, 1u};
    for (uint32_t id = 0u; id < known.size(); ++id) {
        if (!known[id] || !known[id]->needs_table()) continue;
        if (inherited && id != params.parent_pso_id) continue;
        *table = mtl::ComputeImageTable{};
        if (!table->init(nullptr, 0u, core->runner->zero_page_va(), one, one, one))
            return make_native_objc_error(5, @"invalid compute ICB stage table");
        if (NSError *error = [self gmFillImageTable:*table bindings:*known[id] item:used
                                            checked:NO tolerant:YES])
            return error;
        if (known[id]->stage_input || known[id]->uses_buffer_lengths) {
            /* A command brings its buffers as plain addresses: only the encoder's have a length. */
            const bool own = (params.flags & NATIVE_ICB_FLAG_INDIRECT_SIZES) != 0u;
            for (uint32_t i = 0u; i < 31u; ++i)
                table->setLength(i, own ? _slots[i].length - _slots[i].offset : UINT32_MAX);
        }
        params.stage_templates.emplace_back(
            id, std::vector<uint8_t>(table->bytes, table->bytes + sizeof(table->bytes)));
    }
    if (inherited && [_pipeline gmBindings] && [_pipeline gmBindings]->uses_heap) {
        for (const auto &surface : _usedSurfaces) {
            used.textures.push_back(surface.first);
            if (surface.second) used.writtenTextures.push_back(surface.first);
        }
    }
    for (GarnetNativeTexture *tex : used.textures) {
        [_cmdBuf gmRetainInFlight:tex];
        if (![tex gmHasIoSurface]) continue;
        const bool written = std::find(used.writtenTextures.begin(), used.writtenTextures.end(),
                                       tex) != used.writtenTextures.end();
        if (written) [_cmdBuf gmMarkIoSurfaceWrite];
        params.surfaces.emplace_back(tex, written);
    }
    return nil;
}

- (NSError *)gmFillImageTable:(gm::native::mtl::ComputeImageTable &)table
                     bindings:(const gm::native::NativeKernelBindings &)bindings
                         item:(gm::native::mtl::ComputeDispatchItem &)item
                      checked:(BOOL)checked
                     tolerant:(BOOL)tolerant {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    auto core = [_cmdBuf gmCore];
    NSError *error = nil;
    for (const auto &image : bindings.images) {
        id object = _textures[image.slot];
        /* An ICB command may never use this pipeline: an unfit texture reads as unbound. */
        if (tolerant && !gm_compute_texture_fits(object, image.access)) object = nil;
        const bool bufferView = object && [(id<MTLTexture>)object textureType] == MTLTextureTypeTextureBuffer;
        /* Driver kernels always bind a live 2D image; the null descriptor is only for Metal kernels. */
        if (checked && (![object isKindOfClass:GarnetNativeTexture.class] ||
                        [(id<MTLTexture>)object textureType] != MTLTextureType2D ||
                        [(id<MTLTexture>)object sampleCount] != 1))
            return make_native_objc_error(5, [NSString stringWithFormat:@"missing or incompatible texture %u", image.slot]);
        uint32_t desc[8] = {0u, 0u, 0u, 0x80000000u}; /* reads zero, drops writes */
        /* V# and T# are different descriptors; a mismatched object must not reach the shader. */
        if (object && bufferView == (image.dim == NativeKernelBindings::kDimBuffer)) {
            const NSUInteger required = ((image.access & 1u) ? MTLTextureUsageShaderRead : 0) |
                                        ((image.access & 2u) ? MTLTextureUsageShaderWrite : 0);
            const NSUInteger usage = [(id<MTLTexture>)object usage];
            if (usage && (usage & required) != required)
                return make_native_objc_error(5, [NSString stringWithFormat:@"texture %u lacks the shader usage", image.slot]);
            GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(object);
            if (tex.framebufferOnly || ((image.access & 2u) && [tex gmIsReadOnly]))
                return make_native_objc_error(5, [NSString stringWithFormat:@"texture %u is not usable here", image.slot]);
            if (![tex gmBuildSqImgRsrc:desc error:&error])
                return error ?: make_native_objc_error(4, @"invalid compute texture descriptor");
            const bool isWrite = (image.access & 2u) != 0u;
            item.textures.push_back(tex);
            item.textureWritten.push_back(isWrite ? 1u : 0u);
            if (checked)
                item.addressCheck.images.push_back({image.slot, [tex gmBaseGpuVA], [tex gmAllocationSize]});
            if (isWrite) item.writtenTextures.push_back(tex);
        }
        if (!write_texture_descriptor(table.bytes, sizeof(table.bytes), image.slot, desc))
            return make_native_objc_error(4, @"invalid compute texture slot");
    }
    std::memcpy(table.bytes + table.logOffset, &_cmdBuf->_logVA, sizeof(uint64_t));
    if (bindings.stage_input) {
        std::memcpy(table.bytes + table.stageInRegionOffset, _stageInRegion, sizeof(_stageInRegion));
        std::memcpy(table.bytes + table.stageInStrideOffset, _attributeStrides, sizeof(_attributeStrides));
    }
    std::string samplerError;
    for (size_t i = 0; i < kNativeComputeSampDescLimit; ++i) {
        if (!(bindings.sampler_mask & (1u << i))) continue;
        uint32_t desc[4] = {};
        if (_samplers[i]) {
            [_samplers[i] gmCopySqImgSamp:desc];
        } else if (!core->surfaceCtx.build_sampler_descriptor(NativeSamplerDesc{}, desc, samplerError)) {
            return make_native_objc_error(4, @(samplerError.c_str()));
        }
        if (!write_sampler_descriptor(table.bytes, sizeof(table.bytes), i, desc))
            return make_native_objc_error(4, @"invalid compute sampler descriptor");
    }
    if (!write_inline_samplers(core->surfaceCtx, bindings, table.bytes, sizeof(table.bytes), samplerError))
        return make_native_objc_error(4, @(samplerError.c_str()));
    return nil;
}

- (NSError *)gmSnapshotImages:(gm::native::mtl::ComputeDispatchItem &)item {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    const auto &resources = [_pipeline gmFunction].gmComputeResources;
    if (resources.unsupported)
        return make_native_objc_error(1, @"unsupported compute resource layout");
    const auto &bindings = [_pipeline gmBindings];
    if (!bindings) return nil;
    if (bindings->uses_heap) {
        /* Shared surfaces reached through an argument buffer still need their CPU copy synced. */
        for (const auto &used : _usedSurfaces) {
            item.textures.push_back(used.first);
            item.textureWritten.push_back(used.second ? 1u : 0u);
            if (used.second) item.writtenTextures.push_back(used.first);
        }
    }
    if (!bindings->needs_table()) return nil;
    const bool checked = [_pipeline gmChecksAddresses];

    auto core = [_cmdBuf gmCore];
    uint32_t maxTexSlot = 0u;
    for (const auto &image : bindings->images) {
        if (image.slot > maxTexSlot) maxTexSlot = image.slot;
    }
    const bool requireFullTable = checked || item.indirectThreads || item.indirectRegion;
    const size_t usedBytes = mtl::ComputeImageTable::compactSizeBytes(
        maxTexSlot, !bindings->images.empty(), bindings->sampler_mask != 0u,
        !bindings->inline_samplers.empty(), requireFullTable);
    mtl::ComputeImageTable table(mtl::ComputeImageTable::UninitTag{});
    std::memset(table.bytes, 0, usedBytes);
    const void *tableCpu = nullptr;
    if (!core || !core->runner ||
        !table.init(item.bufferVAs.data(), _maxBoundSlotPlusOne, core->runner->zero_page_va(),
                    item.local, item.groups, item.grid))
        return make_native_objc_error(5, @"invalid image dispatch table");
    if (item.indirectVA) /* threads_per_grid then follows the GPU-read group counts */
        std::memset(table.bytes + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, 0, 3 * sizeof(uint32_t));
    for (size_t i = 0; i < _maxBoundSlotPlusOne; ++i)
        table.setLength(i, (resources.tensors.descriptorMask & (1u << i))
                               ? sizeof(NativeTensorGpuDescriptor) : _slots[i].length - _slots[i].offset);

    if (NSError *failed = [self gmFillImageTable:table bindings:*bindings item:item
                                        checked:checked tolerant:NO])
        return failed;
    NSError *error = nil;
    if (bindings->threadgroup_offsets) {
        uint32_t offsets[GM_NATIVE_STAGE_TABLE_MAX_BUFFERS], next = 0u;
        for (uint32_t n = 0u; n < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; next += _tgMemLengths[n++])
            offsets[n] = next;
        std::memcpy(table.bytes + GM_NATIVE_STAGE_TABLE_DYN_TG_OFF_BASE, offsets, sizeof(offsets));
    }
    item.imageblockStride = bindings->imageblock_stride;
    item.imageblockSize[0] = _imageblockSize[0];
    item.imageblockSize[1] = _imageblockSize[1];
    item.imageblockBase = static_cast<uint32_t>(_pipeline.staticThreadgroupMemoryLength);
    if (!item.indirectThreads && !mtl::place_imageblock(item, table.bytes))
        return make_native_objc_error(5, @"the imageblock does not fit into threadgroup memory");
    if (!requireFullTable && _cachedImageTableVA != 0ull &&
        _cachedImageTableBytes == usedBytes &&
        std::memcmp(_cachedImageTableData, table.bytes, usedBytes) == 0) {
        item.imageTableVA = _cachedImageTableVA;
        item.imageTableCpu = nullptr;
        return nil;
    }
    if (![_cmdBuf gmAllocateTransientBytes:table.bytes length:usedBytes
                                  outGpuVA:item.imageTableVA outCpuPtr:&tableCpu error:&error])
        return error ?: make_native_objc_error(4, @"image table allocation failed");
    if (!requireFullTable) {
        _cachedImageTableVA = item.imageTableVA;
        _cachedImageTableBytes = usedBytes;
        std::memcpy(_cachedImageTableData, table.bytes, usedBytes);
    }
    if (checked) {
        auto &check = item.addressCheck;
        check.label = _pipeline.label.UTF8String ?: "unnamed kernel";
        check.table = static_cast<const uint8_t *>(tableCpu);
        check.table_va = item.imageTableVA;
        check.table_bytes = sizeof(table.bytes);
        const uint32_t used = resources.bufferReadOnlyMask | resources.bufferWriteMask;
        for (uint32_t i = 0u; i < 31u; ++i) {
            if (!(used & (1u << i))) continue;
            const bool bound = i < _maxBoundSlotPlusOne;
            check.buffers.push_back({i, bound ? _slots[i].effectiveVA : 0ull,
                                     bound ? _slots[i].length - _slots[i].offset : 0ull});
        }
    }
    /* Dispatch sizes known only at submit are written into the table then. */
    item.imageTableCpu = const_cast<uint8_t *>(static_cast<const uint8_t *>(tableCpu));
    if ((item.indirectThreads || item.indirectRegion) && !item.imageTableCpu)
        return make_native_objc_error(1, @"indirect thread dispatch needs a patchable image table");
    return nil;
}

- (void)gmSnapshotAndAppendItem:(gm::native::mtl::ComputeDispatchItem &)item {
    const auto &resources = [_pipeline gmFunction].gmComputeResources;
    const auto &bindings = [_pipeline gmBindings];
    if (!bindings || !bindings->rt_uses_multi_level) {
        for (uint32_t i = 0u; i < _maxBoundSlotPlusOne; ++i) {
            if (_boundAS[i] && [_boundAS[i] gmNestingDepth] >= 2u) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"single-level RT pipeline cannot traverse multi-level acceleration structure")];
                return;
            }
        }
    }
    if (bindings && bindings->stage_input) {
        for (uint32_t i = 0u; i < 31u; ++i) {
            if (!(resources.dynamicStrideMask & (1u << i)) || _attributeStrides[i] != UINT32_MAX) continue;
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"stage input buffer %u was bound without its attribute stride", i])];
            return;
        }
        if (_stageInRegionArgs) {
            item.indirectRegion = [self gmStageArguments:_stageInRegionArgs offset:_stageInRegionOffset
                                                  length:sizeof(MTLStageInRegionIndirectArguments)];
            if (!item.indirectRegion) return;
        }
    }
    item.pipeline = _pipeline;
    item.dynamicLdsBytes = _dynamicTgBytes;
    item.bufferVAs.resize(_maxBoundSlotPlusOne, 0ull);
    item.bufferAccessFlags.resize(_maxBoundSlotPlusOne,
                                  GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
    item.bindingRefs.reserve(_maxBoundSlotPlusOne);
    item.bufferRanges.reserve(_maxBoundSlotPlusOne);
    const bool usePostNirMasks = bindings != nullptr && !bindings->uses_heap &&
                                 !bindings->reads_pointers && !bindings->writes_pointers &&
                                 !bindings->stage_input;
    uint32_t tensorMask = 0;
    for (uint32_t i = 0u; i < _maxBoundSlotPlusOne; ++i) {
        const uint64_t tensor = _slots[i].tensorVA;
        if (tensor) tensorMask |= 1u << i;
        item.bufferVAs[i] = tensor ? tensor : _slots[i].effectiveVA;
        const bool isRoMeta = (i < 31u && (resources.bufferReadOnlyMask & (1u << i)) != 0u);
        const bool isRoPostNir = (usePostNirMasks && i < 31u && (bindings->written_buffer_mask & (1u << i)) == 0u);
        const uint32_t flags = (isRoMeta || isRoPostNir)
                                   ? GM_NATIVE_HAZARD_ACCESS_READ
                                   : (GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
        item.bufferAccessFlags[i] = flags;
        if (_slots[i].backingBaseVA != 0ull) {
            item.bindingRefs.push_back(
                {_slots[i].backingBaseVA, _slots[i].backingOffset, _slots[i].backingSpan});
            const bool isLiveHazard = !usePostNirMasks || i >= 31u ||
                                      (bindings->live_buffer_mask & (1u << i)) != 0u;
            if (isLiveHazard) {
                item.bufferRanges.push_back(
                    {_slots[i].backingBaseVA, _slots[i].backingOffset, _slots[i].backingSpan, flags});
            }
        }
        if (_slots[i].buffer) {
            if (i < 32u && (resources.bufferWriteMask & (1u << i)) && [_slots[i].buffer gmIsReadOnly]) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithFormat:@"compute buffer %u is a read-only no-copy buffer bound for writing", i])];
                return;
            }
            item.retainedBuffers.push_back(_slots[i].buffer);
        }
    }
    if (tensorMask != resources.tensors.mask) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"missing or stale tensor binding")];
        return;
    }
    if (NSError *error = [self gmSnapshotImages:item]) {
        [_cmdBuf gmRecordEncodeError:error];
        return;
    }
    if (_dispatchType == MTLDispatchTypeConcurrent) {
        item.bufferAccessFlags.resize(GM_NATIVE_STAGE_TABLE_MAX_BUFFERS + 1u, 0u);
        item.bufferAccessFlags[GM_NATIVE_STAGE_TABLE_MAX_BUFFERS] =
            gm::native::kNativeConcurrentDispatchMarker;
    }
    [_cmdBuf gmAppendComputeDispatch:std::move(item)];
}

- (BOOL)gmTryDispatchWmmaWithGrid:(MTLSize)grid {
    if ([_pipeline gmFunction].gmComputeResources.tensors.mask)
        return NO;
    const bool isWs = gm::native::mtl::is_current_process_window_server();

    /* Pure-NIR MPSGraph NHWC FP32 Conv2D WMMA fast-path (default ON 3-term BF16 split
     * outside WindowServer; GARNET_MPS_WMMA=0 disables; GARNET_MPS_WMMA=2/fast/bf16
     * selects 1-pass BF16; GARNET_MPS_FP32_MODE=exact falls back to exact FP32 shader). */
    static const bool kMpsConvLog = []() {
        const char *e = std::getenv("GARNET_MPS_WMMA_LOG");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    auto logMpsConvOnce = [&](const char *tag, const char *detail) {
        if (!kMpsConvLog) return;
        static std::mutex sLogMu;
        static std::unordered_set<uintptr_t> sLogged;
        const uintptr_t key = reinterpret_cast<uintptr_t>((__bridge const void *)_pipeline) ^
                              (static_cast<uintptr_t>(tag[0]) << 1u);
        std::lock_guard<std::mutex> lk(sLogMu);
        if (sLogged.size() < 256u && sLogged.insert(key).second) {
            NSString *en = [[_pipeline gmFunction] gmEntryName] ?: _pipeline.label;
            std::fprintf(stderr, "garnet-mps-conv2d-dispatch: %s fn=%s detail=%s grid=(%lu,%lu,%lu)\n",
                         tag, en ? en.UTF8String : "?", detail,
                         static_cast<unsigned long>(grid.width),
                         static_cast<unsigned long>(grid.height),
                         static_cast<unsigned long>(grid.depth));
        }
    };
    gm::native::NativeMpsConv2dProof convProof{};
    if (![_pipeline gmGetMpsConv2dProof:convProof]) {
        if (kMpsConvLog) {
            NSString *en = [[_pipeline gmFunction] gmEntryName];
            NSString *fn = [_pipeline gmFunction].name;
            if (gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(en.UTF8String ?: "")) ||
                gm::native::native_ai_wmma_is_mps_conv2d_name(std::string(fn.UTF8String ?: ""))) {
                logMpsConvOnce("SKIP", "not_proved");
            }
        }
    } else {
        const auto mode = gm::native::native_ai_wmma_mps_conv2d_mode(
            isWs, std::getenv("GARNET_MPS_WMMA"), std::getenv("GARNET_MPS_FP32_MODE"));
        if (mode == gm::native::NativeMpsConv2dMode::Off) {
            logMpsConvOnce("SKIP", "mode_off");
            return NO;
        }
        auto slotBound = [&](int slot) -> bool {
            return slot >= 0 && slot < 31 && static_cast<uint32_t>(slot) < _maxBoundSlotPlusOne &&
                   _slots[slot].effectiveVA != 0ull;
        };
        const int sSrc = convProof.src_slot;
        const int sWt = convProof.wt_slot;
        const int sOut = convProof.out_slot;
        const int sBias = convProof.bias_slot;
        const int sRes = convProof.res_slot;
        if (!slotBound(26) || !slotBound(sSrc) || !slotBound(sWt) || !slotBound(sOut)) {
            logMpsConvOnce("SKIP", "core_slot_unbound");
            return NO;
        }
        if (convProof.has_buf23 && !slotBound(23)) { logMpsConvOnce("SKIP", "buf23_unbound"); return NO; }
        if (sBias >= 0 && !slotBound(sBias)) { logMpsConvOnce("SKIP", "bias_unbound"); return NO; }
        if (sRes >= 0 && !slotBound(sRes)) { logMpsConvOnce("SKIP", "res_unbound"); return NO; }
        if (!_slots[26].cpu() || (convProof.has_buf23 && !_slots[23].cpu())) {
            logMpsConvOnce("SKIP", "no_param_cpu_ptr");
            return NO;
        }

        auto core = [_cmdBuf gmCore];
        gm_native_gpu_profile_t prof{};
        uint64_t zeroVA = 0ull;
        if (core) {
            std::lock_guard<std::mutex> rl(core->runnerMutex);
            if (core->runner && core->runner->is_initialized()) {
                prof = core->runner->gpu_profile();
                zeroVA = core->runner->zero_page_va();
            }
        }
        if (zeroVA == 0ull)
            return NO;

        gm::native::NativeMpsConv2dDispatchInput cin{};
        cin.buf26 = _slots[26].cpu();
        cin.buf26_len = (_slots[26].length > _slots[26].offset)
                            ? static_cast<size_t>(_slots[26].length - _slots[26].offset)
                            : 0u;
        if (convProof.has_buf23) {
            cin.buf23 = _slots[23].cpu();
            cin.buf23_len = (_slots[23].length > _slots[23].offset)
                                ? static_cast<size_t>(_slots[23].length - _slots[23].offset)
                                : 0u;
        }
        cin.orig_grid_y = static_cast<uint32_t>(grid.height);
        cin.orig_grid_z = static_cast<uint32_t>(grid.depth);
        cin.src_va = _slots[sSrc].baseVA; cin.src_off = _slots[sSrc].offset; cin.src_len = _slots[sSrc].length;
        cin.wt_va  = _slots[sWt].baseVA;  cin.wt_off  = _slots[sWt].offset;  cin.wt_len  = _slots[sWt].length;
        cin.out_va = _slots[sOut].baseVA; cin.out_off = _slots[sOut].offset; cin.out_len = _slots[sOut].length;
        cin.out_read_only = [_slots[sOut].buffer gmIsReadOnly] ? true : false;
        if (sBias >= 0) {
            cin.bias_va = _slots[sBias].baseVA;
            cin.bias_off = _slots[sBias].offset;
            cin.bias_len = _slots[sBias].length;
        }
        if (sRes >= 0) {
            cin.res_va = _slots[sRes].baseVA;
            cin.res_off = _slots[sRes].offset;
            cin.res_len = _slots[sRes].length;
        }

        gm::native::NativeMpsConv2dDispatchPlan plan{};
        if (!gm::native::native_ai_wmma_plan_mps_conv2d_dispatch(convProof, mode, prof, cin, plan)) {
            logMpsConvOnce("SKIP", "plan_rejected");
            return NO;
        }

        gm::native::NativeMlxWmmaCompileDesc desc{};
        desc.is_mps_conv2d = true;
        desc.mps_split_bf16 = plan.split_bf16;
        desc.mps_conv_path = static_cast<uint8_t>(plan.conv_path);
        desc.mps_epilogue = static_cast<uint8_t>(plan.epilogue);
        desc.name = plan.variant_name;

        gm::native::NativeCompiledKernel wmmaKernel;
        NSError *wErr = nil;
        uint64_t pushVA = 0ull;
        if (![_pipeline gmGetMlxWmmaKernelWithDesc:desc outKernel:wmmaKernel error:&wErr] ||
            ![_cmdBuf gmAllocateTransientBytes:&plan.push
                                        length:sizeof(plan.push)
                                      outGpuVA:pushVA
                                         error:&wErr]) {
            logMpsConvOnce("SKIP", "kernel_or_push_failed");
            return NO;
        }
        logMpsConvOnce("HIT", plan.variant_name.c_str());

        std::vector<uint64_t> vas = {
            plan.src_effective_va,
            plan.wt_effective_va,
            plan.out_effective_va,
            (sBias >= 0) ? plan.bias_effective_va : zeroVA,
            (sRes >= 0) ? plan.res_effective_va : zeroVA,
            pushVA,
        };
        std::vector<gm::native::mtl::BindingRef> refs = {
            {_slots[sSrc].backingBaseVA, _slots[sSrc].backingOffset, _slots[sSrc].backingSpan},
            {_slots[sWt].backingBaseVA,  _slots[sWt].backingOffset,  _slots[sWt].backingSpan},
            {_slots[sOut].backingBaseVA, _slots[sOut].backingOffset, _slots[sOut].backingSpan},
            (sBias >= 0) ? gm::native::mtl::BindingRef{_slots[sBias].backingBaseVA, _slots[sBias].backingOffset, _slots[sBias].backingSpan}
                         : gm::native::mtl::BindingRef{zeroVA, 0ull, 0ull},
            (sRes >= 0)  ? gm::native::mtl::BindingRef{_slots[sRes].backingBaseVA, _slots[sRes].backingOffset, _slots[sRes].backingSpan}
                         : gm::native::mtl::BindingRef{zeroVA, 0ull, 0ull},
            {pushVA, 0ull, sizeof(plan.push)},
        };
        std::vector<GarnetNativeBuffer *> ret;
        if (_slots[sSrc].buffer) ret.push_back(_slots[sSrc].buffer);
        if (_slots[sWt].buffer)  ret.push_back(_slots[sWt].buffer);
        if (_slots[sOut].buffer) ret.push_back(_slots[sOut].buffer);
        if (sBias >= 0 && _slots[sBias].buffer) ret.push_back(_slots[sBias].buffer);
        if (sRes >= 0  && _slots[sRes].buffer)  ret.push_back(_slots[sRes].buffer);
        [_cmdBuf gmAppendPrebuiltKernelDispatch:wmmaKernel
                                          local:plan.threads
                                         groups:plan.groups
                                      bufferVAs:vas
                                    bindingRefs:refs
                                retainedBuffers:ret
                                       usedWmma:YES];
        return YES;
    }

    gm::native::NativeWmmaKernelMatch match;
    if (![_pipeline gmMatchesMlxWmma:match])
        return NO;

    const char *gateEnv = match.is_mps_gemm ? std::getenv("GARNET_MPS_WMMA")
                                            : std::getenv("GARNET_MLX_WMMA");
    if (!gm::native::native_ai_wmma_enabled(isWs, gateEnv))
        return NO;

    uint32_t boundMask = 0u;
    for (uint32_t i = 0u; i < _maxBoundSlotPlusOne && i < 31u; ++i) {
        if (_slots[i].effectiveVA != 0ull) boundMask |= (1u << i);
    }
    const uint32_t reqMask = match.is_mps_gemm ? 0x1fu
                                               : ((1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u));
    const size_t minParams = match.is_mps_gemm ? sizeof(gm::native::NativeMpsGemmParams)
                                               : sizeof(gm::native::NativeMlxGemmParams);
    if ((boundMask & reqMask) != reqMask ||
        [_slots[3].buffer gmIsReadOnly] ||
        !_slots[4].cpu() || _slots[4].length < minParams) {
        return NO;
    }

    auto core = [_cmdBuf gmCore];
    gm_native_gpu_profile_t prof{};
    if (core) {
        std::lock_guard<std::mutex> rl(core->runnerMutex);
        if (core->runner && core->runner->is_initialized()) {
            prof = core->runner->gpu_profile();
        }
    }

    /* Apple MPSMatrixMultiplication binds slot 0 = rightMatrix (B), slot 1 = leftMatrix (A);
     * MLX steel_gemm binds slot 0 = A, slot 1 = B. Both write output to slot 3 and params at slot 4. */
    const uint32_t aSlot = match.is_mps_gemm ? 1u : 0u;
    const uint32_t bSlot = match.is_mps_gemm ? 0u : 1u;

    gm::native::NativeWmmaDispatchInput win{};
    win.params_ptr = _slots[4].cpu();
    win.params_len = static_cast<size_t>(_slots[4].length);
    win.orig_grid_x = static_cast<uint32_t>(grid.width);
    win.orig_grid_y = static_cast<uint32_t>(grid.height);
    win.orig_grid_z = static_cast<uint32_t>(grid.depth);
    win.a_va = _slots[aSlot].baseVA;
    win.a_off = _slots[aSlot].offset;
    win.a_len = _slots[aSlot].length;
    win.b_va = _slots[bSlot].baseVA;
    win.b_off = _slots[bSlot].offset;
    win.b_len = _slots[bSlot].length;
    win.d_va = _slots[3].baseVA;
    win.d_off = _slots[3].offset;
    win.d_len = _slots[3].length;
    win.d_aliases_a_or_b = (_slots[3].baseVA == _slots[aSlot].baseVA) ||
                           (_slots[3].baseVA == _slots[bSlot].baseVA);

    gm::native::NativeWmmaDispatchPlan plan;
    const bool planned = match.is_mps_gemm
                             ? gm::native::native_ai_wmma_plan_mps_gemm_dispatch(match, prof, win, plan)
                             : gm::native::native_ai_wmma_plan_dispatch(match, prof, win, plan);
    if (!planned)
        return NO;

    uint8_t dtTag = gm::native::mtl::wmma_dtype_to_meta_enum(match.dtype);
    gm::native::NativeMlxWmmaCompileDesc desc{};
    desc.dtype_tag = dtTag;
    desc.trans_a = match.trans_a;
    desc.trans_b = match.trans_b;
    desc.aligned_64x64x32 = plan.aligned_64x64x32;
    desc.tile_128x128 = plan.tile_128x128;
    desc.output_fp32 = match.output_fp32;
    desc.has_bias = false;
    desc.apply_relu = false;
    desc.accum_fp16 = false;
    desc.name = plan.bundle_entry_name;

    gm::native::NativeCompiledKernel wmmaKernel;
    NSError *wErr = nil;
    uint64_t pushVA = 0ull;
    if (dtTag == 0xFFu ||
        ![_pipeline gmGetMlxWmmaKernelWithDesc:desc outKernel:wmmaKernel error:&wErr] ||
        ![_cmdBuf gmAllocateTransientBytes:&plan.push
                                    length:sizeof(plan.push)
                                  outGpuVA:pushVA
                                     error:&wErr]) {
        return NO;
    }

    std::vector<uint64_t> vas = {
        plan.a_effective_va,
        plan.b_effective_va,
        plan.d_effective_va,
        pushVA,
    };
    std::vector<gm::native::mtl::BindingRef> refs = {
        {_slots[aSlot].backingBaseVA, _slots[aSlot].backingOffset, _slots[aSlot].backingSpan},
        {_slots[bSlot].backingBaseVA, _slots[bSlot].backingOffset, _slots[bSlot].backingSpan},
        {_slots[3].backingBaseVA, _slots[3].backingOffset, _slots[3].backingSpan},
        {pushVA, 0ull, sizeof(plan.push)},
    };
    std::vector<GarnetNativeBuffer *> ret;
    if (_slots[aSlot].buffer) ret.push_back(_slots[aSlot].buffer);
    if (_slots[bSlot].buffer) ret.push_back(_slots[bSlot].buffer);
    if (_slots[3].buffer) ret.push_back(_slots[3].buffer);
    [_cmdBuf gmAppendPrebuiltKernelDispatch:wmmaKernel
                                      local:plan.threads
                                     groups:plan.groups
                                  bufferVAs:vas
                                bindingRefs:refs
                            retainedBuffers:ret
                                   usedWmma:YES];
    return YES;
}

/* Runs the same threads in another threadgroup size when the kernel cannot tell. */
- (void)gmReshapeThreadgroups:(gm::native::mtl::ComputeDispatchItem &)item {
    static uint32_t shape[2];
    static const bool enabled =
        gm::native::native_threadgroup_shape_from_env(std::getenv("GARNET_THREADGROUP_SHAPE"), shape) &&
        gm_native_partial_tg_env_enabled(nullptr);
    const auto &bindings = [_pipeline gmBindings];
    if (!enabled || !bindings || !bindings->partition_oblivious || bindings->stage_input ||
        bindings->threadgroup_offsets || bindings->imageblock_stride || _dynamicTgBytes)
        return;
    uint64_t threads[3];
    for (uint32_t a = 0u; a < 3u; ++a)
        threads[a] = item.useDispatchThreads ? item.grid[a] : uint64_t{item.groups[a]} * item.local[a];
    uint32_t local[3];
    if (!gm::native::native_pick_threadgroup_shape(threads, item.local, shape, local)) {
        /* A large kernel takes seconds to compile again for another size. */
        if (!bindings->serves_any_grid || threads[1] != 1u || threads[2] != 1u || threads[0] > UINT32_MAX) return;
        std::copy_n([_pipeline gmDefaultThreadgroupSize], 3, local);
    }
    item.useDispatchThreads = true;
    item.isNonUniform = false;
    for (uint32_t a = 0u; a < 3u; ++a) {
        item.local[a] = local[a];
        item.grid[a] = static_cast<uint32_t>(threads[a]);
        item.groups[a] = static_cast<uint32_t>((threads[a] + local[a] - 1u) / local[a]);
        item.isNonUniform |= threads[a] % local[a] != 0u;
    }
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) {
        return;
    }
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreadgroups called without compute pipeline state")];
        return;
    }

    /* MLX & MPS Metal 3 WMMA / SGEMM fast-path (default ON outside WindowServer). */
    if ([self gmTryDispatchWmmaWithGrid:threadgroupsPerGrid])
        return;

    const bool empty = !threadgroupsPerGrid.width || !threadgroupsPerGrid.height ||
                       !threadgroupsPerGrid.depth;
    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threadgroups(
        empty ? 1u : threadgroupsPerGrid.width, empty ? 1u : threadgroupsPerGrid.height,
        empty ? 1u : threadgroupsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    if (empty) return;

    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(threadsPerThreadgroup.width);
    item.local[1] = static_cast<uint32_t>(threadsPerThreadgroup.height);
    item.local[2] = static_cast<uint32_t>(threadsPerThreadgroup.depth);
    item.groups[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    item.groups[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    item.groups[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    item.useDispatchThreads = false;
    item.isNonUniform = false;
    [self gmReshapeThreadgroups:item];
    [self gmSnapshotAndAppendItem:item];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended) {
        return;
    }
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreads called without compute pipeline state")];
        return;
    }

    const bool empty = !threadsPerGrid.width || !threadsPerGrid.height || !threadsPerGrid.depth;
    bool nonUniform = false;
    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threads(
        empty ? 1u : threadsPerGrid.width, empty ? 1u : threadsPerGrid.height,
        empty ? 1u : threadsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), nonUniform, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    if (empty) return;

    MTLSize effGrid = MTLSizeMake(
        (threadsPerGrid.width + threadsPerThreadgroup.width - 1ull) / threadsPerThreadgroup.width,
        (threadsPerGrid.height + threadsPerThreadgroup.height - 1ull) / threadsPerThreadgroup.height,
        (threadsPerGrid.depth + threadsPerThreadgroup.depth - 1ull) / threadsPerThreadgroup.depth);
    if ([self gmTryDispatchWmmaWithGrid:effGrid])
        return;

    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(threadsPerThreadgroup.width);
    item.local[1] = static_cast<uint32_t>(threadsPerThreadgroup.height);
    item.local[2] = static_cast<uint32_t>(threadsPerThreadgroup.depth);
    item.grid[0] = static_cast<uint32_t>(threadsPerGrid.width);
    item.grid[1] = static_cast<uint32_t>(threadsPerGrid.height);
    item.grid[2] = static_cast<uint32_t>(threadsPerGrid.depth);
    item.groups[0] = static_cast<uint32_t>((threadsPerGrid.width + item.local[0] - 1ull) / item.local[0]);
    item.groups[1] = static_cast<uint32_t>((threadsPerGrid.height + item.local[1] - 1ull) / item.local[1]);
    item.groups[2] = static_cast<uint32_t>((threadsPerGrid.depth + item.local[2] - 1ull) / item.local[2]);
    item.useDispatchThreads = true;
    item.isNonUniform = nonUniform;
    [self gmReshapeThreadgroups:item];
    [self gmSnapshotAndAppendItem:item];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id)indirectBuffer
                          indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)local {
    using gm::native::mtl::make_native_objc_error;
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            4, @"indirect dispatch called without compute pipeline state")];
        return;
    }
    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threadgroups(
        1u, 1u, 1u, local.width, local.height, local.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st), @(err.c_str()))];
        return;
    }
    GarnetNativeBuffer *args = [self gmIndirectArgs:indirectBuffer
                                             offset:offset
                                             length:sizeof(MTLDispatchThreadgroupsIndirectArguments)];
    if (!args) return;
    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(local.width);
    item.local[1] = static_cast<uint32_t>(local.height);
    item.local[2] = static_cast<uint32_t>(local.depth);
    item.indirectVA = [args gmBaseGpuVA] + offset;
    /* The group counts are GPU-written, so the runtime cannot decide on the
     * CPU whether Y/Z exceed GFX12's 16-bit limit.  Opt into the folded ABI
     * only when explicitly requested; unsupported devices then fail closed in
     * the submit path instead of silently launching a wrapped grid. */
    const char *foldEnv = std::getenv("GARNET_INDIRECT_FOLD");
    item.foldIndirectGrid = foldEnv && std::strcmp(foldEnv, "0") != 0;
    if (args.heap && [args.heap isKindOfClass:GarnetNativeHeap.class]) {
        item.indirectBoId = [(GarnetNativeHeap *)args.heap gmBackingBO].gpu_va;
        item.indirectOffset = static_cast<uint64_t>(args.heapOffset) + offset;
    } else {
        item.indirectBoId = [args gmBaseGpuVA];
        item.indirectOffset = offset;
    }
    if (item.foldIndirectGrid) {
        /* The normal indirect path stays a single GPU dispatch.  When folding is
         * explicitly enabled, snapshot the GPU-written 3D counts first and make
         * a tiny fold record before launching the 1D folded shader.  The copy is
         * ordered on the command buffer, and the CPU fold is fail-closed for
         * inaccessible staging rather than risking wrapped Y/Z IDs. */
        GarnetNativeBuffer *staged = [self gmStageArguments:args offset:offset
                                                      length:sizeof(MTLDispatchThreadgroupsIndirectArguments)];
        if (!staged) return;
        GarnetNativeBuffer *folded = (GarnetNativeBuffer *)[(id<MTLDevice>)_device
            newBufferWithLength:16u options:MTLResourceStorageModeShared];
        if (!folded || !folded.contents) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                4, @"indirect-grid fold pre-pass output allocation failed")];
            return;
        }
        [_cmdBuf gmAppendExternalBatch:^NSError * {
            const uint32_t *src = static_cast<const uint32_t *>(staged.contents);
            uint32_t *dst = static_cast<uint32_t *>(folded.contents);
            if (!src || !dst) {
                return make_native_objc_error(4, @"indirect-grid fold pre-pass staging is inaccessible");
            }
            const uint64_t total = static_cast<uint64_t>(src[0]) * src[1] * src[2];
            if (total == 0ull || total > UINT32_MAX) {
                return make_native_objc_error(5, @"indirect-grid fold pre-pass count overflow");
            }
            dst[0] = static_cast<uint32_t>(total);
            dst[1] = 1u;
            dst[2] = 1u;
            dst[3] = 0u;
            return nil;
        }];
        item.indirectVA = [staged gmBaseGpuVA];
        item.indirectBoId = item.indirectVA;
        item.indirectOffset = 0ull;
        item.foldedIndirectArgsVA = [folded gmBaseGpuVA];
        item.retainedBuffers.push_back(staged);
        item.retainedBuffers.push_back(folded);
    }
    item.retainedBuffers.push_back(args);
    [self gmSnapshotAndAppendItem:item];
}

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    if (!_ended) [_cmdBuf useResidencySets:residencySets count:count];
}

/* The hardware only takes group counts indirectly and here the group size is an
 * argument too, so a one-command indirect command buffer has the expander read the
 * arguments on the GPU. Returns NO for a kernel the expander cannot drive. */
- (BOOL)gmExpandIndirectThreads:(GarnetNativeBuffer *)arguments offset:(NSUInteger)offset {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    if ([_pipeline gmChecksAddresses] ||
        !native_icb_tg_lengths_fit(_tgMemLengths, GM_NATIVE_STAGE_TABLE_MAX_BUFFERS))
        return NO;
    const auto &resources = [_pipeline gmFunction].gmComputeResources;
    for (uint32_t i = 0u; i < _maxBoundSlotPlusOne && i < 32u; ++i) {
        /* The other path reports this binding. */
        if (_slots[i].buffer && (resources.bufferWriteMask & (1u << i)) && [_slots[i].buffer gmIsReadOnly])
            return NO;
    }
    if ([_pipeline gmEnsureDispatchMirrorGpuVA] == 0ull) return NO;

    const auto &bindings = [_pipeline gmBindings];
    if (bindings && bindings->stage_input && (_stageInRegionArgs || resources.dynamicStrideMask)) return NO;

    NativeIcbComputeSlot slot{};
    std::memcpy(slot.stage_in_origin, _stageInRegion, sizeof(slot.stage_in_origin));
    std::memcpy(slot.stage_in_size, _stageInRegion + 3, sizeof(slot.stage_in_size));
    slot.kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads);
    slot.total_tg_mem_bytes = _dynamicTgBytes;
    std::memcpy(slot.reserved, _tgMemLengths, sizeof(slot.reserved));
    auto params = std::make_shared<gm::native::objc_detail::ComputeIcbExecParams>();
    NSError *error = nil;
    if (![_cmdBuf gmAllocateTransientBytes:&slot length:sizeof(slot) outGpuVA:params->icb_va error:&error]) {
        [_cmdBuf gmRecordEncodeError:error ?: make_native_objc_error(4, @"indirect command allocation failed")];
        return YES;
    }
    params->max_commands = params->direct_length = 1u;
    params->allowed_mask = NATIVE_ICB_CMD_BIT_CONCURRENT_DISPATCH_THREADS;
    params->flags = NATIVE_ICB_FLAG_INHERIT_PIPELINE | NATIVE_ICB_FLAG_INDIRECT_SIZES;
    params->parent_pso_id = [_pipeline gmIcbPsoId];
    params->indirect_range_va = [arguments gmBaseGpuVA] + offset;
    params->parent_vas.assign(kNativeIcbMaxBufferBindings, 0ull);
    [self gmInheritIcbBuffers:*params];
    if (NSError *failed = [self gmSnapshotIcbTables:*params inheritedPipeline:YES]) {
        [_cmdBuf gmRecordEncodeError:failed];
        return YES;
    }
    [_cmdBuf gmRetainInFlight:arguments];
    [self gmAppendIcbWork:params];
    return YES;
}

/* The other kernels read the arguments on the CPU: copy them once earlier GPU work has
 * produced them and let the command buffer read them when it submits the dispatch. */
- (void)dispatchThreadsWithIndirectBuffer:(id)indirectBuffer indirectBufferOffset:(NSUInteger)offset {
    using gm::native::mtl::make_native_objc_error;
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            4, @"indirect dispatch called without compute pipeline state")];
        return;
    }
    constexpr NSUInteger length = sizeof(MTLDispatchThreadsIndirectArguments);
    GarnetNativeBuffer *args = [self gmIndirectArgs:indirectBuffer offset:offset length:length];
    if (!args) return;
    [self gmDispatchThreadsFromArguments:args offset:offset];
}

/* `args` holds MTLDispatchThreadsIndirectArguments at `offset`; both are validated. */
- (void)gmDispatchThreadsFromArguments:(GarnetNativeBuffer *)args offset:(NSUInteger)offset {
    using gm::native::mtl::make_native_objc_error;
    if (_ended || !_pipeline || [self gmExpandIndirectThreads:args offset:offset]) return;
    if (GarnetNativeBuffer *staging = [self gmStageArguments:args offset:offset
                                                      length:sizeof(MTLDispatchThreadsIndirectArguments)])
        [self gmDispatchThreadsIndirect:staging];
}

/* Arguments the CPU reads when it submits the next dispatch, copied after the earlier GPU work. */
- (nullable GarnetNativeBuffer *)gmStageArguments:(GarnetNativeBuffer *)args offset:(NSUInteger)offset
                                           length:(NSUInteger)length {
    GarnetNativeBuffer *staging = (GarnetNativeBuffer *)[(id<MTLDevice>)_device
        newBufferWithLength:length options:MTLResourceStorageModeShared];
    if (!staging) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(2, @"indirect argument staging failed")];
        return nil;
    }
    gm::native::mtl::BlitCopyItem copy;
    copy.srcBuf = args;
    copy.dstBuf = staging;
    copy.srcVA = [args gmBaseGpuVA] + offset;
    copy.dstVA = [staging gmBaseGpuVA];
    copy.size = length;
    copy.sparse = [args gmSparse] != nullptr;
    [_cmdBuf gmAppendBlitCopy:std::move(copy)];
    [_cmdBuf gmAppendExternalBatch:^NSError * { return nil; }];
    return staging;
}

/* `arguments` holds MTLDispatchThreadsIndirectArguments by the time the dispatch is
 * submitted; sizes are filled in there. */
- (void)gmDispatchThreadsIndirect:(GarnetNativeBuffer *)arguments {
    if (_ended || !_pipeline) return;
    gm::native::mtl::ComputeDispatchItem item;
    item.useDispatchThreads = true;
    item.indirectThreads = arguments;
    item.threadLimit = static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup);
    item.retainedBuffers.push_back(arguments);
    [self gmSnapshotAndAppendItem:item];
}

/* Arguments the GPU fetches: same device, dword aligned and fully inside the buffer. */
- (nullable GarnetNativeBuffer *)gmIndirectArgs:(id)buffer offset:(NSUInteger)offset length:(NSUInteger)length {
    GarnetNativeBuffer *args = [buffer isKindOfClass:GarnetNativeBuffer.class]
                                   ? static_cast<GarnetNativeBuffer *>(buffer) : nil;
    if (!args || args.device != _device || (offset & 3u) || offset > args.length ||
        length > args.length - offset) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid indirect argument buffer or offset")];
        return nil;
    }
    return args;
}

- (void)setStageInRegion:(MTLRegion)region {
    if (_ended) return;
    const NSUInteger words[6] = {region.origin.x, region.origin.y, region.origin.z,
                                 region.size.width, region.size.height, region.size.depth};
    for (int i = 0; i < 6; ++i) _stageInRegion[i] = static_cast<uint32_t>(words[i]);
    _stageInRegionArgs = nil;
}

- (void)setStageInRegionWithIndirectBuffer:(id)buffer indirectBufferOffset:(NSUInteger)offset {
    if (_ended) return;
    GarnetNativeBuffer *args = [self gmIndirectArgs:buffer offset:offset
                                             length:sizeof(MTLStageInRegionIndirectArguments)];
    if (!args) return;
    _stageInRegionArgs = args;
    _stageInRegionOffset = offset;
}

- (void)gmSetAttributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    if (!_ended && index < 31u)
        _attributeStrides[index] = stride >= UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(stride);
}

/* Strides only feed stage_in fetches; the binding itself is the ordinary one. */
- (void)setBuffer:(id)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride
          atIndex:(NSUInteger)index {
    [self gmSetAttributeStride:stride atIndex:index];
    [self setBuffer:buffer offset:offset atIndex:index];
}

- (void)setBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    [self gmSetAttributeStride:stride atIndex:index];
    [self setBufferOffset:offset atIndex:index];
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length attributeStride:(NSUInteger)stride
         atIndex:(NSUInteger)index {
    [self gmSetAttributeStride:stride atIndex:index];
    [self setBytes:bytes length:length atIndex:index];
}

- (void)setBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets
         withRange:(NSRange)range {
    if (_ended) return;
    if (((!buffers || !offsets) && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::mtl::kMaxBufferBindings)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute buffer range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setBuffers:(const id __unsafe_unretained *)buffers offsets:(const NSUInteger *)offsets
  attributeStrides:(const NSUInteger *)strides withRange:(NSRange)range {
    for (NSUInteger i = 0; strides && i < range.length && range.location < 31u && i < 31u; ++i)
        [self gmSetAttributeStride:strides[i] atIndex:range.location + i];
    [self setBuffers:buffers offsets:offsets withRange:range];
}

- (void)setSamplerState:(id)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax
                atIndex:(NSUInteger)index {
    [self setSamplerState:gm_sampler_with_lod(sampler, lodMin, lodMax, nullptr) atIndex:index];
}

- (void)setSamplerStates:(const id __unsafe_unretained *)samplers lodMinClamps:(const float *)mins
            lodMaxClamps:(const float *)maxs withRange:(NSRange)range {
    if (_ended) return;
    if (((!samplers || !mins || !maxs) && range.length) ||
        !gm::native::mtl::binding_range(range.location, range.length, gm::native::kNativeComputeSampDescLimit)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid compute sampler range")];
        return;
    }
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setSamplerState:samplers[i] lodMinClamp:mins[i] lodMaxClamp:maxs[i] atIndex:range.location + i];
}

- (void)memoryBarrierWithResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (_ended) return;
    if (count && !resources) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"barrier resources are NULL")];
        return;
    }
    if (count) [_cmdBuf gmAppendBarrier];
}

- (void)useHeap:(id)heap {
    if (_ended || !heap) return;
    if (![heap isKindOfClass:GarnetNativeHeap.class] || [(GarnetNativeHeap *)heap device] != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"useHeap requires a heap of this device")];
        return;
    }
    [_cmdBuf gmRetainInFlight:heap];
    [_cmdBuf gmRetainInFlight:[static_cast<GarnetNativeHeap *>(heap) gmBeginUse]];
}

- (void)useHeaps:(const id __unsafe_unretained *)heaps count:(NSUInteger)count {
    if (_ended) return;
    if (count && !heaps) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"useHeaps NULL array")];
        return;
    }
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (_ended) return;
    if (!width != !height || width > 1024u || height > 1024u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid imageblock size")];
        return;
    }
    _imageblockSize[0] = static_cast<uint32_t>(width);
    _imageblockSize[1] = static_cast<uint32_t>(height);
}
/* Debug labels have no GPU effect. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (MTLDispatchType)dispatchType { return _dispatchType; }
- (void)gmSetDispatchType:(MTLDispatchType)type { _dispatchType = type; }

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) return;
    uint32_t total = 0u;
    if (!gm_native_validate_tgmem_set_counted(_tgMemLengths, GM_NATIVE_STAGE_TABLE_MAX_BUFFERS, index, length,
                                             static_cast<uint64_t>(_pipeline.staticThreadgroupMemoryLength), &total)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid threadgroup memory length/index or aggregate exceeds GFX12 LDS limit")];
        return;
    }
    _tgMemLengths[index] = static_cast<uint32_t>(gm_native_align_tgmem_len(length));
    _dynamicTgBytes = total;
}

- (void)useResource:(nullable id)resource usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (usage == 0u || (usage & ~(MTLResourceUsageRead | MTLResourceUsageWrite)) != 0u) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid useResource usage")];
        return;
    }
    if (!resource) return;
    bool ok = false;
    if ([resource isKindOfClass:[GarnetNativeBuffer class]]) {
        ok = [(GarnetNativeBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeTexture class]]) {
        ok = [(GarnetNativeTexture *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]) {
        ok = [(GarnetNativeIndirectCommandBuffer *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        ok = [(GarnetNativeAccelerationStructure *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeVisibleFunctionTable class]]) {
        ok = [(GarnetNativeVisibleFunctionTable *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeIntersectionFunctionTable class]]) {
        ok = [(GarnetNativeIntersectionFunctionTable *)resource device] == _device;
    } else if ([resource isKindOfClass:[GarnetNativeTensor class]]) {
        ok = [(GarnetNativeTensor *)resource gmBacking].device == _device;
    }
    if (!ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResource requires a compatible device resource")];
        return;
    }
    if ([resource isKindOfClass:GarnetNativeTexture.class] && [(GarnetNativeTexture *)resource gmHasIoSurface]) {
        auto *tex = (GarnetNativeTexture *)resource;
        const bool write = (usage & MTLResourceUsageWrite) != 0u;
        auto it = std::find_if(_usedSurfaces.begin(), _usedSurfaces.end(),
                               [tex](const auto &u) { return u.first == tex; });
        if (it == _usedSurfaces.end()) _usedSurfaces.emplace_back(tex, write);
        else it->second = it->second || write;
        if (write) [_cmdBuf gmMarkIoSurfaceWrite];
    }
    [_cmdBuf gmRetainInFlight:resource];
}

- (void)useResources:(const id __unsafe_unretained *)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    if (_ended) return;
    if (count > 0u && !resources) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"useResources NULL array")];
        return;
    }
    for (NSUInteger i = 0u; i < count; ++i) {
        [self useResource:resources[i] usage:usage];
    }
}

- (void)gmExecuteComputeIcb:(id)icbObj
             indirectBuffer:(nullable id)indirectBuffer
             indirectOffset:(NSUInteger)offset
                      range:(NSRange)range
                 isIndirect:(BOOL)isIndirect {
    using namespace gm::native;
    using namespace gm::native::mtl;
    if (_ended) return;
    if (!icbObj || ![icbObj isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"executeCommandsInBuffer requires a valid GarnetNativeIndirectCommandBuffer")];
        return;
    }
    GarnetNativeIndirectCommandBuffer *icb =
        static_cast<GarnetNativeIndirectCommandBuffer *>(icbObj);
    if (icb.device != _device) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"compute ICB belongs to a different device")];
        return;
    }
    const uint32_t ctypes = [icb gmCommandTypes];
    if ((ctypes & NATIVE_ICB_CMD_MASK_COMPUTE) == 0u ||
        (ctypes & NATIVE_ICB_CMD_MASK_RENDER) != 0u) {
        [_cmdBuf gmRecordEncodeError:make_native_objc_error(
            5, @"compute encoder cannot execute a render indirect command buffer")];
        return;
    }
    if (NSError *de = [icb gmDeferredError]) {
        [_cmdBuf gmRecordEncodeError:de];
        return;
    }
    const uint32_t maxCmds = [icb gmMaxCommandCount];
    uint32_t directLoc = 0u;
    uint32_t directLen = 0u;
    uint64_t indRangeVa = 0ull;
    uint32_t flags = 0u;
    if (isIndirect) {
        if (!indirectBuffer ||
            ![indirectBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"executeCommandsInBuffer indirect buffer must be a buffer")];
            return;
        }
        GarnetNativeBuffer *ib = static_cast<GarnetNativeBuffer *>(indirectBuffer);
        if (ib.device != _device || offset > ib.length ||
            sizeof(NativeIcbIndirectRange) > ib.length - offset) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"invalid ICB indirect range buffer offset")];
            return;
        }
        flags |= NATIVE_ICB_FLAG_USE_INDIRECT_RANGE;
        indRangeVa = [ib gmBaseGpuVA] + static_cast<uint64_t>(offset);
        [_cmdBuf gmRetainInFlight:ib];
    } else {
        if (range.location > maxCmds || range.length > maxCmds - range.location) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"compute ICB execution range out of bounds")];
            return;
        }
        directLoc = static_cast<uint32_t>(range.location);
        directLen = static_cast<uint32_t>(range.length);
        if (directLen == 0u) return;
        /* Validate CPU-encoded Shared ICB slots only; Private ICB storage is never read on CPU. */
        if ([icb gmCpuSlotAtIndex:directLoc] != nullptr) {
            auto cpuSlotCore = [_cmdBuf gmCore];
            for (uint32_t i = 0u; i < directLen; ++i) {
                void *sp = [icb gmCpuSlotAtIndex:directLoc + i];
                if (!sp) break;
                const auto &slot = *static_cast<const NativeIcbComputeSlot *>(sp);
                uint32_t slotMaxLds = GM_NATIVE_GFX12_MAX_LDS_BYTES;
                uint32_t slotMaxThreads = 1024u;
                if ((slot.flags & NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                    slot.pso_id < kNativeIcbMaxPsoCount && cpuSlotCore) {
                    std::lock_guard<std::mutex> runLock(cpuSlotCore->runnerMutex);
                    if (cpuSlotCore->icbPsoTableBO.gpu_va != 0ull &&
                        cpuSlotCore->icbPsoTableBO.cpu &&
                        slot.pso_id < cpuSlotCore->icbPsoCount) {
                        const auto *pso = static_cast<const NativeIcbComputePsoMirror *>(
                                              cpuSlotCore->icbPsoTableBO.cpu) +
                                          slot.pso_id;
                        const uint32_t static_blocks = (pso->rsrc2 >> 15u) & 0x1FFu;
                        const uint32_t remaining =
                            static_blocks >= GM_NATIVE_GFX12_MAX_LDS_BLOCKS
                                ? 0u
                                : (GM_NATIVE_GFX12_MAX_LDS_BLOCKS - static_blocks) * 512u;
                        if (const uint32_t own = pso->flags >> kNativeIcbPsoMaxThreadsShift)
                            slotMaxThreads = own;
                        slotMaxLds = std::min<uint32_t>(slotMaxLds, pso->max_lds_bytes);
                        slotMaxLds = std::min<uint32_t>(slotMaxLds, remaining);
                    }
                }
                uint32_t reason = 0u;
                const auto vst = native_icb_validate_cpu_compute_slot(
                    slot, [icb gmMaxKernelBufferBindCount], slotMaxLds, &reason, slotMaxThreads);
                if (vst != NativeIcbStatus::Ok) {
                    NSString *detail = @"invalid compute ICB command slot";
                    if (reason == 1u) detail = @"compute ICB slot references invalid pipeline or command";
                    else if (reason == 2u) detail = @"compute ICB slot has unsupported command kind";
                    else if (reason == 3u || reason == 4u) detail = @"compute ICB threadgroup size invalid";
                    else if (reason == 5u) detail = @"compute ICB threadgroup memory length not 16-byte aligned";
                    else if (reason == 6u) detail = @"compute ICB threadgroup memory exceeds LDS limit";
                    else if (reason == 7u) detail = @"compute ICB buffer binding exceeds descriptor limit";
                    [_cmdBuf gmRecordEncodeError:make_native_objc_error(5, detail)];
                    return;
                }
            }
        }
    }

    uint32_t parentPsoId = 0u;
    if ([icb gmInheritPipelineState]) {
        if (!_pipeline) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"inheritPipelineState requires parent compute pipeline state")];
            return;
        }
        const uint64_t mirrorVA = [_pipeline gmEnsureIcbMirrorGpuVA];
        const uint32_t pid = [_pipeline gmIcbPsoId];
        if (mirrorVA == 0ull || pid == UINT32_MAX) {
            [_cmdBuf gmRecordEncodeError:make_native_objc_error(
                5, @"parent compute pipeline does not support indirect command buffers")];
            return;
        }
        parentPsoId = pid;
        flags |= NATIVE_ICB_FLAG_INHERIT_PIPELINE;
    }
    auto params = std::make_shared<gm::native::objc_detail::ComputeIcbExecParams>();
    params->icb_va = [icb gmGpuAddress];
    params->max_commands = maxCmds;
    params->allowed_mask = ctypes & NATIVE_ICB_CMD_MASK_COMPUTE;
    params->flags = flags;
    params->parent_pso_id = parentPsoId;
    params->direct_location = directLoc;
    params->direct_length = directLen;
    params->indirect_range_va = indRangeVa;
    params->parent_vas.assign(kNativeIcbMaxBufferBindings, 0ull);
    if ([icb gmInheritBuffers]) [self gmInheritIcbBuffers:*params];
    if (NSError *error = [self gmSnapshotIcbTables:*params
                                  inheritedPipeline:[icb gmInheritPipelineState]]) {
        [_cmdBuf gmRecordEncodeError:error];
        return;
    }
    [_cmdBuf gmRetainInFlight:icb];
    [self gmAppendIcbWork:params];
}

- (void)gmInheritIcbBuffers:(gm::native::objc_detail::ComputeIcbExecParams &)params {
    params.flags |= gm::native::NATIVE_ICB_FLAG_INHERIT_BUFFERS;
    for (uint32_t i = 0u; i < gm::native::kNativeIcbMaxBufferBindings && i < _maxBoundSlotPlusOne; ++i) {
        params.parent_vas[i] = _slots[i].tensorVA ? _slots[i].tensorVA : _slots[i].effectiveVA;
        if (_slots[i].buffer) [_cmdBuf gmRetainInFlight:_slots[i].buffer];
    }
}

- (void)gmAppendIcbWork:(std::shared_ptr<gm::native::objc_detail::ComputeIcbExecParams>)params {
    auto coreCopy = [_cmdBuf gmCore];
    [_cmdBuf gmAppendComputeWorkBatch:^NSError * _Nullable(gm::native::mtl::RenderPassSubmitOut &out) {
        uint64_t seq = 0ull;
        NSError *err = gm::native::objc_detail::gmRunComputeIcbBlock(*coreCopy, *params, seq);
        out.ticket.engine = gm::native::PendingGpuEngine::Compute;
        out.ticket.seqno = seq;
        return err;
    } surfaces:params->surfaces];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer withRange:(NSRange)range {
    [self gmExecuteComputeIcb:indirectCommandBuffer
               indirectBuffer:nil
               indirectOffset:0u
                        range:range
                   isIndirect:NO];
}

- (void)executeCommandsInBuffer:(id)indirectCommandBuffer
                 indirectBuffer:(id)indirectBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    [self gmExecuteComputeIcb:indirectCommandBuffer
               indirectBuffer:indirectBuffer
               indirectOffset:indirectBufferOffset
                        range:NSMakeRange(0u, 0u)
                   isIndirect:YES];
}

- (void)updateFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    [_cmdBuf gmAppendSignalFence:gf generation:gen];
}

- (void)waitForFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) {
        return;
    }
    if (!sampleBuffer || ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"sampleCountersInBuffer requires a valid GarnetNativeCounterSampleBuffer")];
        return;
    }
    GarnetNativeCounterSampleBuffer *csb =
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    uint64_t dstVA = 0ull;
    NSError *err = nil;
    if (![csb gmValidateSampleIndex:sampleIndex outGpuVA:dstVA error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            5, @"sampleCountersInBuffer sampleIndex out of bounds")];
        return;
    }
    [_cmdBuf gmAppendSampleTimestamp:csb
                         sampleIndex:sampleIndex
                            dstGpuVA:dstVA
                               invL2:barrier];
}

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    auto endSamples = std::move(_endSampleTimestamps);
    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    [_cmdBuf gmEndActiveEncoder:self];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeBlitCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeBlitCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
    BOOL _ended;
    MTLDispatchType _dispatchType; /* unused on blit encoders; blit commands always order sequentially (only compute applies MTLDispatchTypeConcurrent) */
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _cmdBuf = cmdBuf;
    _device = device;
    _ended = NO;
    return self;
}

- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples {
    _endSampleTimestamps = std::move(endSamples);
}

- (GarnetNativeCommandBuffer *)gmLiveCommandBuffer { return _ended ? nil : _cmdBuf; }

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id)destinationBuffer
     destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    if (_ended) {
        return;
    }
    if (![sourceBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        ![destinationBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"copyFromBuffer requires valid GarnetNativeBuffer operands")];
        return;
    }
    auto *src = static_cast<GarnetNativeBuffer *>(sourceBuffer);
    auto *dst = static_cast<GarnetNativeBuffer *>(destinationBuffer);
    const BOOL srcNonShared =
        (src.storageMode == MTLStorageModePrivate || src.storageMode == MTLStorageModeManaged);
    if (srcNonShared && dst != src && size > 0) {
        (void)[dst gmTryMigrateSharedForReadbackFromNonShared:YES
                                                    dstOffset:static_cast<uint64_t>(destinationOffset)
                                                     copySize:static_cast<uint64_t>(size)];
    }
    gm::native::mtl::BufferCopyValidation v;
    std::string err;
    const auto st = gm::native::mtl::validate_buf_copy(
        [src gmBaseGpuVA], static_cast<uint64_t>(src.length), static_cast<uint64_t>(sourceOffset),
        [dst gmBaseGpuVA], static_cast<uint64_t>(dst.length), static_cast<uint64_t>(destinationOffset),
        static_cast<uint64_t>(size), v, err, [dst gmIsReadOnly]);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) {
        return;
    }
    gm::native::mtl::BlitCopyItem item;
    item.srcBuf = src;
    item.dstBuf = dst;
    item.srcVA = v.src_va;
    item.dstVA = v.dst_va;
    item.size = v.size;
    item.sparse = [src gmSparse] || [dst gmSparse];
    [_cmdBuf gmAppendBlitCopy:std::move(item)];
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
    [self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow
        sourceBytesPerImage:sourceBytesPerImage sourceSize:sourceSize toTexture:destinationTexture
        destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin
        options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id)sourceBuffer
          sourceOffset:(NSUInteger)sourceOffset
     sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
   sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
            sourceSize:(MTLSize)sourceSize
             toTexture:(id)destinationTexture
      destinationSlice:(NSUInteger)destinationSlice
      destinationLevel:(NSUInteger)destinationLevel
     destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options {
    if (_ended) return;
    if (options || gm::native::mtl::has_depth_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_depth_stencil_buffer_copy(
            _cmdBuf, true, sourceBuffer, sourceOffset, sourceBytesPerRow, sourceBytesPerImage,
            destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize, options);
        return;
    }
    gm::native::mtl::record_blit_buf_to_tex(
        _cmdBuf, sourceBuffer, sourceOffset, sourceBytesPerRow, sourceBytesPerImage,
        sourceSize, destinationTexture, destinationSlice, destinationLevel, destinationOrigin);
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
    [self copyFromTexture:sourceTexture sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin
        sourceSize:sourceSize toBuffer:destinationBuffer destinationOffset:destinationOffset
        destinationBytesPerRow:destinationBytesPerRow destinationBytesPerImage:destinationBytesPerImage
        options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
               toBuffer:(id)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset
 destinationBytesPerRow:(NSUInteger)destinationBytesPerRow
destinationBytesPerImage:(NSUInteger)destinationBytesPerImage
                options:(MTLBlitOption)options {
    if (_ended) return;
    if (options || gm::native::mtl::has_depth_stencil_aspect(sourceTexture)) {
        gm::native::mtl::record_depth_stencil_buffer_copy(
            _cmdBuf, false, destinationBuffer, destinationOffset, destinationBytesPerRow, destinationBytesPerImage,
            sourceTexture, sourceSlice, sourceLevel, sourceOrigin, sourceSize, options);
        return;
    }
    gm::native::mtl::record_blit_tex_to_buf(
        _cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
        sourceSize, destinationBuffer, destinationOffset, destinationBytesPerRow,
        destinationBytesPerImage);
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
    if (_ended) return;
    if (gm::native::mtl::has_depth_stencil_aspect(sourceTexture) ||
        gm::native::mtl::has_depth_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_depth_stencil_texture_copy(_cmdBuf, sourceTexture, sourceSlice, sourceLevel,
            sourceOrigin, destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize,
            MTLBlitOptionNone);
        return;
    }
    gm::native::mtl::record_blit_tex_to_tex(
        _cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
        sourceSize, destinationTexture, destinationSlice, destinationLevel, destinationOrigin);
}

- (void)fillBuffer:(id)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended) {
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"fillBuffer requires valid GarnetNativeBuffer operand")];
        return;
    }
    auto *dst = static_cast<GarnetNativeBuffer *>(buffer);
    gm::native::mtl::BufferFillValidation v;
    std::string err;
    const auto st = gm::native::mtl::validate_buf_fill(
        [dst gmBaseGpuVA],
        static_cast<uint64_t>(dst.length),
        static_cast<uint64_t>(range.location),
        static_cast<uint64_t>(range.length),
        v, err, [dst gmIsReadOnly]);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::objc_detail::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (v.is_noop) {
        return;
    }
    gm::native::mtl::BlitFillItem item;
    item.dstBuf = dst;
    item.dstVA = v.dst_va;
    item.size = v.size;
    item.value = value;
    item.sparse = [dst gmSparse] != nullptr;
    [_cmdBuf gmAppendBlitFill:std::move(item)];
}

- (void)updateFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"updateFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmReserveNextGeneration];
    [_cmdBuf gmAppendSignalFence:gf generation:gen];
}

- (void)waitForFence:(id)fence {
    if (_ended) return;
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"waitForFence requires a valid GarnetNativeFence")];
        return;
    }
    GarnetNativeFence *gf = static_cast<GarnetNativeFence *>(fence);
    const uint64_t gen = [gf gmPendingGeneration];
    if (gen > 0ull) {
        [_cmdBuf gmAppendWaitFence:gf generation:gen];
    }
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (_ended) {
        return;
    }
    if (!sampleBuffer || ![sampleBuffer isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"blit sampleCountersInBuffer requires a valid GarnetNativeCounterSampleBuffer")];
        return;
    }
    GarnetNativeCounterSampleBuffer *csb =
        static_cast<GarnetNativeCounterSampleBuffer *>(sampleBuffer);
    uint64_t dstVA = 0ull;
    NSError *err = nil;
    if (![csb gmValidateSampleIndex:sampleIndex outGpuVA:dstVA error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            5, @"blit sampleCountersInBuffer sampleIndex out of bounds")];
        return;
    }
    [_cmdBuf gmAppendSampleTimestamp:csb
                         sampleIndex:sampleIndex
                            dstGpuVA:dstVA
                               invL2:barrier];
}

- (void)synchronizeResource:(id)resource {
    if (_ended) {
        return;
    }
    const bool isBuf = (resource && [resource isKindOfClass:[GarnetNativeBuffer class]]);
    const bool isTex = (resource && [resource isKindOfClass:[GarnetNativeTexture class]]);
    bool sameDev = false;
    gm::native::mtl::MtlStorageMode sm = gm::native::mtl::MtlStorageMode::Shared;
    if (isBuf) {
        GarnetNativeBuffer *b = static_cast<GarnetNativeBuffer *>(resource);
        sameDev = (b.device == _device);
        sm = static_cast<gm::native::mtl::MtlStorageMode>(static_cast<uint64_t>(b.storageMode));
    } else if (isTex) {
        GarnetNativeTexture *t = static_cast<GarnetNativeTexture *>(resource);
        sameDev = (t.device == _device);
        sm = t.gmValidatedDesc.storage_mode;
    }
    bool needsHostSync = false;
    std::string err;
    const auto st = gm::native::mtl::validate_blit_synchronize_resource(
        isBuf || isTex, sameDev, sm, needsHostSync, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    /* A buffer without a second copy is visible to the CPU once the command buffer completes. */
    GarnetNativeBuffer *syncBuf = isBuf ? static_cast<GarnetNativeBuffer *>(resource) : nil;
    GarnetNativeTexture *syncTex = isTex ? static_cast<GarnetNativeTexture *>(resource) : nil;
    if (needsHostSync && [syncBuf gmIsManagedDualCopy]) {
        /* Copied by the GPU in order with the work around it; the CPU sees it once the command buffer completes. */
        gm::native::mtl::BlitCopyItem item;
        item.srcBuf = syncBuf;
        item.dstBuf = syncBuf;
        item.managedCopy = gm::native::mtl::ManagedCopyKind::Readback;
        [_cmdBuf gmAppendBlitCopy:item];
    } else if (needsHostSync && syncTex) {
        if (gm::native::resource_sync::needs_core_animation_flush(
                true, syncTex.gmValidatedDesc.storage_mode == gm::native::mtl::MtlStorageMode::Managed)) {
            [CATransaction flush];
        }
        [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
            NSError *writerError = nil;
            if (![syncTex gmWaitForPendingGpuWrites:&writerError]) return writerError;
            if ([syncTex gmIsRepitchedShadow]) {
                [syncTex gmFlushRepitchToParentBuffer];
            } else {
                id parent = ([syncTex gmRootTexture] ?: syncTex).buffer;
                if (parent && [parent isKindOfClass:[GarnetNativeBuffer class]] &&
                    [static_cast<GarnetNativeBuffer *>(parent) gmIsManagedDualCopy]) {
                    NSError *rbErr = nil;
                    if (![static_cast<GarnetNativeBuffer *>(parent) gmSyncManagedReadbackIfNeeded:&rbErr])
                        return rbErr;
                }
            }
            if ([syncTex gmHasIoSurface]) (void)[syncTex gmSyncToIoSurfaceWithError:nil];
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_mfence();
#else
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
            return nil;
        }];
    }
}

- (void)synchronizeTexture:(id)texture
                     slice:(NSUInteger)slice
                     level:(NSUInteger)level {
    if (_ended) {
        return;
    }
    const bool isTex = (texture && [texture isKindOfClass:[GarnetNativeTexture class]]);
    bool sameDev = false;
    gm::native::mtl::MtlStorageMode sm = gm::native::mtl::MtlStorageMode::Shared;
    uint64_t effSlices = 0ull;
    uint64_t mipLevels = 0ull;
    if (isTex) {
        GarnetNativeTexture *t = static_cast<GarnetNativeTexture *>(texture);
        sameDev = (t.device == _device);
        const auto &d = t.gmValidatedDesc;
        sm = d.storage_mode;
        effSlices = d.effective_slices;
        mipLevels = d.mipmap_levels;
    }
    bool needsHostSync = false;
    std::string err;
    const auto st = gm::native::mtl::validate_blit_synchronize_texture(
        isTex, sameDev, sm, static_cast<uint64_t>(slice), effSlices,
        static_cast<uint64_t>(level), mipLevels, needsHostSync, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    GarnetNativeTexture *syncTex = isTex ? static_cast<GarnetNativeTexture *>(texture) : nil;
    if (needsHostSync && syncTex) {
        if (gm::native::resource_sync::needs_core_animation_flush(
                true, syncTex.gmValidatedDesc.storage_mode == gm::native::mtl::MtlStorageMode::Managed)) {
            [CATransaction flush];
        }
        [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
            NSError *writerError = nil;
            if (![syncTex gmWaitForPendingGpuWrites:&writerError]) return writerError;
            /* synchronizeTexture is a CPU readback operation. For buffer-backed
             * repitched textures, first make the requested level/slice's parent
             * storage current (including Managed VRAM->CPU readback), then flush
             * only as a writeback fallback for non-repitched IOSurface paths. */
            if ([syncTex gmIsRepitchedShadow]) [syncTex gmSyncFromParentBuffer];
            if ([syncTex gmHasIoSurface]) (void)[syncTex gmSyncToIoSurfaceWithError:nil];
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_mfence();
#else
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
            return nil;
        }];
    }
}

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    auto endSamples = std::move(_endSampleTimestamps);
    for (const auto &s : endSamples) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer
                             sampleIndex:s.sampleIndex
                                dstGpuVA:s.dstGpuVA
                                   invL2:NO];
    }
    [_cmdBuf gmEndActiveEncoder:self];
}

@end
