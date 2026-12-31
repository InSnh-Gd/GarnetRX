/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_sharing.mm - events and textures passed to other processes, and the less used
 * MTLDevice entry points that only forward to an existing one.
 */
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>

#import "gm_native_objc_shell.h"
#import "gm_native_objc_sync.h"
#import "gm_native_objc_texture.h"

@interface MTLSharedTextureHandle (GarnetPrivate)
- (instancetype)initWithIOSurface:(IOSurfaceRef)surface label:(NSString *)label;
- (IOSurfaceRef)ioSurface;
@end

@protocol GarnetSystemEvent <MTLSharedEvent>
- (instancetype)initWithOptions:(NSInteger)options;
- (instancetype)initWithSharedEventHandle:(MTLSharedEventHandle *)handle;
- (instancetype)initWithMachPort:(mach_port_t)port;
- (mach_port_t)eventPort;
@end

/* Metal's own IOSurface-backed event class: it is what a handle carries between processes. */
static id<GarnetSystemEvent> gm_alloc_system_event() { return [objc_getClass("_MTLSharedEvent") alloc]; }

static GarnetNativeSharedEvent *gm_import_event(GarnetDevice *device, id<GarnetSystemEvent> system) {
    if (!system) return nil;
    GarnetNativeSharedEvent *event = [[GarnetNativeSharedEvent alloc] initWithDevice:device
                                                                       initialValue:system.signaledValue];
    event.label = system.label;
    [event gmBindSystemEvent:system];
    return event;
}

@implementation GarnetNativeSharedEvent (Sharing)
/* The kernel timeline stays the one the GPU uses. The bound system event mirrors it both ways. */
- (id<GarnetSystemEvent>)gmBoundSystemEvent {
    @synchronized(self) {
        id<GarnetSystemEvent> system = (id<GarnetSystemEvent>)[self gmSystemEvent];
        if (!system) {
            system = [gm_alloc_system_event() initWithOptions:0];
            if (!system) return nil;
            system.label = self.label;
            system.signaledValue = self.signaledValue;
            [self gmBindSystemEvent:system];
        }
        return system;
    }
}
- (nullable MTLSharedEventHandle *)newSharedEventHandle { return [[self gmBoundSystemEvent] newSharedEventHandle]; }
/* QuartzCore attaches this port to the surface of a drawable that a Metal 4 queue signals. */
- (mach_port_t)eventPort { return [[self gmBoundSystemEvent] eventPort]; }
@end

@implementation GarnetNativeTexture (Sharing)
- (nullable MTLSharedTextureHandle *)newSharedTextureHandle {
    IOSurfaceRef surface = self.iosurface;
    return surface ? [[MTLSharedTextureHandle alloc] initWithIOSurface:surface label:self.label] : nil;
}
@end

@interface GarnetDevice (SharedTextureProperties)
- (NSMutableDictionary *)copyIOSurfaceSharedTextureProperties:(MTLTextureDescriptor *)descriptor;
@end

@implementation GarnetDevice (Sharing)
- (nullable id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    return handle ? (id<MTLSharedEvent>)gm_import_event(self, [gm_alloc_system_event() initWithSharedEventHandle:handle])
                  : nil;
}
- (nullable id)newSharedEventWithMachPort:(mach_port_t)port {
    return port ? gm_import_event(self, [gm_alloc_system_event() initWithMachPort:port]) : nil;
}
- (nullable id)newSharedEventWithOptions:(NSInteger)options { return [(id<MTLDevice>)self newSharedEvent]; }
- (nullable id)newEventWithOptions:(NSInteger)options { return [(id<MTLDevice>)self newEvent]; }

/* The kMetal* creation properties are the format Metal's shared texture handle reads: it finds
 * the device from the registry ID, and the receiver rebuilds the descriptor from the rest. */
