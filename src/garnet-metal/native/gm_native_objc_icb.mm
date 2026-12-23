/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_icb.mm - Pure-native Metal 3 Indirect Command Buffer command
 * recording (384-byte GFX12 compute slots), MTLArgumentEncoder, and pipeline
 * mirror registration. All GPU-side compute ICB slot reads happen on the GPU
 * expander; Private ICB storage is never mapped or read from the CPU.
 */
#import "gm_native_objc_icb.h"
#import "gm_native_objc_rt.h"

#include "gm_air_metadata.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"
#include "gm_native_icb.h"
#include "gm_native_rt_accel_pure.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using gm::air::AirArgKind;
using gm::native::NativeIcbComputeKind;
using gm::native::NativeIcbComputeSlot;

NSError *icb_error(NSInteger code, NSString *detail) {
    return gm::native::mtl::make_native_objc_error(code, detail);
}

bool icb_lds_budget_ok(const std::shared_ptr<gm::native::mtl::GarnetDeviceCore> &core,
                       uint32_t pso_id, bool has_pso, uint32_t dynamic_bytes) {
    if (dynamic_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return false;
    if (!has_pso)
        return gm_native_lds_budget_fits(0ull, dynamic_bytes);
    if (pso_id >= gm::native::kNativeIcbMaxPsoCount)
        return false;
    if (!core)
        return false;
    std::lock_guard<std::mutex> runLock(core->runnerMutex);
    if (core->icbPsoTableBO.gpu_va == 0ull || !core->icbPsoTableBO.cpu ||
        pso_id >= core->icbPsoCount)
        return false;
    const auto *pso = static_cast<const gm::native::NativeIcbComputePsoMirror *>(
                          core->icbPsoTableBO.cpu) +
                      pso_id;
    if ((pso->flags & gm::native::NATIVE_ICB_PSO_FLAG_VALID) == 0u)
        return false;
    const uint32_t static_blocks = (pso->rsrc2 >> 15u) & 0x1FFu;
    if (static_blocks > GM_NATIVE_GFX12_MAX_LDS_BLOCKS ||
        dynamic_bytes > pso->max_lds_bytes)
        return false;
    return gm_native_lds_budget_fits(static_cast<uint64_t>(static_blocks) * 512ull,
                                     dynamic_bytes);
}

uint8_t *mapped_contents(id buffer) {
    if (!buffer || ![buffer isKindOfClass:[GarnetNativeBuffer class]]) return nullptr;
    return static_cast<uint8_t *>([static_cast<GarnetNativeBuffer *>(buffer) contents]);
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeIndirectCommandBuffer
 * ------------------------------------------------------------------------- */

@interface GarnetNativeIndirectCommandBuffer ()
- (nullable id)indirectComputeCommandAtIndex:(NSUInteger)index;
- (nullable id)indirectRenderCommandAtIndex:(NSUInteger)index;
- (void)resetWithRange:(NSRange)range;
@end

@implementation GarnetNativeIndirectCommandBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    uint32_t _maxCommandCount;
    uint32_t _slotStrideBytes;
    uint32_t _commandTypes;
    uint32_t _maxKernelBufferBindCount;
    uint32_t _storageMode;
    BOOL _inheritPipelineState;
    BOOL _inheritBuffers;
    NSString *_label;
    std::mutex _errMutex;
    NSError *_deferredError;
    std::atomic<uint64_t> _cpuReadbackCount;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                      maxCommandCount:(NSUInteger)maxCount
                              options:(NSUInteger)options
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!core || !device) {
        if (error) *error = icb_error(5, @"device core is null");
        return nil;
    }
    if (!descriptor || ![descriptor respondsToSelector:@selector(commandTypes)] ||
        ![descriptor respondsToSelector:@selector(inheritPipelineState)] ||
        ![descriptor respondsToSelector:@selector(inheritBuffers)] ||
        ![descriptor respondsToSelector:@selector(maxKernelBufferBindCount)]) {
        if (error) *error = icb_error(5, @"indirect command buffer descriptor is nil or invalid");
        return nil;
    }
    self = [super init];
    if (!self) return nil;
    _cpuReadbackCount.store(0ull, std::memory_order_relaxed);

    const NSUInteger sm_bits = options & (NSUInteger)0xF0u;
    uint32_t storage = 0xFFu;
    if (sm_bits == (NSUInteger)MTLResourceStorageModeShared) storage = 0u;
    else if (sm_bits == (NSUInteger)MTLResourceStorageModeManaged) storage = 1u;
    else if (sm_bits == (NSUInteger)MTLResourceStorageModePrivate) storage = 2u;
    else if (sm_bits == (NSUInteger)MTLResourceStorageModeMemoryless) storage = 3u;

    MTLIndirectCommandBufferDescriptor *desc =
        static_cast<MTLIndirectCommandBufferDescriptor *>(descriptor);
    gm::native::NativeIcbDescriptorInfo info{};
    const uint32_t max_bind = static_cast<uint32_t>(desc.maxKernelBufferBindCount);
    const uint32_t cmd_types = static_cast<uint32_t>(desc.commandTypes);
    const auto st = gm::native::native_icb_validate_descriptor(
        cmd_types, max_bind, static_cast<uint64_t>(maxCount), storage, &info);
    if (st != gm::native::NativeIcbStatus::Ok) {
        if (error) {
            *error = icb_error(5, [NSString stringWithFormat:@"invalid indirect command buffer descriptor (%s)",
                                                             gm::native::native_icb_status_name(st)]);
        }
        return nil;
    }
    if (storage == 3u) {
        if (error) *error = icb_error(5, @"memoryless indirect command buffers are unsupported");
        return nil;
    }

    const uint64_t need_bytes = static_cast<uint64_t>(maxCount) * info.command_slot_bytes;
    gm::native::NativeBuffer bo{};
    std::string err;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) *error = icb_error(2, @"compute runner not initialized");
            return nil;
        }
        bool ok = false;
        if (storage == 2u) {
            ok = core->runner->alloc_private_buffer_aligned(need_bytes, 64ull, bo, err);
        } else {
            ok = core->runner->alloc_buffer_aligned(need_bytes, false, 64ull, bo, err);
            if (ok && bo.cpu) {
                std::memset(bo.cpu, 0, static_cast<size_t>(need_bytes));
                std::atomic_thread_fence(std::memory_order_release);
            }
        }
        if (!ok) {
            if (error) {
                *error = icb_error(4, [NSString stringWithFormat:@"ICB backing alloc failed: %s",
                                                                err.c_str()]);
            }
            return nil;
        }
    }

    _core = std::move(core);
    _device = device;
    _bo = bo;
    _maxCommandCount = static_cast<uint32_t>(maxCount);
    _slotStrideBytes = info.command_slot_bytes;
    _commandTypes = cmd_types;
    _maxKernelBufferBindCount = max_bind;
    _storageMode = storage;
    _inheritPipelineState = desc.inheritPipelineState ? YES : NO;
    _inheritBuffers = desc.inheritBuffers ? YES : NO;
    _deferredError = nil;
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
        _bo = {};
    }
}

- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (NSUInteger)size {
    return static_cast<NSUInteger>(_maxCommandCount) * static_cast<NSUInteger>(_slotStrideBytes);
}

- (MTLStorageMode)storageMode {
    switch (_storageMode) {
    case 1u: return MTLStorageModeManaged;
    case 2u: return MTLStorageModePrivate;
    case 3u: return MTLStorageModeMemoryless;
    default: return MTLStorageModeShared;
    }
}

- (NSUInteger)allocatedSize { return static_cast<NSUInteger>(_bo.size); }

- (uint64_t)gmGpuAddress { return _bo.gpu_va; }
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmCore { return _core; }
- (uint32_t)gmCommandTypes { return _commandTypes; }
- (uint32_t)gmMaxCommandCount { return _maxCommandCount; }
- (uint32_t)gmMaxKernelBufferBindCount { return _maxKernelBufferBindCount; }
- (uint32_t)gmSlotStrideBytes { return _slotStrideBytes; }
- (BOOL)gmInheritPipelineState { return _inheritPipelineState; }
- (BOOL)gmInheritBuffers { return _inheritBuffers; }
- (uint64_t)rdna4ICBCPUReadbackCount { return _cpuReadbackCount.load(std::memory_order_relaxed); }

- (nullable void *)gmCpuSlotAtIndex:(NSUInteger)index {
    if (index >= _maxCommandCount || !_bo.cpu || _storageMode == 2u) return nullptr;
    return static_cast<uint8_t *>(_bo.cpu) + index * _slotStrideBytes;
}

