/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_heap.mm - Hidden-visibility Objective-C++ MTLHeap implementation.
 */
#import "gm_native_objc_heap.h"
#import "gm_native_objc_rt.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_texture.h"

#include "gm_native_mtl_gfx_state.h"

#import <objc/message.h>

#include <algorithm>
#include <mutex>
#include <string>

namespace {

static NSInteger heap_status_code(gm::native::mtl::MtlStatus st) {
    switch (st) {
    case gm::native::mtl::MtlStatus::Unsupported:
        return 1;
    case gm::native::mtl::MtlStatus::InvalidArgument:
    case gm::native::mtl::MtlStatus::OutOfBounds:
    case gm::native::mtl::MtlStatus::Overlap:
        return 5;
    default:
        return 4;
    }
}

static uint64_t storage_mode_from_options(MTLResourceOptions opts, MTLStorageMode fallback) {
    const uint64_t sm = (static_cast<uint64_t>(opts) & 0xF0ull) >> 4;
    if (opts == 0) {
        return static_cast<uint64_t>(fallback);
    }
    return sm;
}

static uint64_t align_up_u64(uint64_t v, uint64_t align) {
    if (align <= 1ull) return v;
    const uint64_t mask = align - 1ull;
    if (v > UINT64_MAX - mask) return v;
    return (v + mask) & ~mask;
}

} // namespace

MTLSize gm_sparse_tile_size(MTLTextureType textureType, MTLPixelFormat pixelFormat,
                            NSUInteger sampleCount, NSInteger sparsePageSize) {
    if (textureType > UINT32_MAX || pixelFormat > UINT32_MAX || sampleCount > UINT32_MAX)
        return MTLSizeMake(0, 0, 0);
    gm::native::SparseTextureDesc sp;
    sp.texture_type = static_cast<gm::native::TextureType>(static_cast<uint32_t>(textureType));
    sp.pixel_format = static_cast<gm::native::PixelFormat>(static_cast<uint32_t>(pixelFormat));
    if (sparsePageSize == 0 ||
        sparsePageSize == static_cast<NSInteger>(gm::native::SparsePageSize::Size64KiB)) {
        sp.page_size = gm::native::SparsePageSize::Size64KiB;
    } else if (sparsePageSize == static_cast<NSInteger>(gm::native::SparsePageSize::Size16KiB)) {
        sp.page_size = gm::native::SparsePageSize::Size16KiB;
    } else {
        return MTLSizeMake(0, 0, 0);
    }
    sp.array_length =
        (textureType == MTLTextureTypeCube || textureType == MTLTextureTypeCubeArray) ? 6u : 1u;
    sp.sample_count = static_cast<uint32_t>(sampleCount ? sampleCount : 1u);

    gm::native::SparseTextureLayout layout;
    if (gm::native::compute_sparse_texture_layout(sp, layout, nullptr) !=
            gm::native::SparsePrtStatus::Ok ||
        !layout.valid) {
        return MTLSizeMake(0, 0, 0);
    }
    return MTLSizeMake(layout.tile_width_px, layout.tile_height_px, layout.tile_depth_px);
}

