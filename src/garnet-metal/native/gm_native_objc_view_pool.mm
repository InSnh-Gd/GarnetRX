/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_view_pool.mm - MTLTextureViewPool: views with consecutive
 * resource IDs, written straight into the device's resource heap.
 */
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_objects.h"
#import "gm_native_objc_resource_heap.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_texture.h"

#include <memory>
#include <mutex>
#include <string>
#include <vector>

__attribute__((visibility("hidden")))
API_AVAILABLE(macos(26.0))
@interface GarnetNativeTextureViewPool : NSObject
@property (nonatomic, readonly) GarnetDevice *device;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly) NSUInteger resourceViewCount;
@property (nonatomic, readonly) MTLResourceID baseResourceID;
@end

@implementation GarnetNativeTextureViewPool {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _mutex;
    NSMutableArray *_views; /* texture or NSNull; keeps the storage behind each descriptor */
    uint64_t _base;
}

- (nullable instancetype)initWithDevice:(GarnetDevice *)device
                                  count:(NSUInteger)count
                                  label:(nullable NSString *)label
                                  error:(NSError **)error {
    if (!(self = [super init])) return nil;
    _core = [device gmDeviceCore];
    std::string message = "resource view count is out of range";
    if (!count || count >= gm::native::mtl::ResourceHeap::kMaxCount || !_core ||
        !_core->resourceHeap.alloc_range(*_core, static_cast<uint32_t>(count), _base, message)) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @(message.c_str()));
        return nil;
    }
    _device = device;
    _label = [label copy];
    _resourceViewCount = count;
    _views = [NSMutableArray arrayWithCapacity:count];
    for (NSUInteger i = 0; i < count; ++i) [_views addObject:NSNull.null];
    return self;
}

- (void)dealloc {
    if (!_resourceViewCount) return;
    {
        std::lock_guard<std::mutex> lock(_core->imageMutex);
        for (NSUInteger i = 0; i < _resourceViewCount; ++i) [_core->images removeObjectForKey:@(_base + i)];
    }
    for (NSUInteger i = 0; i < _resourceViewCount; ++i) _core->resourceHeap.free(_base + i);
}

- (MTLResourceID)baseResourceID {
    MTLResourceID rid;
    rid._impl = _base;
    return rid;
}

- (MTLResourceID)gmStore:(GarnetNativeTexture *)texture atIndex:(NSUInteger)index {
    uint32_t desc[8] = {};
    NSError *error = nil;
    if (![texture gmBuildSqImgRsrc:desc error:&error])
        [NSException raise:NSInvalidArgumentException format:@"texture view has no descriptor: %@", error];
    const uint64_t rid = _base + index;
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_core->resourceHeap.write(rid, desc))
        [NSException raise:NSInternalInconsistencyException format:@"resource view pool slot is gone"];
    _views[index] = texture;
    {
        std::lock_guard<std::mutex> images(_core->imageMutex);
        if (!_core->images) _core->images = [NSMapTable strongToWeakObjectsMapTable];
        [_core->images setObject:texture forKey:@(rid)];
    }
    MTLResourceID out;
    out._impl = rid;
    return out;
}

- (void)gmCheckIndex:(NSUInteger)index count:(NSUInteger)count {
    if (index > _resourceViewCount || count > _resourceViewCount - index)
        [NSException raise:NSInvalidArgumentException format:@"resource view index is out of range"];
}

- (GarnetNativeTexture *)gmTexture:(id)texture {
    if (![texture isKindOfClass:GarnetNativeTexture.class] ||
        [static_cast<GarnetNativeTexture *>(texture) device] != _device)
        [NSException raise:NSInvalidArgumentException format:@"texture view needs a texture of this device"];
    return static_cast<GarnetNativeTexture *>(texture);
}

- (MTLResourceID)setTextureView:(id)texture atIndex:(NSUInteger)index {
    [self gmCheckIndex:index count:1];
    return [self gmStore:[self gmTexture:texture] atIndex:index];
}

- (MTLResourceID)setTextureView:(id)texture descriptor:(id)descriptor atIndex:(NSUInteger)index {
    [self gmCheckIndex:index count:1];
    id view = [(id)[self gmTexture:texture] newTextureViewWithDescriptor:descriptor];
    return [self gmStore:[self gmTexture:view] atIndex:index];
}

- (MTLResourceID)setTextureViewFromBuffer:(id)buffer descriptor:(id)descriptor offset:(NSUInteger)offset
                              bytesPerRow:(NSUInteger)bytesPerRow atIndex:(NSUInteger)index {
    [self gmCheckIndex:index count:1];
    id view = [(id<MTLBuffer>)buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
    return [self gmStore:[self gmTexture:view] atIndex:index];
}

- (MTLResourceID)copyResourceViewsFromPool:(id)pool sourceRange:(NSRange)range
                          destinationIndex:(NSUInteger)index {
    if (![pool isKindOfClass:GarnetNativeTextureViewPool.class] ||
        static_cast<GarnetNativeTextureViewPool *>(pool).device != _device)
        [NSException raise:NSInvalidArgumentException format:@"source pool belongs to another device"];
    auto *source = static_cast<GarnetNativeTextureViewPool *>(pool);
    [source gmCheckIndex:range.location count:range.length];
    [self gmCheckIndex:index count:range.length];
    NSArray *views;
    {
        std::lock_guard<std::mutex> lock(source->_mutex);
        views = [source->_views subarrayWithRange:range];
    }
    for (NSUInteger i = 0; i < views.count; ++i)
        if (views[i] != NSNull.null) [self gmStore:views[i] atIndex:index + i];
    MTLResourceID out;
    out._impl = _base + index;
    return out;
}

@end

@implementation GarnetDevice (TextureViewPools)

- (BOOL)supportsMTLTextureViewPools { return YES; }

- (nullable id)newTextureViewPoolWithDescriptor:(id)descriptor
                                          error:(NSError **)error API_AVAILABLE(macos(26.0)) {
    if (![descriptor isKindOfClass:MTLResourceViewPoolDescriptor.class]) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"missing resource view pool descriptor");
        return nil;
    }
    auto *d = static_cast<MTLResourceViewPoolDescriptor *>(descriptor);
    return [[GarnetNativeTextureViewPool alloc] initWithDevice:self count:d.resourceViewCount
                                                         label:d.label error:error];
}

@end