- (void)gmRecordDeferredError:(NSError *)error {
    if (!error) return;
    std::lock_guard<std::mutex> lock(_errMutex);
    if (!_deferredError) {
        _deferredError = error;
    }
}

- (nullable NSError *)gmDeferredError {
    std::lock_guard<std::mutex> lock(_errMutex);
    return _deferredError;
}

- (nullable id)indirectComputeCommandAtIndex:(NSUInteger)index {
    return [[GarnetNativeIndirectComputeCommand alloc] initWithCommandBuffer:self index:index];
}

- (nullable id)indirectRenderCommandAtIndex:(NSUInteger)index {
    (void)index;
    return nil;
}

- (void)resetWithRange:(NSRange)range {
    if (range.location > _maxCommandCount || range.length > _maxCommandCount - range.location) {
        [self gmRecordDeferredError:icb_error(5, @"resetWithRange out of bounds")];
        return;
    }
    if (range.length == 0) return;
    if (!_bo.cpu || _storageMode == 2u) {
        [self gmRecordDeferredError:icb_error(5, @"resetWithRange requires shared ICB storage")];
        return;
    }
    auto *base = static_cast<uint8_t *>(_bo.cpu);
    for (NSUInteger i = 0; i < range.length; ++i) {
        std::memset(base + (range.location + i) * _slotStrideBytes, 0, _slotStrideBytes);
    }
    std::atomic_thread_fence(std::memory_order_release);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeIndirectComputeCommand (CPU recording)
 * ------------------------------------------------------------------------- */

@interface GarnetNativeIndirectComputeCommand ()
- (nullable NativeIcbComputeSlot *)gmSlot;
@end

@implementation GarnetNativeIndirectComputeCommand {
    GarnetNativeIndirectCommandBuffer *_icb;
    NSUInteger _index;
}

- (instancetype)initWithCommandBuffer:(GarnetNativeIndirectCommandBuffer *)icb
                                index:(NSUInteger)index {
    self = [super init];
    if (!self) return nil;
    _icb = icb;
    _index = index;
    return self;
}

- (nullable NativeIcbComputeSlot *)gmSlot {
    if (!_icb) return nullptr;
    if (_index >= [_icb gmMaxCommandCount]) {
        [_icb gmRecordDeferredError:icb_error(5, @"indirect compute command index out of bounds")];
        return nullptr;
    }
    void *p = [_icb gmCpuSlotAtIndex:_index];
    if (!p) {
        [_icb gmRecordDeferredError:icb_error(
            5, @"CPU encoding an indirect compute command requires shared storage")];
        return nullptr;
    }
    return static_cast<NativeIcbComputeSlot *>(p);
}

- (void)reset {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    std::memset(slot, 0, sizeof(*slot));
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)setComputePipelineState:(nullable id)pipelineState {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    GarnetNativeComputePipelineState *pso = nil;
    if (pipelineState && [pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]]) {
        pso = static_cast<GarnetNativeComputePipelineState *>(pipelineState);
    }
    if (!pso || pso.device != _icb.device || !pso.supportIndirectCommandBuffers) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        slot->pso_id = UINT32_MAX;
        [_icb gmRecordDeferredError:icb_error(
            5, @"compute pipeline state does not support indirect command buffers or wrong device")];
        return;
    }
    const uint64_t mirrorVA = [pso gmEnsureIcbMirrorGpuVA];
    const uint32_t psoId = [pso gmIcbPsoId];
    if (mirrorVA == 0ull || psoId == UINT32_MAX) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        slot->pso_id = UINT32_MAX;
        [_icb gmRecordDeferredError:icb_error(
            4, @"compute pipeline mirror registration failed")];
        return;
    }
    slot->flags &= ~gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
    slot->pso_id = psoId;
    slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET;
    if (!icb_lds_budget_ok([_icb gmCore], psoId, true, slot->total_tg_mem_bytes)) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(
            5, @"ICB static+dynamic LDS exceeds GFX12 64 KiB/128-block limit")];
        return;
    }
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)setKernelBuffer:(nullable id)buffer
                 offset:(NSUInteger)offset
      attributeStride:(NSUInteger)attributeStride
                atIndex:(NSUInteger)index {
    (void)attributeStride;
    [self setKernelBuffer:buffer offset:offset atIndex:index];
}

