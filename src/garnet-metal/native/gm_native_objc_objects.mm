/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_objects.mm - Pure-native Objective-C++ Metal compute, buffer,
 * library, pipeline, queue, command-buffer, compute encoder, and blit encoder
 * implementations over NativeComputeRunner (MES 12.1 UMQ / SDMA 7.0) and
 * NativeMetal-AMD (MTLB/Bitcode/AIR -> NIR -> ACO).
 */
#import "gm_native_objc_objects.h"
#import "gm_native_objc_drawable.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_residency.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_stencil.h"
#import "gm_native_objc_sparse.h"

#include "gm_air_metadata.h"
#include "gm_air_mpp.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace gm::native::mtl {

inline constexpr uint64_t kStagingRingBytes = 1024ull * 1024ull;     /* 1 MiB shared setBytes: ring */
inline constexpr uint64_t kStagingRingMaxSliceBytes = 64ull * 1024ull;

GarnetDeviceCore::~GarnetDeviceCore() {
    if (stagingRingBO.gpu_va != 0ull && runner) {
        std::lock_guard<std::mutex> lock(runnerMutex);
        runner->free_buffer(stagingRingBO);
    }
}

static bool ensure_staging_ring(GarnetDeviceCore &core) {
    /* Caller holds core.stagingMutex. */
    if (core.stagingRingBO.gpu_va != 0ull && core.stagingRingBO.cpu != nullptr) {
        return true;
    }
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(core.runnerMutex);
        if (!core.runner || !core.runner->is_initialized()) {
            return false;
        }
        if (!core.runner->alloc_buffer(kStagingRingBytes, false, bo, err)) {
            return false;
        }
        if (!bo.cpu) {
            core.runner->free_buffer(bo);
            return false;
        }
    }
    core.stagingRingBO = bo;
    core.stagingRing.reset(bo.size, 256ull);
    return true;
}

static void retire_staging_gen_locked(GarnetDeviceCore &core, uint64_t gen) {
    /* Caller holds core.stagingMutex. Advances retired watermark contiguously. */
    if (gen == 0ull) {
        return;
    }
    auto it = std::find(core.pendingStagingGens.begin(), core.pendingStagingGens.end(), gen);
    if (it != core.pendingStagingGens.end()) {
        core.pendingStagingGens.erase(it);
    }
    uint64_t newWatermark = core.nextStagingGen > 0ull ? (core.nextStagingGen - 1ull) : 0ull;
    if (!core.pendingStagingGens.empty()) {
        uint64_t minPending = core.pendingStagingGens.front();
        for (uint64_t g : core.pendingStagingGens) {
            if (g < minPending) minPending = g;
        }
        newWatermark = (minPending > 0ull) ? (minPending - 1ull) : 0ull;
    }
    if (newWatermark > core.retiredStagingGen) {
        core.retiredStagingGen = newWatermark;
    }
    (void)core.stagingRing.reclaim(core.retiredStagingGen);
}

struct PendingGpuTicket {
    bool     isSdma = false;
    uint64_t seqno = 0ull;
};

struct PendingAsyncCompletion {
    std::vector<PendingGpuTicket> tickets;
    std::vector<GarnetNativeEvent *> kernelSignaledEvents;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> hostSignalEvents;
    std::vector<std::pair<GarnetNativeFence *, uint64_t>> hostSignalFences;
    uint64_t timeoutNS = 10000000000ull;
};

bool ensure_gfx_runner(GarnetDeviceCore &core, std::string &out_error) {
    if (core.gfxRunner && core.gfxRunner->is_initialized()) {
        return true;
    }
    if (!core.gfxRunner) {
        core.gfxRunner = std::make_unique<gm::native::NativeGfxRunner>();
    }
    if (!core.gfxRunner->init(out_error)) {
        core.gfxRunner.reset();
        return false;
    }
    return true;
}

NSError *make_native_objc_error(NSInteger code, NSString *detail) {
    /* Code 1 matches GMNativeMetalErrorUnsupported. */
    return [NSError errorWithDomain:GM_NATIVE_METAL_ERROR_DOMAIN_INTERNAL
                               code:code
                           userInfo:@{
                               NSLocalizedDescriptionKey : detail ?: @"native metal error",
                               @"GarnetNativeStatus" : (code == 1) ? @"UNSUPPORTED" : @"ERROR",
                           }];
}

static NSInteger status_to_err_code(MtlStatus st) {
    switch (st) {
    case MtlStatus::Unsupported:
        return 1; /* GMNativeMetalErrorUnsupported */
    case MtlStatus::InvalidArgument:
    case MtlStatus::OutOfBounds:
    case MtlStatus::Overlap:
        return 5; /* GMNativeMetalErrorInvalidArgument */
    case MtlStatus::InvalidState:
    default:
        return 4; /* GMNativeMetalErrorDispatchFailed */
    }
}

static MTLFunctionType air_stage_to_mtl_type(gm::air::AirStage stage) {
    switch (stage) {
    case gm::air::AirStage::Vertex:       return MTLFunctionTypeVertex;
    case gm::air::AirStage::Fragment:     return MTLFunctionTypeFragment;
    case gm::air::AirStage::Compute:      return MTLFunctionTypeKernel;
    case gm::air::AirStage::Visible:      return MTLFunctionTypeVisible;
    case gm::air::AirStage::Intersection: return MTLFunctionTypeIntersection;
    case gm::air::AirStage::Mesh:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Mesh);
    case gm::air::AirStage::Object:
        return static_cast<MTLFunctionType>(gm::native::mtl::MtlFunctionType::Object);
    default:                              return MTLFunctionTypeKernel;
    }
}

static_assert(ComputeImageTable::numGroupsOffset == gm::air::kGmStageTableNumWorkgroupsBase);

static ComputeResources compute_resources(const gm::air::AirModule &mod,
                                          const gm::air::AirEntryPointMeta &entry) {
    using gm::air::AirArgKind;
    ComputeResources r;
    if (entry.stage != gm::air::AirStage::Compute) return r;
    std::vector<gm::air::GmAirTensorSlotInfo> tensors;
    if (!gm::air::classify_entry_tensor_slots(mod, entry, tensors, nullptr))
        r.unsupported = true;
    for (const auto &t : tensors) {
        const bool descriptor = t.kind == gm::air::GM_AIR_TENSOR_SLOT_GPU_DESCRIPTOR_272;
        if ((!descriptor && t.kind != gm::air::GM_AIR_TENSOR_SLOT_DATA_VA) ||
            !r.tensors.add(t.metal_index, t.rank, t.element_type, t.element_bytes, descriptor))
            r.unsupported = true;
    }
    for (const auto &arg : entry.inputs) {
        if (arg.unused) continue;
        for (const auto &field : arg.argbuf_fields) {
            if (field.kind == AirArgKind::Texture || field.kind == AirArgKind::Sampler ||
                field.kind == AirArgKind::Tensor)
                r.unsupported = true;
        }
        if (arg.kind != AirArgKind::Texture && arg.kind != AirArgKind::Sampler) continue;
        r.hasImages = true;
        const uint32_t slot = arg.location_index;
        if (!arg.has_location_index || arg.location_index_global_val_id != UINT32_MAX ||
            arg.array_length_global_val_id != UINT32_MAX || arg.fc_pred_global_val_id != UINT32_MAX ||
            arg.array_length != 1) {
            r.unsupported = true;
        } else if (arg.kind == AirArgKind::Texture) {
            if (slot >= kNativeComputeTexDescLimit || arg.tex_dim != 2 || arg.tex_array || arg.tex_depth)
                r.unsupported = true;
            else
                r.textureAccess[slot] |= arg.access ? arg.access : 1u;
        } else if (slot < kNativeComputeSampDescLimit) {
            r.samplerMask |= 1u << slot;
        } else {
            r.unsupported = true;
        }
    }
    r.hasInlineSamplers = !mod.inline_sampler_global_idx.empty();
    return r;
}

struct ComputeDispatchItem {
    GarnetNativeComputePipelineState *pipeline = nil;
    bool hasPrebuiltKernel = false;
    gm::native::NativeCompiledKernel prebuiltKernel;
    uint32_t local[3] = {1u, 1u, 1u};
    uint32_t groups[3] = {1u, 1u, 1u};
    uint32_t grid[3] = {0u, 0u, 0u};
    bool useDispatchThreads = false;
    bool isNonUniform = false;
    std::vector<uint64_t> bufferVAs;
    std::vector<BindingRef> bindingRefs;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
    uint64_t imageTableVA = 0;
    std::vector<GarnetNativeTexture *> textures;
    std::vector<GarnetNativeSparseTexture *> sparseTextures;
};

struct BlitCopyItem {
    GarnetNativeBuffer *srcBuf = nil;
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t srcVA = 0ull;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
};

struct BlitFillItem {
    GarnetNativeBuffer *dstBuf = nil;
    uint64_t dstVA = 0ull;
    uint64_t size = 0ull;
    uint8_t value = 0u;
};

enum class ExecBatchKind : uint8_t {
    Compute = 0,
    BlitCopy = 1,
    BlitFill = 2,
    External = 3,
    SignalEvent = 4,
    WaitEvent = 5,
    SignalFence = 6,
    WaitFence = 7,
    ComputeBarrier = 8,
};

struct PendingDrawable {
    id drawable = nil;
    CFTimeInterval presentTime = 0.0;
};

struct ExecBatch {
    ExecBatchKind kind = ExecBatchKind::Compute;
    std::vector<ComputeDispatchItem> dispatches;
    std::vector<std::vector<BindingRef>> dispatchBindings;
    std::vector<BlitCopyItem> copies;
    std::vector<BlitFillItem> fills;
    NSError * _Nullable (^externalBlock)(void) = nil;
    GarnetNativeEvent *event = nil;
    GarnetNativeFence *fence = nil;
    uint64_t syncValue = 0ull;
};

inline constexpr uint64_t kDefaultSyncWaitTimeoutMS = 10000ull;

struct SlotBinding {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t tensorVA = 0ull;
    uint64_t offset = 0ull;
    uint64_t length = 0ull;
    bool isTransient = false;
    const uint8_t *cpuPtr = nullptr;
    std::vector<uint8_t> inlineBytes;
};

} // namespace gm::native::mtl

/* -------------------------------------------------------------------------
 * Internal command-buffer recording bridge (hidden, file-local categories)
 * ------------------------------------------------------------------------- */

@interface GarnetNativeCommandBuffer (InternalRecording)
- (void)gmAppendComputeBarrier;
- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item;
- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item;
- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item;
- (BOOL)gmIsEncoderActive:(id)encoder;
@end

@interface GarnetNativeComputeCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
@end

@interface GarnetNativeBlitCommandEncoder (InternalInit)
- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device;
@end