@implementation GarnetNativeHeap {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    gm::native::mtl::MtlHeapAllocator _alloc;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLResourceOptions _resourceOptions;
    MTLHeapType _type;
    NSUInteger _logicalSize;
    std::mutex _sparseMutex;
    uint32_t _sparsePageSizeBytes;
    uint32_t _sparseTotalPages;
    uint32_t _sparseAllocatedPages;
    NSHashTable *_liveChildren;
    std::mutex _childrenMutex;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLHeapDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newHeapWithDescriptor requires a valid MTLHeapDescriptor");
        }
        return nil;
    }

    MTLHeapDescriptor *hd = static_cast<MTLHeapDescriptor *>(descriptor);
    gm::native::mtl::HeapDescInput in;
    in.size = static_cast<uint64_t>(hd.size);
    in.storage_mode = static_cast<uint64_t>(hd.storageMode);
    in.cpu_cache_mode = static_cast<uint64_t>(hd.cpuCacheMode);
    in.hazard_tracking_mode = static_cast<uint64_t>(hd.hazardTrackingMode);
    in.resource_options = static_cast<uint64_t>(hd.resourceOptions);
    in.type = static_cast<uint64_t>(hd.type);
    SEL spSel = sel_registerName("sparsePageSize");
    if ([hd respondsToSelector:spSel]) {
        in.sparse_page_size = static_cast<uint64_t>(
            ((NSInteger (*)(id, SEL))objc_msgSend)(hd, spSel));
    }
    in.max_device_bytes = core->maxWorkingSetBytes;

    gm::native::mtl::ValidatedHeapDesc vhd;
    std::string err;
    const auto vst = gm::native::mtl::validate_heap_desc(in, vhd, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                heap_status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    const bool isPrivate = (vhd.storage_mode == gm::native::mtl::MtlStorageMode::Private);
    const bool isSharedDefault =
        (vhd.storage_mode == gm::native::mtl::MtlStorageMode::Shared &&
         vhd.cpu_cache_mode == gm::native::mtl::MtlCpuCacheMode::DefaultCache);
    const bool preferVram =
        isPrivate || (!isSharedDefault && core->barInfo.bar_class == gm::native::BarClass::FullBar);
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        static constexpr uint64_t kHeapBackingAlign = 65536ull; /* GFX12 SW_64KB_2D placement alignment */
        const bool ok = isPrivate
                            ? core->runner->alloc_private_buffer_aligned(vhd.aligned_size, kHeapBackingAlign, _bo, err)
                            : core->runner->alloc_buffer_aligned(vhd.aligned_size, preferVram, kHeapBackingAlign, _bo, err);
        if (!ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"MTLHeap backing BO alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
        core->runner->count_client_resource(_bo);
    }

    const auto ist = _alloc.init(_bo.size, _bo.gpu_va, vhd.storage_mode, vhd.cpu_cache_mode, vhd.type, err);
    if (ist != gm::native::mtl::MtlStatus::Ok) {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (core->runner) {
            core->runner->free_buffer(_bo);
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                heap_status_code(ist), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _storageMode = static_cast<MTLStorageMode>(vhd.storage_mode);
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(vhd.cpu_cache_mode);
    _hazardTrackingMode = static_cast<MTLHazardTrackingMode>(vhd.hazard_tracking_mode);
    _resourceOptions = hd.resourceOptions;
    _type = static_cast<MTLHeapType>(vhd.type);
    _logicalSize = hd.size;
    _sparsePageSizeBytes = vhd.sparse_page_size_bytes;
    _sparseTotalPages = (_sparsePageSizeBytes > 0u)
                            ? static_cast<uint32_t>(_bo.size / _sparsePageSizeBytes)
                            : 0u;
    _sparseAllocatedPages = 0u;
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
}

- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }
- (MTLHeapType)type { return _type; }
- (NSUInteger)size { return _logicalSize; }
- (NSUInteger)usedSize {
    if (_type == static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        std::lock_guard<std::mutex> lock(_sparseMutex);
        return static_cast<NSUInteger>(_sparseAllocatedPages) * _sparsePageSizeBytes;
    }
    return static_cast<NSUInteger>(_alloc.used_size());
}
- (NSUInteger)currentAllocatedSize { return self.size; }

- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    if (_type == static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        std::lock_guard<std::mutex> lock(_sparseMutex);
        return static_cast<NSUInteger>(_sparseTotalPages - _sparseAllocatedPages) * _sparsePageSizeBytes;
    }
    return static_cast<NSUInteger>(_alloc.max_available_size_with_alignment(static_cast<uint64_t>(alignment)));
}

- (NSUInteger)gmSparsePageSizeBytes { return _sparsePageSizeBytes; }

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount {
    const NSInteger pageEnum = (_sparsePageSizeBytes == gm::native::kSparsePageSize16KiB)
                                   ? static_cast<NSInteger>(gm::native::SparsePageSize::Size16KiB)
                                   : static_cast<NSInteger>(gm::native::SparsePageSize::Size64KiB);
    return [self sparseTileSizeWithTextureType:textureType
                                   pixelFormat:pixelFormat
                                   sampleCount:sampleCount
                                sparsePageSize:pageEnum];
}

- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType
                             pixelFormat:(MTLPixelFormat)pixelFormat
                             sampleCount:(NSUInteger)sampleCount
                          sparsePageSize:(NSInteger)sparsePageSize {
    return gm_sparse_tile_size(textureType, pixelFormat, sampleCount, sparsePageSize);
}

