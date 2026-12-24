/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_log.mm - shader logging: one buffer per command buffer, printed
 * when the GPU is done with it.
 */
#import "gm_native_objc_log.h"
#import "gm_native_objc_compiler.h"

#include <os/log.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../garnet_logstate_pure.h"
#include "gm_air_log.h"
#include "gm_air_metadata.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"

using gm::air::GmAirLogRecord;
static_assert(gm::air::kGmAirLogHeaderBytes == RDNA4_LOGSTATE_HEADER_BYTES);
static_assert(gm::air::kGmAirLogMaxArgs == RDNA4_LOGSTATE_MAX_ARGS);
static_assert(offsetof(rdna4_logstate_ring_header_t, write_offset) == gm::air::kGmAirLogWriteOffset);
static_assert(offsetof(rdna4_logstate_ring_header_t, capacity) == gm::air::kGmAirLogCapacity);
static_assert(offsetof(rdna4_logstate_ring_header_t, dropped_count) == gm::air::kGmAirLogDropped);
static_assert(offsetof(rdna4_logstate_ring_header_t, min_level) == gm::air::kGmAirLogMinLevel);
static_assert(static_cast<uint32_t>(MTLLogLevelDebug) == gm::air::GM_AIR_LOG_DEBUG &&
              static_cast<uint32_t>(MTLLogLevelFault) == gm::air::GM_AIR_LOG_FAULT);

/* ---- Strings ---- */

static std::mutex g_stringMutex;

static std::unordered_map<uint64_t, std::string> &log_strings() {
    static auto *strings = new std::unordered_map<uint64_t, std::string>();
    return *strings;
}

static const char *log_string(uint64_t key) {
    std::lock_guard<std::mutex> lock(g_stringMutex);
    const auto it = log_strings().find(key);
    return it == log_strings().end() ? nullptr : it->second.c_str(); /* never erased */
}

void gm_register_log_strings(const void *code, size_t size) {
    static const char intrinsic[] = "air.os_log";
    if (!code || !memmem(code, size, intrinsic, sizeof(intrinsic) - 1u)) return;
    const auto *bytes = static_cast<const uint8_t *>(code);
    auto add = [](const uint8_t *bitcode, size_t length) {
        gm::air::AirModule mod;
        std::string err;
        if (!gm::air::parse_air_bitcode(bitcode, length, mod, err)) return;
        std::lock_guard<std::mutex> lock(g_stringMutex);
        for (std::string &s : gm::air::air_log_strings(mod)) {
            const uint64_t key = gm::air::air_log_key(s.data(), s.size());
            log_strings().emplace(key, std::move(s));
        }
    };
    if (size >= 4u && std::memcmp(bytes, "MTLB", 4u) == 0) {
        gm::air::MtlbArchive archive;
        std::string err;
        if (!gm::air::parse_mtlb(bytes, size, false, archive, err)) return;
        for (const auto &fn : archive.functions)
            if (fn.has_bitcode) add(fn.bitcode_ptr, fn.bitcode_size);
    } else {
        add(bytes, size);
    }
}

/* ---- Log state ---- */

static NSError *log_error(MTLLogStateError code, NSString *message) {
    return [NSError errorWithDomain:MTLLogStateErrorDomain code:code
                           userInfo:@{NSLocalizedDescriptionKey : message}];
}

@implementation GarnetNativeLogState {
    rdna4_logstate_plan_t _plan;
    std::mutex _mutex;
    NSMutableArray<GarnetNativeBuffer *> *_idle;
    NSMutableArray *_handlers;
    NSMutableDictionary<NSString *, os_log_t> *_logs;
@public
    BOOL _toStderr;
}

- (instancetype)initWithDevice:(GarnetDevice *)device bufferSize:(NSInteger)bufferSize
                         level:(MTLLogLevel)level error:(NSError **)error {
    if (!(self = [super init])) return nil;
    if (!rdna4_logstate_validate_descriptor(bufferSize, level, ((id<MTLDevice>)device).maxBufferLength, &_plan)) {
        if (error)
            *error = _plan.err_code == RDNA4_LOGSTATE_ERR_INVALID_SIZE
                ? log_error(MTLLogStateErrorInvalidSize,
                            [NSString stringWithFormat:@"invalid log buffer size %ld", (long)bufferSize])
                : log_error(MTLLogStateErrorInvalid,
                            [NSString stringWithFormat:@"invalid log level %ld", (long)level]);
        return nil;
    }
    _device = device;
    _idle = [NSMutableArray array];
    _handlers = [NSMutableArray array];
    _logs = [NSMutableDictionary dictionary];
    /* The first buffer is made here, where running out of memory can be reported. */
    GarnetNativeBuffer *buffer = [self gmNewBuffer:error];
    if (!buffer) return nil;
    [_idle addObject:buffer];
    return self;
}