- (nullable id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    NSMutableDictionary *properties = [self copyIOSurfaceSharedTextureProperties:descriptor];
    if (!properties) return nil;
    MTLTextureDescriptor *copy = [descriptor copy];
    [properties addEntriesFromDictionary:@{
        @"kMetalRegistryID" : @(((id<MTLDevice>)self).registryID),
        @"kMetalTextureType" : @((NSUInteger)copy.textureType),
        @"kMetalTexturePixelFormat" : @((NSUInteger)copy.pixelFormat),
        @"kMetalTextureWidth" : @(copy.width),
        @"kMetalTextureHeight" : @(copy.height),
        @"kMetalTextureDepth" : @(copy.depth),
        @"kMetalTextureMipmapLevelCount" : @(copy.mipmapLevelCount),
        @"kMetalTextureSampleCount" : @(copy.sampleCount),
        @"kMetalTextureArrayLength" : @(copy.arrayLength),
        @"kMetalTextureUsage" : @((NSUInteger)copy.usage),
        @"kMetalTextureResourceOptions" : @((NSUInteger)copy.resourceOptions),
        @"kMetalTextureSwizzleKey" : @(((uint32_t)copy.swizzle.alpha << 24) | ((uint32_t)copy.swizzle.blue << 16) |
                                       ((uint32_t)copy.swizzle.green << 8) | (uint32_t)copy.swizzle.red),
        @"kMetalTextureGPUOptimization" : @(copy.allowGPUOptimizedContents),
    }];
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    if (!surface) return nil;
    id<MTLTexture> texture = [(id<MTLDevice>)self newTextureWithDescriptor:copy iosurface:surface plane:0];
    CFRelease(surface);
    return texture;
}
- (nullable id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)handle {
    IOSurfaceRef surface = [handle respondsToSelector:@selector(ioSurface)] ? [handle ioSurface] : nullptr;
    if (!surface) return nil;
    NSDictionary *created = CFBridgingRelease(IOSurfaceCopyValue(surface, CFSTR("CreationProperties")));
    if (![created isKindOfClass:NSDictionary.class]) return nil;
    /* The values come from another process. */
    NSUInteger (^value)(NSString *, NSUInteger) = ^(NSString *key, NSUInteger missing) {
        id number = created[key];
        return [number isKindOfClass:NSNumber.class] ? [number unsignedIntegerValue] : missing;
    };
    const uint64_t format = value(@"kMetalTexturePixelFormat", 0u);
    if (!format || !gm::native::mtl::lookup_mtl_format_traits((uint32_t)format)) return nil;
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:(MTLPixelFormat)format
                                     width:IOSurfaceGetWidth(surface) height:IOSurfaceGetHeight(surface) mipmapped:NO];
    descriptor.usage = value(@"kMetalTextureUsage", MTLTextureUsageShaderRead);
    const NSUInteger key = value(@"kMetalTextureSwizzleKey", 0x05040302u);
    const uint8_t channel[4] = {(uint8_t)key, (uint8_t)(key >> 8), (uint8_t)(key >> 16), (uint8_t)(key >> 24)};
    if (std::any_of(channel, channel + 4, [](uint8_t c) { return c > MTLTextureSwizzleAlpha; })) return nil;
    descriptor.swizzle = MTLTextureSwizzleChannelsMake((MTLTextureSwizzle)channel[0], (MTLTextureSwizzle)channel[1],
                                                       (MTLTextureSwizzle)channel[2], (MTLTextureSwizzle)channel[3]);
    const NSUInteger mode = (value(@"kMetalTextureResourceOptions", 0u) >> MTLResourceStorageModeShift) & 0xFu;
    descriptor.storageMode = mode <= MTLStorageModePrivate ? (MTLStorageMode)mode : MTLStorageModeShared;
    id<MTLTexture> texture = [(id<MTLDevice>)self newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    texture.label = handle.label;
    return texture;
}
- (nullable id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface
                                  plane:(NSUInteger)plane slice:(NSUInteger)slice {
    return slice ? nil : [(id<MTLDevice>)self newTextureWithDescriptor:descriptor iosurface:surface plane:plane];
}

/* Metal 4 stitched libraries and Core Image come through the descriptor form. */
- (nullable id)newLibraryWithDescriptor:(id)descriptor error:(NSError **)error {
    if ([descriptor isKindOfClass:MTLStitchedLibraryDescriptor.class])
        return [(id<MTLDevice>)self newLibraryWithStitchedDescriptor:descriptor error:error];
    if (error) *error = gm::native::mtl::make_native_objc_error(5, @"unknown library descriptor");
    return nil;
}
- (void)newLibraryWithDescriptor:(id)descriptor completionHandler:(MTLNewLibraryCompletionHandler)handler {
    if ([descriptor isKindOfClass:MTLStitchedLibraryDescriptor.class]) {
        [(id<MTLDevice>)self newLibraryWithStitchedDescriptor:descriptor completionHandler:handler];
    } else if (handler) {
        handler(nil, gm::native::mtl::make_native_objc_error(5, @"unknown library descriptor"));
    }
}

- (nullable id)newDynamicLibrary:(id<MTLLibrary>)library computeDescriptor:(id)descriptor error:(NSError **)error {
    return [(id<MTLDevice>)self newDynamicLibrary:library error:error];
}
- (nullable id)newDynamicLibraryFromURL:(NSURL *)url error:(NSError **)error {
    return [(id<MTLDevice>)self newDynamicLibraryWithURL:url error:error];
}
- (nullable id)newDynamicLibraryWithURL:(NSURL *)url options:(NSUInteger)options error:(NSError **)error {
    return [(id<MTLDevice>)self newDynamicLibraryWithURL:url error:error];
}
- (nullable id)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                             maxCount:(NSUInteger)count options:(MTLResourceOptions)options {
    return [(id<MTLDevice>)self newIndirectCommandBufferWithDescriptor:descriptor maxCommandCount:count options:options];
}
- (nullable id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                                                  error:(NSError **)error API_AVAILABLE(macos(13.0)) {
    return [(id<MTLDevice>)self newRenderPipelineStateWithMeshDescriptor:descriptor
                                                                options:MTLPipelineOptionNone reflection:nil error:error];
}
- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
                               completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler API_AVAILABLE(macos(13.0)) {
    MTLMeshRenderPipelineDescriptor *copy = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id state = [self newRenderPipelineStateWithMeshDescriptor:copy error:&error];
        if (handler) handler(state, error);
    });
}

/* Settings that do not apply to this driver. */
- (NSDictionary *)pluginData { return nil; }
- (void)setPluginData:(NSDictionary *)data {}
- (void)compilerPropagatesThreadPriority:(bool)value {}
- (BOOL)metalAssertionsEnabled { return NO; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled {}
- (void)setGPUAssertionsEnabled:(BOOL)enabled {}
- (void)setWritableHeapsEnabled:(BOOL)enabled {}
- (void)setCommandBufferErrorOptions:(NSUInteger)options {}
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)value {}
- (void)setRequiresLegacyCompilerProcessesCount:(BOOL)value {}
- (NSUInteger)halfFPConfig { return 0x3Fu; }
- (id)getMostCompatibleArchitecture:(NSArray *)candidates { return candidates.firstObject; }
@end