- (nullable id)gmNewSparseTextureWithDescriptor:(id)descriptor
                                          error:(NSError * _Nullable * _Nullable)error {
    if (_type != static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"gmNewSparseTextureWithDescriptor requires MTLHeapTypeSparse");
        }
        return nil;
    }
    if (!descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newTextureWithDescriptor requires a valid MTLTextureDescriptor");
        }
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    std::string err;
    if (_alloc.validate_child_storage_mode(static_cast<uint64_t>(td.storageMode), err) !=
        gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    gm::native::SparseTextureDesc sp;
    sp.texture_type = static_cast<gm::native::TextureType>(static_cast<uint32_t>(td.textureType));
    sp.pixel_format = static_cast<gm::native::PixelFormat>(static_cast<uint32_t>(td.pixelFormat));
    sp.page_size = (_sparsePageSizeBytes == gm::native::kSparsePageSize16KiB)
                       ? gm::native::SparsePageSize::Size16KiB
                       : gm::native::SparsePageSize::Size64KiB;
    sp.width = static_cast<uint32_t>(td.width);
    sp.height = static_cast<uint32_t>(td.height);
    sp.depth = static_cast<uint32_t>(td.depth);
    sp.mipmap_levels = static_cast<uint32_t>(td.mipmapLevelCount);
    sp.array_length = static_cast<uint32_t>(td.arrayLength);
    sp.sample_count = static_cast<uint32_t>(td.sampleCount);

    gm::native::SparseTextureLayout layout;
    const auto lst = gm::native::compute_sparse_texture_layout(sp, layout, &err);
    if (lst != gm::native::SparsePrtStatus::Ok || !layout.valid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"sparse texture layout rejected (%s): %s",
                                              gm::native::sparse_prt_status_name(lst),
                                              err.c_str()]);
        }
        return nil;
    }

    /* shortcut: NativeComputeRunner lacks va_range_alloc + AMDGPU_VM_PAGE_PRT reservation ioctl;
     * fail closed instead of faking a contiguous BO as a sparse PRT texture. */
    if (error) {
        *error = gm::native::mtl::make_native_objc_error(
            1, [NSString stringWithFormat:
                @"UNSUPPORTED: sparse texture VA reservation (vbytes=%llu, tiles=%llu, first_tail_mip=%u) requires NativeComputeRunner AMDGPU_VM_PAGE_PRT ioctl wiring",
                static_cast<unsigned long long>(layout.total_virtual_bytes),
                static_cast<unsigned long long>(layout.total_addressable_tiles),
                layout.first_mip_in_tail]);
    }
    return nil;
}

- (BOOL)gmUpdateSparseTextureMappings:(gm::native::NativeSparsePageTableManager &)pageTable
                             requests:(const gm::native::SparseTileUpdateRequest *)requests
                                count:(size_t)count
                              outPlan:(nullable gm::native::SparseBatchPlanResult *)outPlan
                                error:(NSError * _Nullable * _Nullable)error {
    if (_type != static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"updateTextureMappings requires MTLHeapTypeSparse");
        }
        return NO;
    }
    if (!pageTable.is_initialized() || pageTable.heap_bo_handle() != _bo.kms_handle) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"sparse page table is uninitialized or bound to a different heap BO");
        }
        return NO;
    }
    if (count > 0u && !requests) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"sparse tile update requests pointer is null");
        }
        return NO;
    }

    /* Plan on a shadow copy so live tracker state never diverges when the VM ioctl is unavailable. */
    gm::native::NativeSparsePageTableManager shadow = pageTable;
    gm::native::SparseBatchPlanResult plan = shadow.plan_and_apply_batch(requests, count);
    if (outPlan) {
        *outPlan = plan;
    }
    if (!plan.valid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"sparse tile mapping rejected (%s): %s",
                                              gm::native::sparse_prt_status_name(plan.status),
                                              plan.error.c_str()]);
        }
        return NO;
    }
    if (plan.va_ops.empty()) {
        return YES;
    }

    /* shortcut: NativeComputeRunner lacks AMDGPU_VA_OP_{REPLACE,CLEAR} + GL2/UTCL2 VM-invalidate
     * ioctl wiring; fail closed without mutating tracked residency or faking success. */
    if (error) {
        *error = gm::native::mtl::make_native_objc_error(
            1, [NSString stringWithFormat:
                @"UNSUPPORTED: sparse tile mapping planned %zu VA ops (mapped=%llu, unmapped=%llu, vm_inv=%d, utcl2_inv=%d, gl2_inv=%d) but NativeComputeRunner lacks live AMDGPU_VA_OP ioctl",
                plan.va_ops.size(),
                static_cast<unsigned long long>(plan.tiles_mapped),
                static_cast<unsigned long long>(plan.tiles_unmapped),
                plan.hazard_flags.vm_invalidation_required ? 1 : 0,
                plan.hazard_flags.utcl2_invalidate_required ? 1 : 0,
                plan.hazard_flags.gl2_invalidate_required ? 1 : 0]);
    }
    return NO;
}

