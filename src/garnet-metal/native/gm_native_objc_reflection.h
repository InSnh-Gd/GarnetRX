/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_reflection.h - pipeline and argument reflection, built by the
 * Metal framework from the AIRR data stored with each library function.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_REFLECTION_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_REFLECTION_H

#import "gm_native_objc_objects.h"

#include <map>
#include <memory>

NS_ASSUME_NONNULL_BEGIN

namespace gm::native::mtl {

/* Memory layout of one argument buffer struct, by [[id(n)]]. */
/* MTLDataTypeDepthStencilState; the constant needs the macOS 26 SDK. */
constexpr MTLDataType kDataTypeDepthStencilState = static_cast<MTLDataType>(132);

struct ArgumentLayout {
    struct Field {
        NSUInteger offset = 0;
        NSUInteger size = 0;
        MTLDataType type = MTLDataTypeNone;
        std::shared_ptr<const ArgumentLayout> nested; /* what a pointer to another argument buffer points at */
    };
    std::map<NSUInteger, Field> fields;
    NSUInteger length = 0;
    NSUInteger alignment = 1;

    static std::shared_ptr<const ArgumentLayout> from_struct(MTLStructType *type, unsigned depth = 0);
    static std::shared_ptr<const ArgumentLayout> from_descriptors(NSArray<MTLArgumentDescriptor *> *arguments);
};

NSData *_Nullable function_reflection_data(GarnetNativeFunction *_Nullable function);

/* Struct type of the buffer bound at `index`, or nil. */
MTLStructType *_Nullable function_buffer_struct(GarnetNativeFunction *function, NSUInteger index);

/* Decode stitchable/CIKernel return type & parameter bindings directly from AIRR reflectionData
 * when framework twin reflection is unavailable. */
bool airr_function_signature(GarnetNativeFunction *function,
                             id _Nullable *_Nonnull outReturnType,
                             NSArray *_Nullable *_Nonnull outArguments);

MTLComputePipelineReflection *_Nullable compute_reflection(GarnetDevice *device, id _Nullable function,
                                                           MTLStageInputOutputDescriptor *_Nullable stage_in,
                                                           MTLPipelineOption options, NSError **error);
/* Takes a render, mesh or tile pipeline descriptor. */
MTLRenderPipelineReflection *_Nullable render_reflection(GarnetDevice *device, id descriptor,
                                                         MTLPipelineOption options, NSError **error);

} // namespace gm::native::mtl

/* Pipeline states keep the reflection they were created with (-reflection). */
@interface NSObject (GarnetNativePipelineReflection)
- (void)gmSetReflection:(id)reflection;
@end

NS_ASSUME_NONNULL_END

#endif