/* -------------------------------------------------------------------------
 * GarnetNativeBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeHeap *_parentHeap;
    uint64_t _heapHandle;
    NSUInteger _heapOffset;
    gm::native::NativeBuffer _bo;
    NSUInteger _logicalLength;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLResourceOptions _options;
    BOOL _aliasable;
    void *_noCopyUserPtr;
    void (^_noCopyDeallocator)(void *, NSUInteger);
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                               length:(NSUInteger)length
                                bytes:(nullable const void *)bytes
                              options:(MTLResourceOptions)options
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return nil;
    }

    const bool isFullBar = (core->barInfo.bar_class == gm::native::BarClass::FullBar);
    gm::native::mtl::BufferAllocDecision dec;
    std::string err;
    const auto st = gm::native::mtl::validate_buffer_alloc(
        static_cast<uint64_t>(length),
        static_cast<uint64_t>(options),
        core->maxWorkingSetBytes,
        isFullBar,
        dec,
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                gm::native::mtl::status_to_err_code(st),
                [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }
    if (bytes && dec.is_private) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newBufferWithBytes is invalid for MTLStorageModePrivate");
        }
        return nil;
    }

    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        const bool ok = dec.is_private
                            ? core->runner->alloc_private_buffer(length, _bo, err)
                            : core->runner->alloc_buffer(length, dec.prefer_vram, _bo, err);
        if (!ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"buffer alloc failed: %s", err.c_str()]);
            }
            return nil;
        }
    }

    if (bytes && _bo.cpu) {
        std::memcpy(_bo.cpu, bytes, length);
    }

    _core = std::move(core);
    _device = device;
    _logicalLength = length;
    _storageMode = static_cast<MTLStorageMode>(dec.storage_mode);
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(dec.cache_mode);
    _options = options;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (nullable instancetype)initWithHeap:(GarnetNativeHeap *)heap
                                 core:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                   bo:(const gm::native::NativeBuffer &)subBO
                               offset:(NSUInteger)offset
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                           heapHandle:(uint64_t)heapHandle
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!heap || !core || subBO.gpu_va == 0ull || heapHandle == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid heap buffer init arguments");
        }
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _parentHeap = heap;
    _heapHandle = heapHandle;
    _heapOffset = offset;
    _bo = subBO;
    _logicalLength = length;
    _storageMode = heap.storageMode;
    _cpuCacheMode = static_cast<MTLCPUCacheMode>(options & 0x0Full);
    _options = options;
    _aliasable = NO;
    std::lock_guard<std::mutex> guard(_core->bufferMutex);
    _core->buffers[_bo.gpu_va].buffer = self;
    return self;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                          bytesNoCopy:(void *)pointer
                               length:(NSUInteger)length
                              options:(MTLResourceOptions)options
                          deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator
                                error:(NSError * _Nullable * _Nullable)error {
    std::string valErr;
    if (!gm::native::mtl::validate_nocopy_buffer_params(
            pointer, static_cast<uint64_t>(length),
            core ? core->maxWorkingSetBytes : 0ull, valErr)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:valErr.c_str()]);
        }
        return nil;
    }
    self = [self initWithCore:std::move(core)
                       device:device
                       length:length
                        bytes:pointer
                      options:options
                        error:error];
    if (!self) {
        return nil;
    }
    _noCopyUserPtr = pointer;
    _noCopyDeallocator = deallocator ? [deallocator copy] : nil;
    return self;
}

- (void)gmRemoveAddress {
    if (_core && _bo.gpu_va && !_aliasable) {
        std::lock_guard<std::mutex> guard(_core->bufferMutex);
        _core->buffers.erase(_bo.gpu_va);
    }
}

- (void)dealloc {
    [self gmRemoveAddress];
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmReleaseAllocHandle:_heapHandle];
        _heapHandle = 0ull;
        _parentHeap = nil;
    } else if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
    if (_noCopyDeallocator) {
        _noCopyDeallocator(_noCopyUserPtr, _logicalLength);
        _noCopyDeallocator = nil;
    }
}

- (nullable id)heap {
    return _parentHeap;
}

- (NSUInteger)heapOffset {
    return _heapOffset;
}

- (NSUInteger)allocatedSize {
    return static_cast<NSUInteger>(_bo.size);
}

- (void)makeAliasable {
    [self gmRemoveAddress];
    _aliasable = YES;
    if (_parentHeap && _heapHandle != 0ull) {
        [_parentHeap gmMarkAllocAliasable:_heapHandle];
    }
}

- (BOOL)isAliasable {
    return _aliasable;
}

- (BOOL)doesAliasResource:(id)resource {
    if (!resource || !_parentHeap || _heapHandle == 0ull) return NO;
    if (![resource respondsToSelector:@selector(heap)] || [resource heap] != _parentHeap) return NO;
    if (![resource respondsToSelector:@selector(gmBaseGpuVA)] || ![resource respondsToSelector:@selector(allocatedSize)]) return NO;
    const uint64_t a0 = [self gmBaseGpuVA];
    const uint64_t a1 = a0 + static_cast<uint64_t>(self.allocatedSize);
    const uint64_t b0 = [resource gmBaseGpuVA];
    const uint64_t b1 = b0 + static_cast<uint64_t>([resource allocatedSize]);
    return (a0 < b1 && b0 < a1) ? YES : NO;
}

- (BOOL)doesAliasAnyResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([self doesAliasResource:resources[i]]) return YES;
    }
    return NO;
}

- (BOOL)doesAliasAllResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count {
    if (!resources || count == 0) return NO;
    for (NSUInteger i = 0; i < count; ++i) {
        if (![self doesAliasResource:resources[i]]) return NO;
    }
    return YES;
}

- (NSUInteger)length {
    return _logicalLength;
}

- (nullable void *)contents {
    return _bo.cpu;
}

- (uint64_t)gpuAddress {
    return _bo.gpu_va;
}

- (MTLStorageMode)storageMode {
    return _storageMode;
}

- (MTLCPUCacheMode)cpuCacheMode {
    return _cpuCacheMode;
}

- (MTLResourceOptions)resourceOptions {
    return _options;
}

- (void)didModifyRange:(NSRange)range {
    std::string err;
    const auto st = gm::native::mtl::validate_did_modify_range(
        static_cast<uint64_t>(_logicalLength),
        static_cast<gm::native::mtl::MtlStorageMode>(_storageMode),
        static_cast<uint64_t>(range.location),
        static_cast<uint64_t>(range.length),
        err);
    if (st == gm::native::mtl::MtlStatus::Ok && _bo.cpu) {
        /* Ensure CPU stores to MTYPE_NC buffer are ordered before subsequent GPU submit. */
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
}

- (uint64_t)gmBaseGpuVA {
    return _bo.gpu_va;
}

- (BOOL)gmIsPrivate {
    return (_storageMode == MTLStorageModePrivate);
}