- (void)makeAliasable {
    _alloc.make_aliasable();
}

- (BOOL)isAliasable {
    return _alloc.is_aliasable() ? YES : NO;
}

- (void)gmReleaseAllocHandle:(uint64_t)handle {
    _alloc.free(handle);
}

/* Weak tables hand out autoreleased references, which would keep dropped children alive. */
- (void)gmTrackChild:(id)child {
    if (!child) return;
    @autoreleasepool {
        std::lock_guard<std::mutex> lock(_childrenMutex);
        if (!_liveChildren) {
            _liveChildren = [NSHashTable hashTableWithOptions:NSPointerFunctionsWeakMemory |
                                                              NSPointerFunctionsObjectPointerPersonality];
        }
        [_liveChildren addObject:child];
    }
}

- (NSArray *)gmLiveChildren {
    NSArray *children = nil;
    @autoreleasepool {
        std::lock_guard<std::mutex> lock(_childrenMutex);
        children = _liveChildren.allObjects;
    }
    return children ?: @[];
}

- (void)gmMarkAllocAliasable:(uint64_t)handle {
    (void)_alloc.mark_allocation_aliasable(handle);
}

- (const gm::native::NativeBuffer &)gmBackingBO {
    return _bo;
}

- (nullable id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self gmCreateBufferWithLength:length options:options hasOffset:NO offset:0];
}

- (nullable id)newBufferWithLength:(NSUInteger)length
                           options:(MTLResourceOptions)options
                            offset:(NSUInteger)offset {
    return [self gmCreateBufferWithLength:length options:options hasOffset:YES offset:offset];
}

