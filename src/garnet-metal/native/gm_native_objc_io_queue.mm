/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_io_queue.mm - Pure-native Objective-C++ Metal 3 Fast I/O
 * (GarnetNativeIOFileHandle, GarnetNativeIOCommandQueue,
 * GarnetNativeIOCommandBuffer). Zero Vulkan / zero SPIR-V.
 */
#import "gm_native_objc_io_queue.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"

#import <objc/message.h>
#import <objc/runtime.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__MAC_13_0)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static_assert((int)MTLIOStatusPending == RDNA4IO_STATUS_PENDING &&
              (int)MTLIOStatusCancelled == RDNA4IO_STATUS_CANCELLED &&
              (int)MTLIOStatusError == RDNA4IO_STATUS_ERROR &&
              (int)MTLIOStatusComplete == RDNA4IO_STATUS_COMPLETE,
              "MTLIOStatus enum mismatch");
static_assert((int)MTLIOErrorURLInvalid == RDNA4IO_ERR_URL_INVALID &&
              (int)MTLIOErrorInternal == RDNA4IO_ERR_INTERNAL,
              "MTLIOError enum mismatch");
static_assert((int)MTLIOCommandQueueTypeConcurrent == RDNA4IO_QUEUE_CONCURRENT &&
              (int)MTLIOCommandQueueTypeSerial == RDNA4IO_QUEUE_SERIAL,
              "MTLIOCommandQueueType enum mismatch");
static_assert((int)MTLIOPriorityHigh == RDNA4IO_PRIO_HIGH &&
              (int)MTLIOPriorityNormal == RDNA4IO_PRIO_NORMAL &&
              (int)MTLIOPriorityLow == RDNA4IO_PRIO_LOW,
              "MTLIOPriority enum mismatch");
static_assert((int)MTLIOCompressionMethodZlib == RDNA4IO_COMP_ZLIB &&
              (int)MTLIOCompressionMethodLZFSE == RDNA4IO_COMP_LZFSE &&
              (int)MTLIOCompressionMethodLZ4 == RDNA4IO_COMP_LZ4 &&
              (int)MTLIOCompressionMethodLZMA == RDNA4IO_COMP_LZMA &&
              (int)MTLIOCompressionMethodLZBitmap == RDNA4IO_COMP_LZBITMAP,
              "MTLIOCompressionMethod enum mismatch");
#pragma clang diagnostic pop
#endif

namespace {

enum NativeIOCmdKind : int {
    kCmdLoadBytes   = 0,
    kCmdLoadBuffer  = 1,
    kCmdLoadTexture = 2,
    kCmdCopyStatus  = 3,
    kCmdBarrier     = 4,
    kCmdWaitEvent   = 5,
    kCmdSignalEvent = 6,
};

void add_optional_protocol(Class cls, const char *protoName) {
    Protocol *p = objc_getProtocol(protoName);
    if (p && !class_conformsToProtocol(cls, p)) {
        class_addProtocol(cls, p);
    }
}

NSErrorDomain io_error_domain(void) {
#if defined(__MAC_13_0)
    if (@available(macOS 13.0, *)) {
        return MTLIOErrorDomain;
    }
#endif
    return @"MTLIOError";
}

NSError *make_io_error(NSInteger code, NSString *msg) {
    const NSInteger c =
        (code == RDNA4IO_ERR_URL_INVALID) ? RDNA4IO_ERR_URL_INVALID : RDNA4IO_ERR_INTERNAL;
    return [NSError errorWithDomain:io_error_domain()
                               code:c
                           userInfo:@{NSLocalizedDescriptionKey : msg ?: @"I/O error"}];
}

uint64_t monotonic_now_ns(void) {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(ts.tv_nsec);
}

dispatch_queue_t io_event_listener_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("org.garnet.metal.native.io.event-listener",
                                  DISPATCH_QUEUE_SERIAL);
    });
    return q;
}

qos_class_t io_priority_qos(NSInteger prio) {
    if (prio == RDNA4IO_PRIO_HIGH) {
        return QOS_CLASS_USER_INITIATED;
    }
    if (prio == RDNA4IO_PRIO_LOW) {
        return QOS_CLASS_UTILITY;
    }
    return QOS_CLASS_DEFAULT;
}