- (nullable id)newTextureWithDescriptor:(id)descriptor
                                 offset:(NSUInteger)offset
                            bytesPerRow:(NSUInteger)bytesPerRow {
    if (!_core || _aliasable) {
        return nil;
    }
    gm::native::NativeBuffer viewBO = _bo;
    viewBO.size = static_cast<uint64_t>(_logicalLength);
    return [[GarnetNativeTexture alloc] initWithBuffer:self
                                                  core:_core
                                                device:self.device
                                            descriptor:descriptor
                                                    bo:viewBO
                                                offset:offset
                                           bytesPerRow:bytesPerRow
                                                 error:nil];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeFunction
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeFunction {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSString *_name;
    NSString *_entryName;
    MTLFunctionType _functionType;
    NSData *_bitcodeData;
    uint32_t _reqdWG[3];
    uint32_t _maxTotalThreadsPerTG;
    BOOL _requiresSimdgroup32;
    std::vector<gm::native::NativeFuncConstBinding> _funcConstants;
    uint64_t _funcConstantsHash;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                        name:(NSString *)name
                   entryName:(NSString *)entryName
                functionType:(MTLFunctionType)functionType
                 bitcodeData:(NSData *)bitcodeData
                 reqdWGSize0:(uint32_t)wg0
                 reqdWGSize1:(uint32_t)wg1
                 reqdWGSize2:(uint32_t)wg2
        maxTotalThreadsPerTG:(uint32_t)maxTG
         requiresSimdgroup32:(BOOL)reqSimd32 {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _name = [name copy];
    _entryName = [entryName copy];
    _functionType = functionType;
    _bitcodeData = [bitcodeData copy];
    _reqdWG[0] = wg0;
    _reqdWG[1] = wg1;
    _reqdWG[2] = wg2;
    _maxTotalThreadsPerTG = maxTG;
    _requiresSimdgroup32 = reqSimd32;
    return self;
}

- (NSString *)name {
    return _name;
}

- (MTLFunctionType)functionType {
    return _functionType;
}

- (NSData *)gmBitcodeData {
    return _bitcodeData;
}

- (NSString *)gmEntryName {
    return _entryName;
}

- (void)gmCopyReqdWGSize:(uint32_t *)outWG {
    outWG[0] = _reqdWG[0];
    outWG[1] = _reqdWG[1];
    outWG[2] = _reqdWG[2];
}

- (uint32_t)gmMaxTotalThreadsPerTG {
    return _maxTotalThreadsPerTG;
}

- (BOOL)gmRequiresSimdgroup32 {
    return _requiresSimdgroup32;
}

- (void)gmSetFuncConstants:(const std::vector<gm::native::NativeFuncConstBinding> &)fcs
                      hash:(uint64_t)fcHash {
    _funcConstants = fcs;
    _funcConstantsHash = fcHash;
}

- (const std::vector<gm::native::NativeFuncConstBinding> &)gmFuncConstants {
    return _funcConstants;
}

- (uint64_t)gmFuncConstantsHash {
    return _funcConstantsHash;
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeLibrary
 * ------------------------------------------------------------------------- */

static gm::native::mtl::Mtl4MatmulGrid mpp_grid(const gm::air::AirModule &mod,
                                                const gm::air::AirEntryPointMeta &ep) {
    gm::air::MppMatmul plan;
    if (!gm::air::match_mpp_matmul(mod, ep, plan)) return {};
    return {plan.tile_m, plan.tile_n, plan.simdgroups, plan.dtype_tag, plan.output_fp32};
}

@implementation GarnetNativeLibrary {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_exactFunctions;
    NSMutableDictionary<NSString *, GarnetNativeFunction *> *_aliasFunctions;
    NSMutableArray<NSString *> *_functionNames;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 data:(NSData *)data
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!data || data.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"library data is empty");
        }
        return nil;
    }

    _core = core;
    _device = device;
    _exactFunctions = [NSMutableDictionary dictionary];
    _aliasFunctions = [NSMutableDictionary dictionary];
    _functionNames = [NSMutableArray array];

    NSData *backing = [data copy];
    const auto *bytes = static_cast<const uint8_t *>(backing.bytes);
    const size_t size = static_cast<size_t>(backing.length);
    const auto kind = gm::native::mtl::classify_library_data(bytes, size);

    if (kind == gm::native::mtl::LibraryContainerKind::Invalid) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"unrecognized library container (expected MTLB, FAT32, or LLVM AIR bitcode)");
        }
        return nil;
    }

    auto registerFunc = [&](GarnetNativeFunction *fn, const std::string &rawName) {
        NSString *nsRaw = [NSString stringWithUTF8String:rawName.c_str()];
        if (nsRaw && !_exactFunctions[nsRaw]) {
            _exactFunctions[nsRaw] = fn;
            [_functionNames addObject:nsRaw];
        }
        const std::string base = gm::air::extract_itanium_base_name(rawName);
        if (!base.empty() && base != rawName) {
            NSString *nsBase = [NSString stringWithUTF8String:base.c_str()];
            if (nsBase && !_aliasFunctions[nsBase]) {
                _aliasFunctions[nsBase] = fn;
            }
        }
    };

    if (kind == gm::native::mtl::LibraryContainerKind::Metallib ||
        kind == gm::native::mtl::LibraryContainerKind::FatMetallib) {
        gm::air::MtlbArchive archive;
        std::string err;
        if (!gm::air::parse_mtlb(bytes, size, true, archive, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"parse_mtlb failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &entry : archive.functions) {
            if (!entry.has_bitcode || !entry.bitcode_ptr || entry.bitcode_size == 0u) {
                continue;
            }
            NSData *bcCopy = [NSData dataWithBytes:entry.bitcode_ptr length:entry.bitcode_size];
            uint32_t wg[3] = {0u, 0u, 0u};
            uint32_t maxTG = 0u;
            BOOL reqSimd32 = NO;
            gm::native::mtl::Mtl4MatmulGrid grid{};
            gm::native::mtl::ComputeResources resources;
            MTLFunctionType fnType =
                static_cast<MTLFunctionType>(gm::native::mtl::map_mtlb_function_type(entry.type));

            const uint8_t *rawBc = nullptr;
            size_t rawSize = 0u;
            std::string airErr;
            if (gm::air::unwrap_bitcode(entry.bitcode_ptr, entry.bitcode_size, rawBc, rawSize, airErr)) {
                gm::air::AirModule mod;
                if (gm::air::parse_air_bitcode(rawBc, rawSize, mod, airErr) &&
                    gm::air::parse_air_metadata(mod, airErr)) {
                    const std::string base = gm::air::extract_itanium_base_name(entry.name);
                    for (const auto &ep : mod.entries) {
                        if (ep.func_name == entry.name ||
                            (!base.empty() && gm::air::extract_itanium_base_name(ep.func_name) == base)) {
                            if (ep.func_name == entry.name) grid = mpp_grid(mod, ep);
                            resources = gm::native::mtl::compute_resources(mod, ep);
                            wg[0] = ep.reqd_workgroup_size[0];
                            wg[1] = ep.reqd_workgroup_size[1];
                            wg[2] = ep.reqd_workgroup_size[2];
                            maxTG = ep.max_total_threads_per_threadgroup;
                            reqSimd32 = ep.requires_simdgroup_32 ? YES : NO;
                            if (fnType == 0) {
                                fnType = gm::native::mtl::air_stage_to_mtl_type(ep.stage);
                            }
                            break;
                        }
                    }
                }
            }

            NSString *nsName = [NSString stringWithUTF8String:entry.name.c_str()];
            if (!nsName) {
                continue;
            }
            GarnetNativeFunction *fn =
                [[GarnetNativeFunction alloc] initWithCore:core
                                                    device:device
                                                      name:nsName
                                                 entryName:nsName
                                              functionType:fnType
                                               bitcodeData:bcCopy
                                               reqdWGSize0:wg[0]
                                               reqdWGSize1:wg[1]
                                               reqdWGSize2:wg[2]
                                      maxTotalThreadsPerTG:maxTG
                                       requiresSimdgroup32:reqSimd32];
            fn.gmComputeResources = resources;
            fn.gmMatmulGrid = grid;
            registerFunc(fn, entry.name);
        }
    } else {
        const uint8_t *rawBc = nullptr;
        size_t rawSize = 0u;
        std::string err;
        if (!gm::air::unwrap_bitcode(bytes, size, rawBc, rawSize, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"unwrap_bitcode failed: %s", err.c_str()]);
            }
            return nil;
        }
        gm::air::AirModule mod;
        if (!gm::air::parse_air_bitcode(rawBc, rawSize, mod, err) ||
            !gm::air::parse_air_metadata(mod, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"AIR parse failed: %s", err.c_str()]);
            }
            return nil;
        }
        for (const auto &ep : mod.entries) {
            NSString *nsEntry = [NSString stringWithUTF8String:ep.func_name.c_str()];
            if (!nsEntry) {
                continue;
            }
            GarnetNativeFunction *fn =
                [[GarnetNativeFunction alloc] initWithCore:core
                                                    device:device
                                                      name:nsEntry
                                                 entryName:nsEntry
                                              functionType:gm::native::mtl::air_stage_to_mtl_type(ep.stage)
                                               bitcodeData:backing
                                               reqdWGSize0:ep.reqd_workgroup_size[0]
                                               reqdWGSize1:ep.reqd_workgroup_size[1]
                                               reqdWGSize2:ep.reqd_workgroup_size[2]
                                      maxTotalThreadsPerTG:ep.max_total_threads_per_threadgroup
                                       requiresSimdgroup32:ep.requires_simdgroup_32 ? YES : NO];
            fn.gmComputeResources = gm::native::mtl::compute_resources(mod, ep);
            fn.gmMatmulGrid = mpp_grid(mod, ep);
            registerFunc(fn, ep.func_name);
        }
    }

    if (_functionNames.count == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, @"library contains no AIR functions with bitcode");
        }
        return nil;
    }
    return self;
}

- (NSArray<NSString *> *)functionNames {
    return [_functionNames copy];
}

- (nullable id)newFunctionWithName:(NSString *)functionName {
    if (!functionName || functionName.length == 0) {
        return nil;
    }
    GarnetNativeFunction *fn = _exactFunctions[functionName];
    if (!fn) {
        fn = _aliasFunctions[functionName];
    }
    return fn;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeComputePipelineState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeComputePipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeFunction *_function;
    gm::native::NativeCompiledKernel _defaultKernel;
    std::mutex _cacheMutex;
    std::unordered_map<gm::native::mtl::PipelineVariantKey,
                       gm::native::NativeCompiledKernel,
                       gm::native::mtl::PipelineVariantKeyHash> _variants;
    std::unordered_map<std::string, gm::native::NativeCompiledKernel> _wmmaVariants;
    NSUInteger _maxTotalThreads;
    NSUInteger _threadExecutionWidth;
    NSUInteger _staticTGMemLen;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                             function:(GarnetNativeFunction *)function
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !function || ![function isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction must be a valid GarnetNativeFunction");
        }
        return nil;
    }
    if (function.functionType != MTLFunctionTypeKernel) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"computeFunction is not a compute kernel");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _function = function;

    uint32_t reqd[3] = {0u, 0u, 0u};
    uint32_t defLocal[3] = {64u, 1u, 1u};
    [function gmCopyReqdWGSize:reqd];
    gm::native::mtl::choose_default_local_size(reqd, defLocal);

    if (![self gmGetKernelForLocalSize:defLocal
                               partial:NO
                             outKernel:_defaultKernel
                                 error:error]) {
        return nil;
    }

    const uint32_t fnMaxTG = [function gmMaxTotalThreadsPerTG];
    _maxTotalThreads = (fnMaxTG > 0u && fnMaxTG <= gm::native::mtl::kMaxThreadsPerTG)
                           ? fnMaxTG
                           : gm::native::mtl::kMaxThreadsPerTG;
    _threadExecutionWidth = _defaultKernel.wave_size ? _defaultKernel.wave_size : 64u;
    _staticTGMemLen = _defaultKernel.lds_bytes;
    _label = [function.name copy];
    return self;
}

- (BOOL)gmGetKernelForLocalSize:(const uint32_t *)localSize
                        partial:(BOOL)partial
                      outKernel:(gm::native::NativeCompiledKernel &)outKernel
                          error:(NSError * _Nullable * _Nullable)error {
    const gm::native::mtl::PipelineVariantKey key{
        localSize[0], localSize[1], localSize[2], partial ? true : false,
    };

    /* Lock order: _cacheMutex -> _core->runnerMutex. */
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _variants.find(key);
    if (it != _variants.end()) {
        outKernel = it->second;
        return YES;
    }

    NSData *bc = [_function gmBitcodeData];
    NSString *entry = [_function gmEntryName];
    if (!bc || bc.length == 0 || !entry || entry.length == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(3, @"function missing AIR bitcode");
        }
        return NO;
    }

    gm::native::NativeCompiledKernel compiled;
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        const uint32_t ls[3] = {localSize[0], localSize[1], localSize[2]};
        const auto &fcs = [_function gmFuncConstants];
        if (!_core->runner->compile_air_bitcode_fc(
                static_cast<const uint8_t *>(bc.bytes),
                static_cast<size_t>(bc.length),
                std::string(entry.UTF8String),
                ls,
                partial ? true : false,
                fcs,
                compiled,
                err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"AIR->NIR->ACO compile failed: %s", err.c_str()]);
            }
            return NO;
        }
    }

    _variants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (BOOL)gmGetMlxWmmaKernelWithDesc:(const gm::native::NativeMlxWmmaCompileDesc &)desc
                         outKernel:(gm::native::NativeCompiledKernel &)outKernel
                             error:(NSError * _Nullable * _Nullable)error {
    std::string key = desc.name + "|" + std::to_string(desc.dtype_tag) +
                      (desc.trans_a ? "T" : "N") + (desc.trans_b ? "T" : "N") +
                      (desc.aligned_64x64x32 ? "A" : "G") + (desc.tile_128x128 ? "W" : "S") +
                      (desc.output_fp32 ? "F32" : "F16");
    std::lock_guard<std::mutex> cacheLock(_cacheMutex);
    auto it = _wmmaVariants.find(key);
    if (it != _wmmaVariants.end()) {
        outKernel = it->second;
        return YES;
    }

    gm::native::NativeCompiledKernel compiled;
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->compile_mlx_gemm_wmma_kernel(desc, compiled, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"MLX WMMA compile failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    _wmmaVariants.emplace(key, compiled);
    outKernel = std::move(compiled);
    return YES;
}

- (GarnetNativeFunction *)gmFunction {
    return _function;
}

- (BOOL)gmMatchesMlxWmma:(gm::native::NativeWmmaKernelMatch &)outMatch {
    outMatch = {};
    if (!_function) return NO;
    std::string fnName = [_function gmEntryName].UTF8String ?: "";
    const std::string base = gm::air::extract_itanium_base_name(fnName);
    if (!base.empty()) fnName = base;

    gm::native::NativeWmmaFcFlags fcFlags{};
    const auto &fcs = [_function gmFuncConstants];
    if (!fcs.empty()) {
        fcFlags.has_explicit_fcs = true;
        for (const auto &fc : fcs) {
            bool bval = false;
            if (fc.size > 0u) bval = (fc.data[0] != 0u);
            if (fc.index == 10u) fcFlags.has_batch = bval;
            if (fc.index == 100u) fcFlags.use_out_source = bval;
            if (fc.index == 110u) fcFlags.do_axpby = bval;
        }
    }
    /* Slot mask is verified dynamically against encoder bindings during dispatch. */
    gm::native::NativeAirBufferSlotSummary slots{};
    slots.buffer_slot_mask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    return gm::native::native_ai_wmma_match_mlx(fnName, fcFlags, slots, outMatch) ? YES : NO;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup {
    return _maxTotalThreads;
}

- (NSUInteger)threadExecutionWidth {
    return _threadExecutionWidth;
}

- (NSUInteger)staticThreadgroupMemoryLength {
    return _staticTGMemLen;
}

- (BOOL)supportIndirectCommandBuffers {
    return NO;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeCommandQueue
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    dispatch_queue_t _execQueue;
    NSUInteger _maxCount;
    std::mutex _seqMutex;
    uint64_t _lastComputeSeq;
    uint64_t _lastSdmaSeq;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
       maxCommandBufferCount:(NSUInteger)maxCount {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _maxCount = maxCount;
    _lastComputeSeq = 0ull;
    _lastSdmaSeq = 0ull;
    _residencySets = [NSMutableSet set];
    _execQueue = dispatch_queue_create("org.garnet.metal.native.queue", DISPATCH_QUEUE_SERIAL);
    return self;
}

- (nullable id)commandBuffer {
    if (!_core) {
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    return [[GarnetNativeCommandBuffer alloc] initWithCore:_core device:dev queue:self];
}

- (nullable id)commandBufferWithUnretainedReferences {
    /* Retain safely under ARC to avoid dangling GPU references. */
    return [self commandBuffer];
}

- (dispatch_queue_t)gmExecQueue {
    return _execQueue;
}

- (uint64_t)gmLastComputeSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastComputeSeq;
}

- (void)gmSetLastComputeSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastComputeSeq = seq;
}

- (uint64_t)gmLastSdmaSeq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    return _lastSdmaSeq;
}

- (void)gmSetLastSdmaSeq:(uint64_t)seq {
    std::lock_guard<std::mutex> lock(_seqMutex);
    _lastSdmaSeq = seq;
}

- (void)addResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, true);
}