- (nullable id)gmCreateBufferWithLength:(NSUInteger)length
                                options:(MTLResourceOptions)options
                              hasOffset:(BOOL)hasOffset
                                 offset:(NSUInteger)offset {
    GarnetDevice *dev = self.device;
    if (!_core || !dev || length == 0 ||
        _type == static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        return nil;
    }
    const uint64_t childSM = storage_mode_from_options(options, _storageMode);
    std::string err;
    if (_alloc.validate_child_storage_mode(childSM, err) != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    uint64_t subSize = 0ull, subAlign = 0ull;
    gm::native::mtl::compute_heap_buffer_size_and_align(static_cast<uint64_t>(length), subSize, subAlign);
    uint64_t subOffset = 0ull;
    uint64_t handle = 0ull;
    gm::native::mtl::MtlStatus st = gm::native::mtl::MtlStatus::Ok;
    if (hasOffset) {
        subOffset = static_cast<uint64_t>(offset);
        st = _alloc.alloc_placement(subOffset, subSize, subAlign, handle, err);
    } else {
        st = _alloc.alloc_automatic(subSize, subAlign, subOffset, handle, err);
    }
    if (st != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    gm::native::NativeBuffer subBO = _bo;
    subBO.gpu_va = _bo.gpu_va + subOffset;
    subBO.size = subSize;
    subBO.cpu = _bo.cpu ? (static_cast<uint8_t *>(_bo.cpu) + subOffset) : nullptr;

    MTLResourceOptions effOpts =
        (static_cast<MTLResourceOptions>(_storageMode) << 4) |
        (options & 0x0Full);
    GarnetNativeBuffer *buf = [[GarnetNativeBuffer alloc] initWithHeap:self
                                                                  core:_core
                                                                device:dev
                                                                    bo:subBO
                                                                offset:static_cast<NSUInteger>(subOffset)
                                                                length:length
                                                               options:effOpts
                                                            heapHandle:handle
                                                                 error:nil];
    if (!buf) {
        _alloc.free(handle);
        return nil;
    }
    [self gmTrackChild:buf];
    return buf;
}

/* Acceleration structures live in Private tracked or placement heaps only. */
- (nullable id)gmCreateAccelerationStructureWithSize:(NSUInteger)size
                                           hasOffset:(BOOL)hasOffset
                                              offset:(NSUInteger)offset {
    GarnetDevice *dev = self.device;
    if (!_core || !dev || size == 0 || _storageMode != MTLStorageModePrivate ||
        _type == static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        return nil;
    }
    const uint64_t align = gm::native::kNativeRtAsAlignBytes;
    const uint64_t subSize = (static_cast<uint64_t>(size) + align - 1ull) & ~(align - 1ull);
    std::string err;
    uint64_t subOffset = hasOffset ? static_cast<uint64_t>(offset) : 0ull;
    uint64_t handle = 0ull;
    const gm::native::mtl::MtlStatus st =
        hasOffset ? _alloc.alloc_placement(subOffset, subSize, align, handle, err)
                  : _alloc.alloc_automatic(subSize, align, subOffset, handle, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    gm::native::NativeBuffer subBO = _bo;
    subBO.gpu_va = _bo.gpu_va + subOffset;
    subBO.size = subSize;
    subBO.cpu = nullptr;
    GarnetNativeAccelerationStructure *as =
        [[GarnetNativeAccelerationStructure alloc] initWithCore:_core
                                                         device:dev
                                                           size:size
                                                           heap:self
                                                             bo:subBO
                                                         offset:static_cast<NSUInteger>(subOffset)
                                                     heapHandle:handle];
    if (!as) {
        _alloc.free(handle);
        return nil;
    }
    [self gmTrackChild:as];
    return as;
}

- (nullable id)newAccelerationStructureWithSize:(NSUInteger)size {
    return [self gmCreateAccelerationStructureWithSize:size hasOffset:NO offset:0u];
}

- (nullable id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset {
    return [self gmCreateAccelerationStructureWithSize:size hasOffset:YES offset:offset];
}

- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor {
    const MTLAccelerationStructureSizes sizes =
        [self.device accelerationStructureSizesWithDescriptor:static_cast<MTLAccelerationStructureDescriptor *>(descriptor)];
    return [self newAccelerationStructureWithSize:sizes.accelerationStructureSize];
}

- (nullable id)newAccelerationStructureWithDescriptor:(id)descriptor offset:(NSUInteger)offset {
    const MTLAccelerationStructureSizes sizes =
        [self.device accelerationStructureSizesWithDescriptor:static_cast<MTLAccelerationStructureDescriptor *>(descriptor)];
    return [self newAccelerationStructureWithSize:sizes.accelerationStructureSize offset:offset];
}

- (nullable id)gmComputeTexAllocSize:(id)descriptor
                             outSize:(uint64_t &)outSize
                            outAlign:(uint64_t &)outAlign {
    outSize = 0ull;
    outAlign = 4096ull;
    if (!descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    gm::native::mtl::TexDescInput in;
    in.texture_type = static_cast<uint64_t>(td.textureType);
    in.pixel_format = static_cast<uint32_t>(td.pixelFormat);
    in.width = static_cast<uint64_t>(td.width);
    in.height = static_cast<uint64_t>(td.height);
    in.depth = static_cast<uint64_t>(td.depth);
    in.mipmap_levels = static_cast<uint64_t>(td.mipmapLevelCount);
    in.array_length = static_cast<uint64_t>(td.arrayLength);
    in.sample_count = static_cast<uint64_t>(td.sampleCount);
    in.storage_mode = static_cast<uint64_t>(td.storageMode);
    in.cpu_cache = static_cast<uint64_t>(td.cpuCacheMode);
    in.usage = static_cast<uint64_t>(td.usage);

    gm::native::mtl::ValidatedTexDesc vdesc;
    std::string err;
    if (gm::native::mtl::validate_texture_desc(in, _core->maxWorkingSetBytes, vdesc, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    const uint32_t rowAlign = vdesc.prefer_linear ? gm::native::mtl::kGfx12LinearRowAlign : 1u;
    gm::native::mtl::LinearTexLayout ll;
    if (gm::native::mtl::compute_linear_texture_layout(vdesc, rowAlign, ll, err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }
    uint64_t sz = ll.total_bytes;
    uint64_t align = vdesc.prefer_linear ? 4096ull : 65536ull;
    if (_core->surfaceCtxReady) {
        gm::native::NativeTextureDesc sd;
        sd.texture_type = static_cast<gm::native::TextureType>(static_cast<uint32_t>(vdesc.texture_type));
        sd.pixel_format = static_cast<gm::native::PixelFormat>(vdesc.pixel_format);
        sd.width = vdesc.width;
        sd.height = vdesc.height;
        sd.depth = vdesc.depth;
        sd.mipmap_levels = vdesc.mipmap_levels;
        sd.array_length = vdesc.array_length;
        sd.sample_count = vdesc.sample_count;
        sd.linear = vdesc.prefer_linear;
        sd.allow_dcc = false; /* Mixed MTLHeap backing BO never sets PTE.DCC */
        gm::native::NativeSurfaceLayout sl;
        if (_core->surfaceCtx.compute_layout(sd, sl, err) && sl.valid) {
            sz = std::max<uint64_t>(sz, sl.total_size);
            align = std::max<uint64_t>(align, sl.alignment ? sl.alignment : 4096ull);
        }
    }
    outAlign = align;
    outSize = std::max<uint64_t>(align_up_u64(sz, align), align);
    return td;
}

- (nullable id)newTextureWithDescriptor:(id)descriptor {
    return [self gmCreateTextureWithDescriptor:descriptor hasOffset:NO offset:0];
}

- (nullable id)newTextureWithDescriptor:(id)descriptor offset:(NSUInteger)offset {
    return [self gmCreateTextureWithDescriptor:descriptor hasOffset:YES offset:offset];
}

- (nullable id)gmCreateTextureWithDescriptor:(id)descriptor
                                   hasOffset:(BOOL)hasOffset
                                      offset:(NSUInteger)offset {
    GarnetDevice *dev = self.device;
    if (!_core || !dev || !descriptor || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
        return nil;
    }
    if (_type == static_cast<MTLHeapType>(gm::native::mtl::MtlHeapType::Sparse)) {
        if (hasOffset) {
            return nil;
        }
        NSError *spErr = nil;
        id tex = [self gmNewSparseTextureWithDescriptor:descriptor error:&spErr];
        if (!tex) {
            NSLog(@"GarnetNativeHeap: sparse texture creation failed: %@",
                  spErr.localizedDescription ?: @"unknown error");
        }
        return tex;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    std::string err;
    if (_alloc.validate_child_storage_mode(static_cast<uint64_t>(td.storageMode), err) !=
        gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    uint64_t subSize = 0ull, subAlign = 4096ull;
    if (![self gmComputeTexAllocSize:td outSize:subSize outAlign:subAlign]) {
        return nil;
    }
    uint64_t subOffset = 0ull;
    uint64_t handle = 0ull;
    gm::native::mtl::MtlStatus st = gm::native::mtl::MtlStatus::Ok;
    if (hasOffset) {
        subOffset = static_cast<uint64_t>(offset);
        st = _alloc.alloc_placement(subOffset, subSize, subAlign, handle, err);
    } else {
        st = _alloc.alloc_automatic(subSize, subAlign, subOffset, handle, err);
    }
    if (st != gm::native::mtl::MtlStatus::Ok) {
        return nil;
    }

    gm::native::NativeBuffer subBO = _bo;
    subBO.gpu_va = _bo.gpu_va + subOffset;
    subBO.size = subSize;
    subBO.cpu = _bo.cpu ? (static_cast<uint8_t *>(_bo.cpu) + subOffset) : nullptr;

    GarnetNativeTexture *tex =
        [[GarnetNativeTexture alloc] initWithHeap:self
                                             core:_core
                                           device:dev
                                       descriptor:td
                                               bo:subBO
                                           offset:static_cast<NSUInteger>(subOffset)
                                       heapHandle:handle
                                            error:nil];
    if (!tex) {
        _alloc.free(handle);
        return nil;
    }
    [self gmTrackChild:tex];
    return tex;
}

@end