- (void)setKernelBuffer:(nullable id)buffer
                 offset:(NSUInteger)offset
                atIndex:(NSUInteger)index {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    if (index >= gm::native::kNativeIcbMaxBufferBindings ||
        index >= [_icb gmMaxKernelBufferBindCount]) {
        [_icb gmRecordDeferredError:icb_error(5, @"ICB kernel buffer index exceeds descriptor limit")];
        return;
    }
    uint64_t va = 0ull;
    if (buffer) {
        if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
            [_icb gmRecordDeferredError:icb_error(5, @"ICB kernel buffer must be a buffer")];
            return;
        }
        GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
        if (gbuf.device != _icb.device || [gbuf isAliasable] || offset > gbuf.length) {
            [_icb gmRecordDeferredError:icb_error(5, @"invalid ICB kernel buffer/device/offset")];
            return;
        }
        [gbuf gmPinManagedBda:gm::native::BdaPinSite::IndirectCommandBuffer];
        va = [gbuf gmBaseGpuVA] + static_cast<uint64_t>(offset);
    }
    slot->kernel_buffer_vas[index] = va;
    slot->kernel_bind_mask |= (1u << static_cast<uint32_t>(index));
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)concurrentDispatchThreadgroups:(MTLSize)threadgroupsPerGrid
                 threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    const uint64_t tgx = threadsPerThreadgroup.width;
    const uint64_t tgy = threadsPerThreadgroup.height;
    const uint64_t tgz = threadsPerThreadgroup.depth;
    /* Bound each axis and grid dimension before uint32 truncation or 64-bit
     * product wrap; per-axis <= 1024 also makes tgx*tgy*tgz overflow-safe. */
    const uint64_t prod = tgx * tgy * tgz;
    if (threadgroupsPerGrid.width > UINT32_MAX || threadgroupsPerGrid.height > UINT32_MAX ||
        threadgroupsPerGrid.depth > UINT32_MAX || !tgx || !tgy || !tgz ||
        tgx > 1024ull || tgy > 1024ull || tgz > 1024ull || prod > 1024ull) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"invalid ICB dispatch/threadgroup dimensions")];
        return;
    }
    if (threadgroupsPerGrid.width * tgx > UINT32_MAX ||
        threadgroupsPerGrid.height * tgy > UINT32_MAX ||
        threadgroupsPerGrid.depth * tgz > UINT32_MAX) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"ICB grid*threadgroup axis overflow")];
        return;
    }
    if (!icb_lds_budget_ok([_icb gmCore], slot->pso_id,
                           (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                               (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_INVALID) == 0u,
                           slot->total_tg_mem_bytes)) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"ICB static+dynamic LDS exceeds GFX12 64 KiB/128-block limit")];
        return;
    }
    slot->kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatch);
    slot->grid_size[0] = static_cast<uint32_t>(threadgroupsPerGrid.width);
    slot->grid_size[1] = static_cast<uint32_t>(threadgroupsPerGrid.height);
    slot->grid_size[2] = static_cast<uint32_t>(threadgroupsPerGrid.depth);
    slot->threadgroup_size[0] = static_cast<uint32_t>(tgx);
    slot->threadgroup_size[1] = static_cast<uint32_t>(tgy);
    slot->threadgroup_size[2] = static_cast<uint32_t>(tgz);
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)concurrentDispatchThreads:(MTLSize)threadsPerGrid
           threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    const uint64_t tgx = threadsPerThreadgroup.width;
    const uint64_t tgy = threadsPerThreadgroup.height;
    const uint64_t tgz = threadsPerThreadgroup.depth;
    const uint64_t prod = tgx * tgy * tgz;
    if (threadsPerGrid.width > UINT32_MAX || threadsPerGrid.height > UINT32_MAX ||
        threadsPerGrid.depth > UINT32_MAX || !tgx || !tgy || !tgz ||
        tgx > 1024ull || tgy > 1024ull || tgz > 1024ull || prod > 1024ull) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"invalid ICB threadgroup/threads dimensions")];
        return;
    }
    if (!icb_lds_budget_ok([_icb gmCore], slot->pso_id,
                           (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                               (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_INVALID) == 0u,
                           slot->total_tg_mem_bytes)) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"ICB static+dynamic LDS exceeds GFX12 64 KiB/128-block limit")];
        return;
    }
    slot->kind = static_cast<uint32_t>(NativeIcbComputeKind::ConcurrentDispatchThreads);
    slot->grid_size[0] = static_cast<uint32_t>(threadsPerGrid.width);
    slot->grid_size[1] = static_cast<uint32_t>(threadsPerGrid.height);
    slot->grid_size[2] = static_cast<uint32_t>(threadsPerGrid.depth);
    slot->threadgroup_size[0] = static_cast<uint32_t>(tgx);
    slot->threadgroup_size[1] = static_cast<uint32_t>(tgy);
    slot->threadgroup_size[2] = static_cast<uint32_t>(tgz);
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    uint32_t total = 0u;
    if (!gm_native_validate_tgmem_set(slot->reserved, index, length, &total)) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"invalid ICB threadgroup memory length/index or aggregate exceeds GFX12 LDS limit")];
        return;
    }
    if (!icb_lds_budget_ok([_icb gmCore], slot->pso_id,
                           (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_PIPELINE_SET) != 0u &&
                               (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_INVALID) == 0u,
                           total)) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(5, @"ICB static+dynamic LDS exceeds GFX12 64 KiB/128-block limit")];
        return;
    }
    slot->reserved[index] = static_cast<uint32_t>(length);
    slot->total_tg_mem_bytes = total;
    slot->tg_mem_mask |= (1u << static_cast<uint32_t>(index));
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)setStageInRegion:(MTLRegion)region {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    slot->stage_in_origin[0] = static_cast<uint32_t>(region.origin.x);
    slot->stage_in_origin[1] = static_cast<uint32_t>(region.origin.y);
    slot->stage_in_origin[2] = static_cast<uint32_t>(region.origin.z);
    slot->stage_in_size[0] = static_cast<uint32_t>(region.size.width);
    slot->stage_in_size[1] = static_cast<uint32_t>(region.size.height);
    slot->stage_in_size[2] = static_cast<uint32_t>(region.size.depth);
    slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_STAGE_IN;
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)setBarrier {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER;
    std::atomic_thread_fence(std::memory_order_release);
}

