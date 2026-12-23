/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_counters.mm - Pure-native Objective-C++ MTLCounter,
 * MTLCounterSet, and MTLCounterSampleBuffer implementations backed directly
 * by GFX12 RELEASE_MEM(TIMESTAMP) and SMUIO Golden TSC.
 */
#import "gm_native_objc_counters.h"
#include "gm_native_gfx_runner.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

static_assert(sizeof(MTLCounterResultTimestamp) == sizeof(uint64_t),
              "MTLCounterResultTimestamp must be 8 bytes");
static_assert((uint64_t)MTLCounterErrorValue == RDNA4CNT_ERROR_VALUE,
              "MTLCounterErrorValue must match RDNA4CNT_ERROR_VALUE");
static_assert((int)MTLCounterSamplingPointAtStageBoundary == RDNA4CNT_SP_STAGE,
              "stage sampling point enum");
static_assert((int)MTLCounterSamplingPointAtDrawBoundary == RDNA4CNT_SP_DRAW,
              "draw sampling point enum");
static_assert((int)MTLCounterSamplingPointAtDispatchBoundary == RDNA4CNT_SP_DISPATCH,
              "dispatch sampling point enum");
static_assert((int)MTLCounterSamplingPointAtTileDispatchBoundary == RDNA4CNT_SP_TILE_DISPATCH,
              "tile sampling point enum");
static_assert((int)MTLCounterSamplingPointAtBlitBoundary == RDNA4CNT_SP_BLIT,
              "blit sampling point enum");
static_assert((int)MTLStorageModeShared == RDNA4CNT_STORAGE_SHARED,
              "Shared storage enum");
static_assert((int)MTLStorageModePrivate == RDNA4CNT_STORAGE_PRIVATE,
              "Private storage enum");
static_assert((int)MTLStorageModeManaged == RDNA4CNT_STORAGE_MANAGED,
              "Managed storage enum");
static_assert((int)MTLStorageModeMemoryless == RDNA4CNT_STORAGE_MEMORYLESS,
              "Memoryless storage enum");

namespace {

NSError *make_counter_error(MTLCounterSampleBufferError code, NSString *msg) {
    return [NSError errorWithDomain:MTLCounterErrorDomain
                               code:code
                           userInfo:@{
                               NSLocalizedDescriptionKey : msg ?: @"counter sample buffer error",
                           }];
}

MTLCounterSampleBufferError map_counter_error_code(gm::native::NativeCounterErrorCode code) {
    switch (code) {
    case gm::native::NativeCounterErrorCode::OutOfMemory:
        return MTLCounterSampleBufferErrorOutOfMemory;
    case gm::native::NativeCounterErrorCode::Internal:
        return MTLCounterSampleBufferErrorInternal;
    case gm::native::NativeCounterErrorCode::Invalid:
    default:
        return MTLCounterSampleBufferErrorInvalid;
    }
}

uint64_t monotonic_now_ns() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

void full_cpu_fence() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_mfence();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

} // namespace

@implementation GarnetNativeCounter

- (instancetype)initWithName:(NSString *)name {
    self = [super init];
    if (!self) {
        return nil;
    }
    _name = [name copy];
    return self;
}

@end

@implementation GarnetNativeCounterSet

- (nullable instancetype)initTimestampSet {
    self = [super init];
    if (!self) {
        return nil;
    }
    GarnetNativeCounter *ts = [[GarnetNativeCounter alloc] initWithName:MTLCommonCounterTimestamp];
    if (!ts) {
        return nil;
    }
    _name = [MTLCommonCounterSetTimestamp copy];
    _counters = @[ (id<MTLCounter>)ts ];
    return self;
}

@end

