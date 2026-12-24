/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_vft.mm - Pure-native MTLFunctionHandle and
 * MTLVisibleFunctionTable backed by a CPU-mapped GVFT remap BO.
 * Zero Vulkan / zero SPIR-V.
 */
#import "gm_native_objc_vft.h"
#import "gm_native_objc_shell.h"

#include "gm_native_compute_runner.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

@implementation GarnetNativeFunctionHandle {
    __weak GarnetDevice *_device;
    NSString *_name;
    MTLFunctionType _functionType;
    uint32_t _targetIndex;
    const void *_ownerToken;
}

- (instancetype)initWithDevice:(GarnetDevice *)device
                          name:(NSString *)name
                  functionType:(MTLFunctionType)functionType
                   targetIndex:(uint32_t)targetIndex
                    ownerToken:(const void *)ownerToken {
    self = [super init];
    if (!self) return nil;
    _device = device;
    _name = [name copy] ?: @"";
    _functionType = functionType;
    _targetIndex = targetIndex;
    _ownerToken = ownerToken;
    return self;
}

- (GarnetDevice *)device { return _device; }
- (NSString *)name { return _name; }
- (MTLFunctionType)functionType { return _functionType; }
- (uint32_t)gmTargetIndex { return _targetIndex; }
- (const void *)gmOwnerToken { return _ownerToken; }

@end

@implementation GarnetDevice (FunctionHandles)
/* Not tied to a pipeline: a table resolves the handle among the functions its pipeline links. */
- (nullable id)functionHandleWithFunction:(id)function {
    if (![function isKindOfClass:GarnetNativeFunction.class]) return nil;
    auto *fn = static_cast<GarnetNativeFunction *>(function);
    NSString *entry = [fn gmEntryName];
    if (fn.device != self || fn.functionType != MTLFunctionTypeVisible || !entry.length) return nil;
    return [[GarnetNativeFunctionHandle alloc] initWithDevice:self
                                                         name:entry
                                                 functionType:MTLFunctionTypeVisible
                                                  targetIndex:0u
                                                   ownerToken:(__bridge const void *)self];
}
@end

@implementation GarnetNativeVisibleFunctionTable {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    __weak GarnetDevice *_device;
    NSString *_label;
    uint32_t _functionCount;
    uint32_t _targetCount;
    std::vector<std::string> _targetNames;
    const void *_ownerToken;
    gm::native::NativeBuffer _bo;
    std::mutex _bufMu;
    NSMutableArray<id> *_boundBuffers;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                        functionCount:(NSUInteger)functionCount
                          targetCount:(uint32_t)targetCount
                           ownerToken:(const void *)ownerToken
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) return nil;
    if (!core || !device) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"invalid device core for visible function table");
        }
        return nil;
    }

    gm::native::vft::GvftLayout layout{};
    std::string verr;
    if (!gm::native::vft::plan_gvft_layout(
            static_cast<uint64_t>(functionCount),
            gm::native::vft::kGmNativeVftMaxBufferSlots, layout, verr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()]);
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _functionCount = static_cast<uint32_t>(functionCount);
    _targetCount = targetCount;
    _ownerToken = ownerToken;
    _bo = {};
    _boundBuffers = [NSMutableArray arrayWithCapacity:gm::native::vft::kGmNativeVftMaxBufferSlots];
    for (uint32_t i = 0u; i < gm::native::vft::kGmNativeVftMaxBufferSlots; ++i) {
        [_boundBuffers addObject:[NSNull null]];
    }

    std::string aerr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized() ||
            !_core->runner->alloc_buffer(layout.alloc_bytes, true, _bo, aerr) || !_bo.cpu) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"VFT remap BO alloc failed: %s",
                                                  aerr.c_str()]);
            }
            return nil;
        }
    }

    std::memset(_bo.cpu, 0, static_cast<size_t>(_bo.size));
    if (!gm::native::vft::init_gvft_remap_buffer_v2(
            static_cast<uint8_t *>(_bo.cpu), static_cast<size_t>(_bo.size),
            layout, verr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithUTF8String:verr.c_str()]);
        }
        return nil;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return self;
}

- (void)dealloc {
    if (_bo.gpu_va != 0ull && _core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            _core->runner->free_buffer(_bo);
        }
    }
}