- (void)addResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, true);
}

- (void)removeResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    gmChangeResidencySets(_residencySets, self.device, &value, 1, false);
}

- (void)removeResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    gmChangeResidencySets(_residencySets, self.device, residencySets, count, false);
}

- (NSArray<GarnetNativeResidencySet *> *)gmResidencySetsSnapshot {
    @synchronized (_residencySets) {
        return _residencySets.allObjects;
    }
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeCommandBuffer
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeCommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _stateMutex;
    std::condition_variable _stateCV;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSError *_encodeError;
    BOOL _committed;
    BOOL _retirementUnconfirmed;
    BOOL _scheduled;
    BOOL _completed;
    __weak id _activeEncoder;
    std::vector<gm::native::mtl::ExecBatch> _batches;
    std::vector<gm::native::mtl::PendingDrawable> _pendingDrawables;
    std::vector<gm::native::NativeBuffer> _transientBuffers;
    std::vector<uint64_t> _transientSliceTickets;
    uint64_t _stagingSubmitGen;
    std::vector<id> _inFlightRetainedObjects;
    std::vector<void (^)(id)> _completedHandlers;
    uint32_t _wmmaDispatchCount;
    NSMutableSet<GarnetNativeResidencySet *> *_residencySets;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device
                       queue:(GarnetNativeCommandQueue *)queue {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _commandQueue = queue;
    _status = MTLCommandBufferStatusNotEnqueued;
    _stagingSubmitGen = 0ull;
    return self;
}

- (void)dealloc {
    [self gmReleaseTransientBuffers];
}

- (void)gmReleaseTransientBuffers {
    std::vector<gm::native::NativeBuffer> toFree;
    std::vector<uint64_t> sliceTickets;
    uint64_t stagingGen = 0ull;
    std::vector<id> retained;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        toFree.swap(_transientBuffers);
        sliceTickets.swap(_transientSliceTickets);
        stagingGen = _stagingSubmitGen;
        _stagingSubmitGen = 0ull;
        retained.swap(_inFlightRetainedObjects);
    }
    if (_core && (stagingGen != 0ull || !sliceTickets.empty())) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (stagingGen != 0ull) {
            gm::native::mtl::retire_staging_gen_locked(*_core, stagingGen);
        } else {
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.cancel_uncommitted(tid);
            }
            (void)_core->stagingRing.reclaim(_core->retiredStagingGen);
        }
    }
    if (!toFree.empty() && _core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            for (auto &bo : toFree) {
                _core->runner->free_buffer(bo);
            }
        }
    }
    /* Drop retained ObjC resource/BO/drawable/event references only after GPU completion. */
    retained.clear();
}

- (MTLCommandBufferStatus)status {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _status;
}

- (nullable NSError *)error {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _error;
}

- (void)enqueue {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (nullable id)computeCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeComputeCommandEncoder *enc =
        [[GarnetNativeComputeCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)blitCommandEncoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        _encodeError = gm::native::mtl::make_native_objc_error(
            4, _committed ? @"cannot create encoder on committed command buffer"
                          : @"another encoder is already active on command buffer");
        return nil;
    }
    GarnetDevice *dev = self.device;
    if (!dev) {
        return nil;
    }
    GarnetNativeBlitCommandEncoder *enc =
        [[GarnetNativeBlitCommandEncoder alloc] initWithCommandBuffer:self device:dev];
    _activeEncoder = enc;
    return enc;
}

- (nullable id)renderCommandEncoderWithDescriptor:(id)descriptor {
    GarnetDevice *dev = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed || _activeEncoder != nil) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"cannot create encoder on committed command buffer"
                              : @"another encoder is already active on command buffer");
            return nil;
        }
        dev = self.device;
        if (!dev) {
            return nil;
        }
    }
    NSError *encErr = nil;
    GarnetNativeRenderCommandEncoder *enc =
        [[GarnetNativeRenderCommandEncoder alloc] initWithCommandBuffer:self
                                                                 device:dev
                                                             descriptor:descriptor
                                                                  error:&encErr];
    if (!enc) {
        [self gmRecordEncodeError:encErr ?: gm::native::mtl::make_native_objc_error(
            5, @"failed to create render command encoder")];
        return nil;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    _activeEncoder = enc;
    return enc;
}

- (void)presentDrawable:(id)drawable {
    [self presentDrawable:drawable atTime:0.0];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    if (!drawable) {
        return;
    }
    [self gmAppendPendingDrawable:drawable atTime:presentationTime];
}

- (void)encodeSignalEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeSignalEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeSignalEvent called on committed command buffer"
                              : @"encodeSignalEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value {
    if (!event || ![event isKindOfClass:[GarnetNativeEvent class]]) {
        [self gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"encodeWaitForEvent requires a valid GarnetNativeEvent")];
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed || _activeEncoder != nil) {
        if (!_encodeError) {
            _encodeError = gm::native::mtl::make_native_objc_error(
                4, _committed ? @"encodeWaitForEvent called on committed command buffer"
                              : @"encodeWaitForEvent cannot be called while an encoder is active");
        }
        return;
    }
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitEvent;
    batch.event = static_cast<GarnetNativeEvent *>(event);
    batch.syncValue = value;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendSignalFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::SignalFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (void)gmAppendWaitFence:(id)fence generation:(uint64_t)gen {
    if (!fence || ![fence isKindOfClass:[GarnetNativeFence class]] || gen == 0ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::WaitFence;
    batch.fence = static_cast<GarnetNativeFence *>(fence);
    batch.syncValue = gen;
    _batches.push_back(std::move(batch));
}

- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore {
    return _core;
}

- (void)gmAppendExternalBatch:(NSError * _Nullable (^)(void))block {
    if (!block) {
        return;
    }
    std::lock_guard<std::mutex> lock(_stateMutex);
    gm::native::mtl::ExecBatch batch;
    batch.kind = gm::native::mtl::ExecBatchKind::External;
    batch.externalBlock = [block copy];
    _batches.push_back(std::move(batch));
}

- (void)gmAppendPendingDrawable:(id)drawable atTime:(CFTimeInterval)presentationTime {
    std::lock_guard<std::mutex> lock(_stateMutex);
    _pendingDrawables.push_back({drawable, presentationTime});
}

- (BOOL)gmAllocateTransientBytes:(const void *)bytes
                          length:(uint64_t)length
                        outGpuVA:(uint64_t &)outVA
                           error:(NSError * _Nullable * _Nullable)error {
    outVA = 0ull;
    if (!bytes || length == 0ull) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"setBytes staging requires non-empty bytes");
        }
        return NO;
    }
    if (!_core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core is null");
        }
        return NO;
    }

    /* Fast-path: sub-allocate a 256B-aligned slice from the bounded staging ring,
     * reclaimed strictly after this CB's retire_seq completes on GPU. */
    if (length <= gm::native::mtl::kStagingRingMaxSliceBytes) {
        std::lock_guard<std::mutex> sLock(_core->stagingMutex);
        if (gm::native::mtl::ensure_staging_ring(*_core)) {
            gm::native::NativeStagingRing::Slice slice{};
            if (_core->stagingRing.try_alloc(length, _core->retiredStagingGen, slice)) {
                auto *dst = static_cast<uint8_t *>(_core->stagingRingBO.cpu) + slice.offset;
                std::memcpy(dst, bytes, static_cast<size_t>(length));
                __atomic_thread_fence(__ATOMIC_RELEASE);
                outVA = _core->stagingRingBO.gpu_va + slice.offset;
                std::lock_guard<std::mutex> lock(_stateMutex);
                _transientSliceTickets.push_back(slice.ticket_id);
                return YES;
            }
        }
    }

    /* Overflow fallback: standalone BO retained until gmFinishWithError: after GPU completion. */
    gm::native::NativeBuffer bo = {};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->alloc_buffer(length, false, bo, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"setBytes staging alloc failed: %s", err.c_str()]);
            }
            return NO;
        }
    }
    if (!bo.cpu) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(bo);
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"setBytes staging buffer not mapped");
        }
        return NO;
    }
    std::memcpy(bo.cpu, bytes, static_cast<size_t>(length));
    __atomic_thread_fence(__ATOMIC_RELEASE);
    outVA = bo.gpu_va;

    std::lock_guard<std::mutex> lock(_stateMutex);
    _transientBuffers.push_back(bo);
    return YES;
}

- (BOOL)gmRetainResidencySnapshot:(NSArray *)snapshot {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_committed) return NO;
    _inFlightRetainedObjects.push_back(snapshot);
    return YES;
}

- (void)gmRecordEncodeError:(NSError *)error {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (!_encodeError) {
        _encodeError = error;
    }
}

- (void)gmAppendComputeBarrier {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute) return;
    _batches.emplace_back().kind = gm::native::mtl::ExecBatchKind::ComputeBarrier;
}

