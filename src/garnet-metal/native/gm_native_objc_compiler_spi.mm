/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_compiler_spi.mm - the device's compiler object (reflection
 * replies Metal asks for), function metadata and stitched libraries.
 */
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include "../garnet_stitch_reflection.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_reflection.h"

/* Matches Metal's `{?=II}` cache statistics return ABI. */
typedef struct {
    uint32_t a, b;
} GarnetNativeCacheStats;

typedef void (^GarnetReflectionHandler)(NSUInteger, dispatch_data_t _Nullable, NSString *_Nullable);

__attribute__((visibility("hidden")))
@interface GarnetNativeReflectionCompiler : NSObject
@end

/* A reply container with no records: what the stitching callback needs even when conversion fails. */
static dispatch_data_t gm_empty_reflection() {
    static dispatch_data_t reply;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        uint8_t *bytes = nullptr;
        size_t length = 0;
        if (rdna4_stitch_container(nullptr, 0, &bytes, &length)) {
            reply = dispatch_data_create(bytes, length, nil, DISPATCH_DATA_DESTRUCTOR_FREE);
        }
    });
    return reply;
}

@implementation GarnetNativeReflectionCompiler

- (NSUInteger)compilerFlags { return 0u; }
/* There are no cross-platform or cached shader libraries to manage. */
- (void)allowLibrariesFromOtherPlatforms {}
- (void)unloadShaderCaches {}
- (GarnetNativeCacheStats)libraryCacheStats { return (GarnetNativeCacheStats){0u, 0u}; }
- (GarnetNativeCacheStats)pipelineCacheStats { return (GarnetNativeCacheStats){0u, 0u}; }
- (NSArray *)getShaderCacheKeys { return nil; }

- (void)reflectionWithFunction:(id)function
                       options:(NSUInteger)options
             completionHandler:(GarnetReflectionHandler)completion {
    if (!completion) return;
    NSData *data = nil;
    if ([function isKindOfClass:GarnetNativeFunction.class]) {
        data = gm::native::mtl::function_reflection_data(function);
    } else if ([function respondsToSelector:@selector(reflectionData)]) {
        data = [function reflectionData];
    }
    const BOOL visible = [function respondsToSelector:@selector(functionType)] &&
                         [(id<MTLFunction>)function functionType] == MTLFunctionTypeVisible;
    const BOOL stitch = rdna4_reflection_wants_stitch(options, visible ? 1 : 0) != 0;
    if (data.length && stitch) {
        uint8_t *bytes = nullptr;
        size_t length = 0;
        if (rdna4_stitch_reflection(static_cast<const uint8_t *>(data.bytes), data.length, nullptr, &bytes,
                                    &length)) {
            completion(0u, dispatch_data_create(bytes, length, nil, DISPATCH_DATA_DESTRUCTOR_FREE), nil);
        } else {
            completion(1u, gm_empty_reflection(), @"cannot convert AIR reflection to stitching reflection");
        }
        return;
    }
    if (!data.length) {
        completion(1u, stitch ? gm_empty_reflection() : nil, @"function has no AIR reflection data");
        return;
    }
    completion(0u, dispatch_data_create(data.bytes, data.length, nil, ^{ (void)data; }), nil);
}

/* The other forms only add scheduling hints and caches; replies are produced immediately. */
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o compilerTask:(id)task
             completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync compilerTask:(id)task
             completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync binaryArchives:(id)archives
             completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync binaryArchives:(id)archives
                  compilerTask:(id)task completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync pipelineLibrary:(id)library
             completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync pipelineLibrary:(id)library
                  compilerTask:(id)task completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync pipelineLibrary:(id)library
                binaryArchives:(id)archives completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}
- (void)reflectionWithFunction:(id)f options:(NSUInteger)o sync:(BOOL)sync pipelineLibrary:(id)library
                binaryArchives:(id)archives compilerTask:(id)task completionHandler:(GarnetReflectionHandler)h {
    [self reflectionWithFunction:f options:o completionHandler:h];
}

@end

namespace {

/* The same function loaded through Metal.framework, which can stitch it and describe its
 * signature. Specialized functions are refused: their constants are not replayed there. */
id<MTLFunction> gm_framework_function(GarnetNativeFunction *function, NSError **error) {
    auto fail = [&](NSString *detail) -> id<MTLFunction> {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, detail);
        return nil;
    };
    NSData *data = function.gmLibraryData;
    if (!data.length) return fail(@"function was not loaded from a metallib");
    if (![function gmFuncConstants].empty()) return fail(@"specialized functions cannot be stitched or described");
    id<MTLDevice> host = gm::native::mtl::msl_compiler_host(error);
    if (!host) return nil;
    static char key;
    id<MTLLibrary> library = objc_getAssociatedObject(data, &key);
    if (!library) {
        dispatch_data_t blob = dispatch_data_create(data.bytes, data.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        library = [host newLibraryWithData:blob error:error];
        if (!library) return nil;
        objc_setAssociatedObject(data, &key, library, OBJC_ASSOCIATION_RETAIN);
    }
    id<MTLFunction> result = [library newFunctionWithName:[function gmEntryName]];
    return result ?: fail(@"function is missing from its own metallib");
}

id gm_framework_getter(GarnetNativeFunction *function, const char *name) {
    @try {
        id<MTLFunction> twin = gm_framework_function(function, nullptr);
        SEL sel = sel_registerName(name);
        if ([(NSObject *)twin respondsToSelector:sel]) return ((id (*)(id, SEL))objc_msgSend)(twin, sel);
    } @catch (NSException *exception) {
        NSLog(@"GarnetNative: %s of function %@ failed: %@", name, function.name, exception.reason);
    }
    return nil;
}

} // namespace