NSInteger desc_int(id obj, const char *selName, NSInteger fallback) {
    SEL s = sel_registerName(selName);
    if (!obj || ![obj respondsToSelector:s]) {
        return fallback;
    }
    return ((NSInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

NSUInteger desc_uint(id obj, const char *selName, NSUInteger fallback) {
    SEL s = sel_registerName(selName);
    if (!obj || ![obj respondsToSelector:s]) {
        return fallback;
    }
    return ((NSUInteger (*)(id, SEL))objc_msgSend)(obj, s);
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeIOCommand (internal record retaining strong refs)
 * ------------------------------------------------------------------------- */

__attribute__((visibility("hidden")))
@interface GarnetNativeIOCommand : NSObject {
@public
    NativeIOCmdKind kind;
    GarnetNativeIOFileHandle *handle;
    void *dstPtr;
    GarnetNativeBuffer *dstBuffer;
    GarnetNativeTexture *dstTexture;
    uint64_t dstOffset;
    uint64_t srcOffset;
    uint64_t size;
    NSUInteger slice;
    NSUInteger level;
    MTLOrigin origin;
    MTLSize texSize;
    rdna4io_tex_plan_t texPlan;
    GarnetNativeSharedEvent *event;
    uint64_t eventValue;
}
@end

@implementation GarnetNativeIOCommand
@end

/* -------------------------------------------------------------------------
 * GarnetNativeIOFileHandle (MTLIOFileHandle)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeIOFileHandle {
    __weak GarnetDevice *_dev;
    int _fd;
    uint64_t _fileSize;
}

+ (void)initialize {
    if (self == [GarnetNativeIOFileHandle class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_optional_protocol(self, "MTLIOFileHandle");
        });
    }
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                                    url:(NSURL *)url
                      compressionMethod:(NSInteger)method
                             compressed:(BOOL)compressed
                                  error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    _dev = device;
    _fd = -1;
    _fileSize = 0ull;

    if (!url || ![url isKindOfClass:[NSURL class]] || ![url isFileURL]) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_URL_INVALID,
                                   @"MTLIOFileHandle requires a valid file URL");
        }
        return nil;
    }
    if (compressed) {
        int mcode = RDNA4IO_ERR_INTERNAL;
        const char *why = nullptr;
        if (!gm::native::io::native_io_check_compression(static_cast<int>(method), mcode, why)) {
            if (error) {
                *error = make_io_error(mcode,
                                       why ? [NSString stringWithUTF8String:why]
                                           : @"unsupported compression method");
            }
            return nil;
        }
    }
    const char *path = url.fileSystemRepresentation;
    if (!path || !path[0]) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_URL_INVALID,
                                   @"MTLIOFileHandle URL has an empty path");
        }
        return nil;
    }
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        if (error) {
            *error = make_io_error(
                RDNA4IO_ERR_URL_INVALID,
                [NSString stringWithFormat:@"cannot open I/O file '%s': %s", path, strerror(e)]);
        }
        return nil;
    }
    struct stat st = {};
    if (fstat(fd, &st) != 0) {
        const int e = errno;
        close(fd);
        if (error) {
            *error = make_io_error(
                RDNA4IO_ERR_URL_INVALID,
                [NSString stringWithFormat:@"cannot stat I/O file '%s': %s", path, strerror(e)]);
        }
        return nil;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0) {
        close(fd);
        if (error) {
            *error = make_io_error(
                RDNA4IO_ERR_URL_INVALID,
                [NSString stringWithFormat:@"I/O URL '%s' is not a regular file", path]);
        }
        return nil;
    }
    _fd = fd;
    _fileSize = static_cast<uint64_t>(st.st_size);
    return self;
}

- (void)dealloc {
    if (_fd >= 0) {
        close(_fd);
        _fd = -1;
    }
}

- (nullable GarnetDevice *)gmDevice {
    return _dev;
}

- (uint64_t)gmFileSize {
    return _fileSize;
}

- (int)gmFileDescriptor {
    return _fd;
}

- (BOOL)gmReadInto:(void *)dst
              size:(size_t)size
            offset:(uint64_t)offset
             error:(NSError * _Nullable * _Nullable)error {
    std::string err;
    if (!gm::native::io::native_io_pread_exact(_fd, _fileSize, dst, size, offset, err)) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   [NSString stringWithUTF8String:err.c_str()]);
        }
        return NO;
    }
    return YES;
}

@end

/* -------------------------------------------------------------------------
 * Internal declarations connecting queue and command buffer
 * ------------------------------------------------------------------------- */

@interface GarnetNativeIOCommandQueue ()
- (dispatch_queue_t)gmCompletionQueue;
- (uint64_t)gmReserveSlotForBuffer:(GarnetNativeIOCommandBuffer *)cb;
- (void)gmAbandonUncommittedSlot:(uint64_t)slot;
- (BOOL)gmCommitBuffer:(GarnetNativeIOCommandBuffer *)cb slot:(uint64_t)slot;
- (BOOL)gmCancelSlotIfPending:(uint64_t)slot;
- (void)gmSlotDone:(uint64_t)slot;
- (nullable GarnetNativeBuffer *)gmAcquireStaging:(NSUInteger)size
                                           pooled:(BOOL *)outPooled
                                            error:(NSError * _Nullable * _Nullable)error;
- (void)gmReleaseStaging:(GarnetNativeBuffer *)buf pooled:(BOOL)pooled;
- (BOOL)gmBlitBufferFrom:(GarnetNativeBuffer *)src
               srcOffset:(NSUInteger)srcOffset
                toBuffer:(GarnetNativeBuffer *)dst
               dstOffset:(NSUInteger)dstOffset
                    size:(NSUInteger)size
                   error:(NSError * _Nullable * _Nullable)error;
- (BOOL)gmBlitBufferFrom:(GarnetNativeBuffer *)src
               srcOffset:(NSUInteger)srcOffset
                bytesRow:(NSUInteger)bpr
              bytesImage:(NSUInteger)bpi
                    size:(MTLSize)size
               toTexture:(GarnetNativeTexture *)dst
                   slice:(NSUInteger)slice
                   level:(NSUInteger)level
                  origin:(MTLOrigin)origin
                   error:(NSError * _Nullable * _Nullable)error;
@end

@interface GarnetNativeIOCommandBuffer ()
- (instancetype)initWithQueue:(GarnetNativeIOCommandQueue *)queue
                       device:(GarnetDevice *)device
           retainedReferences:(BOOL)retained;
- (void)gmExecuteOnWorkerWithSlot:(uint64_t)slot;
@end

/* -------------------------------------------------------------------------
 * GarnetNativeIOCommandQueue (MTLIOCommandQueue)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeIOCommandQueue {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    __weak GarnetDevice *_device;
    GarnetNativeCommandQueue *_blitQueue;
    dispatch_queue_t _workerQueue;
    dispatch_queue_t _completionQueue;
    pthread_mutex_t _schedMu;
    rdna4io_qsched_t _sched;
    NSMutableDictionary<NSNumber *, GarnetNativeIOCommandBuffer *> *_slotBuffers;
    pthread_mutex_t _stagingMu;
    NSMutableArray<GarnetNativeBuffer *> *_stagingPool;
    pthread_mutex_t _gpuMu;
    uint32_t _maxConcurrency;
}

+ (void)initialize {
    if (self == [GarnetNativeIOCommandQueue class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_optional_protocol(self, "MTLIOCommandQueue");
        });
    }
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !device) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL, @"device is not ready for Fast I/O");
        }
        return nil;
    }
    if (!descriptor) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"newIOCommandQueueWithDescriptor: requires a descriptor");
        }
        return nil;
    }
    const NSInteger type = desc_int(descriptor, "type", RDNA4IO_QUEUE_CONCURRENT);
    const NSInteger prio = desc_int(descriptor, "priority", RDNA4IO_PRIO_NORMAL);
    const NSUInteger maxCB = desc_uint(descriptor, "maxCommandBufferCount", 64);
    const NSUInteger maxConc = desc_uint(descriptor, "maxCommandsInFlight", 0);
    uint32_t effConc = 0u;
    const char *why = nullptr;
    if (!gm::native::io::native_io_check_queue_desc(
            static_cast<int>(type), static_cast<int>(prio),
            static_cast<uint64_t>(maxCB), static_cast<uint64_t>(maxConc),
            effConc, why)) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   why ? [NSString stringWithUTF8String:why]
                                       : @"invalid MTLIOCommandQueueDescriptor");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _blitQueue = [[GarnetNativeCommandQueue alloc] initWithCore:_core
                                                         device:device
                                          maxCommandBufferCount:16];
    if (!_blitQueue) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"failed to create internal native blit queue for Fast I/O");
        }
        return nil;
    }

    _maxConcurrency = effConc;
    const dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_CONCURRENT, io_priority_qos(prio), 0);
    _workerQueue = dispatch_queue_create("org.garnet.metal.native.io.worker", attr);
    _completionQueue = dispatch_queue_create("org.garnet.metal.native.io.completion",
                                             DISPATCH_QUEUE_SERIAL);
    pthread_mutex_init(&_schedMu, nullptr);
    pthread_mutex_init(&_stagingMu, nullptr);
    pthread_mutex_init(&_gpuMu, nullptr);
    rdna4io_qsched_init(&_sched, (type == RDNA4IO_QUEUE_SERIAL) ? 1 : 0, effConc);
    _slotBuffers = [NSMutableDictionary dictionary];
    _stagingPool = [NSMutableArray array];
    return self;
}

- (void)dealloc {
    pthread_mutex_lock(&_schedMu);
    rdna4io_qsched_destroy(&_sched);
    [_slotBuffers removeAllObjects];
    pthread_mutex_unlock(&_schedMu);
    pthread_mutex_destroy(&_schedMu);
    pthread_mutex_destroy(&_stagingMu);
    pthread_mutex_destroy(&_gpuMu);
}

- (nullable id)device {
    return _device;
}

- (nullable id)commandBuffer {
    GarnetDevice *dev = _device;
    if (!dev) {
        return nil;
    }
    return [[GarnetNativeIOCommandBuffer alloc] initWithQueue:self
                                                       device:dev
                                           retainedReferences:YES];
}

- (nullable id)commandBufferWithUnretainedReferences {
    GarnetDevice *dev = _device;
    if (!dev) {
        return nil;
    }
    return [[GarnetNativeIOCommandBuffer alloc] initWithQueue:self
                                                       device:dev
                                           retainedReferences:NO];
}

- (void)enqueueBarrier {
    pthread_mutex_lock(&_schedMu);
    rdna4io_qsched_barrier(&_sched);
    pthread_mutex_unlock(&_schedMu);
}

- (dispatch_queue_t)gmCompletionQueue {
    return _completionQueue;
}

- (void)gmDrainLocked {
    for (;;) {
        const uint64_t nextSlot = rdna4io_qsched_pick(&_sched);
        if (!nextSlot) {
            break;
        }
        NSNumber *key = @(nextSlot);
        GarnetNativeIOCommandBuffer *cb = _slotBuffers[key];
        [_slotBuffers removeObjectForKey:key];
        if (!cb) {
            rdna4io_qsched_complete(&_sched, nextSlot);
            continue;
        }
        dispatch_async(_workerQueue, ^{
            @autoreleasepool {
                [cb gmExecuteOnWorkerWithSlot:nextSlot];
            }
        });
    }
}

- (uint64_t)gmReserveSlotForBuffer:(GarnetNativeIOCommandBuffer *)cb {
    pthread_mutex_lock(&_schedMu);
    const uint64_t slot = rdna4io_qsched_reserve(&_sched, 0);
    if (slot) {
        _slotBuffers[@(slot)] = cb;
    }
    pthread_mutex_unlock(&_schedMu);
    return slot;
}

- (void)gmAbandonUncommittedSlot:(uint64_t)slot {
    if (!slot) {
        return;
    }
    pthread_mutex_lock(&_schedMu);
    (void)rdna4io_qsched_cancel_pending(&_sched, slot);
    [_slotBuffers removeObjectForKey:@(slot)];
    [self gmDrainLocked];
    pthread_mutex_unlock(&_schedMu);
}

- (BOOL)gmCommitBuffer:(GarnetNativeIOCommandBuffer *)cb slot:(uint64_t)slot {
    (void)cb;
    pthread_mutex_lock(&_schedMu);
    const int ok = rdna4io_qsched_mark_committed(&_sched, slot);
    if (ok) {
        [self gmDrainLocked];
    }
    pthread_mutex_unlock(&_schedMu);
    return ok ? YES : NO;
}

- (BOOL)gmCancelSlotIfPending:(uint64_t)slot {
    if (!slot) {
        return NO;
    }
    pthread_mutex_lock(&_schedMu);
    const int removed = rdna4io_qsched_cancel_pending(&_sched, slot);
    if (removed) {
        [_slotBuffers removeObjectForKey:@(slot)];
        [self gmDrainLocked];
    }
    pthread_mutex_unlock(&_schedMu);
    return removed ? YES : NO;
}

- (void)gmSlotDone:(uint64_t)slot {
    if (!slot) {
        return;
    }
    pthread_mutex_lock(&_schedMu);
    (void)rdna4io_qsched_complete(&_sched, slot);
    [self gmDrainLocked];
    pthread_mutex_unlock(&_schedMu);
}

- (nullable GarnetNativeBuffer *)gmAcquireStaging:(NSUInteger)size
                                           pooled:(BOOL *)outPooled
                                            error:(NSError * _Nullable * _Nullable)error {
    if (outPooled) {
        *outPooled = NO;
    }
    GarnetDevice *dev = _device;
    if (!dev) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL, @"device deallocated during I/O staging");
        }
        return nil;
    }
    const NSUInteger allocSize = (size <= RDNA4_IO_STAGING_CHUNK) ? RDNA4_IO_STAGING_CHUNK : size;
    if (size <= RDNA4_IO_STAGING_CHUNK) {
        pthread_mutex_lock(&_stagingMu);
        GarnetNativeBuffer *cached = _stagingPool.lastObject;
        if (cached) {
            [_stagingPool removeLastObject];
        }
        pthread_mutex_unlock(&_stagingMu);
        if (cached && cached.contents) {
            if (outPooled) {
                *outPooled = YES;
            }
            return cached;
        }
    }
    NSError *bErr = nil;
    GarnetNativeBuffer *buf = [[GarnetNativeBuffer alloc] initWithCore:_core
                                                                device:dev
                                                                length:allocSize
                                                                 bytes:nullptr
                                                               options:MTLResourceStorageModeShared
                                                                 error:&bErr];
    if (!buf || !buf.contents) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   bErr.localizedDescription ?: @"staging buffer allocation failed");
        }
        return nil;
    }
    if (outPooled && size <= RDNA4_IO_STAGING_CHUNK) {
        *outPooled = YES;
    }
    return buf;
}

- (void)gmReleaseStaging:(GarnetNativeBuffer *)buf pooled:(BOOL)pooled {
    if (!buf || !pooled || buf.length != RDNA4_IO_STAGING_CHUNK) {
        return;
    }
    pthread_mutex_lock(&_stagingMu);
    if (_stagingPool.count < RDNA4_IO_MAX_CONCURRENCY) {
        [_stagingPool addObject:buf];
    }
    pthread_mutex_unlock(&_stagingMu);
}

- (BOOL)gmBlitBufferFrom:(GarnetNativeBuffer *)src
               srcOffset:(NSUInteger)srcOffset
                toBuffer:(GarnetNativeBuffer *)dst
               dstOffset:(NSUInteger)dstOffset
                    size:(NSUInteger)size
                   error:(NSError * _Nullable * _Nullable)error {
    if (size == 0) {
        return YES;
    }
    pthread_mutex_lock(&_gpuMu);
    GarnetNativeCommandBuffer *cb = [_blitQueue commandBuffer];
    GarnetNativeBlitCommandEncoder *enc = cb ? [cb blitCommandEncoder] : nil;
    if (!cb || !enc) {
        pthread_mutex_unlock(&_gpuMu);
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"failed to create native blit encoder for buffer upload");
        }
        return NO;
    }
    [enc copyFromBuffer:src
           sourceOffset:srcOffset
               toBuffer:dst
      destinationOffset:dstOffset
                   size:size];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const MTLCommandBufferStatus st = cb.status;
    NSError *cbErr = cb.error;
    pthread_mutex_unlock(&_gpuMu);

    if (st != MTLCommandBufferStatusCompleted || cbErr) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   cbErr.localizedDescription ?: @"native buffer blit upload failed");
        }
        return NO;
    }
    return YES;
}

- (BOOL)gmBlitBufferFrom:(GarnetNativeBuffer *)src
               srcOffset:(NSUInteger)srcOffset
                bytesRow:(NSUInteger)bpr
              bytesImage:(NSUInteger)bpi
                    size:(MTLSize)size
               toTexture:(GarnetNativeTexture *)dst
                   slice:(NSUInteger)slice
                   level:(NSUInteger)level
                  origin:(MTLOrigin)origin
                   error:(NSError * _Nullable * _Nullable)error {
    pthread_mutex_lock(&_gpuMu);
    GarnetNativeCommandBuffer *cb = [_blitQueue commandBuffer];
    GarnetNativeBlitCommandEncoder *enc = cb ? [cb blitCommandEncoder] : nil;
    if (!cb || !enc) {
        pthread_mutex_unlock(&_gpuMu);
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"failed to create native blit encoder for texture upload");
        }
        return NO;
    }
    [enc copyFromBuffer:src
           sourceOffset:srcOffset
      sourceBytesPerRow:bpr
    sourceBytesPerImage:bpi
             sourceSize:size
              toTexture:dst
       destinationSlice:slice
       destinationLevel:level
      destinationOrigin:origin];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    const MTLCommandBufferStatus st = cb.status;
    NSError *cbErr = cb.error;
    pthread_mutex_unlock(&_gpuMu);

    if (st != MTLCommandBufferStatusCompleted || cbErr) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   cbErr.localizedDescription ?: @"native texture blit upload failed");
        }
        return NO;
    }
    if ([dst gmHasIoSurface]) {
        NSError *syncErr = nil;
        if (![dst gmSyncToIoSurfaceWithError:&syncErr]) {
            if (error) {
                *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                       syncErr.localizedDescription ?: @"IOSurface sync failed");
            }
            return NO;
        }
    }
    return YES;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeIOCommandBuffer (MTLIOCommandBuffer)
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeIOCommandBuffer {
    GarnetNativeIOCommandQueue *_q;
    __weak GarnetDevice *_dev;
    BOOL _retained;
    pthread_mutex_t _mu;
    pthread_cond_t _cond;
    rdna4io_cb_state_t _state;
    BOOL _finishing;
    uint64_t _slotId;
    NSError *_err;
    NSMutableArray<GarnetNativeIOCommand *> *_cmds;
    NSMutableArray<void (^)(id)> *_handlers;
    dispatch_semaphore_t _waitEventSem;
}

+ (void)initialize {
    if (self == [GarnetNativeIOCommandBuffer class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_optional_protocol(self, "MTLIOCommandBuffer");
        });
    }
}

- (instancetype)initWithQueue:(GarnetNativeIOCommandQueue *)queue
                       device:(GarnetDevice *)device
           retainedReferences:(BOOL)retained {
    self = [super init];
    if (!self) {
        return nil;
    }
    _q = queue;
    _dev = device;
    _retained = retained;
    pthread_mutex_init(&_mu, nullptr);
    pthread_cond_init(&_cond, nullptr);
    rdna4io_cb_init(&_state);
    _cmds = [NSMutableArray array];
    _handlers = [NSMutableArray array];
    return self;
}

- (void)dealloc {
    pthread_cond_destroy(&_cond);
    pthread_mutex_destroy(&_mu);
}

- (BOOL)retainedReferences {
    return _retained;
}

- (MTLIOStatus)status API_AVAILABLE(macos(13.0)) {
    pthread_mutex_lock(&_mu);
    const int s = _state.status;
    pthread_mutex_unlock(&_mu);
    return static_cast<MTLIOStatus>(s);
}

- (nullable NSError *)error {
    pthread_mutex_lock(&_mu);
    NSError *e = _err;
    pthread_mutex_unlock(&_mu);
    return e;
}

- (void)gmLatchLocked:(rdna4io_reason_t)reason
               mtlErr:(NSInteger)mtlErr
               detail:(nullable NSString *)detail {
    rdna4io_cb_latch_error(&_state, static_cast<int>(mtlErr), reason);
    if (!_err) {
        _err = make_io_error(mtlErr,
                             detail ?: [NSString stringWithUTF8String:rdna4io_reason_text(reason)]);
    }
}

- (BOOL)gmRecordCommandLocked:(nullable GarnetNativeIOCommand *)cmd {
    if (_finishing) {
        return NO;
    }
    const rdna4io_reason_t r = rdna4io_cb_add_command(&_state);
    if (r != RDNA4IO_OK) {
        [self gmLatchLocked:r mtlErr:RDNA4IO_ERR_INTERNAL detail:nil];
        return NO;
    }
    if (cmd) {
        [_cmds addObject:cmd];
    }
    return YES;
}

- (void)addCompletedHandler:(void (^)(id commandBuffer))block {
    if (!block) {
        return;
    }
    void (^copyBlk)(id) = [block copy];
    BOOL dispatchNow = NO;
    pthread_mutex_lock(&_mu);
    if (_state.phase == RDNA4IO_PHASE_TERMINAL) {
        dispatchNow = YES;
    } else {
        [_handlers addObject:copyBlk];
    }
    pthread_mutex_unlock(&_mu);
    if (dispatchNow) {
        dispatch_async([_q gmCompletionQueue], ^{
            copyBlk(self);
        });
    }
}

- (void)loadBytes:(void *)pointer
             size:(NSUInteger)size
     sourceHandle:(id)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![sourceHandle isKindOfClass:[GarnetNativeIOFileHandle class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"loadBytes: requires a GarnetNativeIOFileHandle"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    auto *fh = static_cast<GarnetNativeIOFileHandle *>(sourceHandle);
    if ([fh gmDevice] != _dev) {
        [self gmLatchLocked:RDNA4IO_R_DEVICE_MISMATCH mtlErr:RDNA4IO_ERR_INTERNAL detail:nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    const char *why = nullptr;
    if (!gm::native::io::native_io_check_load_bytes(
            [fh gmFileSize], static_cast<uint64_t>(sourceHandleOffset),
            static_cast<uint64_t>(size), pointer != nullptr, why)) {
        [self gmLatchLocked:RDNA4IO_R_SRC_OOB
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:why ? [NSString stringWithUTF8String:why] : nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdLoadBytes;
    cmd->handle = fh;
    cmd->dstPtr = pointer;
    cmd->size = static_cast<uint64_t>(size);
    cmd->srcOffset = static_cast<uint64_t>(sourceHandleOffset);
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)loadBuffer:(id)buffer
            offset:(NSUInteger)offset
              size:(NSUInteger)size
      sourceHandle:(id)sourceHandle
sourceHandleOffset:(NSUInteger)sourceHandleOffset {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![sourceHandle isKindOfClass:[GarnetNativeIOFileHandle class]] ||
        ![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"loadBuffer: invalid buffer or source handle"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    auto *fh = static_cast<GarnetNativeIOFileHandle *>(sourceHandle);
    auto *dst = static_cast<GarnetNativeBuffer *>(buffer);
    if ([fh gmDevice] != _dev || dst.device != _dev) {
        [self gmLatchLocked:RDNA4IO_R_DEVICE_MISMATCH mtlErr:RDNA4IO_ERR_INTERNAL detail:nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    const char *why = nullptr;
    if (!gm::native::io::native_io_check_load_buffer(
            [fh gmFileSize], static_cast<uint64_t>(sourceHandleOffset),
            static_cast<uint64_t>(dst.length), static_cast<uint64_t>(offset),
            static_cast<uint64_t>(size), why)) {
        [self gmLatchLocked:RDNA4IO_R_DST_OOB
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:why ? [NSString stringWithUTF8String:why] : nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdLoadBuffer;
    cmd->handle = fh;
    cmd->dstBuffer = dst;
    cmd->dstOffset = static_cast<uint64_t>(offset);
    cmd->size = static_cast<uint64_t>(size);
    cmd->srcOffset = static_cast<uint64_t>(sourceHandleOffset);
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)loadTexture:(id)texture
              slice:(NSUInteger)slice
              level:(NSUInteger)level
               size:(MTLSize)size
  sourceBytesPerRow:(NSUInteger)sourceBytesPerRow
sourceBytesPerImage:(NSUInteger)sourceBytesPerImage
  destinationOrigin:(MTLOrigin)destinationOrigin
       sourceHandle:(id)sourceHandle
 sourceHandleOffset:(NSUInteger)sourceHandleOffset {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![sourceHandle isKindOfClass:[GarnetNativeIOFileHandle class]] ||
        ![texture isKindOfClass:[GarnetNativeTexture class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"loadTexture: invalid texture or source handle"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    auto *fh = static_cast<GarnetNativeIOFileHandle *>(sourceHandle);
    auto *tex = static_cast<GarnetNativeTexture *>(texture);
    if ([fh gmDevice] != _dev || tex.device != _dev) {
        [self gmLatchLocked:RDNA4IO_R_DEVICE_MISMATCH mtlErr:RDNA4IO_ERR_INTERNAL detail:nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    const auto &td = [tex gmValidatedDesc];
    if (!gm::native::io::native_io_format_allowed(
            td.is_depth, td.is_stencil, static_cast<uint64_t>(tex.sampleCount))) {
        [self gmLatchLocked:RDNA4IO_R_BAD_LAYOUT
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"loadTexture: multisample or combined depth/stencil is unsupported"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    const MTLTextureType tt = tex.textureType;
    const bool is1D = (tt == MTLTextureType1D || tt == MTLTextureType1DArray ||
                       tt == MTLTextureTypeTextureBuffer);
    const bool is3D = (tt == MTLTextureType3D);
    rdna4io_tex_plan_t plan = {};
    const char *why = nullptr;
    if (!gm::native::io::native_io_plan_texture_load(
            [fh gmFileSize], static_cast<uint64_t>(sourceHandleOffset),
            static_cast<uint64_t>(sourceBytesPerRow), static_cast<uint64_t>(sourceBytesPerImage),
            static_cast<uint64_t>(tex.width), static_cast<uint64_t>(tex.height),
            static_cast<uint64_t>(tex.depth), static_cast<uint64_t>(tex.mipmapLevelCount),
            static_cast<uint64_t>(td.effective_slices),
            is1D, is3D, td.is_compressed, td.bpe,
            static_cast<uint64_t>(slice), static_cast<uint64_t>(level),
            static_cast<uint64_t>(destinationOrigin.x), static_cast<uint64_t>(destinationOrigin.y),
            static_cast<uint64_t>(destinationOrigin.z),
            static_cast<uint64_t>(size.width), static_cast<uint64_t>(size.height),
            static_cast<uint64_t>(size.depth),
            plan, why)) {
        [self gmLatchLocked:RDNA4IO_R_BAD_LAYOUT
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:why ? [NSString stringWithUTF8String:why] : nil];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdLoadTexture;
    cmd->handle = fh;
    cmd->dstTexture = tex;
    cmd->srcOffset = static_cast<uint64_t>(sourceHandleOffset);
    cmd->slice = slice;
    cmd->level = level;
    cmd->origin = destinationOrigin;
    cmd->texSize = size;
    cmd->texPlan = plan;
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)copyStatusToBuffer:(id)buffer offset:(NSUInteger)offset {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"copyStatusToBuffer: requires a GarnetNativeBuffer"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    auto *dst = static_cast<GarnetNativeBuffer *>(buffer);
    if (dst.device != _dev ||
        !rdna4io_range_ok(static_cast<uint64_t>(dst.length),
                          static_cast<uint64_t>(offset), sizeof(int64_t))) {
        [self gmLatchLocked:RDNA4IO_R_DST_OOB
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"copyStatusToBuffer: invalid device or out-of-bounds offset"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdCopyStatus;
    cmd->dstBuffer = dst;
    cmd->dstOffset = static_cast<uint64_t>(offset);
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)addBarrier {
    pthread_mutex_lock(&_mu);
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdBarrier;
    (void)[self gmRecordCommandLocked:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)waitForEvent:(id)event value:(uint64_t)value {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![event isKindOfClass:[GarnetNativeSharedEvent class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"waitForEvent: requires an MTLSharedEvent"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdWaitEvent;
    cmd->event = static_cast<GarnetNativeSharedEvent *>(event);
    cmd->eventValue = value;
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)signalEvent:(id)event value:(uint64_t)value {
    pthread_mutex_lock(&_mu);
    if (![self gmRecordCommandLocked:nil]) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (![event isKindOfClass:[GarnetNativeSharedEvent class]]) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"signalEvent: requires an MTLSharedEvent"];
        pthread_mutex_unlock(&_mu);
        return;
    }
    GarnetNativeIOCommand *cmd = [GarnetNativeIOCommand new];
    cmd->kind = kCmdSignalEvent;
    cmd->event = static_cast<GarnetNativeSharedEvent *>(event);
    cmd->eventValue = value;
    [_cmds addObject:cmd];
    pthread_mutex_unlock(&_mu);
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (void)enqueue {
    pthread_mutex_lock(&_mu);
    const BOOL needReserve = (!_slotId && !_finishing && rdna4io_cb_enqueue(&_state) != 0);
    pthread_mutex_unlock(&_mu);
    if (!needReserve) {
        return;
    }
    const uint64_t slot = [_q gmReserveSlotForBuffer:self];
    BOOL abandon = NO;
    pthread_mutex_lock(&_mu);
    if (!slot) {
        [self gmLatchLocked:RDNA4IO_R_INVALID_ARG
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:@"cannot reserve I/O queue slot"];
    } else if (_slotId || _finishing || _state.phase >= RDNA4IO_PHASE_COMMITTED) {
        abandon = YES;
    } else {
        _slotId = slot;
    }
    pthread_mutex_unlock(&_mu);
    if (abandon) {
        [_q gmAbandonUncommittedSlot:slot];
    }
}

- (BOOL)gmWriteStatus:(int64_t)statusVal
             toBuffer:(GarnetNativeBuffer *)dst
               offset:(uint64_t)off
                error:(NSError * _Nullable * _Nullable)error {
    if (!rdna4io_range_ok(static_cast<uint64_t>(dst.length), off, sizeof(statusVal))) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"copyStatusToBuffer: offset exceeds destination buffer length");
        }
        return NO;
    }
    if (dst.contents) {
        std::memcpy(static_cast<uint8_t *>(dst.contents) + off, &statusVal, sizeof(statusVal));
        if (dst.storageMode == MTLStorageModeManaged) {
            [dst didModifyRange:NSMakeRange(static_cast<NSUInteger>(off), sizeof(statusVal))];
        }
        return YES;
    }
    BOOL pooled = NO;
    NSError *err = nil;
    GarnetNativeBuffer *stg = [_q gmAcquireStaging:sizeof(statusVal) pooled:&pooled error:&err];
    if (!stg) {
        if (error) {
            *error = err ?: make_io_error(RDNA4IO_ERR_INTERNAL,
                                          @"copyStatusToBuffer: staging allocation failed");
        }
        return NO;
    }
    std::memcpy(stg.contents, &statusVal, sizeof(statusVal));
    const BOOL ok = [_q gmBlitBufferFrom:stg
                               srcOffset:0
                                toBuffer:dst
                               dstOffset:static_cast<NSUInteger>(off)
                                    size:sizeof(statusVal)
                                   error:&err];
    [_q gmReleaseStaging:stg pooled:pooled];
    if (!ok && error) {
        *error = err ?: make_io_error(RDNA4IO_ERR_INTERNAL,
                                      @"copyStatusToBuffer: blit upload failed");
    }
    return ok;
}

- (void)gmFinishWithReason:(rdna4io_reason_t)reason
                    mtlErr:(NSInteger)mtlErr
                    detail:(nullable NSString *)detail
                  startIdx:(NSUInteger)startIdx
               releaseSlot:(uint64_t)releaseSlot {
    NSArray<GarnetNativeIOCommand *> *cmds = nil;
    NSArray<void (^)(id)> *handlers = nil;
    int finalStatus = RDNA4IO_STATUS_ERROR;

    /* Single-finalizer claim before publishing TERMINAL so waiters and handlers
     * never observe completion before status writes, event poison, and slot release. */
    pthread_mutex_lock(&_mu);
    if (_finishing || _state.phase == RDNA4IO_PHASE_TERMINAL) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    _finishing = YES;
    if (reason != RDNA4IO_OK) {
        [self gmLatchLocked:reason mtlErr:mtlErr detail:detail];
    }
    if (reason == RDNA4IO_R_CANCELLED || (_state.cancel_requested && reason == RDNA4IO_OK)) {
        finalStatus = RDNA4IO_STATUS_CANCELLED;
    } else if (reason != RDNA4IO_OK || _state.sticky_reason != RDNA4IO_OK) {
        finalStatus = RDNA4IO_STATUS_ERROR;
    } else {
        finalStatus = RDNA4IO_STATUS_COMPLETE;
    }
    cmds = [_cmds copy];
    [_cmds removeAllObjects];
    _slotId = 0;
    pthread_mutex_unlock(&_mu);

    NSMutableArray<GarnetNativeIOCommand *> *writtenStatusCmds = [NSMutableArray array];
    BOOL statusWriteFailed = NO;
    NSError *statusWriteErr = nil;
    for (GarnetNativeIOCommand *c in cmds) {
        if (c->kind == kCmdCopyStatus && c->dstBuffer) {
            NSError *wErr = nil;
            if ([self gmWriteStatus:static_cast<int64_t>(finalStatus)
                           toBuffer:c->dstBuffer
                             offset:c->dstOffset
                              error:&wErr]) {
                [writtenStatusCmds addObject:c];
            } else {
                statusWriteFailed = YES;
                if (!statusWriteErr) {
                    statusWriteErr = wErr ?: make_io_error(
                        RDNA4IO_ERR_INTERNAL,
                        @"copyStatusToBuffer: failed to write terminal status");
                }
            }
        }
    }
    if (statusWriteFailed && finalStatus == RDNA4IO_STATUS_COMPLETE) {
        finalStatus = RDNA4IO_STATUS_ERROR;
        reason = RDNA4IO_R_GPU_FAILED;
        mtlErr = RDNA4IO_ERR_INTERNAL;
        for (GarnetNativeIOCommand *prev in writtenStatusCmds) {
            NSError *rewriteErr = nil;
            (void)[self gmWriteStatus:static_cast<int64_t>(RDNA4IO_STATUS_ERROR)
                             toBuffer:prev->dstBuffer
                               offset:prev->dstOffset
                                error:&rewriteErr];
        }
    }

    if (finalStatus != RDNA4IO_STATUS_COMPLETE && startIdx < cmds.count) {
        NSString *why = (finalStatus == RDNA4IO_STATUS_CANCELLED)
                            ? @"I/O producer command buffer was cancelled"
                            : @"I/O producer command buffer failed";
        for (NSUInteger i = startIdx; i < cmds.count; ++i) {
            GarnetNativeIOCommand *c = cmds[i];
            if (c->kind == kCmdSignalEvent && c->event) {
                [c->event gmPoisonWithReason:why];
            }
        }
    }

    if (releaseSlot) {
        [_q gmSlotDone:releaseSlot];
    }

    pthread_mutex_lock(&_mu);
    if (statusWriteFailed) {
        [self gmLatchLocked:RDNA4IO_R_GPU_FAILED
                     mtlErr:RDNA4IO_ERR_INTERNAL
                     detail:statusWriteErr.localizedDescription];
    }
    (void)rdna4io_cb_finish(&_state, reason, static_cast<int>(mtlErr));
    if (_state.status == RDNA4IO_STATUS_CANCELLED && !_err) {
        _err = make_io_error(RDNA4IO_ERR_INTERNAL, @"I/O command buffer was cancelled");
    } else if (_state.status == RDNA4IO_STATUS_ERROR && !_err) {
        _err = make_io_error(
            _state.sticky_mtl_err ? _state.sticky_mtl_err : RDNA4IO_ERR_INTERNAL,
            [NSString stringWithUTF8String:rdna4io_reason_text(_state.sticky_reason)]);
    }
    handlers = [_handlers copy];
    [_handlers removeAllObjects];
    pthread_cond_broadcast(&_cond);
    pthread_mutex_unlock(&_mu);

    if (handlers.count) {
        dispatch_async([_q gmCompletionQueue], ^{
            for (void (^h)(id) in handlers) {
                h(self);
            }
        });
    }
}

- (void)commit {
    pthread_mutex_lock(&_mu);
    if (!rdna4io_cb_commit(&_state)) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    BOOL cancelled = _state.cancel_requested != 0;
    uint64_t slot = _slotId;
    pthread_mutex_unlock(&_mu);

    if (cancelled) {
        if (slot) {
            (void)[_q gmCancelSlotIfPending:slot];
        }
        [self gmFinishWithReason:RDNA4IO_R_CANCELLED
                          mtlErr:RDNA4IO_ERR_INTERNAL
                          detail:@"I/O command buffer was cancelled before commit"
                        startIdx:0
                     releaseSlot:0];
        return;
    }

    if (!slot) {
        const uint64_t newSlot = [_q gmReserveSlotForBuffer:self];
        uint64_t abandonSlot = 0;
        pthread_mutex_lock(&_mu);
        if (_slotId) {
            slot = _slotId;
            abandonSlot = newSlot;
        } else {
            _slotId = newSlot;
            slot = newSlot;
        }
        cancelled = _state.cancel_requested != 0;
        pthread_mutex_unlock(&_mu);
        if (abandonSlot) {
            [_q gmAbandonUncommittedSlot:abandonSlot];
        }
        if (!slot) {
            [self gmFinishWithReason:RDNA4IO_R_INVALID_ARG
                              mtlErr:RDNA4IO_ERR_INTERNAL
                              detail:@"cannot reserve I/O queue slot on commit"
                            startIdx:0
                         releaseSlot:0];
            return;
        }
        if (cancelled && [_q gmCancelSlotIfPending:slot]) {
            [self gmFinishWithReason:RDNA4IO_R_CANCELLED
                              mtlErr:RDNA4IO_ERR_INTERNAL
                              detail:@"I/O command buffer was cancelled before execution"
                            startIdx:0
                         releaseSlot:0];
            return;
        }
    }

    if (![_q gmCommitBuffer:self slot:slot]) {
        [self gmFinishWithReason:RDNA4IO_R_CANCELLED
                          mtlErr:RDNA4IO_ERR_INTERNAL
                          detail:@"I/O command buffer queue slot was cancelled or unavailable"
                        startIdx:0
                     releaseSlot:0];
    }
}

- (void)tryCancel {
    BOOL cancelPendingSlot = NO;
    uint64_t slot = 0;
    dispatch_semaphore_t wakeSem = nil;
    pthread_mutex_lock(&_mu);
    if (_finishing || !rdna4io_cb_request_cancel(&_state)) {
        pthread_mutex_unlock(&_mu);
        return;
    }
    if (!_err) {
        _err = make_io_error(RDNA4IO_ERR_INTERNAL, @"I/O command buffer was cancelled");
    }
    if (_state.phase == RDNA4IO_PHASE_COMMITTED && _slotId) {
        cancelPendingSlot = YES;
        slot = _slotId;
    }
    wakeSem = _waitEventSem;
    pthread_mutex_unlock(&_mu);

    if (wakeSem) {
        dispatch_semaphore_signal(wakeSem);
    }
    if (cancelPendingSlot && [_q gmCancelSlotIfPending:slot]) {
        [self gmFinishWithReason:RDNA4IO_R_CANCELLED
                          mtlErr:RDNA4IO_ERR_INTERNAL
                          detail:@"I/O command buffer was cancelled before execution"
                        startIdx:0
                     releaseSlot:0];
    }
}

- (void)waitUntilCompleted {
    pthread_mutex_lock(&_mu);
    while (_state.phase != RDNA4IO_PHASE_TERMINAL) {
        if (_state.phase < RDNA4IO_PHASE_COMMITTED && _state.cancel_requested && !_finishing) {
            break;
        }
        pthread_cond_wait(&_cond, &_mu);
    }
    pthread_mutex_unlock(&_mu);
}

- (BOOL)gmCancelledNow {
    pthread_mutex_lock(&_mu);
    const BOOL stop = rdna4io_cb_should_stop(&_state) != 0;
    pthread_mutex_unlock(&_mu);
    return stop;
}

- (BOOL)gmExecLoadBuffer:(GarnetNativeIOCommand *)c
                   error:(NSError * _Nullable * _Nullable)error
               cancelled:(BOOL *)cancelled {
    if (c->size == 0u) {
        return YES;
    }
    GarnetNativeBuffer *dst = c->dstBuffer;
    if (dst.contents) {
        const BOOL ok = [c->handle gmReadInto:static_cast<uint8_t *>(dst.contents) + c->dstOffset
                                         size:static_cast<size_t>(c->size)
                                       offset:c->srcOffset
                                        error:error];
        if (ok && dst.storageMode == MTLStorageModeManaged) {
            [dst didModifyRange:NSMakeRange(static_cast<NSUInteger>(c->dstOffset),
                                            static_cast<NSUInteger>(c->size))];
        }
        return ok;
    }
    uint64_t done = 0u;
    while (done < c->size) {
        if ([self gmCancelledNow]) {
            if (cancelled) *cancelled = YES;
            return NO;
        }
        const uint64_t rem = c->size - done;
        const NSUInteger chunk =
            (rem > RDNA4_IO_STAGING_CHUNK) ? RDNA4_IO_STAGING_CHUNK : static_cast<NSUInteger>(rem);
        BOOL pooled = NO;
        GarnetNativeBuffer *stg = [_q gmAcquireStaging:chunk pooled:&pooled error:error];
        if (!stg) {
            return NO;
        }
        if (![c->handle gmReadInto:stg.contents size:chunk offset:c->srcOffset + done error:error]) {
            [_q gmReleaseStaging:stg pooled:pooled];
            return NO;
        }
        if ([self gmCancelledNow]) {
            [_q gmReleaseStaging:stg pooled:pooled];
            if (cancelled) *cancelled = YES;
            return NO;
        }
        const BOOL gpuOK = [_q gmBlitBufferFrom:stg
                                      srcOffset:0
                                       toBuffer:dst
                                      dstOffset:static_cast<NSUInteger>(c->dstOffset + done)
                                           size:chunk
                                          error:error];
        [_q gmReleaseStaging:stg pooled:pooled];
        if (!gpuOK) {
            return NO;
        }
        done += chunk;
    }
    return YES;
}

- (BOOL)gmExecLoadTexture:(GarnetNativeIOCommand *)c
                    error:(NSError * _Nullable * _Nullable)error
                cancelled:(BOOL *)cancelled {
    GarnetNativeTexture *tex = c->dstTexture;
    const rdna4io_tex_plan_t &p = c->texPlan;
    if (p.packed_bytes == 0u) {
        return YES;
    }
    if (tex.textureType == MTLTextureTypeTextureBuffer) {
        if (![tex.buffer isKindOfClass:[GarnetNativeBuffer class]]) {
            if (error) {
                *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                       @"texture buffer has invalid backing buffer");
            }
            return NO;
        }
        const auto &td = [tex gmValidatedDesc];
        auto *backing = static_cast<GarnetNativeBuffer *>(tex.buffer);
        const uint64_t dstOff =
            static_cast<uint64_t>(tex.bufferOffset) +
            static_cast<uint64_t>(c->origin.x) * static_cast<uint64_t>(td.bpe);
        const char *why = nullptr;
        if (!gm::native::io::native_io_check_load_buffer(
                [c->handle gmFileSize], c->srcOffset,
                static_cast<uint64_t>(backing.length), dstOff, p.row_bytes, why)) {
            if (error) {
                *error = make_io_error(
                    RDNA4IO_ERR_INTERNAL,
                    why ? [NSString stringWithUTF8String:why]
                        : @"texture buffer copy exceeds backing buffer bounds");
            }
            return NO;
        }
        GarnetNativeIOCommand *tmp = [GarnetNativeIOCommand new];
        tmp->kind = kCmdLoadBuffer;
        tmp->handle = c->handle;
        tmp->dstBuffer = backing;
        tmp->dstOffset = dstOff;
        tmp->srcOffset = c->srcOffset;
        tmp->size = p.row_bytes;
        return [self gmExecLoadBuffer:tmp error:error cancelled:cancelled];
    }
    if (p.packed_bytes > static_cast<uint64_t>(SIZE_MAX)) {
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   @"texture upload exceeds addressable memory");
        }
        return NO;
    }
    BOOL pooled = NO;
    GarnetNativeBuffer *stg =
        [_q gmAcquireStaging:static_cast<NSUInteger>(p.packed_bytes) pooled:&pooled error:error];
    if (!stg) {
        return NO;
    }
    std::string rerr;
    const bool readOK = gm::native::io::native_io_unpack_texture_rows(
        [c->handle gmFileDescriptor],
        [c->handle gmFileSize],
        p,
        c->srcOffset,
        static_cast<uint8_t *>(stg.contents),
        static_cast<size_t>(stg.length),
        rerr);
    if (!readOK) {
        [_q gmReleaseStaging:stg pooled:pooled];
        if (error) {
            *error = make_io_error(RDNA4IO_ERR_INTERNAL,
                                   [NSString stringWithUTF8String:rerr.c_str()]);
        }
        return NO;
    }
    if ([self gmCancelledNow]) {
        [_q gmReleaseStaging:stg pooled:pooled];
        if (cancelled) *cancelled = YES;
        return NO;
    }
    const NSUInteger packedBpr = static_cast<NSUInteger>(p.row_bytes);
    const NSUInteger packedBpi = static_cast<NSUInteger>(p.row_bytes * p.bh);
    const BOOL gpuOK = [_q gmBlitBufferFrom:stg
                                  srcOffset:0
                                   bytesRow:packedBpr
                                 bytesImage:packedBpi
                                       size:c->texSize
                                  toTexture:tex
                                      slice:c->slice
                                      level:c->level
                                     origin:c->origin
                                      error:error];
    [_q gmReleaseStaging:stg pooled:pooled];
    return gpuOK;
}

