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

namespace gm::native::mtl {

/* Implemented in gm_native_objc_command.mm, which owns the recorded work. */
bool resource_in_use(id resource);
void resource_wait_until_unused(id resource);

} // namespace gm::native::mtl

#endif