@implementation GarnetNativeCounterSampleBuffer {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    rdna4cnt_pool_state _state;
    std::vector<uint64_t> _slotLastSeq;
    std::vector<uint64_t> _slotLastGfxSeq;
    std::mutex _mu;
    NSString *_lbl;
    NSUInteger _sampleCount;
    MTLStorageMode _storageMode;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id _Nullable)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorOutOfMemory,
                                        @"failed to allocate GarnetNativeCounterSampleBuffer");
        }
        return nil;
    }
    if (!descriptor || ![descriptor isKindOfClass:[MTLCounterSampleBufferDescriptor class]]) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorInvalid,
                                        @"counter sample buffer descriptor is nil or invalid");
        }
        return nil;
    }
    MTLCounterSampleBufferDescriptor *d =
        static_cast<MTLCounterSampleBufferDescriptor *>(descriptor);
    if (!d.counterSet || ![d.counterSet isKindOfClass:[GarnetNativeCounterSet class]]) {
        if (error) {
            *error = make_counter_error(
                MTLCounterSampleBufferErrorInvalid,
                @"counterSet must be a supported timestamp counter set from this device");
        }
        return nil;
    }

    const char *why = nullptr;
    const auto vcode = gm::native::native_counter_validate_desc(
        static_cast<uint64_t>(d.sampleCount),
        static_cast<uint64_t>(d.storageMode),
        &why);
    if (vcode != gm::native::NativeCounterErrorCode::Ok) {
        if (error) {
            *error = make_counter_error(
                map_counter_error_code(vcode),
                [NSString stringWithUTF8String:why ? why : "invalid counter sample buffer descriptor"]);
        }
        return nil;
    }

    if (!gm::native::native_counters_enabled(std::getenv("GARNET_NATIVE_COUNTERS"))) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorInternal,
                                        @"native GPU counter sampling disabled by GARNET_NATIVE_COUNTERS=0");
        }
        return nil;
    }

    const auto caps = gm::native::mtl::query_device_counter_caps(core);
    if (!caps.supported) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorInternal,
                                        @"GPU timestamp counter sampling is unsupported by the runtime");
        }
        return nil;
    }

    if (!rdna4cnt_pool_init(&_state,
                            static_cast<uint32_t>(d.sampleCount),
                            static_cast<uint32_t>(d.storageMode),
                            caps.valid_bits,
                            caps.period_ns)) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorOutOfMemory,
                                        @"cannot allocate counter sample tracking state");
        }
        return nil;
    }

    const uint64_t byteSize = static_cast<uint64_t>(d.sampleCount) * sizeof(uint64_t);
    gm::native::NativeBuffer bo = {};
    std::string allocErr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            rdna4cnt_pool_destroy(&_state);
            if (error) {
                *error = make_counter_error(MTLCounterSampleBufferErrorInternal,
                                            @"compute runner is not initialized");
            }
            return nil;
        }
        /* Private sample buffers stay CPU mapped so that blit resolves can convert ticks. */
        const bool ok = core->runner->alloc_buffer(byteSize, /*prefer_vram=*/false, bo, allocErr);
        if (!ok || bo.gpu_va == 0ull || (bo.gpu_va & 7ull) != 0ull ||
            !bo.cpu) {
            if (bo.gpu_va != 0ull) {
                core->runner->free_buffer(bo);
            }
            rdna4cnt_pool_destroy(&_state);
            if (error) {
                *error = make_counter_error(
                    MTLCounterSampleBufferErrorOutOfMemory,
                    [NSString stringWithFormat:@"counter sample buffer alloc failed: %s",
                                               allocErr.c_str()]);
            }
            return nil;
        }
    }

    /* Initialize every slot to MTLCounterErrorValue (~0ULL) so unsampled or
     * aborted slots never resolve as fake 0 success. */
    if (bo.cpu) {
        auto *slots = static_cast<uint64_t *>(bo.cpu);
        for (NSUInteger i = 0; i < d.sampleCount; ++i) {
            slots[i] = RDNA4CNT_ERROR_VALUE;
        }
        full_cpu_fence();
    }

    _core = std::move(core);
    _device = device;
    _bo = bo;
    _lbl = [d.label copy];
    _sampleCount = d.sampleCount;
    _storageMode = d.storageMode;
    _slotLastSeq.assign(static_cast<size_t>(d.sampleCount), 0ull);
    _slotLastGfxSeq.assign(static_cast<size_t>(d.sampleCount), 0ull);
    return self;
}