namespace gm::native::mtl {

id framework_function_value(id function, const char *name) {
    return gm_framework_getter(static_cast<GarnetNativeFunction *>(function), name);
}

id framework_function_reflection(id function, NSUInteger options) {
    @try {
        id twin = gm_framework_function(static_cast<GarnetNativeFunction *>(function), nullptr);
        SEL sel = sel_registerName("reflectionWithOptions:");
        if ([twin respondsToSelector:sel]) return ((id (*)(id, SEL, NSUInteger))objc_msgSend)(twin, sel, options);
    } @catch (NSException *exception) {
        NSLog(@"GarnetNative: function reflection failed: %@", exception.reason);
    }
    return nil;
}

id framework_library_reflection(NSData *data, NSString *name) {
    NSError *error = nil;
    id<MTLDevice> host = data.length ? msl_compiler_host(&error) : nil;
    if (!host || !name) return nil;
    @try {
        dispatch_data_t blob = dispatch_data_create(data.bytes, data.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id library = [host newLibraryWithData:blob error:&error];
        SEL sel = sel_registerName("reflectionForFunctionWithName:");
        if ([library respondsToSelector:sel]) return ((id (*)(id, SEL, id))objc_msgSend)(library, sel, name);
    } @catch (NSException *exception) {
        NSLog(@"GarnetNative: library reflection failed: %@", exception.reason);
    }
    return nil;
}

} // namespace gm::native::mtl

/* Private metadata getters of visible and stitchable functions (RenderBox, SwiftUI shaders). */
@implementation GarnetNativeFunction (Signature)
- (id)returnType { return gm_framework_getter(self, "returnType"); }
- (NSArray *)arguments { return gm_framework_getter(self, "arguments"); }
@end

id gm::native::mtl::reflection_compiler() {
    static GarnetNativeReflectionCompiler *compiler;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ compiler = [GarnetNativeReflectionCompiler new]; });
    return compiler;
}

@implementation GarnetDevice (CompilerSpi)

- (id)compiler { return gm::native::mtl::reflection_compiler(); }
- (void)allowLibrariesFromOtherPlatforms {}
- (void)unloadShaderCaches {}
- (GarnetNativeCacheStats)libraryCacheStats { return (GarnetNativeCacheStats){0u, 0u}; }
- (GarnetNativeCacheStats)pipelineCacheStats { return (GarnetNativeCacheStats){0u, 0u}; }
- (NSArray *)getShaderCacheKeys { return nil; }

/* Stitching is a source-to-AIR transform in Metal.framework; the native compiler then sees an
 * ordinary library. */
- (id)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                 error:(NSError **)error API_AVAILABLE(macos(12.0)) {
    if (error) *error = nil;
    auto fail = [&](NSString *detail) -> id {
        if (error && !*error) *error = gm::native::mtl::make_native_objc_error(5, detail);
        return nil;
    };
    if (![descriptor isKindOfClass:MTLStitchedLibraryDescriptor.class]) return fail(@"invalid stitched library descriptor");
    auto core = [self gmDeviceCore];
    if (!core || !self.isReady) return fail(@"GarnetDevice is not initialized");
    if (@available(macOS 15.0, *)) {
        if (descriptor.options & MTLStitchedLibraryOptionFailOnBinaryArchiveMiss)
            return fail(@"binary archives cannot hold stitched libraries");
    }
    NSMutableArray<id<MTLFunction>> *functions = [NSMutableArray array];
    for (id function in descriptor.functions) {
        if (![function isKindOfClass:GarnetNativeFunction.class] || [(GarnetNativeFunction *)function device] != self)
            return fail(@"stitched functions must come from this device");
        id<MTLFunction> twin = gm_framework_function(function, error);
        if (!twin) return nil;
        [functions addObject:twin];
    }
    id<MTLDevice> host = gm::native::mtl::msl_compiler_host(error);
    if (!host) return nil;
    NSData *data = nil;
    @try {
        MTLStitchedLibraryDescriptor *translated = [MTLStitchedLibraryDescriptor new];
        translated.functions = functions;
        translated.functionGraphs = descriptor.functionGraphs;
        id library = [host newLibraryWithStitchedDescriptor:translated error:error];
        if (!library) return fail(@"function stitching failed");
        for (NSString *name in @[ @"libraryDataContents", @"bitcodeData" ]) {
            SEL sel = NSSelectorFromString(name);
            if (!data.length && [library respondsToSelector:sel])
                data = ((id (*)(id, SEL))objc_msgSend)(library, sel);
        }
    } @catch (NSException *exception) {
        return fail([NSString stringWithFormat:@"function stitching failed: %@", exception.reason]);
    }
    if (![data isKindOfClass:NSData.class] || !data.length) return fail(@"stitched library has no AIR data");
    return [[GarnetNativeLibrary alloc] initWithCore:core device:self data:data error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(void (^)(id<MTLLibrary>, NSError *))handler API_AVAILABLE(macos(12.0)) {
    MTLStitchedLibraryDescriptor *snapshot = [descriptor copy];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id library = [self newLibraryWithStitchedDescriptor:snapshot error:&error];
        handler(library, error);
    });
}

@end
