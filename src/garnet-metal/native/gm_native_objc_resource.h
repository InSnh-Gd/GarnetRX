/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_resource.h - completion queries behind the shared
 * MTLResource/MTLAllocation implementation in gm_native_objc_resource.mm.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RESOURCE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RESOURCE_H

#import <Foundation/Foundation.h>

#include "gm_native_mem.h"

#include <mutex>

namespace gm::native {
struct NativeBuffer;
}

namespace gm::native::mtl {

struct GarnetDeviceCore;

/* Implemented in gm_native_objc_command.mm, which owns the recorded work. */
bool resource_in_use(id resource);
/* Committed and not completed. Counted before the work is submitted, so it is exact under runnerMutex. */
bool any_command_buffer_in_flight();
void resource_wait_until_unused(id resource);

/* Moves a Shared buffer that a shader wrote to cached host memory before the program first reads it.
 * `use` holds what the buffer knows about itself. `bufferMutex` guards `bo` and `contentsExposed`. */
void move_shared_buffer_for_cpu_read(GarnetDeviceCore *core, NativeBuffer &bo, std::mutex &bufferMutex,
                                     const bool &contentsExposed, SharedContentsMoveInput use);

} // namespace gm::native::mtl

#endif