- (void)gmAppendComputeDispatch:(gm::native::mtl::ComputeDispatchItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    const bool split =
        _batches.empty() ||
        _batches.back().kind != gm::native::mtl::ExecBatchKind::Compute ||
        gm::native::mtl::batch_has_same_bo_diff_offset(_batches.back().dispatchBindings,
                                                       item.bindingRefs);
    if (split) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::Compute;
        _batches.push_back(std::move(batch));
    }
    auto &batch = _batches.back();
    batch.dispatchBindings.push_back(item.bindingRefs);
    batch.dispatches.push_back(std::move(item));
}

- (void)gmAppendBlitCopy:(gm::native::mtl::BlitCopyItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitCopy) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitCopy;
        _batches.push_back(std::move(batch));
    }
    _batches.back().copies.push_back(std::move(item));
}

- (void)gmAppendBlitFill:(gm::native::mtl::BlitFillItem)item {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_batches.empty() || _batches.back().kind != gm::native::mtl::ExecBatchKind::BlitFill) {
        gm::native::mtl::ExecBatch batch;
        batch.kind = gm::native::mtl::ExecBatchKind::BlitFill;
        _batches.push_back(std::move(batch));
    }
    _batches.back().fills.push_back(std::move(item));
}

- (BOOL)gmIsEncoderActive:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return (_activeEncoder == encoder);
}

- (void)gmEndActiveEncoder:(id)encoder {
    std::lock_guard<std::mutex> lock(_stateMutex);
    if (_activeEncoder == encoder) {
        _activeEncoder = nil;
    }
}

- (void)gmAppendPrebuiltKernelDispatch:(const gm::native::NativeCompiledKernel &)kernel
                                 local:(const uint32_t *)local
                                groups:(const uint32_t *)groups
                             bufferVAs:(const std::vector<uint64_t> &)bufferVAs
                           bindingRefs:(const std::vector<gm::native::mtl::BindingRef> &)refs
                       retainedBuffers:(const std::vector<GarnetNativeBuffer *> &)retained
                              usedWmma:(BOOL)usedWmma {
    gm::native::mtl::ComputeDispatchItem item;
    item.hasPrebuiltKernel = true;
    item.prebuiltKernel = kernel;
    item.local[0] = local[0];
    item.local[1] = local[1];
    item.local[2] = local[2];
    item.groups[0] = groups[0];
    item.groups[1] = groups[1];
    item.groups[2] = groups[2];
    item.bufferVAs = bufferVAs;
    item.bindingRefs = refs;
    item.retainedBuffers = retained;
    if (usedWmma) {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _wmmaDispatchCount += 1u;
    }
    [self gmAppendComputeDispatch:std::move(item)];
}

- (uint32_t)gmWmmaDispatchCount {
    std::lock_guard<std::mutex> lock(_stateMutex);
    return _wmmaDispatchCount;
}

- (void)gmFinishWithError:(nullable NSError *)err {
    std::vector<void (^)(id)> handlers;
    std::vector<gm::native::mtl::PendingDrawable> drawables;
    std::vector<gm::native::mtl::ExecBatch> leftover;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _error = err;
        _status = err ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted;
        _scheduled = YES;
        leftover.swap(_batches);
        drawables.swap(_pendingDrawables);
    }

    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (const auto &b : leftover) {
            if (b.kind == gm::native::mtl::ExecBatchKind::SignalEvent && b.event) {
                [b.event gmPoisonWithReason:reason];
            } else if (b.kind == gm::native::mtl::ExecBatchKind::SignalFence && b.fence) {
                [b.fence gmPoisonWithReason:reason];
            }
        }
    }

    /* Present drawables (including IOSurface sync + presentedHandlers) strictly AFTER
     * GPU completion and BEFORE releasing retained resources or waking waitUntilCompleted
     * so callers see synced IOSurface bytes and presented state (M5 render invariant). */
    if (!err) {
        for (const auto &pd : drawables) {
            if (!pd.drawable) continue;
            if ([pd.drawable isKindOfClass:[GarnetNativeDrawable class]]) {
                GarnetNativeDrawable *gd = static_cast<GarnetNativeDrawable *>(pd.drawable);
                [gd gmCompletePresentAtTime:(pd.presentTime > 0.0) ? pd.presentTime : CACurrentMediaTime()];
            } else if ([pd.drawable respondsToSelector:@selector(present)]) {
                [pd.drawable present];
            }
        }
    }

    /* Release transient BOs, staging ring slices, and retained ObjC resources only
     * strictly AFTER GPU completion and drawable presentation. */
    if (_retirementUnconfirmed) {
        // Completion was not proven. Keep this command's BOs, images, and
        // staging generation alive instead of returning live addresses for reuse.
        (void)CFBridgingRetain(self);
    } else {
        [self gmReleaseTransientBuffers];
    }

    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        handlers.swap(_completedHandlers);
    }
    for (auto &fn : handlers) {
        if (fn) {
            fn(self);
        }
    }

    std::vector<void (^)(id)> lateHandlers;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        _completed = YES;
        lateHandlers.swap(_completedHandlers);
    }
    _stateCV.notify_all();

    for (auto &fn : lateHandlers) {
        if (fn) {
            fn(self);
        }
    }
}

- (NSError * _Nullable)gmWaitTickets:(const std::vector<gm::native::mtl::PendingGpuTicket> &)tickets
                           timeoutNS:(uint64_t)timeoutNS {
    if (tickets.empty()) return nil;
    if (!_core || !_core->runner) {
        _retirementUnconfirmed = YES;
        return gm::native::mtl::make_native_objc_error(4, @"runner unavailable while retiring GPU work");
    }
    for (const auto &t : tickets) {
        std::string werr;
        /* Never hold _core->runnerMutex across GPU waits so pipelined submits cannot deadlock. */
        const bool ok = t.isSdma ? _core->runner->wait_sdma_seqno(t.seqno, timeoutNS, werr)
                                 : _core->runner->wait_seqno(t.seqno, timeoutNS, werr);
        if (!ok) {
            _retirementUnconfirmed = YES;
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"async %s wait failed: %s",
                                              t.isSdma ? "SDMA" : "compute", werr.c_str()]);
        }
    }
    return nil;
}

- (void)gmFinalizeCompletionSignals:(const gm::native::mtl::PendingAsyncCompletion &)pending
                              error:(nullable NSError *)err {
    if (err) {
        NSString *reason = err.localizedDescription ?: @"command buffer failed";
        for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : pending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        return;
    }
    for (GarnetNativeEvent *ev : pending.kernelSignaledEvents) {
        if (ev) [ev gmSyncFromKernelTimelineLive:YES];
    }
    for (const auto &p : pending.hostSignalEvents) {
        if (p.first) (void)[p.first gmSignalValue:p.second error:nil];
    }
    for (const auto &p : pending.hostSignalFences) {
        if (p.first) [p.first gmMarkCompletedGeneration:p.second];
    }
}