- (void)dealloc {
    if (_core && _bo.gpu_va != 0ull) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(_bo);
        }
    }
    rdna4cnt_pool_destroy(&_state);
}

- (NSString *)label {
    return _lbl;
}

- (NSUInteger)sampleCount {
    return _sampleCount;
}

- (MTLStorageMode)storageMode {
    return _storageMode;
}

- (BOOL)gmValidateSampleIndex:(NSUInteger)sampleIndex
                     outGpuVA:(uint64_t &)outGpuVA
                        error:(NSError * _Nullable * _Nullable)error {
    outGpuVA = 0ull;
    if (!rdna4cnt_index_ok(static_cast<uint64_t>(_state.sample_count),
                           static_cast<uint64_t>(sampleIndex))) {
        if (error) {
            *error = make_counter_error(
                MTLCounterSampleBufferErrorInvalid,
                [NSString stringWithFormat:@"sampleIndex %lu out of range (sampleCount %u)",
                                           static_cast<unsigned long>(sampleIndex),
                                           _state.sample_count]);
        }
        return NO;
    }
    if (_bo.gpu_va == 0ull || (_bo.gpu_va & 7ull) != 0ull) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorInternal,
                                        @"counter sample buffer backing unavailable");
        }
        return NO;
    }
    outGpuVA = _bo.gpu_va + static_cast<uint64_t>(sampleIndex) * sizeof(uint64_t);
    return YES;
}

- (BOOL)gmPrepareSlotForSample:(NSUInteger)sampleIndex
                     timeoutNS:(uint64_t)timeoutNS
                         error:(NSError * _Nullable * _Nullable)error {
    if (sampleIndex >= _sampleCount) {
        if (error) {
            *error = make_counter_error(
                MTLCounterSampleBufferErrorInvalid,
                [NSString stringWithFormat:@"sampleIndex %lu out of range (sampleCount %lu)",
                                           static_cast<unsigned long>(sampleIndex),
                                           static_cast<unsigned long>(_sampleCount)]);
        }
        return NO;
    }
    if (_storageMode != MTLStorageModeShared || !_bo.cpu) {
        return YES;
    }
    while (true) {
        uint64_t prevSeq = 0ull;
        uint64_t prevGfxSeq = 0ull;
        {
            std::lock_guard<std::mutex> lock(_mu);
            prevSeq = _slotLastSeq[static_cast<size_t>(sampleIndex)];
            prevGfxSeq = _slotLastGfxSeq[static_cast<size_t>(sampleIndex)];
        }
        if (prevSeq != 0ull) {
            if (!_core || !_core->runner) {
                if (error) {
                    *error = make_counter_error(
                        MTLCounterSampleBufferErrorInternal,
                        @"compute runner unavailable while waiting on prior timestamp slot write");
                }
                return NO;
            }
            /* Wait outside _mu and runnerMutex; fail closed on timeout/error instead of
             * overwriting a slot whose prior GPU write may still be in flight. */
            std::string werr;
            if (!_core->runner->wait_seqno(prevSeq, timeoutNS, werr)) {
                if (error) {
                    *error = make_counter_error(
                        MTLCounterSampleBufferErrorInternal,
                        [NSString stringWithFormat:
                                      @"prior timestamp write wait failed for slot %lu: %s",
                                      static_cast<unsigned long>(sampleIndex),
                                      werr.c_str()]);
                }
                return NO;
            }
        }
        if (prevGfxSeq != 0ull) {
            gm::native::NativeGfxRunner *gfx = nullptr;
            if (_core) {
                std::lock_guard<std::mutex> gLock(_core->gfxMutex);
                gfx = _core->gfxRunner.get();
            }
            if (!gfx) {
                if (error) {
                    *error = make_counter_error(
                        MTLCounterSampleBufferErrorInternal,
                        @"GFX runner unavailable while waiting on prior render timestamp slot write");
                }
                return NO;
            }
            /* Wait outside _mu and gfxMutex; fail closed on timeout/error. */
            std::string werr;
            if (!gfx->wait_seqno(prevGfxSeq, timeoutNS, werr)) {
                if (error) {
                    *error = make_counter_error(
                        MTLCounterSampleBufferErrorInternal,
                        [NSString stringWithFormat:
                                      @"prior render timestamp write wait failed for slot %lu: %s",
                                      static_cast<unsigned long>(sampleIndex),
                                      werr.c_str()]);
                }
                return NO;
            }
        }
        /* Re-verify both sequence tickets under _mu; if another queue submitted a newer write
         * while we waited, loop and wait for that ticket before resetting sentinel. */
        std::lock_guard<std::mutex> lock(_mu);
        if (_slotLastSeq[static_cast<size_t>(sampleIndex)] == prevSeq &&
            _slotLastGfxSeq[static_cast<size_t>(sampleIndex)] == prevGfxSeq) {
            auto *slots = static_cast<uint64_t *>(_bo.cpu);
            __atomic_store_n(&slots[sampleIndex], RDNA4CNT_ERROR_VALUE, __ATOMIC_RELEASE);
            rdna4cnt_slot_clear(&_state, static_cast<uint32_t>(sampleIndex));
            _slotLastSeq[static_cast<size_t>(sampleIndex)] = 0ull;
            _slotLastGfxSeq[static_cast<size_t>(sampleIndex)] = 0ull;
            return YES;
        }
    }
}