- (BOOL)gmExecWaitEvent:(GarnetNativeSharedEvent *)event
                  value:(uint64_t)value
                  error:(NSError * _Nullable * _Nullable)error
              cancelled:(BOOL *)cancelled {
    if (event.signaledValue >= value) {
        return YES;
    }
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    pthread_mutex_lock(&_mu);
    _waitEventSem = sem;
    pthread_mutex_unlock(&_mu);

    MTLSharedEventListener *listener =
        [[MTLSharedEventListener alloc] initWithDispatchQueue:io_event_listener_queue()];
    [event notifyListener:listener
                  atValue:value
                    block:^(id<MTLSharedEvent> e, uint64_t v) {
                        (void)e;
                        (void)v;
                        dispatch_semaphore_signal(sem);
                    }];

    const uint64_t startNS = monotonic_now_ns();
    BOOL ok = NO;
    for (;;) {
        if (event.signaledValue >= value) {
            ok = YES;
            break;
        }
        if ([self gmCancelledNow]) {
            if (cancelled) *cancelled = YES;
            break;
        }
        NSError *evErr = nil;
        const auto wr = [event gmWaitForValue:value timeoutMS:0 error:&evErr];
        if (wr == gm::native::mtl::EventWaitResult::Satisfied) {
            ok = YES;
            break;
        }
        if (wr == gm::native::mtl::EventWaitResult::Poisoned) {
            if (error) {
                *error = make_io_error(
                    RDNA4IO_ERR_INTERNAL,
                    evErr.localizedDescription ?: @"waitForEvent: producer event was poisoned");
            }
            break;
        }
        if (monotonic_now_ns() - startNS >= 60ull * 1000000000ull) {
            if (error) {
                *error = make_io_error(
                    RDNA4IO_ERR_INTERNAL,
                    [NSString stringWithFormat:@"waitForEvent: timed out waiting for value %llu",
                                               static_cast<unsigned long long>(value)]);
            }
            break;
        }
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_MSEC));
    }

    pthread_mutex_lock(&_mu);
    _waitEventSem = nil;
    pthread_mutex_unlock(&_mu);
    return ok;
}