- (void)clearBarrier {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    slot->flags &= ~gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER;
    std::atomic_thread_fence(std::memory_order_release);
}

- (BOOL)hasBarrier {
    NativeIcbComputeSlot *slot = [self gmSlot];
    return (slot && (slot->flags & gm::native::NATIVE_ICB_SLOT_FLAG_BARRIER) != 0u) ? YES : NO;
}

- (NSUInteger)getThreadgroupMemoryLengthAtIndex:(NSUInteger)index {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot || index >= 12u) return 0u;
    return slot->reserved[index];
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    NativeIcbComputeSlot *slot = [self gmSlot];
    if (!slot) return;
    if (width != 0u || height != 0u) {
        slot->flags |= gm::native::NATIVE_ICB_SLOT_FLAG_INVALID;
        [_icb gmRecordDeferredError:icb_error(
            1, @"TBDR imageblock dimensions are unsupported in compute ICBs")];
    }
    std::atomic_thread_fence(std::memory_order_release);
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeArgumentEncoder
 * ------------------------------------------------------------------------- */

namespace {

struct EncodedArgField {
    uint32_t byte_offset = 0u;
    uint32_t byte_size = 0u;
    uint32_t location_index = 0u;
    uint32_t array_length = 1u;
    AirArgKind kind = AirArgKind::Unknown;
};

} // namespace

@implementation GarnetNativeArgumentEncoder {
    GarnetNativeFunction *_function;
    NSMutableArray *_retainedObjects;
    GarnetNativeBuffer *_argumentBuffer;
    NSUInteger _argumentOffset;
    uint32_t _encodedLength;
    std::vector<EncodedArgField> _fields;
}