- (GarnetNativeBuffer *)gmNewBuffer:(NSError **)error {
    GarnetNativeBuffer *buffer = [[GarnetNativeBuffer alloc] initWithCore:[_device gmDeviceCore] device:_device
                                                                   length:_plan.alloc_bytes bytes:nullptr
                                                                  options:MTLResourceStorageModeShared error:nil];
    if (buffer.contents) {
        std::memset(buffer.contents, 0, _plan.alloc_bytes);
        return buffer;
    }
    if (error)
        *error = log_error(MTLLogStateErrorInvalidSize, @"the log buffer does not fit into memory");
    return nil;
}

- (GarnetNativeBuffer *)gmTakeBuffer {
    if (_plan.min_level == RDNA4_LOG_LEVEL_UNDEFINED) return nil;
    GarnetNativeBuffer *buffer = nil;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        buffer = _idle.lastObject;
        if (buffer) [_idle removeLastObject];
    }
    if (!buffer) buffer = [self gmNewBuffer:nil];
    if (buffer) rdna4_logstate_ring_init(buffer.contents, _plan.alloc_bytes, _plan.capacity, _plan.min_level, 0u);
    return buffer;
}

- (void)addLogHandler:(void (^)(NSString *, NSString *, MTLLogLevel, NSString *))block {
    std::lock_guard<std::mutex> lock(_mutex);
    if (block) [_handlers addObject:[block copy]];
}

- (os_log_t)gmLogForSubsystem:(NSString *)subsystem category:(NSString *)category {
    if (!subsystem) return OS_LOG_DEFAULT;
    NSString *key = [NSString stringWithFormat:@"%@\x1f%@", subsystem, category];
    std::lock_guard<std::mutex> lock(_mutex);
    os_log_t log = _logs[key];
    if (!log) _logs[key] = log = os_log_create(subsystem.UTF8String, category ? category.UTF8String : "");
    return log;
}

- (void)gmEmit:(NSArray *)handlers subsystem:(NSString *)subsystem category:(NSString *)category
         level:(MTLLogLevel)level message:(const char *)message {
    NSString *text = [NSString stringWithUTF8String:message] ?: @"";
    if (_toStderr)
        std::fprintf(stderr, "[%s:%s] %s\n", subsystem ? subsystem.UTF8String : "", category ? category.UTF8String : "",
                     message);
    for (void (^handler)(NSString *, NSString *, MTLLogLevel, NSString *) in handlers)
        handler(subsystem, category, level, text);
    if (handlers.count || _toStderr) return;
    const os_log_type_t type = level == MTLLogLevelDebug ? OS_LOG_TYPE_DEBUG
                             : level == MTLLogLevelInfo ? OS_LOG_TYPE_INFO
                             : level == MTLLogLevelError ? OS_LOG_TYPE_ERROR
                             : level == MTLLogLevelFault ? OS_LOG_TYPE_FAULT : OS_LOG_TYPE_DEFAULT;
    os_log_with_type([self gmLogForSubsystem:subsystem category:category], type, "%{public}s", message);
}