- (NSError * _Nullable)gmSubmitBatches:(gm::native::mtl::PendingAsyncCompletion &)outPending {
    outPending = {};
    std::vector<gm::native::mtl::ExecBatch> work;
    // The submit queue is the sole writer until completion polling starts.
    // A later batch can fail after an earlier batch has already reached the GPU.
    auto &retainList = _inFlightRetainedObjects;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        work.swap(_batches);
        for (const auto &pd : _pendingDrawables) {
            if (pd.drawable) {
                retainList.push_back(pd.drawable);
            }
        }
    }

    GarnetNativeCommandQueue *queue = self.commandQueue;
    gm::native::NativeTimelineBackendOps tlOps{};
    const gm::native::NativeTimelineRoPage *tlRoPage = nullptr;
    bool hasKernelTimelineDag = false;
    if (_core) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner && _core->runner->is_initialized()) {
            tlOps = _core->runner->timeline_backend();
            tlRoPage = _core->runner->timeline_ro_page();
            hasKernelTimelineDag = (tlOps.create != nullptr && tlOps.submit_timeline != nullptr);
        }
    }

    std::vector<gm::native::NativeTimelineSubmitWait> pendingKernelWaits;
    std::vector<std::pair<GarnetNativeEvent *, uint64_t>> pendingHostWaits;

    auto retainObj = [&](id obj) {
        if (obj) {
            retainList.push_back(obj);
        }
    };

    auto recordTicket = [&](bool sdma, uint64_t seq, gm::native::NativeSubmitResult &result) {
        // A synchronous wait can fail after submission has returned a ticket.
        if (seq) {
            outPending.tickets.push_back({sdma, seq});
        } else if (result.ok) {
            _retirementUnconfirmed = YES;
            result.ok = false;
            result.error = "missing GPU retirement ticket";
        }
    };

    auto poisonAllRemaining = [&](size_t idx, NSError *err) {
        NSString *reason = err.localizedDescription ?: @"prior batch failed";
        for (GarnetNativeEvent *ev : outPending.kernelSignaledEvents) {
            if (ev) [ev gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalEvents) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        for (const auto &p : outPending.hostSignalFences) {
            if (p.first) [p.first gmPoisonWithReason:reason];
        }
        [self gmPoisonRemainingSignalsIn:work afterIndex:idx error:err];
    };

    auto flushPendingHostWaits = [&]() -> NSError * {
        for (const auto &pw : pendingHostWaits) {
            if (!pw.first) continue;
            NSError *waitErr = nil;
            const auto wr = [pw.first gmWaitForValue:pw.second
                                           timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                               error:&waitErr];
            if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                return waitErr ?: gm::native::mtl::make_native_objc_error(4, @"event wait failed");
            }
        }
        pendingHostWaits.clear();
        return nil;
    };

    auto flushPendingTicketsNow = [&]() -> NSError * {
        if (outPending.tickets.empty()) {
            return nil;
        }
        NSError *werr = [self gmWaitTickets:outPending.tickets timeoutNS:outPending.timeoutNS];
        if (!werr) {
            [self gmFinalizeCompletionSignals:outPending error:nil];
        }
        outPending.tickets.clear();
        outPending.kernelSignaledEvents.clear();
        outPending.hostSignalEvents.clear();
        outPending.hostSignalFences.clear();
        return werr;
    };

    auto flushKernelWaitsForNonTimelineEngine = [&]() -> NSError * {
        for (const auto &kw : pendingKernelWaits) {
            if (!kw.event) continue;
            const auto ws = kw.event->wait(kw.value, outPending.timeoutNS, nullptr);
            if (ws != gm::native::TimelineWaitStatus::Satisfied) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"timeline wait before non-timeline op failed (%u)",
                                                  static_cast<unsigned>(ws)]);
            }
        }
        pendingKernelWaits.clear();
        return nil;
    };

    for (size_t batchIdx = 0; batchIdx < work.size(); ++batchIdx) {
        const auto &batch = work[batchIdx];
        if (batch.kind == gm::native::mtl::ExecBatchKind::WaitEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (hasKernelTimelineDag &&
                    [batch.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                    gm::native::NativeTimelineEvent *ke = [batch.event gmKernelTimelineEvent];
                    if (ke) {
                        pendingKernelWaits.push_back({ke, batch.syncValue, 0u});
                        continue;
                    }
                }
                pendingHostWaits.push_back({batch.event, batch.syncValue});
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::SignalEvent) {
            if (batch.event) {
                retainObj(batch.event);
                if (outPending.tickets.empty()) {
                    if (NSError *he = flushPendingHostWaits()) {
                        poisonAllRemaining(batchIdx, he);
                        return he;
                    }
                    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                        poisonAllRemaining(batchIdx, ke);
                        return ke;
                    }
                    NSError *sigErr = nil;
                    if (![batch.event gmSignalValue:batch.syncValue error:&sigErr]) {
                        NSError *ret = sigErr ?: gm::native::mtl::make_native_objc_error(4, @"signal event failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                } else {
                    outPending.hostSignalEvents.push_back({batch.event, batch.syncValue});
                }
            }
            continue;
        }

        if (batch.kind == gm::native::mtl::ExecBatchKind::Compute) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            /* Preserve same-queue SDMA -> Compute ordering without blocking unrelated queues. */
            if (queue) {
                const uint64_t prevSdma = [queue gmLastSdmaSeq];
                if (prevSdma != 0ull) {
                    std::string serr;
                    if (!_core->runner->wait_sdma_seqno(prevSdma, outPending.timeoutNS, serr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"SDMA->Compute barrier failed: %s", serr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastSdmaSeq:0ull];
                }
            }

            std::vector<gm::native::NativeCompiledKernel> kernels;
            std::vector<gm::native::NativeCompiledKernel> partialKernels;
            std::vector<uint8_t> hasPartial(batch.dispatches.size(), 0u);
            kernels.resize(batch.dispatches.size());
            partialKernels.resize(batch.dispatches.size());
            bool anyPartial = false;
            std::vector<GarnetNativeSparseTexture *> sparseTextures;

            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                retainObj(item.pipeline);
                for (GarnetNativeBuffer *rb : item.retainedBuffers) {
                    retainObj(rb);
                }
                for (GarnetNativeTexture *tex : item.textures) {
                    if ([tex isAliasable] || [tex.parentTexture isAliasable]) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(5, @"compute texture became aliasable");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    retainObj(tex);
                }
                for (auto tex : item.sparseTextures) {
                    sparseTextures.push_back(tex);
                    retainObj(tex);
                }
                if (item.hasPrebuiltKernel) {
                    kernels[i] = item.prebuiltKernel;
                    continue;
                }
                NSError *compErr = nil;
                if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                    partial:NO
                                                  outKernel:kernels[i]
                                                      error:&compErr]) {
                    NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(3, @"pipeline compile failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (item.useDispatchThreads && item.isNonUniform) {
                    if (![item.pipeline gmGetKernelForLocalSize:item.local
                                                        partial:YES
                                                      outKernel:partialKernels[i]
                                                          error:&compErr]) {
                        NSError *ret = compErr ?: gm::native::mtl::make_native_objc_error(
                            3, @"partial threadgroup variant compile failed");
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    hasPartial[i] = 1u;
                    anyPartial = true;
                }
            }

            std::vector<gm::native::NativeDispatchSpec> specs;
            specs.reserve(batch.dispatches.size());
            for (size_t i = 0; i < batch.dispatches.size(); ++i) {
                const auto &item = batch.dispatches[i];
                gm::native::NativeDispatchSpec spec;
                spec.kernel = &kernels[i];
                spec.partial_kernel = hasPartial[i] ? &partialKernels[i] : nullptr;
                spec.threads[0] = item.local[0];
                spec.threads[1] = item.local[1];
                spec.threads[2] = item.local[2];
                spec.groups[0] = item.groups[0];
                spec.groups[1] = item.groups[1];
                spec.groups[2] = item.groups[2];
                spec.use_dispatch_threads = item.useDispatchThreads;
                spec.dispatch_threads[0] = item.grid[0];
                spec.dispatch_threads[1] = item.grid[1];
                spec.dispatch_threads[2] = item.grid[2];
                spec.custom_stage_table_va = item.imageTableVA;
                spec.buffer_vas = item.bufferVAs;
                spec.buffer_access_flags.assign(
                    item.bufferVAs.size(),
                    GM_NATIVE_HAZARD_ACCESS_READ | GM_NATIVE_HAZARD_ACCESS_WRITE);
                specs.push_back(std::move(spec));
            }

            gm::native::NativeSubmitOptions opts;
            opts.partial_tg_override = anyPartial ? 1 : -1;
            // The runner tracks buffer VAs only. Preserve RAW/WAW ordering for
            // image views with the conservative per-dispatch cache barrier.
            if (std::any_of(specs.begin(), specs.end(), [](const auto &d) { return d.custom_stage_table_va != 0; }))
                opts.hazard_track_override = 0;
            opts.waits.swap(pendingKernelWaits);

            /* Fuse immediately following kernel-timeline SignalEvents onto RDNA4_SEL_SUBMIT_TIMELINE. */
            if (hasKernelTimelineDag) {
                while (batchIdx + 1u < work.size() &&
                       work[batchIdx + 1u].kind == gm::native::mtl::ExecBatchKind::SignalEvent &&
                       opts.signals.size() < gm::native::kTimelineMaxDeps) {
                    const auto &sigB = work[batchIdx + 1u];
                    if (sigB.event &&
                        [sigB.event gmBindKernelTimeline:tlOps roPage:tlRoPage error:nil]) {
                        gm::native::NativeTimelineEvent *ke = [sigB.event gmKernelTimelineEvent];
                        if (ke) {
                            retainObj(sigB.event);
                            opts.signals.push_back({ke, sigB.syncValue, 0u});
                            outPending.kernelSignaledEvents.push_back(sigB.event);
                            ++batchIdx;
                            continue;
                        }
                    }
                    break;
                }
            }

            gm::native::NativeSubmitResult res;
            uint64_t seq = 0ull;
            auto submit = [&]() {
                std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                return _core->runner->run_dispatches_async(specs, opts, seq);
            };
            res = sparseTextures.empty() ? submit() :
                gm::native::mtl::submit_sparse_images(sparseTextures, submit, seq);
            recordTicket(false, seq, res);
            if (!res.ok) {
                NSError *ret = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"UMQ dispatch failed: %s", res.error.c_str()]);
                poisonAllRemaining(batchIdx, ret);
                return ret;
            }
            if (queue) {
                [queue gmSetLastComputeSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitCopy) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            /* Preserve same-queue Compute -> SDMA ordering. */
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

            std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
            for (const auto &c : batch.copies) {
                retainObj(c.srcBuf);
                retainObj(c.dstBuf);
                uint64_t rem = c.size;
                uint64_t sVA = c.srcVA;
                uint64_t dVA = c.dstVA;
                while (rem > 0ull) {
                    const uint64_t chunk = std::min<uint64_t>(rem, GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES);
                    sdmaOps.push_back({sVA, dVA, chunk});
                    sVA += chunk;
                    dVA += chunk;
                    rem -= chunk;
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch) {
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                        sdmaOps.clear();
                    }
                }
            }
            if (!sdmaOps.empty()) {
                uint64_t seq = 0ull;
                gm::native::NativeSubmitResult res;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                }
                recordTicket(true, seq, res);
                if (!res.ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"SDMA copy failed: %s", res.error.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                if (queue) [queue gmSetLastSdmaSeq:seq];
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::BlitFill) {
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (queue) {
                const uint64_t prevComp = [queue gmLastComputeSeq];
                if (prevComp != 0ull) {
                    std::string cerr;
                    if (!_core->runner->wait_seqno(prevComp, outPending.timeoutNS, cerr)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"Compute->SDMA barrier failed: %s", cerr.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                    [queue gmSetLastComputeSeq:0ull];
                }
            }

            for (const auto &f : batch.fills) {
                retainObj(f.dstBuf);
                const uint64_t patBytes = gm::native::mtl::choose_fill_pattern_bytes(f.size);
                gm::native::NativeBuffer patBO = {};
                std::string err;
                {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    if (!_core->runner->alloc_buffer(patBytes, false, patBO, err)) {
                        NSError *ret = gm::native::mtl::make_native_objc_error(
                            4, [NSString stringWithFormat:@"fillBuffer pattern alloc failed: %s",
                                                          err.c_str()]);
                        poisonAllRemaining(batchIdx, ret);
                        return ret;
                    }
                }
                if (!patBO.cpu) {
                    std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                    _core->runner->free_buffer(patBO);
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        4, @"fillBuffer pattern buffer not CPU-mapped");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
                std::memset(patBO.cpu, f.value, static_cast<size_t>(patBytes));
                __atomic_thread_fence(__ATOMIC_RELEASE);

                /* Retain pattern BO until gmFinishWithError: strictly AFTER GPU completion. */
                {
                    std::lock_guard<std::mutex> lock(_stateMutex);
                    _transientBuffers.push_back(patBO);
                }

                std::vector<gm::native::mtl::SdmaCopyChunk> chunks;
                const auto pst = gm::native::mtl::plan_fill_chunks(
                    f.dstVA, patBO.gpu_va, f.size, patBytes, chunks, err);
                if (pst != gm::native::mtl::MtlStatus::Ok) {
                    NSError *ret = gm::native::mtl::make_native_objc_error(
                        gm::native::mtl::status_to_err_code(pst),
                        [NSString stringWithUTF8String:err.c_str()]);
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }

                std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> sdmaOps;
                for (size_t i = 0; i < chunks.size(); ++i) {
                    sdmaOps.push_back({chunks[i].src_va, chunks[i].dst_va, chunks[i].byte_count});
                    if (sdmaOps.size() >= gm::native::mtl::kMaxSdmaCopiesPerBatch ||
                        i + 1u == chunks.size()) {
                        uint64_t seq = 0ull;
                        gm::native::NativeSubmitResult res;
                        {
                            std::lock_guard<std::mutex> runLock(_core->runnerMutex);
                            res = _core->runner->run_sdma_copies_async(sdmaOps, outPending.timeoutNS, seq);
                        }
                        sdmaOps.clear();
                        recordTicket(true, seq, res);
                        if (!res.ok) {
                            NSError *ret = gm::native::mtl::make_native_objc_error(
                                4, [NSString stringWithFormat:@"SDMA fill copy failed: %s",
                                                              res.error.c_str()]);
                            poisonAllRemaining(batchIdx, ret);
                            return ret;
                        }
                        if (queue) [queue gmSetLastSdmaSeq:seq];
                    }
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::External ||
                   batch.kind == gm::native::mtl::ExecBatchKind::ComputeBarrier) {
            // End the IB, drain its tickets and start the next IB with full cache invalidation.
            if (NSError *he = flushPendingHostWaits()) {
                poisonAllRemaining(batchIdx, he);
                return he;
            }
            if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
                poisonAllRemaining(batchIdx, ke);
                return ke;
            }
            if (NSError *te = flushPendingTicketsNow()) {
                poisonAllRemaining(batchIdx, te);
                return te;
            }
            if (batch.externalBlock) {
                NSError *extErr = batch.externalBlock();
                if (extErr) {
                    poisonAllRemaining(batchIdx, extErr);
                    return extErr;
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::SignalFence) {
            if (batch.fence) {
                retainObj(batch.fence);
                if (outPending.tickets.empty()) {
                    [batch.fence gmMarkCompletedGeneration:batch.syncValue];
                } else {
                    outPending.hostSignalFences.push_back({batch.fence, batch.syncValue});
                }
            }
        } else if (batch.kind == gm::native::mtl::ExecBatchKind::WaitFence) {
            if (batch.fence) {
                retainObj(batch.fence);
                if (NSError *te = flushPendingTicketsNow()) {
                    poisonAllRemaining(batchIdx, te);
                    return te;
                }
                NSError *waitErr = nil;
                const auto wr = [batch.fence gmWaitForGeneration:batch.syncValue
                                                       timeoutMS:gm::native::mtl::kDefaultSyncWaitTimeoutMS
                                                           error:&waitErr];
                if (wr != gm::native::mtl::EventWaitResult::Satisfied) {
                    NSError *ret = waitErr ?: gm::native::mtl::make_native_objc_error(4, @"fence wait failed");
                    poisonAllRemaining(batchIdx, ret);
                    return ret;
                }
            }
        }
    }

    if (NSError *he = flushPendingHostWaits()) {
        poisonAllRemaining(work.size(), he);
        return he;
    }
    if (NSError *ke = flushKernelWaitsForNonTimelineEngine()) {
        poisonAllRemaining(work.size(), ke);
        return ke;
    }

    return nil;
}

- (void)gmPoisonRemainingSignalsIn:(const std::vector<gm::native::mtl::ExecBatch> &)work
                        afterIndex:(size_t)idx
                             error:(NSError *)err {
    NSString *reason = err.localizedDescription ?: @"prior batch failed";
    for (size_t j = idx; j < work.size(); ++j) {
        if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalEvent && work[j].event) {
            [work[j].event gmPoisonWithReason:reason];
        } else if (work[j].kind == gm::native::mtl::ExecBatchKind::SignalFence && work[j].fence) {
            [work[j].fence gmPoisonWithReason:reason];
        }
    }
}

- (void)commit {
    NSError *immediateErr = nil;
    GarnetNativeCommandQueue *queue = self.commandQueue;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_committed) {
            return;
        }
        _committed = YES;
        if (_activeEncoder != nil) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commit called while a command encoder is still active");
        } else if (_encodeError) {
            immediateErr = _encodeError;
        } else if (!queue) {
            immediateErr = gm::native::mtl::make_native_objc_error(
                4, @"commandQueue released before commit");
        } else {
            _status = MTLCommandBufferStatusCommitted;
        }
    }

    if (immediateErr) {
        [self gmFinishWithError:immediateErr];
        return;
    }

    /* Retain committed residency-set snapshots until GPU retirement; fail on aliasable entries. */
    {
        NSMutableArray<GarnetNativeResidencySet *> *allSets = [NSMutableArray array];
        NSArray<GarnetNativeResidencySet *> *qSets = [queue gmResidencySetsSnapshot];
        if (qSets.count) [allSets addObjectsFromArray:qSets];
        if (_residencySets) {
            @synchronized (_residencySets) {
                if (_residencySets.count) [allSets addObjectsFromArray:_residencySets.allObjects];
            }
        }
        std::vector<id> extraRetain;
        for (GarnetNativeResidencySet *rs in allSets) {
            NSArray *snap = [rs gmSnapshot];
            if (!snap) {
                [self gmFinishWithError:gm::native::mtl::make_native_objc_error(
                    5, @"residency set contains aliasable allocation at commit")];
                return;
            }
            for (id obj in snap) {
                extraRetain.push_back(obj);
                if ([obj isKindOfClass:GarnetNativeHeap.class]) {
                    for (id child in [(GarnetNativeHeap *)obj gmLiveChildren]) {
                        extraRetain.push_back(child);
                    }
                }
            }
        }
        if (!extraRetain.empty()) {
            std::lock_guard<std::mutex> lock(_stateMutex);
            _inFlightRetainedObjects.insert(_inFlightRetainedObjects.end(),
                                             extraRetain.begin(), extraRetain.end());
        }
    }

    /* Bind any staged setBytes: ring slices to a monotonic retirement generation before submit. */
    if (_core) {
        std::vector<uint64_t> sliceTickets;
        {
            std::lock_guard<std::mutex> lock(_stateMutex);
            sliceTickets = _transientSliceTickets;
        }
        if (!sliceTickets.empty()) {
            std::lock_guard<std::mutex> sLock(_core->stagingMutex);
            const uint64_t gen = _core->nextStagingGen++;
            _core->pendingStagingGens.push_back(gen);
            for (uint64_t tid : sliceTickets) {
                _core->stagingRing.mark_submitted(tid, gen);
            }
            std::lock_guard<std::mutex> lock(_stateMutex);
            _stagingSubmitGen = gen;
        }
    }

    GarnetNativeCommandBuffer *strongSelf = self;
    dispatch_async([queue gmExecQueue], ^{
        gm::native::mtl::PendingAsyncCompletion pending;
        NSError *submitErr = [strongSelf gmSubmitBatches:pending];
        if (submitErr) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinishWithError:waitErr ?: submitErr];
            return;
        }

        /* Mark Scheduled strictly once submitted to UMQ/timeline (before GPU completion). */
        {
            std::lock_guard<std::mutex> lock(strongSelf->_stateMutex);
            strongSelf->_scheduled = YES;
            strongSelf->_status = MTLCommandBufferStatusScheduled;
        }
        strongSelf->_stateCV.notify_all();

        const bool forceSync = gm::native::native_sync_submit_enabled();
        if (pending.tickets.empty() || forceSync) {
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
            return;
        }

        /* Decouple GPU completion polling off _execQueue so subsequent commits pipeline freely. */
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSError *waitErr = [strongSelf gmWaitTickets:pending.tickets timeoutNS:pending.timeoutNS];
            [strongSelf gmFinalizeCompletionSignals:pending error:waitErr];
            [strongSelf gmFinishWithError:waitErr];
        });
    });
}