- (void)gmMarkSlotSampled:(NSUInteger)sampleIndex retireSeq:(uint64_t)seq {
    if (sampleIndex >= _sampleCount) {
        return;
    }
    std::lock_guard<std::mutex> lock(_mu);
    rdna4cnt_slot_mark_sampled(&_state, static_cast<uint32_t>(sampleIndex));
    if (seq != 0ull) {
        _slotLastSeq[static_cast<size_t>(sampleIndex)] = seq;
    }
}

- (void)gmMarkSlotSampled:(NSUInteger)sampleIndex gfxRetireSeq:(uint64_t)seq {
    if (sampleIndex >= _sampleCount) {
        return;
    }
    std::lock_guard<std::mutex> lock(_mu);
    rdna4cnt_slot_mark_sampled(&_state, static_cast<uint32_t>(sampleIndex));
    if (seq != 0ull) {
        _slotLastGfxSeq[static_cast<size_t>(sampleIndex)] = seq;
    }
}

- (nullable NSData *)resolveCounterRange:(NSRange)range {
    if (!rdna4cnt_resolve_cpu_allowed(_state.storage_mode)) {
        return nil;
    }
    return [self gmResolveForBlit:range];
}

- (nullable NSData *)gmResolveForBlit:(NSRange)range {
    if (!rdna4cnt_range_ok(static_cast<uint64_t>(_state.sample_count),
                           static_cast<uint64_t>(range.location),
                           static_cast<uint64_t>(range.length))) {
        return nil;
    }
    if (!_bo.cpu) {
        return nil;
    }
    NSMutableData *out = [NSMutableData dataWithLength:range.length * sizeof(MTLCounterResultTimestamp)];
    if (!out) {
        return nil;
    }
    auto *dst = static_cast<uint64_t *>(out.mutableBytes);
    auto *raw = static_cast<const uint64_t *>(_bo.cpu);
    full_cpu_fence();

    std::lock_guard<std::mutex> lock(_mu);
    rdna4cnt_pool_state readable = _state;
    readable.storage_mode = static_cast<uint32_t>(MTLStorageModeShared);
    if (!gm::native::native_counter_resolve_slots(
            readable, raw,
            static_cast<uint64_t>(range.location),
            static_cast<uint64_t>(range.length),
            dst)) {
        return nil;
    }
    return out;
}

