/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tess.mm - Hidden-visibility Objective-C++ Tessellation
 * validation and GarnetNativeRenderCommandEncoder category over
 * gm_native_mesh_tess.{h,cpp}. Default-OFF via GARNET_NATIVE_TESS=1;
 * WindowServer always disabled.
 */
#import "gm_native_objc_tess.h"
#import <objc/runtime.h>

#include "gm_native_mesh_tess.h"

#include <algorithm>
#include <cstdlib>
#include <string>

__attribute__((visibility("hidden")))
@interface GarnetNativeTessEncoderState : NSObject
@property (nonatomic, strong, nullable) GarnetNativeBuffer *factorBuffer;
@property (nonatomic, assign) NSUInteger factorOffset;
@property (nonatomic, assign) NSUInteger factorInstanceStride;
@property (nonatomic, assign) float factorScale;
@end

@implementation GarnetNativeTessEncoderState
- (instancetype)init {
    self = [super init];
    if (self) _factorScale = 1.0f;
    return self;
}
@end

namespace {

static char kTessStateAssocKey = 0;

static GarnetNativeTessEncoderState *get_tess_state(GarnetNativeRenderCommandEncoder *enc) {
    GarnetNativeTessEncoderState *st = objc_getAssociatedObject(enc, &kTessStateAssocKey);
    if (!st) {
        st = [[GarnetNativeTessEncoderState alloc] init];
        objc_setAssociatedObject(enc, &kTessStateAssocKey, st, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return st;
}

static uint32_t map_mtl_factor_format(MTLTessellationFactorFormat f, bool &ok) {
    ok = true;
    switch (f) {
    case MTLTessellationFactorFormatHalf: return 0u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_cp_index_type(MTLTessellationControlPointIndexType t, bool &ok) {
    ok = true;
    switch (t) {
    case MTLTessellationControlPointIndexTypeNone:   return 0u;
    case MTLTessellationControlPointIndexTypeUInt16: return 1u;
    case MTLTessellationControlPointIndexTypeUInt32: return 2u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_step_fn(MTLTessellationFactorStepFunction s, bool &ok) {
    ok = true;
    switch (s) {
    case MTLTessellationFactorStepFunctionConstant:               return 0u;
    case MTLTessellationFactorStepFunctionPerPatch:               return 1u;
    case MTLTessellationFactorStepFunctionPerInstance:            return 2u;
    case MTLTessellationFactorStepFunctionPerPatchAndPerInstance: return 3u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_winding(MTLWinding w, bool &ok) {
    ok = true;
    switch (w) {
    case MTLWindingClockwise:        return 0u;
    case MTLWindingCounterClockwise: return 1u;
    default: ok = false; return 0u;
    }
}

static uint32_t map_mtl_partition(MTLTessellationPartitionMode m, bool &ok) {
    ok = true;
    switch (m) {
    case MTLTessellationPartitionModePow2:           return 0u;
    case MTLTessellationPartitionModeInteger:        return 1u;
    case MTLTessellationPartitionModeFractionalOdd:  return 2u;
    case MTLTessellationPartitionModeFractionalEven: return 3u;
    default: ok = false; return 0u;
    }
}

} // namespace

namespace gm::native::mtl {

BOOL validate_tess_render_descriptor(MTLRenderPipelineDescriptor *rpd,
                                     bool isWindowServer,
                                     NSError * _Nullable * _Nullable error) {
    if (!rpd) return YES;
    id vf = rpd.vertexFunction;
    MTLPatchType patchType = MTLPatchTypeNone;
    if (vf && [vf respondsToSelector:@selector(patchType)]) {
        patchType = [vf patchType];
    }
    NSInteger rawPatchCp = -1;
    if (vf && [vf respondsToSelector:@selector(patchControlPointCount)]) {
        rawPatchCp = [vf patchControlPointCount];
    }
    if (rawPatchCp < -1) {
        if (error) {
            *error = make_native_objc_error(
                5, @"MTLFunction patchControlPointCount must be >= -1");
        }
        return NO;
    }
    const bool hasPatchVertex = (patchType != MTLPatchTypeNone);
    const bool hasNonDefaultTess =
        hasPatchVertex ||
        rpd.maxTessellationFactor != 16u ||
        rpd.isTessellationFactorScaleEnabled ||
        rpd.tessellationFactorFormat != MTLTessellationFactorFormatHalf ||
        rpd.tessellationControlPointIndexType != MTLTessellationControlPointIndexTypeNone ||
        rpd.tessellationFactorStepFunction != MTLTessellationFactorStepFunctionConstant ||
        rpd.tessellationOutputWindingOrder != MTLWindingClockwise ||
        rpd.tessellationPartitionMode != MTLTessellationPartitionModePow2;

    bool fmtOk = true, idxOk = true, stepOk = true, windOk = true, partOk = true;
    gm::native::TessDescriptorValidationInput in{};
    in.max_tess_factor = static_cast<uint64_t>(rpd.maxTessellationFactor);
    in.factor_format = map_mtl_factor_format(rpd.tessellationFactorFormat, fmtOk);
    in.cp_index_type = map_mtl_cp_index_type(rpd.tessellationControlPointIndexType, idxOk);
    in.step_function = map_mtl_step_fn(rpd.tessellationFactorStepFunction, stepOk);
    in.winding = map_mtl_winding(rpd.tessellationOutputWindingOrder, windOk);
    in.partition_mode = map_mtl_partition(rpd.tessellationPartitionMode, partOk);
    if (rawPatchCp > static_cast<NSInteger>(gm::native::kTessMaxControlPoints)) {
        if (error) {
            *error = make_native_objc_error(
                5, @"MTLFunction patchControlPointCount exceeds 32");
        }
        return NO;
    }
    in.input_control_points = (rawPatchCp > 0) ? static_cast<uint32_t>(rawPatchCp) : 0u;

    if (!fmtOk || !idxOk || !stepOk || !windOk || !partOk) {
        if (error) {
            *error = make_native_objc_error(
                5, @"invalid MTLRenderPipelineDescriptor tessellation enum value");
        }
        return NO;
    }

    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_tess_descriptor_params(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        if (error) {
            *error = make_native_objc_error(
                5, [NSString stringWithFormat:@"invalid tessellation descriptor (%s): %s",
                                              gm::native::mesh_tess_status_name(st), err.c_str()]);
        }
        return NO;
    }

    if (hasNonDefaultTess &&
        !gm::native::native_tess_ready(isWindowServer, std::getenv("GARNET_NATIVE_TESS"))) {
        if (error) {
            *error = make_native_objc_error(
                1, @"UNSUPPORTED: pure-native tessellation requires GARNET_NATIVE_TESS=1 (disabled on WindowServer)");
        }
        return NO;
    }
    return YES;
}

} // namespace gm::native::mtl

@implementation GarnetNativeRenderCommandEncoder (Tessellation)

- (void)setTessellationFactorBuffer:(nullable id)buffer
                             offset:(NSUInteger)offset
                     instanceStride:(NSUInteger)instanceStride {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setTessellationFactorBuffer requires GARNET_NATIVE_TESS=1")];
        return;
    }
    GarnetNativeTessEncoderState *st = get_tess_state(self);
    if (!buffer) {
        st.factorBuffer = nil;
        st.factorOffset = 0u;
        st.factorInstanceStride = 0u;
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTessellationFactorBuffer requires GarnetNativeBuffer")];
        return;
    }
    GarnetNativeBuffer *nb = static_cast<GarnetNativeBuffer *>(buffer);
    if (nb.device != self.device) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTessellationFactorBuffer device mismatch")];
        return;
    }
    std::string err;
    const gm::native::MeshTessStatus vst = gm::native::validate_tess_factor_buffer_binding(
        nb.gpuAddress, static_cast<uint64_t>(nb.length),
        static_cast<uint64_t>(offset), static_cast<uint64_t>(instanceStride), &err);
    if (vst != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"invalid tessellation factor buffer (%s): %s",
                                          gm::native::mesh_tess_status_name(vst), err.c_str()])];
        return;
    }
    st.factorBuffer = nb;
    st.factorOffset = offset;
    st.factorInstanceStride = instanceStride;
}

- (void)setTessellationFactorScale:(float)scale {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setTessellationFactorScale requires GARNET_NATIVE_TESS=1")];
        return;
    }
    std::string err;
    if (gm::native::validate_tess_factor_scale(scale, &err) != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    get_tess_state(self).factorScale = scale;
}

- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints
         patchStart:(NSUInteger)patchStart
         patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(nullable id)patchIndexBuffer
patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount
       baseInstance:(NSUInteger)baseInstance {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: drawPatches requires GARNET_NATIVE_TESS=1")];
        return;
    }
    gm::native::TessDrawPatchesValidationInput in{};
    in.control_points_per_patch = static_cast<uint64_t>(numberOfPatchControlPoints);
    in.patch_start = static_cast<uint64_t>(patchStart);
    in.patch_count = static_cast<uint64_t>(patchCount);
    in.instance_count = static_cast<uint64_t>(instanceCount);
    in.base_instance = static_cast<uint64_t>(baseInstance);
    if (patchIndexBuffer) {
        if (![patchIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
            static_cast<GarnetNativeBuffer *>(patchIndexBuffer).device != self.device) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"drawPatches patchIndexBuffer invalid or device mismatch")];
            return;
        }
        GarnetNativeBuffer *pb = static_cast<GarnetNativeBuffer *>(patchIndexBuffer);
        in.has_patch_index_buffer = true;
        in.patch_index_va = pb.gpuAddress;
        in.patch_index_len = static_cast<uint64_t>(pb.length);
        in.patch_index_offset = static_cast<uint64_t>(patchIndexBufferOffset);
    }
    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_draw_patches_args(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"drawPatches rejected (%s): %s",
                                          gm::native::mesh_tess_status_name(st), err.c_str()])];
        return;
    }
    /* Fail closed honestly until live GFX12 tessellation draw lowering and
     * RX 9060 XT verification pass; never fake success. */
    [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        1, @"UNSUPPORTED: live GFX12 tessellation patch draw awaits lowering and hardware verification")];
}

- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints
                patchStart:(NSUInteger)patchStart
                patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(nullable id)patchIndexBuffer
    patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id)controlPointIndexBuffer
controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount
              baseInstance:(NSUInteger)baseInstance {
    if ([self gmIsEnded]) return;
    GarnetNativeCommandBuffer *cb = [self gmCommandBuffer];
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tess_ready(isWs, std::getenv("GARNET_NATIVE_TESS"))) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: drawIndexedPatches requires GARNET_NATIVE_TESS=1")];
        return;
    }
    if (!controlPointIndexBuffer ||
        ![controlPointIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
        static_cast<GarnetNativeBuffer *>(controlPointIndexBuffer).device != self.device) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches controlPointIndexBuffer invalid or device mismatch")];
        return;
    }
    gm::native::TessDrawPatchesValidationInput in{};
    in.control_points_per_patch = static_cast<uint64_t>(numberOfPatchControlPoints);
    in.patch_start = static_cast<uint64_t>(patchStart);
    in.patch_count = static_cast<uint64_t>(patchCount);
    in.instance_count = static_cast<uint64_t>(instanceCount);
    in.base_instance = static_cast<uint64_t>(baseInstance);
    if (patchIndexBuffer) {
        if (![patchIndexBuffer isKindOfClass:[GarnetNativeBuffer class]] ||
            static_cast<GarnetNativeBuffer *>(patchIndexBuffer).device != self.device) {
            [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"drawIndexedPatches patchIndexBuffer invalid or device mismatch")];
            return;
        }
        GarnetNativeBuffer *pb = static_cast<GarnetNativeBuffer *>(patchIndexBuffer);
        in.has_patch_index_buffer = true;
        in.patch_index_va = pb.gpuAddress;
        in.patch_index_len = static_cast<uint64_t>(pb.length);
        in.patch_index_offset = static_cast<uint64_t>(patchIndexBufferOffset);
    }
    GarnetNativeBuffer *cpb = static_cast<GarnetNativeBuffer *>(controlPointIndexBuffer);
    if (cpb.gpuAddress == 0ull ||
        static_cast<uint64_t>(controlPointIndexBufferOffset) > static_cast<uint64_t>(cpb.length) ||
        cpb.gpuAddress > UINT64_MAX - static_cast<uint64_t>(controlPointIndexBufferOffset)) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPatches controlPointIndexBuffer invalid or offset out of bounds")];
        return;
    }
    /* Leave indexed_control_points false here rather than guessing a hardcoded
     * stride (UInt16 vs UInt32 depends on the bound pipeline's cp_index_type). */
    std::string err;
    const gm::native::MeshTessStatus st = gm::native::validate_draw_patches_args(in, &err);
    if (st != gm::native::MeshTessStatus::Ok) {
        [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"drawIndexedPatches rejected (%s): %s",
                                          gm::native::mesh_tess_status_name(st), err.c_str()])];
        return;
    }
    [cb gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        1, @"UNSUPPORTED: drawIndexedPatches requires a bound tessellation pipeline with explicit controlPointIndexType (UInt16/UInt32) and live GFX12 lowering")];
}

@end
