/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_system.h - Process-level integration outside Metal itself: kernel
 * driver check, WindowServer compatibility, video codecs and OpenGL surfaces.
 */
#ifndef GM_NATIVE_SYSTEM_H
#define GM_NATIVE_SYSTEM_H

#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* False when the loaded kernel driver is too old for this Metal driver. */
bool gm_native_kernel_compatible(io_service_t accelerator);
/* Installs the hooks that fit this process; repeated calls do nothing. */
void gm_native_system_attach(io_service_t accelerator);

/* Waits, for a bounded time, until submitted GPU work has finished. Set once at startup. */
void gm_native_set_gpu_drain(void (*drain)(void));

id gm_native_new_gl_drawable(void) NS_RETURNS_RETAINED;
int gm_native_gl_surface_mode(uint32_t sid, unsigned long long *mode, unsigned *width, unsigned *height);
/* AIR for a function made by the OpenGL front end; its own bitcode for any other function. */
NSData *gm_native_function_air(id function);

#ifdef __cplusplus
}
#endif

#endif
