/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_compiler.h - Internal (hidden-visibility) runtime MSL->AIR
 * compiler bridge (via macOS built-in MTLCompilerService.xpc), real
 * MTLFunctionConstantValues specialization, NoCopy buffer factory, and
 * GarnetDevice real-app convenience initializers.
 *
 * Zero Xcode CLI dependency (works on CLT-only macOS 26), zero SPIR-V,
 * zero Vulkan, zero extra exported symbols from GarnetMetal.bundle.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMPILER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMPILER_H

#import "gm_native_objc_objects.h"
#import "gm_native_objc_shell.h"

#include <memory>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

/* Compile MSL source text to a real Apple AIR MTLB archive NSData using macOS's
 * built-in MTLCompilerService.xpc (works on CLT-only macOS 26). */
BOOL compile_msl_source_to_mtlb(NSString *source,
                                id _Nullable options,
                                NSData * _Nullable * _Nonnull outData,
                                NSError * _Nullable * _Nullable error);

/* The private MTLDevice that fronts MTLCompilerService: Metal.framework services that need a
 * _MTLDevice (source compilation, function stitching, function metadata) run through it. */
/* Stands in for MTLCompiler: reflection comes from AIR, never from the backend compiler service. */
id reflection_compiler();
id _Nullable msl_compiler_host(NSError * _Nullable * _Nullable error);

} // namespace gm::native::mtl

@interface GarnetDevice (GarnetM5CompilerInternal)
- (nullable instancetype)initLiveWithError:(NSError * _Nullable * _Nullable)error;
- (std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)gmDeviceCore;
- (nullable id)gmCompileLibraryWithSource:(NSString *)source
                                  options:(nullable id)options
                                    error:(NSError * _Nullable * _Nullable)error;
@end

@interface GarnetDevice (GarnetM5Compiler)
- (nullable instancetype)init;
- (nullable instancetype)initWithAcceleratorPort:(uint32_t)port;
- (void)newLibraryWithSource:(NSString *)source
                     options:(nullable id)options
           completionHandler:(void (^)(id _Nullable library, NSError * _Nullable error))completionHandler;
- (nullable id)newBufferWithBytesNoCopy:(void *)pointer
                                 length:(NSUInteger)length
                                options:(MTLResourceOptions)options
                            deallocator:(void (^ _Nullable)(void *pointer, NSUInteger length))deallocator;
- (BOOL)supportsMac2;
- (BOOL)supportsMetal3;
@end

namespace gm::native::mtl {
/* Values Metal.framework reads from the same function; nil when it cannot tell. */
id _Nullable framework_function_value(id function, const char *name);
id _Nullable framework_function_reflection(id function, NSUInteger options);
id _Nullable framework_library_reflection(NSData *_Nullable data, NSString *_Nullable name);
} // namespace gm::native::mtl

@interface GarnetNativeLibrary (GarnetM5Compiler)
- (nullable id)newFunctionWithName:(NSString *)name
                    constantValues:(id)constantValues
                             error:(NSError * _Nullable * _Nullable)error;
- (nullable id)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                   error:(NSError * _Nullable * _Nullable)error;
- (void)newFunctionWithName:(NSString *)name
             constantValues:(id)constantValues
          completionHandler:(void (^)(id _Nullable function, NSError * _Nullable error))completionHandler;
@end

NS_ASSUME_NONNULL_END

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_OBJC_COMPILER_H */