@end

namespace gm::native::mtl {

NativeCounterCaps query_device_counter_caps(const std::shared_ptr<GarnetDeviceCore> &core) {
    NativeCounterCaps caps;
    if (!core || !native_counters_enabled(std::getenv("GARNET_NATIVE_COUNTERS"))) {
        return caps;
    }
    uint32_t validBits = 0u;
    double periodNs = 0.0;
    bool ok = false;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (core->runner && core->runner->is_initialized()) {
            ok = core->runner->query_timestamp_caps(validBits, periodNs);
        }
    }
    if (!ok || !rdna4cnt_period_valid(validBits, periodNs)) {
        return caps;
    }
    caps.supported = true;
    caps.valid_bits = validBits;
    caps.period_ns = periodNs;
    native_counter_apply_supported_points(caps);
    return caps;
}

NSArray<id<MTLCounterSet>> *device_counter_sets(
    const std::shared_ptr<GarnetDeviceCore> &core) {
    const auto caps = query_device_counter_caps(core);
    if (!caps.supported) {
        return @[];
    }
    static NSArray<id<MTLCounterSet>> *sSets = nil;
    static std::once_flag sOnce;
    std::call_once(sOnce, []() {
        GarnetNativeCounterSet *ts = [[GarnetNativeCounterSet alloc] initTimestampSet];
        sSets = ts ? @[ (id<MTLCounterSet>)ts ] : @[];
    });
    return sSets;
}

BOOL device_supports_counter_sampling(
    const std::shared_ptr<GarnetDeviceCore> &core,
    MTLCounterSamplingPoint point) {
    const auto caps = query_device_counter_caps(core);
    return native_counter_supports_sampling_point(
               caps,
               static_cast<uint64_t>(point),
               std::getenv("GARNET_NATIVE_COUNTERS"))
               ? YES
               : NO;
}

id _Nullable device_new_counter_sample_buffer(
    const std::shared_ptr<GarnetDeviceCore> &core,
    GarnetDevice *device,
    id _Nullable descriptor,
    NSError * _Nullable * _Nullable error) {
    if (!core) {
        if (error) {
            *error = make_counter_error(MTLCounterSampleBufferErrorInternal,
                                        @"device core is not initialized");
        }
        return nil;
    }
    return [[GarnetNativeCounterSampleBuffer alloc] initWithCore:core
                                                          device:device
                                                      descriptor:descriptor
                                                           error:error];
}

void device_sample_timestamps(
    const std::shared_ptr<GarnetDeviceCore> &core,
    MTLTimestamp * _Nullable cpuTimestamp,
    MTLTimestamp * _Nullable gpuTimestamp) {
    const auto caps = query_device_counter_caps(core);
    uint64_t cpuNs = 0ull;
    uint64_t gpuNs = 0ull;
    native_counter_sample_timestamps_pair(
        []() { return monotonic_now_ns(); },
        [&core](uint64_t &outTicks) {
            if (!core) {
                return false;
            }
            std::string err;
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            if (!core->runner || !core->runner->is_initialized()) {
                return false;
            }
            return core->runner->sample_gpu_timestamp(outTicks, err);
        },
        caps,
        cpuTimestamp ? &cpuNs : nullptr,
        gpuTimestamp ? &gpuNs : nullptr,
        std::getenv("GARNET_NATIVE_COUNTERS"));
    if (cpuTimestamp) {
        *cpuTimestamp = static_cast<MTLTimestamp>(cpuNs);
    }
    if (gpuTimestamp) {
        *gpuTimestamp = static_cast<MTLTimestamp>(gpuNs);
    }
}

