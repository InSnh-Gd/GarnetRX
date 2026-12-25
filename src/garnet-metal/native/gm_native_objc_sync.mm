/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_sync.mm - Hidden-visibility Objective-C++ MTLEvent,
 * MTLSharedEvent, and MTLFence implementations.
 */
#import "gm_native_objc_sync.h"
#import <objc/runtime.h>
#import "gm_native_objc_objects.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {

static std::atomic<uint64_t> gNextEventID{1ull};

struct ListenerEntry {
    dispatch_queue_t queue = nil;
    MTLSharedEventNotificationBlock block = nil;
    uint64_t targetValue = 0ull;
};

} // namespace

@implementation GarnetNativeEvent {
    uint64_t _eventID;
    gm::native::mtl::TimelineEventState _state;
    gm::native::NativeTimelineEvent _kernelEvent;
    std::mutex _kernelMutex;
    std::mutex _listenerMutex;
    std::unordered_map<uint64_t, ListenerEntry> _listeners;
    /* Lock-free fast-path mirrors for MTLSharedEvent.signaledValue 'GRTL' RO reads. */
    std::atomic<bool> _kernelBoundAtomic;
    std::atomic<uint32_t> _kernelHandleAtomic;
    std::atomic<const gm::native::NativeTimelineRoPage *> _roPageAtomic;
    std::atomic<uint64_t> _cachedSignaledAtomic;
}

- (instancetype)initWithDevice:(GarnetDevice *)device initialValue:(uint64_t)initialValue {
    self = [super init];
    if (!self) {
        return nil;
    }
    _device = device;
    _eventID = gNextEventID.fetch_add(1ull, std::memory_order_relaxed);
    _kernelBoundAtomic.store(false, std::memory_order_relaxed);
    _kernelHandleAtomic.store(0u, std::memory_order_relaxed);
    _roPageAtomic.store(nullptr, std::memory_order_relaxed);
    _cachedSignaledAtomic.store(initialValue, std::memory_order_relaxed);
    if (initialValue != 0ull) {
        std::vector<uint64_t> ready;
        std::string err;
        (void)_state.signal(initialValue, ready, err);
    }
    return self;
}

- (void)gmAdvanceCachedSignaled:(uint64_t)value {
    uint64_t cur = _cachedSignaledAtomic.load(std::memory_order_acquire);
    while (value > cur) {
        if (_cachedSignaledAtomic.compare_exchange_weak(
                cur, value, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }
}

- (BOOL)gmBindKernelTimeline:(const gm::native::NativeTimelineBackendOps &)ops
                      roPage:(nullable const gm::native::NativeTimelineRoPage *)roPage
                       error:(NSError * _Nullable * _Nullable)error {
    std::lock_guard<std::mutex> lock(_kernelMutex);
    if (_kernelEvent.is_valid()) {
        if (roPage) {
            _kernelEvent.set_ro_page(roPage);
            _roPageAtomic.store(roPage, std::memory_order_release);
        }
        return YES;
    }
    if (!ops.create || !ops.destroy || !ops.query || !ops.signal || !ops.wait) {
        return NO;
    }
    const bool isShared = [self isKindOfClass:[GarnetNativeSharedEvent class]];
    const uint64_t initVal = _state.value();
    std::string err;
    if (!_kernelEvent.create(ops, initVal, isShared, err)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"kernel timeline create failed: %s", err.c_str()]);
        }
        return NO;
    }
    if (roPage) {
        _kernelEvent.set_ro_page(roPage);
        _roPageAtomic.store(roPage, std::memory_order_release);
    }
    _kernelHandleAtomic.store(_kernelEvent.kernel_handle(), std::memory_order_release);
    _kernelBoundAtomic.store(true, std::memory_order_release);
    [self gmAdvanceCachedSignaled:initVal];
    return YES;
}

- (BOOL)gmHasKernelTimeline {
    std::lock_guard<std::mutex> lock(_kernelMutex);
    return _kernelEvent.is_valid() ? YES : NO;
}

- (nullable gm::native::NativeTimelineEvent *)gmKernelTimelineEvent {
    std::lock_guard<std::mutex> lock(_kernelMutex);
    return _kernelEvent.is_valid() ? &_kernelEvent : nullptr;
}

- (void)gmSyncFromKernelTimeline {
    [self gmSyncFromKernelTimelineLive:NO];
}