- (void)waitUntilScheduled {
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _scheduled || _completed; });
}

- (void)waitUntilCompleted {
    std::unique_lock<std::mutex> lock(_stateMutex);
    if (!_committed) {
        return;
    }
    _stateCV.wait(lock, [&]() { return _completed; });
}

- (void)addCompletedHandler:(void (^)(id commandBuffer))block {
    if (!block) {
        return;
    }
    void (^copyBlock)(id) = [block copy];
    bool alreadyDone = false;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (_completed) {
            alreadyDone = true;
        } else {
            _completedHandlers.push_back(copyBlock);
        }
    }
    if (alreadyDone) {
        copyBlock(self);
    }
}

- (void)useResidencySet:(id)residencySet {
    __unsafe_unretained id value = residencySet;
    [self useResidencySets:&value count:1];
}

- (void)useResidencySets:(const id __unsafe_unretained *)residencySets count:(NSUInteger)count {
    NSMutableSet<GarnetNativeResidencySet *> *sets = nil;
    {
        std::lock_guard<std::mutex> lock(_stateMutex);
        if (!_residencySets) _residencySets = [NSMutableSet set];
        sets = _residencySets;
    }
    gmChangeResidencySets(sets, self.device, residencySets, count, true);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeComputeCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeComputeCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    GarnetNativeComputePipelineState *_pipeline;
    gm::native::mtl::SlotBinding _slots[gm::native::mtl::kMaxBufferBindings];
    id _textures[gm::native::kNativeComputeTexDescLimit];
    GarnetNativeSamplerState *_samplers[gm::native::kNativeComputeSampDescLimit];
    uint32_t _maxBoundSlotPlusOne;
    BOOL _ended;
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
    _ended = NO;
    return self;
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
        (texture && ((![texture isKindOfClass:GarnetNativeTexture.class] &&
                      ![texture isKindOfClass:GarnetNativeSparseTexture.class]) ||
                     [(id)texture device] != _device))) {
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
    [_cmdBuf gmAppendComputeBarrier];
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    if (index >= gm::native::mtl::kMaxBufferBindings ||
        (buffer && (![buffer isKindOfClass:[GarnetNativeBuffer class]] ||
                    [(GarnetNativeBuffer *)buffer device] != _device || [(GarnetNativeBuffer *)buffer isAliasable]))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"invalid buffer, device or binding index")];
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
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    auto &slot = _slots[index];
    slot.buffer = gbuf;
    slot.baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    slot.effectiveVA = effVA;
    slot.tensorVA = 0;
    slot.offset = static_cast<uint64_t>(offset);
    slot.length = gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull;
    slot.isTransient = false;
    slot.inlineBytes.clear();
    slot.cpuPtr = (gbuf && [gbuf contents])
                      ? (static_cast<const uint8_t *>([gbuf contents]) + offset)
                      : nullptr;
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
    if (_ended || index >= _maxBoundSlotPlusOne || !_slots[index].buffer ||
        _slots[index].effectiveVA != desc.address ||
        !mtl_data_type_to_air_fc(type, airType, bytes) || bytes != desc.element_bytes ||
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

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended) {
        return;
    }
    std::string err;
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"invalid setBytes index")];
        return;
    }
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index),
        bytes != nullptr,
        static_cast<uint64_t>(length),
        err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    uint64_t gpuVA = 0ull;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes
                                    length:static_cast<uint64_t>(length)
                                  outGpuVA:gpuVA
                                     error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"setBytes transient upload failed")];
        return;
    }

    auto &slot = _slots[index];
    slot.buffer = nil;
    slot.baseVA = gpuVA;
    slot.effectiveVA = gpuVA;
    slot.tensorVA = 0;
    slot.offset = 0ull;
    slot.length = static_cast<uint64_t>(length);
    slot.isTransient = true;
    slot.inlineBytes.assign(static_cast<const uint8_t *>(bytes),
                            static_cast<const uint8_t *>(bytes) + length);
    slot.cpuPtr = slot.inlineBytes.data();
    if (index + 1u > _maxBoundSlotPlusOne) {
        _maxBoundSlotPlusOne = static_cast<uint32_t>(index + 1u);
    }
}