- (void)gmDrainBuffer:(GarnetNativeBuffer *)buffer {
    rdna4_logstate_ring_header_t header;
    std::memcpy(&header, buffer.contents, sizeof(header));
    const uint32_t used = std::min(header.write_offset, _plan.capacity);
    if (used == 0u && header.dropped_count == 0u) {
        std::lock_guard<std::mutex> lock(_mutex);
        [_idle addObject:buffer];
        return;
    }
    const auto *base = static_cast<const uint8_t *>(buffer.contents) + RDNA4_LOGSTATE_HEADER_BYTES;
    const std::vector<uint8_t> records(base, base + used);
    /* Space that was reserved past the end keeps what it held, so it must never look like a record. */
    std::memset(static_cast<uint8_t *>(buffer.contents) + RDNA4_LOGSTATE_HEADER_BYTES, 0, used);
    NSArray *handlers = nil;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        [_idle addObject:buffer];
        handlers = [_handlers copy];
    }
    auto string = [](uint64_t key) -> NSString * {
        const char *s = key ? log_string(key) : nullptr;
        return s ? [NSString stringWithUTF8String:s] : nil;
    };
    std::vector<char> message(RDNA4_LOGSTATE_MAX_MESSAGE_BYTES);
    for (size_t at = 0u; at + sizeof(GmAirLogRecord) <= used;) {
        GmAirLogRecord r;
        std::memcpy(&r, records.data() + at, sizeof(r));
        if (r.magic != gm::air::kGmAirLogMagic || r.arg_count > gm::air::kGmAirLogMaxArgs ||
            r.bytes != sizeof(r) + r.arg_count * 8u || at + r.bytes > used)
            break;
        uint64_t args[gm::air::kGmAirLogMaxArgs] = {};
        std::memcpy(args, records.data() + at + sizeof(r), r.arg_count * 8u);
        const char *format = log_string(r.format);
        rdna4_logstate_format_message(format ?: "<unknown shader log format>", r.arg_count, r.types, args, nullptr,
                                      message.data(), message.size());
        [self gmEmit:handlers subsystem:string(r.subsystem) category:string(r.category)
               level:static_cast<MTLLogLevel>(r.level) message:message.data()];
        at += r.bytes;
    }
    if (header.dropped_count) {
        std::snprintf(message.data(), message.size(), "shader log buffer is full: %u messages dropped (%u bytes)",
                      header.dropped_count, _plan.capacity);
        [self gmEmit:handlers subsystem:@"org.garnet.metal" category:@"logstate" level:MTLLogLevelError
             message:message.data()];
    }
}

@end

id gm_environment_log_state(GarnetDevice *device) {
    static const char *const names[] = {"Undefined", "Debug", "Info", "Notice", "Error", "Fault"};
    static NSInteger level = -1;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *wanted = std::getenv("MTL_LOG_LEVEL");
        if (wanted && std::strncmp(wanted, "MTLLogLevel", 11) == 0) wanted += 11;
        for (NSInteger i = 1; wanted && i < 6; ++i)
            if (std::strcmp(wanted, names[i]) == 0) level = i;
    });
    if (level < 0) return nil;
    static std::mutex mutex;
    static NSMapTable *states = [NSMapTable weakToStrongObjectsMapTable];
    std::lock_guard<std::mutex> lock(mutex);
    id state = [states objectForKey:device];
    if (state) return state;
    if (@available(macOS 15.0, *)) {
        const char *size = std::getenv("MTL_LOG_BUFFER_SIZE");
        const char *toStderr = std::getenv("MTL_LOG_TO_STDERR");
        GarnetNativeLogState *made =
            [[GarnetNativeLogState alloc] initWithDevice:device
                                              bufferSize:size ? std::atol(size) : RDNA4_LOGSTATE_DEFAULT_BUFFER_SIZE
                                                   level:static_cast<MTLLogLevel>(level) error:nil];
        if (made) made->_toStderr = toStderr && std::atoi(toStderr) != 0;
        if (made) [states setObject:made forKey:device];
        return made;
    }
    return nil;
}

@implementation GarnetNativeCommandBuffer (ShaderLog)

- (void)gmSetLogState:(id)state {
    if (!state) state = gm_environment_log_state(self.device);
    if (!state) return;
    if (@available(macOS 15.0, *)) {
        if (![state isKindOfClass:GarnetNativeLogState.class] ||
            [(GarnetNativeLogState *)state device] != self.device)
            [NSException raise:NSInvalidArgumentException format:@"the log state belongs to another device"];
        GarnetNativeLogState *log = state;
        GarnetNativeBuffer *buffer = [log gmTakeBuffer];
        if (!buffer) return;
        _logVA = buffer.gpuAddress;
        /* First in line: the messages of a command buffer come before its completion handlers. */
        [self addCompletedHandler:^(id) { [log gmDrainBuffer:buffer]; }];
    }
}

@end
