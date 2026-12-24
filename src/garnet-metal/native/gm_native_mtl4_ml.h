/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mtl4_ml.h - Metal 4 machine learning on the native backend.
 */
#pragma once

#import <Metal/Metal.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

/* Opens url when it is a machine learning package; *handled stays NO for any other library. */
id _Nullable gm_native_ml_library(id<MTLDevice> device, NSURL *url,
                                  id _Nullable (^systemLoader)(NSError * _Nullable * _Nullable),
                                  BOOL *handled, NSError * _Nullable * _Nullable error)
    NS_RETURNS_RETAINED API_AVAILABLE(macos(26.0));

id _Nullable gm_native_ml_pipeline(id<MTLDevice> device, id _Nullable descriptor,
                                   NSError * _Nullable * _Nullable error)
    NS_RETURNS_RETAINED API_AVAILABLE(macos(26.0));

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