- (void)gmExecuteOnWorkerWithSlot:(uint64_t)slot {
    NSArray<GarnetNativeIOCommand *> *cmds = nil;
    pthread_mutex_lock(&_mu);
    const int run = rdna4io_cb_begin_run(&_state);
    if (!run) {
        const int st = _state.status;
        const rdna4io_reason_t reason = _state.sticky_reason;
        const int mcode = _state.sticky_mtl_err;
        _state.phase = RDNA4IO_PHASE_COMMITTED;
        _state.status = RDNA4IO_STATUS_PENDING;
        pthread_mutex_unlock(&_mu);
        [self gmFinishWithReason:(st == RDNA4IO_STATUS_CANCELLED ? RDNA4IO_R_CANCELLED : reason)
                          mtlErr:(mcode ? mcode : RDNA4IO_ERR_INTERNAL)
                          detail:nil
                        startIdx:0
                     releaseSlot:slot];
        return;
    }
    cmds = [_cmds copy];
    pthread_mutex_unlock(&_mu);

    NSUInteger i = 0;
    for (; i < cmds.count; ++i) {
        if ([self gmCancelledNow]) {
            [self gmFinishWithReason:RDNA4IO_R_CANCELLED
                              mtlErr:RDNA4IO_ERR_INTERNAL
                              detail:@"I/O command buffer was cancelled"
                            startIdx:i
                         releaseSlot:slot];
            return;
        }
        GarnetNativeIOCommand *c = cmds[i];
        NSError *opErr = nil;
        BOOL cancelled = NO;
        BOOL ok = YES;
        switch (c->kind) {
        case kCmdLoadBytes:
            ok = [c->handle gmReadInto:c->dstPtr
                                  size:static_cast<size_t>(c->size)
                                offset:c->srcOffset
                                 error:&opErr];
            break;
        case kCmdLoadBuffer:
            ok = [self gmExecLoadBuffer:c error:&opErr cancelled:&cancelled];
            break;
        case kCmdLoadTexture:
            ok = [self gmExecLoadTexture:c error:&opErr cancelled:&cancelled];
            break;
        case kCmdBarrier:
            /* Prior load commands wait on their own native blit completion before returning. */
            break;
        case kCmdWaitEvent:
            ok = [self gmExecWaitEvent:c->event value:c->eventValue error:&opErr cancelled:&cancelled];
            break;
        case kCmdSignalEvent:
            ok = [c->event gmSignalValue:c->eventValue error:&opErr];
            break;
        case kCmdCopyStatus:
            /* Written in gmFinishWithReason with the terminal status. */
            break;
        }
        if (!ok) {
            [self gmFinishWithReason:(cancelled ? RDNA4IO_R_CANCELLED : RDNA4IO_R_GPU_FAILED)
                              mtlErr:RDNA4IO_ERR_INTERNAL
                              detail:opErr.localizedDescription
                            startIdx:i
                         releaseSlot:slot];
            return;
        }
    }

    [self gmFinishWithReason:RDNA4IO_OK
                      mtlErr:RDNA4IO_ERR_NONE
                      detail:nil
                    startIdx:cmds.count
                 releaseSlot:slot];
}

@end