- (GarnetDevice *)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (void)gmSetTargetNames:(const std::vector<std::string> &)names { _targetNames = names; }

- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) {
    MTLResourceID rid;
    rid._impl = _bo.gpu_va;
    return rid;
}

- (void)setFunction:(nullable id)function atIndex:(NSUInteger)index {
    if (!_bo.cpu || index >= _functionCount) {
        return;
    }
    uint32_t targetId = gm::native::vft::kGmNativeVftEmptySlot;
    if (function != nil) {
        if (![function isKindOfClass:[GarnetNativeFunctionHandle class]]) {
            return;
        }
        auto *h = static_cast<GarnetNativeFunctionHandle *>(function);
        if (h.device && [h gmOwnerToken] == (__bridge const void *)h.device) {
            /* A device handle works in any table whose pipeline links the function. */
            const auto it = std::find(_targetNames.begin(), _targetNames.end(), std::string(h.name.UTF8String));
            if (h.device != _device || it == _targetNames.end()) return;
            targetId = static_cast<uint32_t>(it - _targetNames.begin());
        } else {
            if (!gm::native::vft::validate_vft_handle_ownership([h gmOwnerToken], _ownerToken)) return;
            targetId = [h gmTargetIndex];
        }
    }
    std::string verr;
    if (gm::native::vft::write_vft_remap_slot(
            static_cast<uint8_t *>(_bo.cpu), static_cast<size_t>(_bo.size),
            _functionCount, static_cast<uint32_t>(index),
            targetId, _targetCount, verr)) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
}

- (void)setFunctions:(const id _Nullable __unsafe_unretained * _Nullable)functions
           withRange:(NSRange)range {
    if (!functions) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFunction:functions[i] atIndex:(range.location + i)];
    }
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (!_bo.cpu || index >= gm::native::vft::kGmNativeVftMaxBufferSlots) {
        return;
    }
    uint64_t bufVA = 0ull;
    uint64_t bufLen = 0ull;
    id retainObj = [NSNull null];
    if (buffer != nil) {
        if (![buffer isKindOfClass:[GarnetNativeBuffer class]] ||
            [(GarnetNativeBuffer *)buffer device] != _device) {
            return;
        }
        auto *nb = static_cast<GarnetNativeBuffer *>(buffer);
        [nb gmPinManagedBda:gm::native::BdaPinSite::FunctionTable];
        bufVA = [nb gmBaseGpuVA];
        if (bufVA == 0ull) {
            return;
        }
        bufLen = static_cast<uint64_t>(nb.length);
        retainObj = nb;
    }
    uint64_t effVA = 0ull;
    std::string verr;
    if (!gm::native::vft::validate_gvft_buffer_bind(
            bufVA, bufLen, static_cast<uint64_t>(offset),
            static_cast<uint32_t>(index), gm::native::vft::kGmNativeVftMaxBufferSlots,
            effVA, verr)) {
        return;
    }
    std::lock_guard<std::mutex> lock(_bufMu);
    if (!gm::native::vft::write_gvft_buffer_slot(
            static_cast<uint8_t *>(_bo.cpu), static_cast<size_t>(_bo.size),
            static_cast<uint32_t>(index), effVA, verr)) {
        return;
    }
    _boundBuffers[index] = retainObj;
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

- (void)setBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
           offsets:(const NSUInteger * _Nullable)offsets
         withRange:(NSRange)range {
    if (!buffers || range.location >= gm::native::vft::kGmNativeVftMaxBufferSlots) return;
    const NSUInteger count = std::min<NSUInteger>(
        range.length, gm::native::vft::kGmNativeVftMaxBufferSlots - range.location);
    for (NSUInteger i = 0; i < count; ++i) {
        [self setBuffer:buffers[i] offset:(offsets ? offsets[i] : 0) atIndex:(range.location + i)];
    }
}

- (uint64_t)gmBaseGpuVA { return _bo.gpu_va; }
- (NSUInteger)allocatedSize { return static_cast<NSUInteger>(_bo.size); }
- (uint64_t)gmByteSize { return _bo.size; }
- (uint32_t)gmFunctionCount { return _functionCount; }
- (const void *)gmOwnerToken { return _ownerToken; }

@end