- (void)gmSyncFromKernelTimelineLive:(BOOL)forceLiveQuery {
    uint64_t observed = 0ull;
    bool hasKernel = false;
    bool poisoned = false;
    {
        std::lock_guard<std::mutex> lock(_kernelMutex);
        if (_kernelEvent.is_valid()) {
            hasKernel = true;
            observed = _kernelEvent.completed_seq();
            if (forceLiveQuery) {
                uint64_t live = observed;
                if (_kernelEvent.query_live(live, nullptr) && live > observed) {
                    observed = live;
                }
            }
            poisoned = _kernelEvent.is_poisoned();
        }
    }
    if (!hasKernel) {
        return;
    }
    if (poisoned) {
        [self gmPoisonWithReason:@"kernel timeline poisoned"];
        return;
    }
    [self gmAdvanceCachedSignaled:observed];
    std::vector<uint64_t> ready;
    (void)_state.observe_external(observed, ready);
    [self gmDispatchListenerIDs:ready value:observed];
}

- (uint64_t)gmEventID {
    return _eventID;
}

- (uint64_t)gmSignaledValue {
    /* Zero-mutex fast-path: acquire-read 'GRTL' RO page directly without touching
     * _kernelMutex or _state.mutex_, advancing _cachedSignaledAtomic monotonically. */
    uint64_t cached = _cachedSignaledAtomic.load(std::memory_order_acquire);
    if (_kernelBoundAtomic.load(std::memory_order_acquire)) {
        const auto *ro = _roPageAtomic.load(std::memory_order_acquire);
        const uint32_t handle = _kernelHandleAtomic.load(std::memory_order_acquire);
        uint64_t roVal = 0ull;
        if (ro && handle != 0u && ro->try_read(handle, roVal) && roVal > cached) {
            [self gmAdvanceCachedSignaled:roVal];
            cached = roVal;
        }
        return cached;
    }
    return cached;
}

- (void)gmDispatchListenerIDs:(const std::vector<uint64_t> &)ids value:(uint64_t)value {
    if (ids.empty()) {
        return;
    }
    std::vector<ListenerEntry> fire;
    fire.reserve(ids.size());
    {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        for (uint64_t lid : ids) {
            auto it = _listeners.find(lid);
            if (it != _listeners.end()) {
                fire.push_back(std::move(it->second));
                _listeners.erase(it);
            }
        }
    }
    id<MTLSharedEvent> selfEvent = reinterpret_cast<id<MTLSharedEvent>>(self);
    for (auto &entry : fire) {
        if (!entry.block) {
            continue;
        }
        dispatch_queue_t q = entry.queue ?: dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
        MTLSharedEventNotificationBlock blk = entry.block;
        dispatch_async(q, ^{
            blk(selfEvent, value);
        });
    }
}

- (BOOL)gmSignalValue:(uint64_t)value error:(NSError * _Nullable * _Nullable)error {
    std::vector<uint64_t> ready;
    {
        /* Hold _kernelMutex across both kernel timeline signaling and _state.signal()
         * (same lock order _kernelMutex -> _state.mutex_ as gmBindKernelTimeline:) so a
         * concurrent lazy bind cannot snapshot an old _state.value() after signal returns. */
        std::lock_guard<std::mutex> lock(_kernelMutex);
        if (_kernelEvent.is_valid()) {
            std::string kerr;
            if (!_kernelEvent.signal_cpu(value, kerr)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"kernel timeline signal failed: %s", kerr.c_str()]);
                }
                return NO;
            }
        }
        std::string err;
        const auto st = _state.signal(value, ready, err);
        if (st != gm::native::mtl::MtlStatus::Ok) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    (st == gm::native::mtl::MtlStatus::InvalidArgument) ? 5 : 4,
                    [NSString stringWithUTF8String:err.c_str()]);
            }
            return NO;
        }
        [self gmAdvanceCachedSignaled:value];
    }
    [self gmDispatchListenerIDs:ready value:value];
    return YES;
}

