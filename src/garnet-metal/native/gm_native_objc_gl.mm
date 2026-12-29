/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_gl.mm - What the system OpenGL renderer needs from a Metal
 * device: drawables, textures over window surfaces, and its shader functions.
 */
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <mutex>

#import "gm_native_objc_gl.h"
#import "gm_native_objc_shell.h"
#import "gm_native_system.h"

namespace {

std::mutex g_queues_mutex;
/* OpenGL waits for a surface, not for a queue, so the wait covers every live queue. */
NSHashTable<GarnetNativeCommandQueue *> *g_queues;

constexpr int64_t kDrainBudgetNs = 2ll * NSEC_PER_SEC;

void drain_queues() {
    NSArray<GarnetNativeCommandQueue *> *queues;
    {
        std::lock_guard<std::mutex> lock(g_queues_mutex);
        queues = g_queues.allObjects;
    }
    dispatch_group_t group = dispatch_group_create();
    for (GarnetNativeCommandQueue *queue in queues) {
        [queue gmFlushHeldCommandBuffers];
        dispatch_group_enter(group);
        /* Both queues are serial, so this runs after everything committed so far has retired. */
        dispatch_async([queue gmExecQueue], ^{
            dispatch_async([queue gmRetireQueue], ^{ dispatch_group_leave(group); });
        });
    }
    if (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, kDrainBudgetNs)))
        NSLog(@"GarnetNative: OpenGL surface wait timed out");
}

MTLPixelFormat surface_format(IOSurfaceRef surface) {
    switch (IOSurfaceGetPixelFormat(surface)) {
    case 'BGRA': return MTLPixelFormatBGRA8Unorm;
    case 'RGBA': return MTLPixelFormatRGBA8Unorm;
    case 'RGhA': return MTLPixelFormatRGBA16Float;
    case 'l10r': return MTLPixelFormatBGR10A2Unorm;
    case 'w30r': return static_cast<MTLPixelFormat>(554); /* MTLPixelFormatBGR10_XR */
    case 'w40a':
    case 'w40m': return static_cast<MTLPixelFormat>(552); /* MTLPixelFormatBGRA10_XR */
    case 'R10k':
    case 'AB30': return MTLPixelFormatRGB10A2Unorm;
    default: return MTLPixelFormatInvalid;
    }
}

/* The OpenGL renderer hands over Metal's own function objects. */
id own_function(GarnetDevice *device, id function) {
    if (!function || [function isKindOfClass:GarnetNativeFunction.class]) return function;
    static char key;
    @synchronized(function) {
        GarnetNativeFunction *own = objc_getAssociatedObject(function, &key);
        if (own) return own;
        NSData *air = gm_native_function_air(function);
        if (!air.length) return function;
        dispatch_data_t data = dispatch_data_create(air.bytes, air.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithData:data error:&error];
        NSString *name = [function name];
        if (![library.functionNames containsObject:name]) name = library.functionNames.firstObject;
        own = name ? [library newFunctionWithName:name] : nil;
        if (!own) {
            NSLog(@"GarnetNative: OpenGL shader rejected: %@", error.localizedDescription ?: @"no entry point");
            return function;
        }
        objc_setAssociatedObject(function, &key, own, OBJC_ASSOCIATION_RETAIN);
        return own;
    }
}

} // namespace

namespace gm::native::mtl {

void track_queue(GarnetNativeCommandQueue *queue) {
    std::lock_guard<std::mutex> lock(g_queues_mutex);
    if (!g_queues) {
        g_queues = [NSHashTable weakObjectsHashTable];
        gm_native_set_gpu_drain(drain_queues);
    }
    [g_queues addObject:queue];
}

id own_render_descriptor(GarnetDevice *device, id descriptor) {
    if (![descriptor isKindOfClass:MTLRenderPipelineDescriptor.class]) return descriptor;
    MTLRenderPipelineDescriptor *rpd = descriptor;
    id vertex = own_function(device, rpd.vertexFunction);
    id fragment = own_function(device, rpd.fragmentFunction);
    if (vertex == rpd.vertexFunction && fragment == rpd.fragmentFunction) return descriptor;
    rpd = [rpd copy];
    rpd.vertexFunction = vertex;
    rpd.fragmentFunction = fragment;
    return rpd;
}

} // namespace gm::native::mtl

@implementation GarnetDevice (OpenGL)

- (id)newGLDrawable { return gm_native_new_gl_drawable(); }

- (int)getSurfaceMode:(unsigned long long *)mode width:(unsigned *)width
               height:(unsigned *)height forId:(uint32_t)sid {
    return gm_native_gl_surface_mode(sid, mode, width, height);
}

/* surface is an OpenGL drawable or, for buffer 0, an IOSurface itself. */
- (nullable id)newTextureWithSurface:(id)surface buffer:(NSUInteger)buffer {
    if (!surface) return nil;
    IOSurfaceRef ios = nullptr;
    SEL lookup = sel_registerName("lookupIOSurfaceAtIndex:");
    if ([surface respondsToSelector:lookup])
        ios = ((IOSurfaceRef (*)(id, SEL, unsigned long long))objc_msgSend)(surface, lookup, buffer);
    else if (buffer == 0u && CFGetTypeID((__bridge CFTypeRef)surface) == IOSurfaceGetTypeID())
        ios = (IOSurfaceRef)CFRetain((__bridge CFTypeRef)surface);
    if (!ios) return nil;
    id texture = nil;
    const MTLPixelFormat format = surface_format(ios);
    if (format != MTLPixelFormatInvalid && IOSurfaceGetWidth(ios) && IOSurfaceGetHeight(ios)) {
        MTLTextureDescriptor *desc =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                               width:IOSurfaceGetWidth(ios)
                                                              height:IOSurfaceGetHeight(ios)
                                                           mipmapped:NO];
        desc.storageMode = MTLStorageModeManaged;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        texture = [self newTextureWithDescriptor:desc iosurface:ios plane:0u];
    }
    CFRelease(ios);
    return texture;
}

@end