- (nullable instancetype)initWithFunction:(GarnetNativeFunction *)function
                              bufferIndex:(NSUInteger)bufferIndex {
    if (!function) return nil;
    NSData *bc = [function gmBitcodeData];
    NSString *entryName = [function gmEntryName];
    if (!bc || bc.length == 0u || !entryName || entryName.length == 0u) return nil;
    const uint8_t *bytes = static_cast<const uint8_t *>(bc.bytes);
    const uint8_t *raw = nullptr;
    size_t rawSize = 0u;
    std::string err;
    if (!gm::air::unwrap_bitcode(bytes, static_cast<size_t>(bc.length), raw, rawSize, err)) return nil;
    gm::air::AirModule mod;
    if (!gm::air::parse_air_bitcode(raw, rawSize, mod, err)) return nil;
    if (!gm::air::parse_air_metadata(mod, err)) return nil;

    const gm::air::AirEntryPointMeta *entry = nullptr;
    const std::string want = std::string(entryName.UTF8String);
    for (const auto &ep : mod.entries) {
        if (ep.func_name == want) {
            entry = &ep;
            break;
        }
    }
    if (!entry) return nil;

    const gm::air::AirArgMeta *arg = nullptr;
    for (const auto &a : entry->inputs) {
        if (a.kind == AirArgKind::ArgumentBuffer && a.location_index == bufferIndex) {
            arg = &a;
            break;
        }
    }
    if (!arg) return nil;

    self = [super init];
    if (!self) return nil;
    _function = function;
    _retainedObjects = [NSMutableArray array];
    _argumentBuffer = nil;
    _argumentOffset = 0u;
    _encodedLength = arg->buffer_size;
    uint32_t max_end = _encodedLength;
    for (const auto &f : arg->argbuf_fields) {
        EncodedArgField ef{};
        ef.byte_offset = f.byte_offset;
        ef.byte_size = f.byte_size;
        ef.location_index = f.location_index;
        ef.array_length = std::max(1u, f.array_length);
        ef.kind = f.kind;
        const uint32_t span = std::max<uint32_t>(
            ef.byte_size, ef.kind == AirArgKind::Buffer || ef.kind == AirArgKind::CommandBuffer ||
                                  ef.kind == AirArgKind::IndirectCommandBuffer ||
                                  ef.kind == AirArgKind::ComputePipelineState ||
                                  ef.kind == AirArgKind::AccelerationStructure
                              ? 8u * ef.array_length
                              : ef.byte_size);
        max_end = std::max(max_end, ef.byte_offset + span);
        _fields.push_back(ef);
    }
    if (_encodedLength == 0u) {
        _encodedLength = (max_end + 7u) & ~7u;
    }
    return self;
}

- (NSUInteger)encodedLength { return _encodedLength; }

- (void)setArgumentBuffer:(nullable id)buffer offset:(NSUInteger)offset {
    _argumentBuffer = nil;
    _argumentOffset = 0u;
    [_retainedObjects removeAllObjects];
    if (!buffer) return;
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) return;
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    if (gbuf.device != _function.device) return;
    if (offset > gbuf.length || _encodedLength > gbuf.length - offset) return;
    if (!gbuf.contents) return;
    [gbuf gmPinManagedBda:gm::native::BdaPinSite::ArgumentBuffer];
    _argumentBuffer = gbuf;
    _argumentOffset = offset;
}

- (nullable void *)constantDataAtIndex:(NSUInteger)index {
    uint8_t *base = mapped_contents(_argumentBuffer);
    if (!base) return nullptr;
    for (const auto &f : _fields) {
        if (f.location_index == index && f.kind == AirArgKind::Unknown) {
            return base + _argumentOffset + f.byte_offset;
        }
    }
    return nullptr;
}

- (void)setBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    uint8_t *base = mapped_contents(_argumentBuffer);
    if (!base) return;
    uint64_t va = 0ull;
    if (buffer) {
        if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) return;
        GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
        if (gbuf.device != _function.device || offset > gbuf.length) return;
        [gbuf gmPinManagedBda:gm::native::BdaPinSite::ArgumentBuffer];
        va = [gbuf gmBaseGpuVA] + static_cast<uint64_t>(offset);
        [_retainedObjects addObject:gbuf];
    }
    for (const auto &f : _fields) {
        if (f.kind != AirArgKind::Buffer) continue;
        if (index < f.location_index || index >= f.location_index + f.array_length) continue;
        const uint32_t off = f.byte_offset + (static_cast<uint32_t>(index) - f.location_index) * 8u;
        if (off + 8u > _encodedLength) return;
        std::memcpy(base + _argumentOffset + off, &va, sizeof(va));
        return;
    }
}