- (gm::native::mtl::EventWaitResult)gmWaitForValue:(uint64_t)value
                                         timeoutMS:(uint64_t)timeoutMS
                                             error:(NSError * _Nullable * _Nullable)error {
    gm::native::NativeTimelineEvent *ke = [self gmKernelTimelineEvent];
    if (ke) {
        const uint64_t timeoutNS = (timeoutMS > UINT64_MAX / 1000000ull)
                                       ? gm::native::kTimelineTimeoutInfinite
                                       : (timeoutMS * 1000000ull);
        uint64_t observed = 0ull;
        const auto ks = ke->wait(value, timeoutNS, &observed);
        if (ks == gm::native::TimelineWaitStatus::Satisfied) {
            const uint64_t satVal = (observed >= value) ? observed : value;
            [self gmAdvanceCachedSignaled:satVal];
            std::vector<uint64_t> ready;
            (void)_state.observe_external(satVal, ready);
            [self gmDispatchListenerIDs:ready value:satVal];
            return gm::native::mtl::EventWaitResult::Satisfied;
        }
        if (ks == gm::native::TimelineWaitStatus::DeviceLost) {
            [self gmPoisonWithReason:@"kernel timeline device lost"];
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"kernel event poisoned before reaching %llu",
                                                  static_cast<unsigned long long>(value)]);
            }
            return gm::native::mtl::EventWaitResult::Poisoned;
        }
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"kernel event wait timeout waiting for %llu (observed %llu, timeout %llums)",
                                              static_cast<unsigned long long>(value),
                                              static_cast<unsigned long long>(observed),
                                              static_cast<unsigned long long>(timeoutMS)]);
        }
        return gm::native::mtl::EventWaitResult::Timeout;
    }

    uint64_t observed = 0ull;
    const auto res = _state.wait_until(value, timeoutMS, observed);
    if (res == gm::native::mtl::EventWaitResult::Poisoned) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"event poisoned before reaching %llu (observed %llu): %s",
                                              static_cast<unsigned long long>(value),
                                              static_cast<unsigned long long>(observed),
                                              _state.poison_reason().c_str()]);
        }
    } else if (res == gm::native::mtl::EventWaitResult::Timeout) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"event wait timeout waiting for %llu (observed %llu, timeout %llums)",
                                              static_cast<unsigned long long>(value),
                                              static_cast<unsigned long long>(observed),
                                              static_cast<unsigned long long>(timeoutMS)]);
        }
    }
    return res;
}

- (void)gmPoisonWithReason:(NSString *)reason {
    std::vector<uint64_t> cancelled;
    _state.poison(reason ? std::string(reason.UTF8String) : std::string("event poisoned"), cancelled);
    /* Clear cancelled pending listeners cleanly without fabricating a satisfied signal. */
    if (!cancelled.empty()) {
        std::lock_guard<std::mutex> lock(_listenerMutex);
        for (uint64_t lid : cancelled) {
            _listeners.erase(lid);
        }
    }
}

- (void)gmRegisterListener:(MTLSharedEventListener *)listener
                   atValue:(uint64_t)value
                     block:(MTLSharedEventNotificationBlock)block {
    if (!block) {
        return;
    }
    dispatch_queue_t q = (listener && listener.dispatchQueue)
                             ? listener.dispatchQueue
                             : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    MTLSharedEventNotificationBlock copyBlock = [block copy];
    uint64_t lid = 0ull;
    bool alreadySatisfied = false;
    bool poisoned = false;
    {
        /* Lock order: _listenerMutex -> _state.mutex_ (via register_listener). */
        std::lock_guard<std::mutex> lock(_listenerMutex);
        (void)_state.register_listener(value, lid, alreadySatisfied, poisoned);
        if (!alreadySatisfied && !poisoned) {
            _listeners.emplace(lid, ListenerEntry{q, copyBlock, value});
        }
    }
    if (alreadySatisfied) {
        const uint64_t curVal = _state.value();
        id<MTLSharedEvent> selfEvent = reinterpret_cast<id<MTLSharedEvent>>(self);
        dispatch_async(q, ^{
            copyBlock(selfEvent, curVal);
        });
    }
}

@end

@implementation GarnetNativeSharedEvent

- (void)gmSyncFromSystemEventValue:(uint64_t)reached {
    if (reached > [super gmSignaledValue]) {
        (void)[self gmSignalValue:reached error:nil];
    }
}

- (uint64_t)gmSignaledValue {
    if (id<MTLSharedEvent> system = [self gmSystemEvent]) {
        const uint64_t sysVal = system.signaledValue;
        if (sysVal > [super gmSignaledValue]) {
            [self gmSyncFromSystemEventValue:sysVal];
        }
    }
    return [super gmSignaledValue];
}

- (uint64_t)signaledValue {
    return [self gmSignaledValue];
}

- (void)setSignaledValue:(uint64_t)signaledValue {
    (void)[self gmSignalValue:signaledValue error:nil];
}

- (gm::native::mtl::EventWaitResult)gmWaitForValue:(uint64_t)value
                                         timeoutMS:(uint64_t)timeoutMS
                                             error:(NSError * _Nullable * _Nullable)error {
    if (id<MTLSharedEvent> system = [self gmSystemEvent]) {
        [self gmSyncFromSystemEventValue:system.signaledValue];
    }
    return [super gmWaitForValue:value timeoutMS:timeoutMS error:error];
}

- (void)gmRegisterListener:(MTLSharedEventListener *)listener
                   atValue:(uint64_t)value
                     block:(MTLSharedEventNotificationBlock)block {
    if (id<MTLSharedEvent> system = [self gmSystemEvent]) {
        [self gmSyncFromSystemEventValue:system.signaledValue];
    }
    [super gmRegisterListener:listener atValue:value block:block];
}

- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block {
    [self gmRegisterListener:listener atValue:value block:block];
}

- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    const auto res = [self gmWaitForValue:value timeoutMS:milliseconds error:nil];
    return (res == gm::native::mtl::EventWaitResult::Satisfied) ? YES : NO;
}

- (id<MTLSharedEvent>)gmSystemEvent { return objc_getAssociatedObject(self, @selector(gmSystemEvent)); }

- (void)gmBindSystemEvent:(id<MTLSharedEvent>)system {
    objc_setAssociatedObject(self, @selector(gmSystemEvent), system, OBJC_ASSOCIATION_RETAIN);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc]
        initWithDispatchQueue:dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0)];
    objc_setAssociatedObject(system, @selector(gmBindSystemEvent:), listener, OBJC_ASSOCIATION_RETAIN);
    const uint64_t sysVal = system.signaledValue;
    [self gmSyncFromSystemEventValue:sysVal];
    [self gmFollowSystemEvent:system listener:listener after:std::max(sysVal, [super gmSignaledValue])];
}

- (void)gmFollowSystemEvent:(id<MTLSharedEvent>)system listener:(MTLSharedEventListener *)listener after:(uint64_t)value {
    if (value == UINT64_MAX) return;
    __weak GarnetNativeSharedEvent *weakSelf = self;
    [system notifyListener:listener atValue:value + 1u block:^(id<MTLSharedEvent> event, uint64_t reached) {
        GarnetNativeSharedEvent *event_ = weakSelf;
        if (!event_) return;
        [event_ gmSyncFromSystemEventValue:reached];
        MTLSharedEventListener *next = objc_getAssociatedObject(event, @selector(gmBindSystemEvent:));
        if (next) [event_ gmFollowSystemEvent:event listener:next after:std::max(reached, value + 1u)];
    }];
}

- (void)gmAdvanceCachedSignaled:(uint64_t)value {
    [super gmAdvanceCachedSignaled:value];
    id<MTLSharedEvent> system = [self gmSystemEvent];
    if (system && system.signaledValue < value) system.signaledValue = value;
}

@end

@implementation GarnetNativeFence {
    std::atomic<uint64_t> _pendingGen;
    gm::native::mtl::FenceState _state;
    std::mutex _submitMutex;
    uint64_t _submittedGen;
    __weak id _submitQueue;
}

- (void)gmNoteSubmittedGeneration:(uint64_t)gen onQueue:(id)queue {
    std::lock_guard<std::mutex> lock(_submitMutex);
    if (gen < _submittedGen) return;
    _submittedGen = gen;
    _submitQueue = queue;
}

/* Only the newest generation is known; an older one is waited for as before. */
- (BOOL)gmSubmittedGeneration:(uint64_t)gen onQueue:(id)queue {
    std::lock_guard<std::mutex> lock(_submitMutex);
    return _submittedGen == gen && _submitQueue == queue;
}

- (instancetype)initWithDevice:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _device = device;
    _pendingGen.store(0ull, std::memory_order_relaxed);
    return self;
}

- (uint64_t)gmReserveNextGeneration {
    return _pendingGen.fetch_add(1ull, std::memory_order_acq_rel) + 1ull;
}

- (uint64_t)gmPendingGeneration {
    return _pendingGen.load(std::memory_order_acquire);
}

- (uint64_t)gmCompletedGeneration {
    return _state.generation();
}

- (void)gmMarkCompletedGeneration:(uint64_t)gen {
    _state.complete(gen);
}

- (gm::native::mtl::EventWaitResult)gmWaitForGeneration:(uint64_t)targetGen
                                              timeoutMS:(uint64_t)timeoutMS
                                                  error:(NSError * _Nullable * _Nullable)error {
    uint64_t observed = 0ull;
    const auto res = _state.wait_generation(targetGen, timeoutMS, observed);
    if (res == gm::native::mtl::EventWaitResult::Poisoned) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(4, @"fence poisoned due to command buffer error");
        }
    } else if (res == gm::native::mtl::EventWaitResult::Timeout) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"fence wait timeout waiting for gen %llu (observed %llu, timeout %llums)",
                                              static_cast<unsigned long long>(targetGen),
                                              static_cast<unsigned long long>(observed),
                                              static_cast<unsigned long long>(timeoutMS)]);
        }
    }
    return res;
}

- (void)gmPoisonWithReason:(NSString *)reason {
    _state.poison(reason ? std::string(reason.UTF8String) : std::string("fence poisoned"));
}

@end
