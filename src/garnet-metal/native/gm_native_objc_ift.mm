/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_ift.mm - Pure-native MTLIntersectionFunctionTable backed by
 * a CPU-mapped "GVFT" remap BO (0xFFFFFFFFu = empty/nil/OOB -> AABB miss / tri confirm,
 * 0xFFFFFFFEu = opaque triangle override -> tri confirm / AABB miss).
 * Zero Vulkan / zero SPIR-V.
 */
#import "gm_native_objc_ift.h"
#import "gm_native_objc_vft.h"

#include "gm_native_compute_runner.h"

#include <cstring>
#include <string>

@implementation GarnetNativeIntersectionFunctionTable {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    __weak GarnetDevice *_device;
    NSString *_label;
    uint32_t _functionCount;
    uint32_t _targetCount;
    const void *_ownerToken;
    gm::native::NativeBuffer _bo;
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
                5, @"invalid device core for intersection function table");
        }
        return nil;
    }
    uint64_t allocBytes = 0ull;
    std::string verr;
    if (!gm::native::vft::validate_vft_descriptor(
            static_cast<uint64_t>(functionCount), allocBytes, verr)) {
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

    std::string aerr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized() ||
            !_core->runner->alloc_buffer(allocBytes, true, _bo, aerr) || !_bo.cpu) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"IFT remap BO alloc failed: %s",
                                                  aerr.c_str()]);
            }
            return nil;
        }
    }
    std::memset(_bo.cpu, 0, static_cast<size_t>(_bo.size));
    if (!gm::native::vft::init_vft_remap_buffer(
            static_cast<uint8_t *>(_bo.cpu), static_cast<size_t>(_bo.size),
            _functionCount, verr)) {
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

- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) {
    MTLResourceID rid;
    rid._impl = _bo.gpu_va;
    return rid;
}

- (void)setFunction:(nullable id)function atIndex:(NSUInteger)index {
    if (!_bo.cpu || index >= _functionCount) return;
    uint32_t targetId = gm::native::vft::kGmNativeVftEmptySlot;
    if (function != nil) {
        if (![function isKindOfClass:[GarnetNativeFunctionHandle class]]) return;
        auto *h = static_cast<GarnetNativeFunctionHandle *>(function);
        if (!gm::native::vft::validate_vft_handle_ownership([h gmOwnerToken], _ownerToken)) return;
        targetId = [h gmTargetIndex];
    }
    std::string verr;
    if (gm::native::vft::write_ift_remap_slot(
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

- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                   atIndex:(NSUInteger)index {
    (void)signature;
    if (!_bo.cpu || index >= _functionCount) return;
    std::string verr;
    if (gm::native::vft::write_ift_remap_slot(
            static_cast<uint8_t *>(_bo.cpu), static_cast<size_t>(_bo.size),
            _functionCount, static_cast<uint32_t>(index),
            gm::native::vft::kGmNativeIftOpaqueTriSlot, _targetCount, verr)) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
}

- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature
                                                 withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setOpaqueTriangleIntersectionFunctionWithSignature:signature
                                                         atIndex:(range.location + i)];
    }
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset;
    // shortcut: remap-table IFTs do not bind private per-table resource slots yet;
    // follow up with per-table slot backing if a caller binds non-nil buffers.
    if (buffer != nil) {
        NSLog(@"GarnetNativeIntersectionFunctionTable: setBuffer:atIndex:%lu ignored (unsupported on GVFT remap table)",
              static_cast<unsigned long>(index));
    }
}

- (void)setBuffers:(const id _Nullable __unsafe_unretained * _Nullable)buffers
           offsets:(const NSUInteger * _Nullable)offsets
         withRange:(NSRange)range {
    if (!buffers) return;
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:(offsets ? offsets[i] : 0) atIndex:(range.location + i)];
    }
}

- (uint64_t)gmBaseGpuVA { return _bo.gpu_va; }
- (uint64_t)gmByteSize { return _bo.size; }
- (uint32_t)gmFunctionCount { return _functionCount; }
- (const void *)gmOwnerToken { return _ownerToken; }

@end