- (NSError *)gmSnapshotImages:(gm::native::mtl::ComputeDispatchItem &)item {
    using namespace gm::native;
    using mtl::make_native_objc_error;
    const auto resources = [_pipeline gmFunction].gmComputeResources;
    if (resources.unsupported)
        return make_native_objc_error(1, @"unsupported compute resource layout");
    if (!resources.hasImages) return nil;

    auto core = [_cmdBuf gmCore];
    mtl::ComputeImageTable table;
    if (!core || !core->runner ||
        !table.init(item.bufferVAs.data(), _maxBoundSlotPlusOne, core->runner->zero_page_va(),
                    item.local, item.groups, item.grid))
        return make_native_objc_error(5, @"invalid image dispatch table");
    for (size_t i = 0; i < _maxBoundSlotPlusOne; ++i)
        table.setLength(i, (resources.tensors.descriptorMask & (1u << i))
                               ? sizeof(NativeTensorGpuDescriptor) : _slots[i].length - _slots[i].offset);

    NSError *error = nil;
    for (size_t i = 0; i < kNativeComputeTexDescLimit; ++i) {
        const uint8_t access = resources.textureAccess[i];
        if (!access) continue;
        id texObject = _textures[i];
        const NSUInteger required = ((access & 1) ? MTLTextureUsageShaderRead : 0) |
                                    ((access & 2) ? MTLTextureUsageShaderWrite : 0);
        if ([texObject isKindOfClass:GarnetNativeSparseTexture.class]) {
            GarnetNativeSparseTexture *sparse = static_cast<GarnetNativeSparseTexture *>(texObject);
            uint32_t desc[8];
            if ((sparse.usage && (sparse.usage & required) != required) ||
                ![sparse gmBuildSqImgRsrc:desc error:&error] ||
                !write_texture_descriptor(table.bytes, sizeof(table.bytes), i, desc))
                return error ?: make_native_objc_error(5, @"invalid sparse compute texture");
            item.sparseTextures.push_back(sparse);
            continue;
        }
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(texObject);
        if (!tex || tex.textureType != MTLTextureType2D || tex.sampleCount != 1 || tex.framebufferOnly ||
            tex.iosurface || [tex isAliasable] || [tex.parentTexture isAliasable] ||
            (tex.usage && (tex.usage & required) != required) ||
            ((access & 2) && ([tex gmValidatedDesc].is_depth || [tex gmValidatedDesc].is_stencil)))
            return make_native_objc_error(5, [NSString stringWithFormat:@"missing or incompatible texture %zu", i]);
        uint32_t desc[8];
        if (![tex gmBuildSqImgRsrc:desc error:&error] ||
            !write_texture_descriptor(table.bytes, sizeof(table.bytes), i, desc))
            return error ?: make_native_objc_error(4, @"invalid compute texture descriptor");
        item.textures.push_back(tex);
    }
    for (size_t i = 0; i < kNativeComputeSampDescLimit; ++i) {
        if (!(resources.samplerMask & (1u << i))) continue;
        if (!_samplers[i]) return make_native_objc_error(5, @"missing compute sampler");
        uint32_t desc[4];
        [_samplers[i] gmCopySqImgSamp:desc];
        if (!write_sampler_descriptor(table.bytes, sizeof(table.bytes), i, desc))
            return make_native_objc_error(4, @"invalid compute sampler descriptor");
    }
    if (resources.hasInlineSamplers) {
        gm::native::NativeSamplerDesc desc;
        uint32_t words[4] = {};
        std::string samplerError;
        if (!core->surfaceCtx.build_sampler_descriptor(desc, words, samplerError))
            return make_native_objc_error(4, [NSString stringWithUTF8String:samplerError.c_str()]);
        constexpr size_t inlineOffset = kNativeComputeSampDescBase +
            (gm::air::kGmInlineSamplerSlotBase - gm::air::kGmSamplerSlotBase) * kNativeComputeSampDescStride;
        std::memcpy(table.bytes + inlineOffset, words, sizeof(words));
    }
    if (![_cmdBuf gmAllocateTransientBytes:table.bytes length:sizeof(table.bytes)
                                  outGpuVA:item.imageTableVA error:&error])
        return error ?: make_native_objc_error(4, @"image table allocation failed");
    return nil;
}

- (void)gmSnapshotAndAppendItem:(gm::native::mtl::ComputeDispatchItem &)item {
    item.pipeline = _pipeline;
    item.bufferVAs.resize(_maxBoundSlotPlusOne, 0ull);
    item.bindingRefs.reserve(_maxBoundSlotPlusOne);
    uint32_t tensorMask = 0;
    for (uint32_t i = 0u; i < _maxBoundSlotPlusOne; ++i) {
        const uint64_t tensor = _slots[i].tensorVA;
        if (tensor) tensorMask |= 1u << i;
        item.bufferVAs[i] = tensor ? tensor : _slots[i].effectiveVA;
        if (_slots[i].baseVA != 0ull) {
            item.bindingRefs.push_back(
                {_slots[i].baseVA, _slots[i].offset, _slots[i].length});
        }
        if (_slots[i].buffer) {
            item.retainedBuffers.push_back(_slots[i].buffer);
        }
    }
    if (tensorMask != [_pipeline gmFunction].gmComputeResources.tensors.mask) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, @"missing or stale tensor binding")];
        return;
    }
    if (NSError *error = [self gmSnapshotImages:item]) {
        [_cmdBuf gmRecordEncodeError:error];
        return;
    }
    [_cmdBuf gmAppendComputeDispatch:std::move(item)];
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

    /* MLX Metal 3 WMMA fast-path (default ON outside WindowServer; GARNET_MLX_WMMA=0 disables). */
    if (![_pipeline gmFunction].gmComputeResources.tensors.mask &&
        gm::native::native_ai_wmma_enabled(gm::native::mtl::is_current_process_window_server(),
                                           std::getenv("GARNET_MLX_WMMA"))) {
        gm::native::NativeWmmaKernelMatch match;
        if ([_pipeline gmMatchesMlxWmma:match]) {
            uint32_t boundMask = 0u;
            for (uint32_t i = 0u; i < _maxBoundSlotPlusOne && i < 31u; ++i) {
                if (_slots[i].effectiveVA != 0ull) boundMask |= (1u << i);
            }
            constexpr uint32_t kMlxMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
            if ((boundMask & kMlxMask) == kMlxMask &&
                _slots[4].cpuPtr && _slots[4].length >= sizeof(gm::native::NativeMlxGemmParams)) {
                auto core = [_cmdBuf gmCore];
                gm_native_gpu_profile_t prof{};
                if (core) {
                    std::lock_guard<std::mutex> rl(core->runnerMutex);
                    if (core->runner && core->runner->is_initialized()) {
                        prof = core->runner->gpu_profile();
                    }
                }
                gm::native::NativeWmmaDispatchInput win{};
                win.params_ptr = _slots[4].cpuPtr;
                win.params_len = static_cast<size_t>(_slots[4].length);
                win.orig_grid_x = static_cast<uint32_t>(threadgroupsPerGrid.width);
                win.orig_grid_y = static_cast<uint32_t>(threadgroupsPerGrid.height);
                win.orig_grid_z = static_cast<uint32_t>(threadgroupsPerGrid.depth);
                win.a_va = _slots[0].baseVA;
                win.a_off = _slots[0].offset;
                win.a_len = _slots[0].length;
                win.b_va = _slots[1].baseVA;
                win.b_off = _slots[1].offset;
                win.b_len = _slots[1].length;
                win.d_va = _slots[3].baseVA;
                win.d_off = _slots[3].offset;
                win.d_len = _slots[3].length;
                win.d_aliases_a_or_b = (_slots[3].baseVA == _slots[0].baseVA) ||
                                       (_slots[3].baseVA == _slots[1].baseVA);

                gm::native::NativeWmmaDispatchPlan plan;
                if (gm::native::native_ai_wmma_plan_dispatch(match, prof, win, plan)) {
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
                    if (dtTag != 0xFFu &&
                        [_pipeline gmGetMlxWmmaKernelWithDesc:desc outKernel:wmmaKernel error:&wErr] &&
                        [_cmdBuf gmAllocateTransientBytes:&plan.push
                                                   length:sizeof(plan.push)
                                                 outGpuVA:pushVA
                                                    error:&wErr]) {
                        std::vector<uint64_t> vas = {
                            plan.a_effective_va,
                            plan.b_effective_va,
                            plan.d_effective_va,
                            pushVA,
                        };
                        std::vector<gm::native::mtl::BindingRef> refs = {
                            {_slots[0].baseVA, _slots[0].offset, _slots[0].length},
                            {_slots[1].baseVA, _slots[1].offset, _slots[1].length},
                            {_slots[3].baseVA, _slots[3].offset, _slots[3].length},
                            {pushVA, 0ull, sizeof(plan.push)},
                        };
                        std::vector<GarnetNativeBuffer *> ret;
                        if (_slots[0].buffer) ret.push_back(_slots[0].buffer);
                        if (_slots[1].buffer) ret.push_back(_slots[1].buffer);
                        if (_slots[3].buffer) ret.push_back(_slots[3].buffer);
                        [_cmdBuf gmAppendPrebuiltKernelDispatch:wmmaKernel
                                                          local:plan.threads
                                                         groups:plan.groups
                                                      bufferVAs:vas
                                                    bindingRefs:refs
                                                retainedBuffers:ret
                                                       usedWmma:YES];
                        return;
                    }
                }
            }
        }
    }

    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threadgroups(
        threadgroupsPerGrid.width, threadgroupsPerGrid.height, threadgroupsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

    gm::native::mtl::ComputeDispatchItem item;
    item.local[0] = static_cast<uint32_t>(threadsPerThreadgroup.width);
    item.local[1] = static_cast<uint32_t>(threadsPerThreadgroup.height);
    item.local[2] = static_cast<uint32_t>(threadsPerThreadgroup.depth);
    item.groups[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    item.groups[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    item.groups[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    item.useDispatchThreads = false;
    item.isNonUniform = false;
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

    bool nonUniform = false;
    std::string err;
    const auto st = gm::native::mtl::validate_dispatch_threads(
        threadsPerGrid.width, threadsPerGrid.height, threadsPerGrid.depth,
        threadsPerThreadgroup.width, threadsPerThreadgroup.height, threadsPerThreadgroup.depth,
        static_cast<uint32_t>(_pipeline.maxTotalThreadsPerThreadgroup), nonUniform, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
            [NSString stringWithUTF8String:err.c_str()])];
        return;
    }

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
    [self gmSnapshotAndAppendItem:item];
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

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    [_cmdBuf gmEndActiveEncoder:self];
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeBlitCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeBlitCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    BOOL _ended;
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
    gm::native::mtl::BufferCopyValidation v;
    std::string err;
    const auto st = gm::native::mtl::validate_buf_copy(
        [src gmBaseGpuVA], static_cast<uint64_t>(src.length), static_cast<uint64_t>(sourceOffset),
        [dst gmBaseGpuVA], static_cast<uint64_t>(dst.length), static_cast<uint64_t>(destinationOffset),
        static_cast<uint64_t>(size), v, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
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
    if (options || gm::native::mtl::has_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_stencil_buffer_copy(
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
    if (options || gm::native::mtl::has_stencil_aspect(sourceTexture)) {
        gm::native::mtl::record_stencil_buffer_copy(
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
    if (gm::native::mtl::has_stencil_aspect(sourceTexture) ||
        gm::native::mtl::has_stencil_aspect(destinationTexture)) {
        gm::native::mtl::record_stencil_texture_copy(_cmdBuf, sourceTexture, sourceSlice, sourceLevel, sourceOrigin,
            destinationTexture, destinationSlice, destinationLevel, destinationOrigin, sourceSize);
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
        v, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            gm::native::mtl::status_to_err_code(st),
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

- (void)endEncoding {
    if (_ended) {
        return;
    }
    _ended = YES;
    [_cmdBuf gmEndActiveEncoder:self];
}

@end
