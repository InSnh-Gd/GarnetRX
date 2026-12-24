/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_gl.h - Support for the system OpenGL renderer.
 */
#ifndef GM_NATIVE_OBJC_GL_H
#define GM_NATIVE_OBJC_GL_H

#import "gm_native_objc_objects.h"

namespace gm::native::mtl {

/* Makes a queue visible to OpenGL's wait for a surface. */
void track_queue(GarnetNativeCommandQueue *queue);
/* The descriptor with functions of the OpenGL renderer replaced by this driver's own. */
id own_render_descriptor(GarnetDevice *device, id descriptor);

} // namespace gm::native::mtl

#endif