BOOL extract_pass_sample_attachments(
    id _Nullable passDescriptor,
    GarnetDevice * _Nullable device,
    std::vector<PassSampleRequest> &outStart,
    std::vector<PassSampleRequest> &outEnd,
    NSError * _Nullable * _Nullable error) {
    outStart.clear();
    outEnd.clear();
    if (!passDescriptor || ![passDescriptor respondsToSelector:@selector(sampleBufferAttachments)]) {
        return YES;
    }
    id sbas = [static_cast<MTLComputePassDescriptor *>(passDescriptor) sampleBufferAttachments];
    if (!sbas) {
        return YES;
    }
    for (NSUInteger i = 0; i < RDNA4CNT_MAX_PASS_ATTACHMENTS; ++i) {
        id att = [sbas objectAtIndexedSubscript:i];
        if (!att) {
            continue;
        }
        id rawSb = [att respondsToSelector:@selector(sampleBuffer)] ? [att sampleBuffer] : nil;
        if (!rawSb) {
            continue;
        }
        if (![rawSb isKindOfClass:[GarnetNativeCounterSampleBuffer class]] ||
            (device && static_cast<GarnetNativeCounterSampleBuffer *>(rawSb).device != device)) {
            if (error) {
                *error = make_counter_error(
                    MTLCounterSampleBufferErrorInvalid,
                    @"pass sampleBufferAttachment references an invalid counter sample buffer");
            }
            return NO;
        }
        GarnetNativeCounterSampleBuffer *csb =
            static_cast<GarnetNativeCounterSampleBuffer *>(rawSb);
        auto addIfValid = [&](NSUInteger idx, std::vector<PassSampleRequest> &dst) -> BOOL {
            if (idx == MTLCounterDontSample) {
                return YES;
            }
            uint64_t va = 0ull;
            if (![csb gmValidateSampleIndex:idx outGpuVA:va error:error]) {
                return NO;
            }
            dst.push_back({csb, idx, va});
            return YES;
        };
        if ([att respondsToSelector:@selector(startOfEncoderSampleIndex)]) {
            if (!addIfValid([static_cast<MTLComputePassSampleBufferAttachmentDescriptor *>(att)
                                startOfEncoderSampleIndex],
                            outStart)) {
                return NO;
            }
        }
        if ([att respondsToSelector:@selector(endOfEncoderSampleIndex)]) {
            if (!addIfValid([static_cast<MTLComputePassSampleBufferAttachmentDescriptor *>(att)
                                endOfEncoderSampleIndex],
                            outEnd)) {
                return NO;
            }
        }
        if ([att respondsToSelector:@selector(startOfVertexSampleIndex)]) {
            if (!addIfValid([static_cast<MTLRenderPassSampleBufferAttachmentDescriptor *>(att)
                                startOfVertexSampleIndex],
                            outStart)) {
                return NO;
            }
        }
        if ([att respondsToSelector:@selector(startOfFragmentSampleIndex)]) {
            if (!addIfValid([static_cast<MTLRenderPassSampleBufferAttachmentDescriptor *>(att)
                                startOfFragmentSampleIndex],
                            outStart)) {
                return NO;
            }
        }
        if ([att respondsToSelector:@selector(endOfVertexSampleIndex)]) {
            if (!addIfValid([static_cast<MTLRenderPassSampleBufferAttachmentDescriptor *>(att)
                                endOfVertexSampleIndex],
                            outEnd)) {
                return NO;
            }
        }
        if ([att respondsToSelector:@selector(endOfFragmentSampleIndex)]) {
            if (!addIfValid([static_cast<MTLRenderPassSampleBufferAttachmentDescriptor *>(att)
                                endOfFragmentSampleIndex],
                            outEnd)) {
                return NO;
            }
        }
    }
    return YES;
}

} // namespace gm::native::mtl
