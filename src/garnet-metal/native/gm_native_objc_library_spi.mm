/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_library_spi.mm - the rest of MTLLibrary and MTLFunction. System frameworks call the
 * private getters without asking first, so each one answers with the real value or an empty one.
 */
#import <Metal/Metal.h>
#import <objc/message.h>

#import "gm_native_objc_compiler.h"
#import "gm_native_objc_reflection.h"

#include <CommonCrypto/CommonDigest.h>

using gm::native::mtl::make_native_objc_error;

namespace {
typedef struct { unsigned char key[32]; } GarnetHashKey;

template <typename Work> void gm_async(Work work, void (^handler)(id, NSError *)) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *error = nil;
        id result = work(&error);
        if (handler) handler(result, error);
    });
}
} // namespace

@implementation GarnetNativeLibrary (Spi)
- (MTLLibraryType)type { return static_cast<MTLLibraryType>([self gmLibraryType]); }
- (NSString *)installName { return [self gmInstallName]; }
- (NSData *)bitcodeData { return [self gmBitcodeData]; }
- (NSArray *)externFunctionNames { return @[]; } /* Only stitching inputs have externs. */
- (id)newExternFunctionWithName:(NSString *)name { return nil; }
- (NSString *)libraryIdentifier { return nil; }
- (NSString *)overrideTriple { return nil; }
- (void)setOverrideTriple:(NSString *)triple {}
- (BOOL)shaderValidationEnabled { return NO; }
- (void)setShaderValidationEnabled:(BOOL)enabled {}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    return [[self gmBitcodeData] writeToURL:url options:NSDataWritingAtomic error:error];
}

- (id)newFunctionWithName:(NSString *)name constantValues:(id)values functionCache:(id)cache
                    error:(NSError **)error {
    return [self newFunctionWithName:name constantValues:values error:error];
}
- (id)newFunctionWithName:(NSString *)name constantValues:(id)values pipelineLibrary:(id)library
                    error:(NSError **)error {
    return [self newFunctionWithName:name constantValues:values error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(id)values pipelineLibrary:(id)library
          completionHandler:(void (^)(id, NSError *))handler {
    [self newFunctionWithName:name constantValues:values completionHandler:handler];
}
- (id)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor destinationArchive:(id)archive
                          error:(NSError **)error {
    return [self newFunctionWithDescriptor:descriptor error:error];
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                completionHandler:(void (^)(id, NSError *))handler {
    MTLFunctionDescriptor *copy = [descriptor copy];
    gm_async([=](NSError **error) { return [self newFunctionWithDescriptor:copy error:error]; }, handler);
}
- (id)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                                      error:(NSError **)error {
    if (error) *error = nil;
    id fn = [self newFunctionWithDescriptor:descriptor error:error];
    if (fn && [fn functionType] != MTLFunctionTypeIntersection) {
        if (error) *error = make_native_objc_error(5, @"not an intersection function");
        return nil;
    }
    return fn;
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)descriptor
                            completionHandler:(void (^)(id, NSError *))handler {
    MTLIntersectionFunctionDescriptor *copy = [descriptor copy];
    gm_async([=](NSError **error) { return [self newIntersectionFunctionWithDescriptor:copy error:error]; }, handler);
}
- (id)reflectionForFunctionWithName:(NSString *)name API_AVAILABLE(macos(26.0)) {
    return gm::native::mtl::framework_library_reflection([self gmBitcodeData], name);
}
@end

@implementation GarnetNativeFunction (Spi)
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (NSArray *)vertexAttributes { return gm::native::mtl::framework_function_value(self, "vertexAttributes"); }
- (NSArray *)stageInputAttributes { return gm::native::mtl::framework_function_value(self, "stageInputAttributes"); }
- (NSDictionary *)functionConstantsDictionary {
    return gm::native::mtl::framework_function_value(self, "functionConstantsDictionary") ?: @{};
}
- (NSArray *)bindings { return gm::native::mtl::framework_function_value(self, "bindings"); }
- (NSArray *)importedSymbols { return gm::native::mtl::framework_function_value(self, "importedSymbols"); }
- (NSArray *)importedLibraries { return gm::native::mtl::framework_function_value(self, "importedLibraries"); }
- (NSArray *)relocations { return nil; }
- (void)setRelocations:(NSArray *)relocations {}
- (NSString *)filePath { return nil; }
- (NSString *)unpackedFilePath { return nil; }
- (NSInteger)lineNumber { return 0; }
- (id)debugInstrumentationData { return nil; }
- (id)functionHandle { return nil; }
- (NSUInteger)renderTargetArrayIndexType { return 0u; }
- (id)newFunctionWithPluginData:(id)data bitcodeType:(uint8_t)type { return nil; }

- (const GarnetHashKey *)bitCodeHash {
    static char key;
    @synchronized(self) {
        NSData *hash = objc_getAssociatedObject(self, &key);
        if (!hash) {
            NSData *air = [self gmBitcodeData];
            GarnetHashKey value = {};
            CC_SHA256(air.bytes, static_cast<CC_LONG>(air.length), value.key);
            hash = [NSData dataWithBytes:&value length:sizeof(value)];
            objc_setAssociatedObject(self, &key, hash, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        return static_cast<const GarnetHashKey *>(hash.bytes);
    }
}

- (id)newArgumentEncoderWithBufferIndex:(NSUInteger)index pipelineLibrary:(id)library {
    return [(id<MTLFunction>)self newArgumentEncoderWithBufferIndex:index];
}
- (id)newArgumentEncoderWithBufferIndex:(NSUInteger)index
                             reflection:(MTLAutoreleasedArgument *)reflection
                        pipelineLibrary:(id)library {
    return [(id<MTLFunction>)self newArgumentEncoderWithBufferIndex:index reflection:reflection];
}
- (id)newArgumentEncoderWithBufferIndex:(NSUInteger)index
                             reflection:(MTLAutoreleasedArgument *)reflection
                         binaryArchives:(NSArray *)archives {
    return [(id<MTLFunction>)self newArgumentEncoderWithBufferIndex:index reflection:reflection];
}

- (id)reflectionWithOptions:(NSUInteger)options {
    return gm::native::mtl::framework_function_reflection(self, options);
}
- (id)reflectionWithOptions:(NSUInteger)options pipelineLibrary:(id)library { return [self reflectionWithOptions:options]; }
- (id)reflectionWithOptions:(NSUInteger)options binaryArchives:(NSArray *)archives {
    return [self reflectionWithOptions:options];
}
- (void)reflectionWithOptions:(NSUInteger)options completionHandler:(void (^)(id, NSError *))handler {
    gm_async([=](NSError **) { return [self reflectionWithOptions:options]; }, handler);
}
@end