- (void)setIndirectCommandBuffer:(nullable id)buffer atIndex:(NSUInteger)index {
    uint8_t *base = mapped_contents(_argumentBuffer);
    if (!base) return;
    uint64_t va = 0ull;
    if (buffer) {
        if (![buffer isKindOfClass:[GarnetNativeIndirectCommandBuffer class]]) return;
        GarnetNativeIndirectCommandBuffer *icb =
            static_cast<GarnetNativeIndirectCommandBuffer *>(buffer);
        if (icb.device != _function.device) return;
        va = [icb gmGpuAddress];
        [_retainedObjects addObject:icb];
    }
    for (const auto &f : _fields) {
        if (f.kind != AirArgKind::CommandBuffer && f.kind != AirArgKind::IndirectCommandBuffer) continue;
        if (index < f.location_index || index >= f.location_index + f.array_length) continue;
        const uint32_t off = f.byte_offset + (static_cast<uint32_t>(index) - f.location_index) * 8u;
        if (off + 8u > _encodedLength) return;
        std::memcpy(base + _argumentOffset + off, &va, sizeof(va));
        return;
    }
}

- (void)setComputePipelineState:(nullable id)pipelineState atIndex:(NSUInteger)index {
    uint8_t *base = mapped_contents(_argumentBuffer);
    if (!base) return;
    uint64_t va = 0ull;
    GarnetNativeComputePipelineState *pso = nil;
    if (pipelineState) {
        if (![pipelineState isKindOfClass:[GarnetNativeComputePipelineState class]]) return;
        pso = static_cast<GarnetNativeComputePipelineState *>(pipelineState);
        if (pso.device != _function.device) return;
        va = [pso gmEnsureIcbMirrorGpuVA];
        [_retainedObjects addObject:pso];
    }
    for (const auto &f : _fields) {
        if (f.kind != AirArgKind::ComputePipelineState) continue;
        if (index < f.location_index || index >= f.location_index + f.array_length) continue;
        const uint32_t off = f.byte_offset + (static_cast<uint32_t>(index) - f.location_index) * 8u;
        if (off + 8u > _encodedLength) return;
        std::memcpy(base + _argumentOffset + off, &va, sizeof(va));
        return;
    }
}

- (void)setAccelerationStructure:(nullable id)as atIndex:(NSUInteger)index {
    uint8_t *base = mapped_contents(_argumentBuffer);
    if (!base) return;
    GarnetNativeAccelerationStructure *gas = nil;
    if (as) {
        if (![as isKindOfClass:[GarnetNativeAccelerationStructure class]]) return;
        gas = static_cast<GarnetNativeAccelerationStructure *>(as);
        if (gas.device != _function.device) return;
    }
    const uint64_t va = gas ? [gas gmBaseGpuVA] : 0ull;
    const uint64_t sz = gas ? static_cast<uint64_t>(gas.size) : 0ull;
    for (const auto &f : _fields) {
        if (f.kind != AirArgKind::AccelerationStructure) continue;
        if (index < f.location_index || index >= f.location_index + f.array_length) continue;
        const uint32_t arrIdx = static_cast<uint32_t>(index) - f.location_index;
        if (!gm::native::rt::native_rt_encode_argbuf_as(
                base, static_cast<size_t>(_argumentOffset), static_cast<size_t>(_encodedLength),
                f.byte_offset, arrIdx, f.array_length, va, sz)) {
            return;
        }
        if (gas) {
            [_retainedObjects addObject:gas];
        }
        return;
    }
}

@end

@implementation GarnetNativeFunction (IcbArgumentEncoder)

- (nullable id)newArgumentEncoderWithBufferIndex:(NSUInteger)bufferIndex {
    return [[GarnetNativeArgumentEncoder alloc] initWithFunction:self bufferIndex:bufferIndex];
}

@end
