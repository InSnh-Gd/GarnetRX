/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_rt.mm - Pure-native Objective-C++
 * MTLAccelerationStructure & MTLAccelerationStructureCommandEncoder backed by
 * ABI-v2 bvh8_gfx12.gmnirb1 Wave64 compute shaders on NativeComputeRunner.
 * Zero Vulkan / zero SPIR-V.
 */
#import "gm_native_objc_rt.h"
#import "gm_native_objc_heap.h"
#import "gm_native_objc_shell.h"
#import "gm_native_objc_sync.h"

#include "gm_mesa_gfx_bridge.h"

#import <objc/message.h>
#import <objc/runtime.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <vector>

namespace {

bool run_rt_unaligned(gm::native::NativeComputeRunner &runner,
                      const gm::native::NativeCompiledKernel &kernel,
                      uint64_t pushArgsVA,
                      uint32_t exactThreads,
                      std::string &out_error);

void add_rt_protocol(Class cls, const char *name) {
    Protocol *p = objc_getProtocol(name);
    if (p && !class_conformsToProtocol(cls, p)) {
        class_addProtocol(cls, p);
    }
}

std::string current_bundle_resources_dir(void) {
    Dl_info info = {};
    if (!dladdr(reinterpret_cast<const void *>(&current_bundle_resources_dir), &info) ||
        !info.dli_fname) {
        return {};
    }
    std::string path(info.dli_fname);
    const size_t macosPos = path.rfind("/Contents/MacOS/");
    if (macosPos == std::string::npos) {
        return {};
    }
    return path.substr(0u, macosPos) + "/Contents/Resources";
}

static bool map_mtl_curve_cp_fmt(NSUInteger mtlFmt, uint32_t &outFmt) {
    switch (mtlFmt) {
    case MTLAttributeFormatFloat2:  outFmt = gm::native::rt::kRtCurveCpFmtFloat2; return true;
    case MTLAttributeFormatInvalid:
    case MTLAttributeFormatFloat3:  outFmt = gm::native::rt::kRtCurveCpFmtFloat3; return true;
    case MTLAttributeFormatFloat4:  outFmt = gm::native::rt::kRtCurveCpFmtFloat4; return true;
    case MTLAttributeFormatHalf2:   outFmt = gm::native::rt::kRtCurveCpFmtHalf2;  return true;
    case MTLAttributeFormatHalf3:   outFmt = gm::native::rt::kRtCurveCpFmtHalf3;  return true;
    case MTLAttributeFormatHalf4:   outFmt = gm::native::rt::kRtCurveCpFmtHalf4;  return true;
    default: return false;
    }
}

static bool map_mtl_curve_rad_fmt(NSUInteger mtlFmt, uint32_t &outFmt) {
    switch (mtlFmt) {
    case MTLAttributeFormatInvalid:
    case MTLAttributeFormatFloat: outFmt = gm::native::rt::kRtCurveRadFmtFloat; return true;
    case MTLAttributeFormatHalf:  outFmt = gm::native::rt::kRtCurveRadFmtHalf;  return true;
    default: return false;
    }
}

static bool map_mtl_motion_vfmt(NSUInteger mtlFmt, uint32_t &outFmt) {
    switch (mtlFmt) {
    case MTLAttributeFormatInvalid:
    case MTLAttributeFormatFloat3:            outFmt = gm::native::rt::kRtVfmtFloat3;      return true;
    case MTLAttributeFormatFloat2:            outFmt = gm::native::rt::kRtVfmtFloat2;      return true;
    case MTLAttributeFormatHalf2:             outFmt = gm::native::rt::kRtVfmtHalf2;       return true;
    case MTLAttributeFormatHalf4:             outFmt = gm::native::rt::kRtVfmtHalf4;       return true;
    case MTLAttributeFormatShort2Normalized:  outFmt = gm::native::rt::kRtVfmtShort2Norm;  return true;
    case MTLAttributeFormatShort4Normalized:  outFmt = gm::native::rt::kRtVfmtShort4Norm;  return true;
    case MTLAttributeFormatUShort2Normalized: outFmt = gm::native::rt::kRtVfmtUShort2Norm; return true;
    case MTLAttributeFormatUShort4Normalized: outFmt = gm::native::rt::kRtVfmtUShort4Norm; return true;
    default: return false;
    }
}

struct RtBlasRefitMeta {
    std::vector<gm::native::rt::NativeRtBlasGeomSignature> geom_signatures;
    std::vector<uint8_t> sidecar_kinds; /* 0=none, 1=curve, 2=motion_tri, 3=motion_box */
    gm::native::rt::NativeRtMultiGeomSidecarLayout sidecar_layout;
};

struct RtCurveBuildItem {
    uint32_t geomIndex = 0u;
    gm::native::rt::NativeRtCurveGeomInput input{};
    gm::native::rt::NativeRtCurveMetaHeader hdr{};
    uint64_t cpVA = 0ull;
    uint64_t radVA = 0ull;
    uint64_t idxVA = 0ull;
    uint32_t aabbCount = 0u;
    uint64_t aabbOffset = 0ull;
    uint64_t payloadBytes = 0ull;
};

struct RtMotionBuildItem {
    uint32_t geomIndex = 0u;
    gm::native::rt::NativeRtMotionGeomInput input{};
    gm::native::rt::NativeRtMotionGeomHeader hdr{};
    std::vector<uint64_t> kfVAs;
    uint64_t kfTableOffset = 0ull;
    uint64_t idxVA = 0ull;
    uint64_t xformVA = 0ull;
    uint32_t aabbCount = 0u;
    uint64_t aabbOffset = 0ull;
    uint64_t payloadBytes = 0ull;
};

bool rt_checked_mul_u64(uint64_t a, uint64_t b, uint64_t &out) {
    if (a != 0ull && b > UINT64_MAX / a) {
        return false;
    }
    out = a * b;
    return true;
}

bool parse_curve_geom_desc(MTLAccelerationStructureGeometryDescriptor *g,
                           uint32_t geomIdx,
                           GarnetNativeCommandBuffer *cmdBuf,
                           RtCurveBuildItem &outItem,
                           std::string &out_error) {
    outItem = {};
    outItem.geomIndex = geomIdx;
    id cpBuf = [g performSelector:@selector(controlPointBuffer)];
    id radBuf = [g performSelector:@selector(radiusBuffer)];
    id idxBuf = [g performSelector:@selector(indexBuffer)];
    if (![cpBuf isKindOfClass:[GarnetNativeBuffer class]] ||
        ![radBuf isKindOfClass:[GarnetNativeBuffer class]]) {
        out_error = "curve geometry requires GarnetNativeBuffer controlPointBuffer and radiusBuffer";
        return false;
    }
    auto *gcp = static_cast<GarnetNativeBuffer *>(cpBuf);
    auto *grad = static_cast<GarnetNativeBuffer *>(radBuf);
    [cmdBuf gmRetainInFlight:gcp];
    [cmdBuf gmRetainInFlight:grad];
    const NSUInteger cpOff = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(controlPointBufferOffset));
    const NSUInteger radOff = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(radiusBufferOffset));
    if (cpOff >= gcp.length || radOff >= grad.length) {
        out_error = "curve buffer offset out of bounds";
        return false;
    }
    outItem.cpVA = [gcp gmBaseGpuVA] + static_cast<uint64_t>(cpOff);
    outItem.radVA = [grad gmBaseGpuVA] + static_cast<uint64_t>(radOff);
    if (idxBuf) {
        if (![idxBuf isKindOfClass:[GarnetNativeBuffer class]]) {
            out_error = "curve indexBuffer must be GarnetNativeBuffer";
            return false;
        }
        auto *gib = static_cast<GarnetNativeBuffer *>(idxBuf);
        [cmdBuf gmRetainInFlight:gib];
        const NSUInteger idxOff = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(indexBufferOffset));
        if (idxOff >= gib.length) {
            out_error = "curve indexBufferOffset out of bounds";
            return false;
        }
        outItem.idxVA = [gib gmBaseGpuVA] + static_cast<uint64_t>(idxOff);
        const NSUInteger idxType = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(indexType));
        outItem.input.idx_type = (idxType == MTLIndexTypeUInt16) ? 1u : 2u;
    }
    outItem.input.curve_type = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(curveType)));
    outItem.input.curve_basis = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(curveBasis)));
    outItem.input.end_caps = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(curveEndCaps)));
    outItem.input.segment_cp_count = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(segmentControlPointCount)));
    outItem.input.segment_count = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(segmentCount)));
    outItem.input.control_point_count = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(controlPointCount)));
    outItem.input.cp_stride = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(controlPointStride)));
    outItem.input.rad_stride = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(radiusStride)));
    const NSUInteger rawCpFmt = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(controlPointFormat));
    const NSUInteger rawRadFmt = ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(radiusFormat));
    if (!map_mtl_curve_cp_fmt(rawCpFmt, outItem.input.cp_fmt) ||
        !map_mtl_curve_rad_fmt(rawRadFmt, outItem.input.rad_fmt)) {
        out_error = "unsupported curve controlPointFormat or radiusFormat";
        return false;
    }
    outItem.input.geom_index = geomIdx;
    if (!gm::native::rt::pack_curve_meta_header(
            outItem.input, gm::native::rt::kRtSidecarHeaderBytes, 0ull, outItem.hdr, out_error)) {
        return false;
    }
    outItem.aabbCount = outItem.input.segment_count * outItem.hdr.sub_splits;
    if (!rt_checked_mul_u64(static_cast<uint64_t>(outItem.aabbCount),
                            sizeof(gm::native::rt::NativeRtCurveSegGpu),
                            outItem.payloadBytes)) {
        out_error = "curve sidecar payload size overflow";
        return false;
    }
    return true;
}

bool parse_motion_geom_desc(MTLPrimitiveAccelerationStructureDescriptor *pd,
                            MTLAccelerationStructureGeometryDescriptor *g,
                            bool isMotTri,
                            uint32_t geomIdx,
                            GarnetNativeCommandBuffer *cmdBuf,
                            RtMotionBuildItem &outItem,
                            std::string &out_error) {
    outItem = {};
    outItem.geomIndex = geomIdx;
    outItem.input.geom_kind = isMotTri ? gm::native::rt::kRtMotionGeomTriangles
                                       : gm::native::rt::kRtMotionGeomAabbs;
    outItem.input.keyframe_count = static_cast<uint32_t>(pd.motionKeyframeCount);
    outItem.input.start_border = static_cast<uint32_t>(pd.motionStartBorderMode);
    outItem.input.end_border = static_cast<uint32_t>(pd.motionEndBorderMode);
    outItem.input.start_time = pd.motionStartTime;
    outItem.input.end_time = pd.motionEndTime;
    NSArray *kfArr = isMotTri ? [g performSelector:@selector(vertexBuffers)]
                              : [g performSelector:@selector(boundingBoxBuffers)];
    if (!kfArr || kfArr.count < outItem.input.keyframe_count) {
        out_error = "motion geometry missing keyframe buffers";
        return false;
    }
    outItem.kfVAs.reserve(outItem.input.keyframe_count);
    for (uint32_t k = 0u; k < outItem.input.keyframe_count; ++k) {
        id md = kfArr[k];
        id mb = [md respondsToSelector:@selector(buffer)] ? [md performSelector:@selector(buffer)] : nil;
        if (![mb isKindOfClass:[GarnetNativeBuffer class]]) {
            out_error = "motion keyframe buffer must be GarnetNativeBuffer";
            return false;
        }
        auto *gmb = static_cast<GarnetNativeBuffer *>(mb);
        [cmdBuf gmRetainInFlight:gmb];
        const NSUInteger moff = ((NSUInteger (*)(id, SEL))objc_msgSend)(md, @selector(offset));
        if (moff >= gmb.length) {
            out_error = "motion keyframe buffer offset out of bounds";
            return false;
        }
        outItem.kfVAs.push_back([gmb gmBaseGpuVA] + static_cast<uint64_t>(moff));
    }
    outItem.input.prim_count = static_cast<uint32_t>(
        isMotTri ? ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(triangleCount))
                 : ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(boundingBoxCount)));
    const NSUInteger rawStride =
        isMotTri ? ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(vertexStride))
                 : ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(boundingBoxStride));
    outItem.input.src_stride = rawStride ? static_cast<uint32_t>(rawStride)
                                         : (isMotTri ? 12u : 24u);
    if (isMotTri) {
        const NSUInteger rawVfmt =
            [g respondsToSelector:@selector(vertexFormat)]
                ? ((NSUInteger (*)(id, SEL))objc_msgSend)(g, @selector(vertexFormat))
                : MTLAttributeFormatFloat3;
        if (!map_mtl_motion_vfmt(rawVfmt, outItem.input.vfmt)) {
            out_error = "unsupported motion triangle vertexFormat";
            return false;
        }
        id idxBuf = [g respondsToSelector:@selector(indexBuffer)]
                        ? [g performSelector:@selector(indexBuffer)]
                        : nil;
        if (idxBuf) {
            if (![idxBuf isKindOfClass:[GarnetNativeBuffer class]]) {
                out_error = "motion triangle indexBuffer must be GarnetNativeBuffer";
                return false;
            }
            auto *gib = static_cast<GarnetNativeBuffer *>(idxBuf);
            [cmdBuf gmRetainInFlight:gib];
            const NSUInteger idxOff = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                g, @selector(indexBufferOffset));
            if (idxOff >= gib.length) {
                out_error = "motion triangle indexBufferOffset out of bounds";
                return false;
            }
            const NSUInteger idxType = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                g, @selector(indexType));
            if (idxType == MTLIndexTypeUInt16) {
                outItem.input.idx_type = gm::native::rt::kRtIdxTypeU16;
            } else if (idxType == MTLIndexTypeUInt32) {
                outItem.input.idx_type = gm::native::rt::kRtIdxTypeU32;
            } else {
                out_error = "unsupported motion triangle indexType";
                return false;
            }
            outItem.idxVA = [gib gmBaseGpuVA] + static_cast<uint64_t>(idxOff);
        }
        id xfBuf = [g respondsToSelector:@selector(transformationMatrixBuffer)]
                       ? [g performSelector:@selector(transformationMatrixBuffer)]
                       : nil;
        if (xfBuf) {
            if (![xfBuf isKindOfClass:[GarnetNativeBuffer class]]) {
                out_error = "motion triangle transformationMatrixBuffer must be GarnetNativeBuffer";
                return false;
            }
            auto *gxf = static_cast<GarnetNativeBuffer *>(xfBuf);
            [cmdBuf gmRetainInFlight:gxf];
            const NSUInteger xfOff = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                g, @selector(transformationMatrixBufferOffset));
            if (xfOff > gxf.length || gxf.length - xfOff < 48u) {
                out_error = "motion triangle transformationMatrixBufferOffset out of bounds";
                return false;
            }
            outItem.xformVA = [gxf gmBaseGpuVA] + static_cast<uint64_t>(xfOff);
            if ([g respondsToSelector:@selector(transformationMatrixLayout)]) {
                const NSUInteger layout = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    g, @selector(transformationMatrixLayout));
                /* MTLMatrixLayoutRowMajor == 1; ColumnMajor == 0. */
                outItem.input.xform_row_major = (layout == 1u);
            }
        }
    }
    if (!gm::native::rt::pack_motion_geom_header(
            outItem.input, gm::native::rt::kRtSidecarHeaderBytes, outItem.hdr, out_error)) {
        return false;
    }
    outItem.aabbCount = outItem.input.prim_count;
    uint64_t primKf = 0ull;
    if (!rt_checked_mul_u64(static_cast<uint64_t>(outItem.input.prim_count),
                            static_cast<uint64_t>(outItem.input.keyframe_count), primKf) ||
        !rt_checked_mul_u64(primKf, static_cast<uint64_t>(outItem.hdr.prim_stride),
                            outItem.payloadBytes)) {
        out_error = "motion sidecar payload size overflow";
        return false;
    }
    return true;
}

bool assign_sidecar_expand_offsets(std::vector<RtCurveBuildItem> &curveItems,
                                   std::vector<RtMotionBuildItem> &motionItems,
                                   uint64_t &outTotalAuxAabbBytes,
                                   uint64_t &outTotalKfTableBytes,
                                   std::string &out_error) {
    outTotalAuxAabbBytes = 0ull;
    outTotalKfTableBytes = 0ull;
    uint64_t aabbCursor = 0ull;
    for (auto &item : curveItems) {
        uint64_t alignedOff = 0ull;
        uint64_t itemBytes = 0ull;
        if (!gm::native::rt::rt_sidecar_checked_align_up(aabbCursor, gm::native::rt::kRtSidecarSubAlign, alignedOff) ||
            !rt_checked_mul_u64(static_cast<uint64_t>(item.aabbCount), 24ull, itemBytes) ||
            !gm::native::rt::rt_sidecar_checked_add(alignedOff, itemBytes, aabbCursor)) {
            out_error = "curve auxiliary AABB buffer size overflow";
            return false;
        }
        item.aabbOffset = alignedOff;
    }
    uint64_t kfCursor = 0ull;
    for (auto &item : motionItems) {
        uint64_t alignedOff = 0ull;
        uint64_t itemBytes = 0ull;
        if (!gm::native::rt::rt_sidecar_checked_align_up(aabbCursor, gm::native::rt::kRtSidecarSubAlign, alignedOff) ||
            !rt_checked_mul_u64(static_cast<uint64_t>(item.aabbCount), 24ull, itemBytes) ||
            !gm::native::rt::rt_sidecar_checked_add(alignedOff, itemBytes, aabbCursor)) {
            out_error = "motion auxiliary AABB buffer size overflow";
            return false;
        }
        item.aabbOffset = alignedOff;

        uint64_t kfOff = 0ull;
        uint64_t kfBytes = 0ull;
        if (!gm::native::rt::rt_sidecar_checked_align_up(kfCursor, gm::native::rt::kRtSidecarSubAlign, kfOff) ||
            !rt_checked_mul_u64(static_cast<uint64_t>(item.kfVAs.size()), sizeof(uint64_t), kfBytes) ||
            !gm::native::rt::rt_sidecar_checked_add(kfOff, kfBytes, kfCursor)) {
            out_error = "motion keyframe VA table size overflow";
            return false;
        }
        item.kfTableOffset = kfOff;
    }
    outTotalAuxAabbBytes = aabbCursor;
    outTotalKfTableBytes = kfCursor;
    return true;
}

/* Caller holds runnerMutex, so the kernels come in ready: ensureKernelForPass takes _mu then runnerMutex. */
bool expand_sidecar_items_on_gpu(
    const gm::native::NativeCompiledKernel &kCurves,
    const gm::native::NativeCompiledKernel &kMotion,
    gm::native::NativeComputeRunner &runner,
    const std::vector<RtCurveBuildItem> &curveItems,
    const std::vector<RtMotionBuildItem> &motionItems,
    const gm::native::rt::NativeRtMultiGeomSidecarLayout &layout,
    const gm::native::NativeBuffer &bAuxAabb,
    const gm::native::NativeBuffer &bSidecar,
    const gm::native::NativeBuffer &bKfAddrs,
    const gm::native::NativeBuffer &bPc,
    std::vector<gm::native::rt::Bvh8GeomData> &geomDatas,
    NSError * _Nullable * _Nullable outError) {
    if (layout.use_directory) {
        std::string derr;
        if (!gm::native::rt::pack_rt_sidecar_dir_header_and_table(
                static_cast<uint8_t *>(bSidecar.cpu), static_cast<size_t>(bSidecar.size),
                layout, derr)) {
            if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @(derr.c_str()));
            return false;
        }
    }
    auto *sidecarCpu = static_cast<uint8_t *>(bSidecar.cpu);
    auto *pcBytesPtr = static_cast<uint8_t *>(bPc.cpu);
    if (!curveItems.empty()) {
        for (const auto &item : curveItems) {
            if (item.geomIndex >= layout.slots.size() || !layout.slots[item.geomIndex].active) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @"missing curve sidecar slot");
                return false;
            }
            const auto &slot = layout.slots[item.geomIndex];
            if (item.payloadBytes > slot.payload_bytes ||
                slot.sub_offset + gm::native::rt::kRtSidecarHeaderBytes > bSidecar.size) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @"curve sidecar slot too small");
                return false;
            }
            std::memset(sidecarCpu + slot.sub_offset, 0, gm::native::rt::kRtSidecarHeaderBytes);
            std::memcpy(sidecarCpu + slot.sub_offset, &item.hdr, sizeof(item.hdr));
            std::atomic_thread_fence(std::memory_order_release);
            gm::native::rt::NativeRtCurveExpandPc cpc{};
            std::string cerr;
            if (!gm::native::rt::pack_curve_expand_pc(
                    item.input, item.cpVA, item.radVA, item.idxVA,
                    bAuxAabb.gpu_va + item.aabbOffset, bSidecar.gpu_va + slot.payload_offset, cpc, cerr)) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @(cerr.c_str()));
                return false;
            }
            std::memcpy(pcBytesPtr + 2048u, &cpc, sizeof(cpc));
            if (!run_rt_unaligned(runner, kCurves, bPc.gpu_va + 2048u, item.aabbCount, cerr)) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(4, @(cerr.c_str()));
                return false;
            }
            geomDatas[item.geomIndex].data = bAuxAabb.gpu_va + item.aabbOffset;
        }
    }
    if (!motionItems.empty()) {
        auto *kfCpu = static_cast<uint8_t *>(bKfAddrs.cpu);
        for (const auto &item : motionItems) {
            if (item.geomIndex >= layout.slots.size() || !layout.slots[item.geomIndex].active) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @"missing motion sidecar slot");
                return false;
            }
            const auto &slot = layout.slots[item.geomIndex];
            if (item.payloadBytes > slot.payload_bytes ||
                slot.sub_offset + gm::native::rt::kRtSidecarHeaderBytes > bSidecar.size) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @"motion sidecar slot too small");
                return false;
            }
            const size_t kfBytes = item.kfVAs.size() * sizeof(uint64_t);
            if (!kfCpu || item.kfTableOffset + kfBytes > bKfAddrs.size) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @"motion keyframe table too small");
                return false;
            }
            std::memcpy(kfCpu + item.kfTableOffset, item.kfVAs.data(), kfBytes);
            std::memset(sidecarCpu + slot.sub_offset, 0, gm::native::rt::kRtSidecarHeaderBytes);
            std::memcpy(sidecarCpu + slot.sub_offset, &item.hdr, sizeof(item.hdr));
            std::atomic_thread_fence(std::memory_order_release);
            gm::native::rt::NativeRtMotionBlasExpandPc mpc{};
            std::string merr;
            if (!gm::native::rt::pack_motion_blas_expand_pc(
                    item.input, bKfAddrs.gpu_va + item.kfTableOffset, item.idxVA, item.xformVA,
                    bAuxAabb.gpu_va + item.aabbOffset, bSidecar.gpu_va + slot.payload_offset, 0ull, mpc, merr)) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(5, @(merr.c_str()));
                return false;
            }
            std::memcpy(pcBytesPtr + 2048u, &mpc, sizeof(mpc));
            if (!run_rt_unaligned(runner, kMotion, bPc.gpu_va + 2048u, item.input.prim_count, merr)) {
                if (outError) *outError = gm::native::mtl::make_native_objc_error(4, @(merr.c_str()));
                return false;
            }
            geomDatas[item.geomIndex].data = bAuxAabb.gpu_va + item.aabbOffset;
        }
    }
    return true;
}

bool build_bvh8_request_from_descriptor(MTLAccelerationStructureDescriptor *descriptor,
                                        gm::native::NativeRtBvh8BuildRequest &req,
                                        std::string &out_error) {
    req = {};
    req.mode = gm::native::NativeRtBuildMode::Build;
    req.require_va_validation = false;

    const NSUInteger usage = static_cast<NSUInteger>(descriptor.usage);
    if (usage & MTLAccelerationStructureUsageRefit) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_ALLOW_REFIT;
    }
    if (usage & MTLAccelerationStructureUsagePreferFastBuild) {
        req.usage_flags |= gm::native::NATIVE_RT_USAGE_PREFER_FAST_BUILD;
    }
    if (usage & (1u << 2)) req.usage_flags |= gm::native::NATIVE_RT_USAGE_EXTENDED_LIMITS;
    if (usage & (1u << 4)) req.usage_flags |= gm::native::NATIVE_RT_USAGE_PREFER_FAST_TRACE;
    if (usage & (1u << 5)) req.usage_flags |= gm::native::NATIVE_RT_USAGE_MINIMIZE_MEMORY;

    if ([descriptor isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        auto *pd = static_cast<MTLPrimitiveAccelerationStructureDescriptor *>(descriptor);
        const bool isWs = gm::native::mtl::is_current_process_window_server();
        const bool curvesReady =
            gm::native::rt::native_rt_curves_ready(isWs, std::getenv("GARNET_RT_CURVES"), true);
        const bool motionReady =
            gm::native::rt::native_rt_motion_ready(isWs, std::getenv("GARNET_RT_MOTION"), true);
        const uint64_t kfCount = static_cast<uint64_t>(pd.motionKeyframeCount);
        const bool hasMotion = (kfCount > 1ull);
        if (hasMotion && !motionReady) {
            out_error = "UNSUPPORTED: primitive motion blur requires GARNET_RT_MOTION=1";
            return false;
        }
        if (!hasMotion && !gm::native::rt::validate_motion_keyframes(kfCount)) {
            out_error = "invalid motionKeyframeCount";
            return false;
        }
        if (pd.geometryDescriptors.count == 0) {
            out_error = "primitive acceleration structure requires >= 1 geometry";
            return false;
        }
        Class curveCls = NSClassFromString(@"MTLAccelerationStructureCurveGeometryDescriptor");
        Class motTriCls = NSClassFromString(@"MTLAccelerationStructureMotionTriangleGeometryDescriptor");
        Class motBoxCls = NSClassFromString(@"MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor");
        req.level = gm::native::NativeRtAsLevel::Blas;
        for (MTLAccelerationStructureGeometryDescriptor *g in pd.geometryDescriptors) {
            if (!g) {
                out_error = "nil geometry descriptor";
                return false;
            }
            gm::native::NativeRtGeometryDesc gd;
            gd.opaque = g.opaque ? true : false;
            if (curveCls && [g isKindOfClass:curveCls]) {
                if (!curvesReady) {
                    out_error = "UNSUPPORTED: curve geometry requires GARNET_RT_CURVES=1";
                    return false;
                }
                if (hasMotion) {
                    out_error = "UNSUPPORTED: combined motion-curve geometry is not yet supported";
                    return false;
                }
                const NSUInteger segCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    g, @selector(segmentCount));
                const NSUInteger basis = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    g, @selector(curveBasis));
                if (segCount == 0 || segCount > UINT32_MAX ||
                    basis > gm::native::rt::kRtCurveBasisBezier) {
                    out_error = "invalid curve segmentCount or basis";
                    return false;
                }
                const uint32_t splits =
                    gm::native::rt::curve_sub_splits(static_cast<uint32_t>(basis));
                if (segCount > UINT32_MAX / splits) {
                    out_error = "curve AABB count overflow";
                    return false;
                }
                gd.kind = gm::native::NativeRtGeometryKind::Aabbs;
                gd.primitive_count = static_cast<uint32_t>(segCount) * splits;
                gd.vertex_stride = 24u;
            } else if (motTriCls && [g isKindOfClass:motTriCls]) {
                if (!motionReady || !hasMotion) {
                    out_error = "motion triangle geometry requires GARNET_RT_MOTION=1 and keyframes >= 2";
                    return false;
                }
                const NSUInteger triCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    g, @selector(triangleCount));
                if (triCount == 0 || triCount > UINT32_MAX) {
                    out_error = "invalid motion triangleCount";
                    return false;
                }
                gd.kind = gm::native::NativeRtGeometryKind::Aabbs;
                gd.primitive_count = static_cast<uint32_t>(triCount);
                gd.vertex_stride = 24u;
            } else if (motBoxCls && [g isKindOfClass:motBoxCls]) {
                if (!motionReady || !hasMotion) {
                    out_error = "motion AABB geometry requires GARNET_RT_MOTION=1 and keyframes >= 2";
                    return false;
                }
                const NSUInteger boxCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
                    g, @selector(boundingBoxCount));
                if (boxCount == 0 || boxCount > UINT32_MAX) {
                    out_error = "invalid motion boundingBoxCount";
                    return false;
                }
                gd.kind = gm::native::NativeRtGeometryKind::Aabbs;
                gd.primitive_count = static_cast<uint32_t>(boxCount);
                gd.vertex_stride = 24u;
            } else if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                auto *tg = static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(g);
                if (tg.triangleCount == 0 || tg.triangleCount > UINT32_MAX) {
                    out_error = "invalid triangleCount";
                    return false;
                }
                const NSUInteger stride = tg.vertexStride ? tg.vertexStride : 12u;
                gd.kind = gm::native::NativeRtGeometryKind::Triangles;
                gd.primitive_count = static_cast<uint32_t>(tg.triangleCount);
                gd.vertex_stride = static_cast<uint32_t>(stride);
                if (tg.indexBuffer) {
                    if (tg.indexType == MTLIndexTypeUInt16) gd.index_bytes = 2u;
                    else if (tg.indexType == MTLIndexTypeUInt32) gd.index_bytes = 4u;
                    else {
                        out_error = "unsupported triangle indexType";
                        return false;
                    }
                }
            } else if ([g isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                auto *bg = static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(g);
                if (bg.boundingBoxCount == 0 || bg.boundingBoxCount > UINT32_MAX) {
                    out_error = "invalid boundingBoxCount";
                    return false;
                }
                const NSUInteger stride = bg.boundingBoxStride ? bg.boundingBoxStride : 24u;
                gd.kind = gm::native::NativeRtGeometryKind::Aabbs;
                gd.primitive_count = static_cast<uint32_t>(bg.boundingBoxCount);
                gd.vertex_stride = static_cast<uint32_t>(stride);
            } else {
                out_error = "unsupported geometry descriptor class";
                return false;
            }
            if (!req.geometries.empty() && req.geometries[0].kind != gd.kind) {
                out_error = "mixed Triangle and AABB geometries in a single BLAS are unsupported";
                return false;
            }
            req.geometries.push_back(gd);
        }
        return true;
    }

    if ([descriptor isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        auto *id_desc = static_cast<MTLInstanceAccelerationStructureDescriptor *>(descriptor);
        if (id_desc.instanceCount == 0 || id_desc.instanceCount > UINT32_MAX) {
            out_error = "invalid instanceCount";
            return false;
        }
        req.level = gm::native::NativeRtAsLevel::Tlas;
        req.instances.instance_count = static_cast<uint32_t>(id_desc.instanceCount);
        if (id_desc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeDefault) {
            req.instances.format = gm::native::NativeRtInstanceDescFormat::Default;
            req.instances.stride_bytes =
                id_desc.instanceDescriptorStride ? static_cast<uint32_t>(id_desc.instanceDescriptorStride) : 64u;
        } else if (id_desc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeUserID) {
            req.instances.format = gm::native::NativeRtInstanceDescFormat::UserId;
            req.instances.stride_bytes =
                id_desc.instanceDescriptorStride ? static_cast<uint32_t>(id_desc.instanceDescriptorStride) : 68u;
        } else if (id_desc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeMotion) {
            const NSUInteger stride = id_desc.instanceDescriptorStride;
            if (stride != 0 && stride < 44u) {
                out_error = "motion instanceDescriptorStride must be >= 44";
                return false;
            }
            req.instances.format = gm::native::NativeRtInstanceDescFormat::Motion;
            req.instances.stride_bytes = stride ? static_cast<uint32_t>(stride) : 44u;
            req.instances.has_motion_transforms = true;
            req.instances.motion_transform_count =
                id_desc.motionTransformCount > UINT32_MAX ? 0u : static_cast<uint32_t>(id_desc.motionTransformCount);
        } else {
            out_error = "unsupported instanceDescriptorType";
            return false;
        }
        req.instances.matrix_layout = gm::native::NativeRtMatrixLayout::ColumnMajor;
        return true;
    }

    Class indirectCls = NSClassFromString(@"MTLIndirectInstanceAccelerationStructureDescriptor");
    if (indirectCls && [descriptor isKindOfClass:indirectCls]) {
        const NSUInteger maxCount = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(maxInstanceCount));
        if (maxCount == 0 || maxCount > UINT32_MAX) {
            out_error = "invalid indirect maxInstanceCount";
            return false;
        }
        const NSUInteger descType = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(instanceDescriptorType));
        if (descType != 3u /* MTLAccelerationStructureInstanceDescriptorTypeIndirect */) {
            out_error = "unsupported indirect instanceDescriptorType";
            return false;
        }
        const NSUInteger stride = ((NSUInteger (*)(id, SEL))objc_msgSend)(
            descriptor, @selector(instanceDescriptorStride));
        if (stride != 0 && stride < 72u) {
            out_error = "indirect instanceDescriptorStride must be >= 72";
            return false;
        }
        req.level = gm::native::NativeRtAsLevel::Tlas;
        req.instances.instance_count = static_cast<uint32_t>(maxCount);
        req.instances.format = gm::native::NativeRtInstanceDescFormat::Default;
        req.instances.stride_bytes = stride ? static_cast<uint32_t>(stride) : 72u;
        req.instances.matrix_layout = gm::native::NativeRtMatrixLayout::ColumnMajor;
        return true;
    }

    out_error = "unsupported MTLAccelerationStructureDescriptor class";
    return false;
}

bool fill_geom_data(MTLAccelerationStructureGeometryDescriptor *g,
                    uint32_t geomIdx,
                    uint32_t firstId,
                    uint32_t &outPrimCount,
                    gm::native::rt::Bvh8GeomData &outGd,
                    std::string &out_error) {
    outGd = {};
    outPrimCount = 0u;
    outGd.geometry_id = geomIdx | (g.opaque ? gm::native::rt::kVkGeomOpaqueFlag : 0u);
    outGd.first_id = firstId;

    if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
        auto *tg = static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(g);
        if (![tg.vertexBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
            out_error = "triangle geometry missing GarnetNativeBuffer vertexBuffer";
            return false;
        }
        auto *vb = static_cast<GarnetNativeBuffer *>(tg.vertexBuffer);
        if (tg.vertexBufferOffset >= vb.length) {
            out_error = "triangle vertexBufferOffset exceeds buffer length";
            return false;
        }
        [vb gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
        outGd.data = [vb gmBaseGpuVA] + static_cast<uint64_t>(tg.vertexBufferOffset);
        outGd.geometry_type = gm::native::rt::kVkGeomTypeTriangles;
        outGd.stride = tg.vertexStride ? static_cast<uint32_t>(tg.vertexStride) : 12u;
        outGd.vertex_format = gm::native::rt::kVkFormatR32G32B32Float;
        if (tg.indexBuffer) {
            if (![tg.indexBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
                out_error = "triangle geometry indexBuffer is not a GarnetNativeBuffer";
                return false;
            }
            auto *ib = static_cast<GarnetNativeBuffer *>(tg.indexBuffer);
            if (tg.indexBufferOffset >= ib.length) {
                out_error = "triangle indexBufferOffset exceeds buffer length";
                return false;
            }
            [ib gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
            outGd.indices = [ib gmBaseGpuVA] + static_cast<uint64_t>(tg.indexBufferOffset);
            outGd.index_format = (tg.indexType == MTLIndexTypeUInt16)
                                     ? gm::native::rt::kVkIndexTypeUint16
                                     : gm::native::rt::kVkIndexTypeUint32;
        } else {
            outGd.index_format = gm::native::rt::kVkIndexTypeNone;
        }
        if (tg.transformationMatrixBuffer) {
            if (![tg.transformationMatrixBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
                out_error = "triangle transformationMatrixBuffer is not a GarnetNativeBuffer";
                return false;
            }
            auto *tb = static_cast<GarnetNativeBuffer *>(tg.transformationMatrixBuffer);
            if (tg.transformationMatrixBufferOffset > tb.length ||
                tb.length - tg.transformationMatrixBufferOffset < 48u) {
                out_error = "triangle transformationMatrixBufferOffset out of bounds";
                return false;
            }
            [tb gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
            outGd.transform = [tb gmBaseGpuVA] + static_cast<uint64_t>(tg.transformationMatrixBufferOffset);
        }
        outPrimCount = static_cast<uint32_t>(tg.triangleCount);
        return true;
    }

    if ([g isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
        auto *bg = static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(g);
        if (![bg.boundingBoxBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
            out_error = "AABB geometry missing GarnetNativeBuffer boundingBoxBuffer";
            return false;
        }
        auto *bb = static_cast<GarnetNativeBuffer *>(bg.boundingBoxBuffer);
        if (bg.boundingBoxBufferOffset >= bb.length) {
            out_error = "AABB boundingBoxBufferOffset exceeds buffer length";
            return false;
        }
        [bb gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
        outGd.data = [bb gmBaseGpuVA] + static_cast<uint64_t>(bg.boundingBoxBufferOffset);
        outGd.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
        outGd.stride = bg.boundingBoxStride ? static_cast<uint32_t>(bg.boundingBoxStride) : 24u;
        outGd.index_format = gm::native::rt::kVkIndexTypeNone;
        outPrimCount = static_cast<uint32_t>(bg.boundingBoxCount);
        return true;
    }

    out_error = "unsupported geometry descriptor";
    return false;
}

bool run_rt_step(gm::native::NativeComputeRunner &runner,
                 const gm::native::NativeCompiledKernel &kernel,
                 uint64_t pushArgsVA,
                 uint32_t threadsX,
                 uint32_t groupsX,
                 std::string &out_error,
                 bool ordered = false) {
    gm::native::NativeDispatchSpec ds{};
    ds.kernel = &kernel;
    ds.threads[0] = threadsX;
    ds.threads[1] = 1u;
    ds.threads[2] = 1u;
    ds.groups[0] = groupsX;
    ds.groups[1] = 1u;
    ds.groups[2] = 1u;
    ds.ordered = ordered;
    ds.tier2_heap_va = pushArgsVA;
    const auto res = runner.run_dispatches({ds});
    if (!res.ok) {
        out_error = res.error.empty() ? "BVH8 GPU dispatch failed" : res.error;
        return false;
    }
    return true;
}

/* Dispatch an exact unaligned 1D invocation count without rounding up past the end
 * or exceeding GFX12's 1024-thread workgroup limit. */
bool run_rt_unaligned(gm::native::NativeComputeRunner &runner,
                      const gm::native::NativeCompiledKernel &kernel,
                      uint64_t pushArgsVA,
                      uint32_t exactThreads,
                      std::string &out_error) {
    if (exactThreads == 0u) {
        return true;
    }
    if (exactThreads <= 64u) {
        return run_rt_step(runner, kernel, pushArgsVA, exactThreads, 1u, out_error);
    }
    gm::native::NativeDispatchSpec ds{};
    ds.kernel = &kernel;
    ds.threads[0] = 64u;
    ds.threads[1] = 1u;
    ds.threads[2] = 1u;
    ds.groups[0] = (exactThreads + 63u) / 64u;
    ds.groups[1] = 1u;
    ds.groups[2] = 1u;
    ds.use_dispatch_threads = true;
    ds.dispatch_threads[0] = exactThreads;
    ds.dispatch_threads[1] = 1u;
    ds.dispatch_threads[2] = 1u;
    ds.tier2_heap_va = pushArgsVA;
    const auto res = runner.run_dispatches({ds});
    if (!res.ok) {
        out_error = res.error.empty() ? "BVH8 unaligned GPU dispatch failed" : res.error;
        return false;
    }
    return true;
}

static_assert(sizeof(GmRtInstanceTransposeParams) == sizeof(gm::native::rt::NativeRtInstanceTransposeUbo),
              "GmRtInstanceTransposeParams and NativeRtInstanceTransposeUbo size mismatch");
static_assert(offsetof(GmRtInstanceTransposeParams, instance_count) ==
                  offsetof(gm::native::rt::NativeRtInstanceTransposeUbo, instance_count) &&
              offsetof(GmRtInstanceTransposeParams, src_stride) ==
                  offsetof(gm::native::rt::NativeRtInstanceTransposeUbo, src_stride) &&
              offsetof(GmRtInstanceTransposeParams, desc_type) ==
                  offsetof(gm::native::rt::NativeRtInstanceTransposeUbo, desc_type) &&
              offsetof(GmRtInstanceTransposeParams, blas_count) ==
                  offsetof(gm::native::rt::NativeRtInstanceTransposeUbo, blas_count) &&
              offsetof(GmRtInstanceTransposeParams, src_byte_offset) ==
                  offsetof(gm::native::rt::NativeRtInstanceTransposeUbo, src_byte_offset),
              "GmRtInstanceTransposeParams and NativeRtInstanceTransposeUbo field offset mismatch");

/* Caller holds core.runnerMutex. */
const gm::native::NativeCompiledKernel *get_rt_instance_transpose_kernel(
    gm::native::mtl::GarnetDeviceCore &core,
    enum radeon_family family,
    std::string &out_error) {
    if (!core.runner || !core.runner->is_initialized()) {
        out_error = "compute runner unavailable for RT instance transpose kernel";
        return nullptr;
    }
    if (core.metaRtInstanceTransposeReady) {
        return &core.metaRtInstanceTranspose;
    }
    gm_aco_compiled_shader compiled = gm_nir_meta_rt_instance_transpose_gfx12(
        family, /*record_asm=*/false, /*record_ir=*/false);
    if (!compiled.ok || compiled.code.empty()) {
        out_error = compiled.error.empty()
                        ? "gm_nir_meta_rt_instance_transpose_gfx12 failed"
                        : compiled.error;
        return nullptr;
    }
    gm::native::NativeShaderUploadDesc udesc;
    udesc.name = "gm_meta_rt_instance_transpose";
    udesc.code = compiled.code.data();
    udesc.code_dwords = compiled.code.size();
    udesc.exec_size_bytes = compiled.exec_size;
    udesc.wave_size = compiled.wave_size ? compiled.wave_size : 64u;
    udesc.num_vgprs = std::max<uint32_t>(compiled.config.num_vgprs, 1u);
    udesc.num_sgprs = compiled.config.num_sgprs;
    udesc.num_shared_vgprs = compiled.config.num_shared_vgprs;
    udesc.spilled_vgprs = compiled.config.spilled_vgprs;
    udesc.spilled_sgprs = compiled.config.spilled_sgprs;
    udesc.float_mode = compiled.config.float_mode;
    udesc.lds_bytes = compiled.config.lds_size;
    udesc.scratch_bytes_per_wave = compiled.config.scratch_bytes_per_wave;
    udesc.wgp_mode = compiled.config.wgp_mode;
    udesc.num_user_sgprs = compiled.num_user_sgprs ? compiled.num_user_sgprs : 4u;
    udesc.inline_buffer_mask = compiled.inline_buffer_mask;
    udesc.uses_tg_size_sgpr = compiled.uses_tg_size_sgpr;
    udesc.uses_grid_tiles = compiled.uses_grid_tiles;
    if (!core.runner->upload_compiled_shader(udesc, core.metaRtInstanceTranspose, out_error)) {
        return nullptr;
    }
    core.metaRtInstanceTransposeReady = true;
    return &core.metaRtInstanceTranspose;
}

} // namespace

@interface GarnetNativeRtBlasMetaHolder : NSObject {
@public
    RtBlasRefitMeta meta;
}
@end

@implementation GarnetNativeRtBlasMetaHolder
@end

static const void *kRtBlasMetaAssocKey = &kRtBlasMetaAssocKey;

static void set_rt_blas_meta(GarnetNativeAccelerationStructure *as,
                             const RtBlasRefitMeta &meta) {
    if (!as) return;
    GarnetNativeRtBlasMetaHolder *holder = [[GarnetNativeRtBlasMetaHolder alloc] init];
    holder->meta = meta;
    objc_setAssociatedObject(as, kRtBlasMetaAssocKey, holder, OBJC_ASSOCIATION_RETAIN);
}

static void clear_rt_blas_meta(GarnetNativeAccelerationStructure *as) {
    if (!as) return;
    objc_setAssociatedObject(as, kRtBlasMetaAssocKey, nil, OBJC_ASSOCIATION_RETAIN);
}

static bool get_rt_blas_meta(GarnetNativeAccelerationStructure *as,
                             RtBlasRefitMeta &outMeta) {
    if (!as) return false;
    GarnetNativeRtBlasMetaHolder *holder = objc_getAssociatedObject(as, kRtBlasMetaAssocKey);
    if (!holder) return false;
    outMeta = holder->meta;
    return true;
}

/* -------------------------------------------------------------------------
 * GarnetNativeRtBundleRuntime
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRtBundleRuntime {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::mutex _mu;
    gm::native::Gmnirb1Bundle _bundle;
    bool _loaded;
    std::string _loadError;
    std::array<gm::native::NativeCompiledKernel, static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)> _kernels;
    std::array<bool, static_cast<size_t>(gm::native::NativeRtBvh8Pass::Count)> _kernelReady;
    gm::native::NativeBuffer _unitBoxBlasBo;
    bool _unitBoxBlasReady;
}

- (void)dealloc {
    if (_unitBoxBlasBo.bo_opaque && _core && _core->runner) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        _core->runner->free_buffer(_unitBoxBlasBo);
    }
}

- (BOOL)hasUnitBoxBlas {
    return _unitBoxBlasReady ? YES : NO;
}

- (BOOL)ensureUnitBoxBlasVaLocked:(uint64_t &)outVA
                            kLeaf:(const gm::native::NativeCompiledKernel &)kLeaf
                          kMorton:(const gm::native::NativeCompiledKernel &)kMorton
                            kLbvh:(const gm::native::NativeCompiledKernel &)kLbvh
                           kGenIr:(const gm::native::NativeCompiledKernel &)kGenIr
                             kEnc:(const gm::native::NativeCompiledKernel &)kEnc
                             kHdr:(const gm::native::NativeCompiledKernel &)kHdr
                            error:(NSError * _Nullable * _Nullable)error {
    if (_unitBoxBlasReady && _unitBoxBlasBo.gpu_va != 0ull) {
        outVA = _unitBoxBlasBo.gpu_va;
        return YES;
    }
    auto &runner = *_core->runner;
    gm::native::NativeRtBvh8BuildRequest ureq{};
    ureq.mode = gm::native::NativeRtBuildMode::Build;
    ureq.level = gm::native::NativeRtAsLevel::Blas;
    ureq.require_va_validation = false;
    gm::native::NativeRtGeometryDesc ug{};
    ug.kind = gm::native::NativeRtGeometryKind::Aabbs;
    ug.primitive_count = 1u;
    ug.vertex_stride = 24u;
    ug.opaque = true;
    ureq.geometries.push_back(ug);
    gm::native::NativeRtBvh8MemoryPlan uplan{};
    if (gm::native::native_rt_bvh8_plan_memory(ureq, uplan) != gm::native::NativeRtBvh8Status::Ok) {
        if (error) *error = gm::native::mtl::make_native_objc_error(5, @"unit-box BLAS memory plan failed");
        return NO;
    }
    gm::native::NativeBuffer bDst{}, bScr{}, bAabb{}, bHdr{}, bCounts{}, bPc{};
    std::string aerr;
    auto uclean = [&]() {
        runner.free_buffer(bPc);
        runner.free_buffer(bCounts);
        runner.free_buffer(bHdr);
        runner.free_buffer(bAabb);
        runner.free_buffer(bScr);
    };
    const uint64_t hdrBytes = gm::native::rt::compute_ir_header_buffer_bytes(1u);
    if (!runner.alloc_private_buffer_aligned(std::max<uint64_t>(256ull, uplan.result_bytes), 256ull, bDst, aerr) ||
        !runner.alloc_private_buffer_aligned(std::max<uint64_t>(256ull, uplan.build_scratch_bytes), 256ull, bScr, aerr) ||
        !runner.alloc_buffer(256ull, false, bAabb, aerr) ||
        !runner.alloc_buffer(hdrBytes, false, bHdr, aerr) ||
        !runner.alloc_buffer(4096ull, false, bCounts, aerr) ||
        !runner.alloc_buffer(4096ull, true, bPc, aerr)) {
        uclean();
        runner.free_buffer(bDst);
        if (error) *error = gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
        return NO;
    }
    static const float kUnitBox[6] = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    std::memset(bAabb.cpu, 0, 256u);
    std::memcpy(bAabb.cpu, kUnitBox, sizeof(kUnitBox));
    std::memset(bHdr.cpu, 0, static_cast<size_t>(hdrBytes));
    std::memset(bCounts.cpu, 0, 4096u);
    std::memset(bPc.cpu, 0, 4096u);
    uint32_t dstLeafRel = 0u, dstIntRel = 0u;
    gm::native::rt::compute_ir_node_offsets(false, uplan.bvh_offset, uplan.leaf_nodes_offset,
                                            uplan.internal_nodes_offset, dstLeafRel, dstIntRel);
    gm::native::rt::Bvh8VkIrHeader irHdr{};
    gm::native::rt::init_vk_ir_header(irHdr);
    irHdr.dst_node_offset = dstIntRel;
    irHdr.dst_leaf_node_offset = dstLeafRel;
    std::memcpy(bHdr.cpu, &irHdr, sizeof(irHdr));
    const uint64_t irVA = bScr.gpu_va + uplan.scratch_ir_offset;
    const uint64_t ids0VA = bScr.gpu_va + uplan.scratch_sort_buf0_offset;
    const uint64_t ids1VA = bScr.gpu_va + uplan.scratch_sort_buf1_offset;
    const uint64_t nodeInfoVA = bScr.gpu_va + uplan.scratch_sort_internal_offset;
    const uint32_t intBase = static_cast<uint32_t>(uplan.scratch_ir_internal_offset - uplan.scratch_ir_offset);
    auto *pc = static_cast<uint8_t *>(bPc.cpu);
    gm::native::rt::Bvh8LeafArgs la{};
    la.bvh = irVA; la.header = bHdr.gpu_va; la.ids = ids0VA;
    la.geom_data.data = bAabb.gpu_va;
    la.geom_data.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
    la.geom_data.stride = 24u;
    la.geom_data.geometry_id = gm::native::rt::kVkGeomOpaqueFlag;
    std::memcpy(pc + 0u, &la, sizeof(la));
    gm::native::rt::Bvh8MortonSortArgs ma{irVA, bHdr.gpu_va, ids0VA, ids1VA, bCounts.gpu_va, 1u};
    std::memcpy(pc + 256u, &ma, sizeof(ma));
    const uint64_t sortedVA = (uplan.morton_sort_passes & 1u) ? ids1VA : ids0VA;
    gm::native::rt::Bvh8LbvhMainArgs lma{irVA, sortedVA, nodeInfoVA, bHdr.gpu_va, intBase, 0u};
    std::memcpy(pc + 512u, &lma, sizeof(lma));
    gm::native::rt::Bvh8LbvhGenIrArgs lga{irVA, nodeInfoVA, bHdr.gpu_va, intBase, 0u};
    std::memcpy(pc + 768u, &lga, sizeof(lga));
    gm::native::rt::Bvh8EncodeGfx12Args ea{irVA, bDst.gpu_va, bHdr.gpu_va,
        static_cast<uint32_t>(uplan.bvh_offset), static_cast<uint32_t>(uplan.leaf_node_offsets_offset),
        1u, gm::native::rt::kVkGeomTypeAabbs};
    std::memcpy(pc + 1024u, &ea, sizeof(ea));
    gm::native::rt::Bvh8HeaderInitData hi{bHdr.gpu_va, bDst.gpu_va,
        static_cast<uint32_t>(uplan.bvh_offset), dstIntRel, 1u,
        gm::native::rt::kVkAsTypeBottomLevel, gm::native::rt::kVkGeomTypeAabbs, 1u,
        static_cast<uint32_t>(uplan.leaf_node_offsets_offset), 0u};
    std::memcpy(pc + 1536u, &hi, sizeof(hi));
    const uint64_t hdrArrVA = bPc.gpu_va + 1536u;
    std::memcpy(pc + 1792u, &hdrArrVA, sizeof(hdrArrVA));
    std::string derr;
    const bool ok =
        run_rt_unaligned(runner, kLeaf, bPc.gpu_va + 0u, 1u, derr) &&
        run_rt_step(runner, kMorton, bPc.gpu_va + 256u, gm::native::kNativeRtMortonWorkgroupSize,
                    std::max<uint32_t>(1u, uplan.morton_sort_dispatch_groups), derr) &&
        run_rt_step(runner, kLbvh, bPc.gpu_va + 512u, 64u, 1u, derr) &&
        run_rt_step(runner, kGenIr, bPc.gpu_va + 768u, 64u, 1u, derr) &&
        run_rt_step(runner, kEnc, bPc.gpu_va + 1024u, 64u,
                    gm::native::rt::compute_encode_dispatch_groups(uplan.ir_internal_node_count), derr, true) &&
        run_rt_step(runner, kHdr, bPc.gpu_va + 1792u, 1u, 1u, derr);
    uclean();
    if (!ok) {
        runner.free_buffer(bDst);
        if (error) *error = gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
        return NO;
    }
    _unitBoxBlasBo = bDst;
    _unitBoxBlasReady = true;
    outVA = _unitBoxBlasBo.gpu_va;
    return YES;
}

+ (NSString *)resolvedBundlePath {
    const std::string path = gm::native::rt::resolve_bvh8_bundle_path(
        std::getenv("GARNET_BVH8_BUNDLE_PATH"), current_bundle_resources_dir());
    return path.empty() ? @"" : [NSString stringWithUTF8String:path.c_str()];
}

+ (nullable GarnetNativeRtBundleRuntime *)sharedRuntimeForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                                                         error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!core) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"device core unavailable for RT");
        }
        return nil;
    }
    static std::mutex sInitMu;
    static GarnetNativeRtBundleRuntime *sRuntime = nil;
    static gm::native::mtl::GarnetDeviceCore *sCorePtr = nullptr;

    std::lock_guard<std::mutex> lock(sInitMu);
    if (sRuntime && sCorePtr == core.get() && sRuntime->_loaded) {
        return sRuntime;
    }
    GarnetNativeRtBundleRuntime *rt = [[GarnetNativeRtBundleRuntime alloc] initWithCore:core];
    if (!rt->_loaded) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, [NSString stringWithFormat:@"bvh8_gfx12.gmnirb1 unavailable: %s",
                                              rt->_loadError.c_str()]);
        }
        return nil;
    }
    sRuntime = rt;
    sCorePtr = core.get();
    return sRuntime;
}

+ (BOOL)hasValidBundleForCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core {
    return [self sharedRuntimeForCore:std::move(core) error:nil] != nil;
}

- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _loaded = false;
    _kernelReady.fill(false);
    _unitBoxBlasBo = {};
    _unitBoxBlasReady = false;

    const std::string path = gm::native::rt::resolve_bvh8_bundle_path(
        std::getenv("GARNET_BVH8_BUNDLE_PATH"), current_bundle_resources_dir());
    if (path.empty()) {
        _loadError = "bundle path empty";
        return self;
    }
    const gm::native::Gmnirb1Status loadSt = _bundle.load_from_file(path, 0ull);
    if (loadSt != gm::native::Gmnirb1Status::Ok) {
        _loadError = std::string("failed to load GMNIRB1 bundle (") +
                     gm::native::gmnirb1_status_name(loadSt) + "): " + path;
        return self;
    }
    /* Verify all required BVH8 passes exist before advertising rt_ready. */
    static constexpr gm::native::NativeRtBvh8Pass kRequired[] = {
        gm::native::NativeRtBvh8Pass::Leaf,
        gm::native::NativeRtBvh8Pass::MortonSort32,
        gm::native::NativeRtBvh8Pass::MortonSort64,
        gm::native::NativeRtBvh8Pass::LbvhMain,
        gm::native::NativeRtBvh8Pass::LbvhGenerateIr,
        gm::native::NativeRtBvh8Pass::Hploc,
        gm::native::NativeRtBvh8Pass::Encode,
        gm::native::NativeRtBvh8Pass::EncodeGeneric,
        gm::native::NativeRtBvh8Pass::EncodeOffsets,
        gm::native::NativeRtBvh8Pass::EncodePair,
        gm::native::NativeRtBvh8Pass::EncodeCompact,
        gm::native::NativeRtBvh8Pass::EncodeCompactRetry,
        gm::native::NativeRtBvh8Pass::HeaderInit,
        gm::native::NativeRtBvh8Pass::Update,
        gm::native::NativeRtBvh8Pass::Copy,
    };
    for (auto pass : kRequired) {
        const gm::native::Gmnirb1EntryView *ev = nullptr;
        if (gm::native::native_rt_bvh8_select_bundle_entry(_bundle, pass, &ev) !=
            gm::native::NativeRtBvh8Status::Ok) {
            _loadError = std::string("missing BVH8 bundle pass: ") +
                         gm::native::native_rt_bvh8_pass_entry_name(pass);
            return self;
        }
    }
    _loaded = true;
    return self;
}

- (BOOL)ensureKernelForPass:(gm::native::NativeRtBvh8Pass)pass
                  outKernel:(gm::native::NativeCompiledKernel &)outKernel
                      error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    const size_t idx = static_cast<size_t>(pass);
    if (idx >= _kernels.size()) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(5, @"invalid BVH8 pass index");
        }
        return NO;
    }
    std::lock_guard<std::mutex> lock(_mu);
    if (_kernelReady[idx]) {
        outKernel = _kernels[idx];
        return YES;
    }
    if (!_loaded) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, [NSString stringWithUTF8String:_loadError.c_str()]);
        }
        return NO;
    }
    const gm::native::Gmnirb1EntryView *entry = nullptr;
    const auto st = gm::native::native_rt_bvh8_select_bundle_entry(_bundle, pass, &entry);
    if (st != gm::native::NativeRtBvh8Status::Ok || !entry) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, [NSString stringWithFormat:@"missing BVH8 pass %s",
                                              gm::native::native_rt_bvh8_pass_entry_name(pass)]);
        }
        return NO;
    }

    std::string cerr;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return NO;
        }
        if (!_core->runner->compile_bvh8_nir(
                entry->nir_data, entry->nir_size, entry->name, entry->flags,
                _kernels[idx], cerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"BVH8 pass %s compile failed: %s",
                                                  entry->name.c_str(), cerr.c_str()]);
            }
            return NO;
        }
    }
    _kernelReady[idx] = true;
    outKernel = _kernels[idx];
    return YES;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeDeferredSidecarBo - defers freeing replaced sidecar BOs until
 * the owning command buffer finishes in-flight GPU work.
 * ------------------------------------------------------------------------- */
@interface GarnetNativeDeferredSidecarBo : NSObject
- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                          bo:(const gm::native::NativeBuffer &)bo;
@end

@implementation GarnetNativeDeferredSidecarBo {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
}
- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                          bo:(const gm::native::NativeBuffer &)bo {
    self = [super init];
    if (self) { _core = std::move(core); _bo = bo; }
    return self;
}
- (void)dealloc {
    if (_bo.bo_opaque && _core) {
        std::lock_guard<std::mutex> lock(_core->runnerMutex);
        if (_core->runner) _core->runner->free_buffer(_bo);
        _bo = {};
    }
}
@end

static bool has_as_cycle(GarnetNativeAccelerationStructure *target,
                         const std::vector<GarnetNativeAccelerationStructure *> &children,
                         uint32_t depth = 0u) {
    if (!target || depth > 8u) return false;
    for (GarnetNativeAccelerationStructure *c : children) {
        if (c == target) return true;
        NSHashTable<GarnetNativeAccelerationStructure *> *sub = [c gmChildStructures];
        if (sub && sub.count > 0) {
            std::vector<GarnetNativeAccelerationStructure *> next;
            for (GarnetNativeAccelerationStructure *sc in sub) {
                if (sc) next.push_back(sc);
            }
            if (has_as_cycle(target, next, depth + 1u)) return true;
        }
    }
    return false;
}

/* -------------------------------------------------------------------------
 * GarnetNativeAccelerationStructure
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeAccelerationStructure {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm::native::NativeBuffer _bo;
    gm::native::NativeBuffer _sidecarBo;
    NSUInteger _size;
    BOOL _built;
    BOOL _refittable;
    BOOL _compacted;
    gm::native::NativeRtAsLevel _level;
    uint32_t _leafNodeCount;
    uint64_t _resultBytes;
    uint64_t _compactedSize;
    uint32_t _copyGroupsX;
    uint32_t _updateThreads;
    uint32_t _nestingDepth;
    NSArray<GarnetNativeAccelerationStructure *> *_retainedSidecarChildren;
    NSHashTable<GarnetNativeAccelerationStructure *> *_childStructures;
    id _parentHeap;
    uint64_t _heapHandle;
    NSUInteger _heapOffset;
    BOOL _aliasableFlag;
}

+ (void)initialize {
    if (self == [GarnetNativeAccelerationStructure class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_rt_protocol(self, "MTLAccelerationStructure");
        });
    }
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 size:(NSUInteger)size
                                 heap:(id)heap
                                   bo:(const gm::native::NativeBuffer &)bo
                               offset:(NSUInteger)offset
                           heapHandle:(uint64_t)handle {
    self = [super init];
    if (!self) {
        return nil;
    }
    _core = std::move(core);
    _device = device;
    _size = size;
    _bo = bo;
    _parentHeap = heap;
    _heapOffset = offset;
    _heapHandle = handle;
    _level = gm::native::NativeRtAsLevel::Blas;
    gm_mtl4_register_acceleration_structure(self, _bo.gpu_va);
    return self;
}

- (id)heap { return _parentHeap; }
- (NSUInteger)heapOffset { return _heapOffset; }

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                                 size:(NSUInteger)size
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !device || size == 0) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newAccelerationStructureWithSize: requires non-zero size and live device");
        }
        return nil;
    }
    const uint64_t allocBytes =
        (static_cast<uint64_t>(size) + gm::native::kNativeRtAsAlignBytes - 1ull) &
        ~(static_cast<uint64_t>(gm::native::kNativeRtAsAlignBytes) - 1ull);
    std::string aerr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"compute runner not initialized");
            }
            return nil;
        }
        if (!core->runner->alloc_private_buffer_aligned(
                allocBytes, gm::native::kNativeRtAsAlignBytes, _bo, aerr)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"AS VRAM alloc failed: %s", aerr.c_str()]);
            }
            return nil;
        }
        core->runner->count_client_resource(_bo);
    }
    _core = std::move(core);
    _device = device;
    _size = size;
    _built = NO;
    _refittable = NO;
    _compacted = NO;
    _level = gm::native::NativeRtAsLevel::Blas;
    _leafNodeCount = 0u;
    _resultBytes = 0ull;
    _compactedSize = 0ull;
    _copyGroupsX = 0u;
    _updateThreads = 0u;
    gm_mtl4_register_acceleration_structure(self, _bo.gpu_va);
    return self;
}

- (void)dealloc {
    if (_core && (_bo.bo_opaque || _sidecarBo.bo_opaque)) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            if (_sidecarBo.bo_opaque) _core->runner->free_buffer(_sidecarBo);
            /* A heap placement shares the heap's BO and only gives its range back. */
            if (_bo.bo_opaque && !_parentHeap) _core->runner->free_buffer(_bo);
        }
    }
    if (_parentHeap) [(GarnetNativeHeap *)_parentHeap gmReleaseAllocHandle:_heapHandle];
}

- (void)makeAliasable {
    if (_parentHeap) [(GarnetNativeHeap *)_parentHeap gmMarkAllocAliasable:_heapHandle];
    _aliasableFlag = YES;
}
- (BOOL)isAliasable { return _aliasableFlag; }

- (NSUInteger)size { return _size; }
- (NSUInteger)allocatedSize { return static_cast<NSUInteger>(_bo.size); }

- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) {
    MTLResourceID rid = {};
    rid._impl = _bo.gpu_va;
    return rid;
}

- (uint64_t)gmBaseGpuVA { return _bo.gpu_va; }
- (uint64_t)gmSidecarGpuVA { return _sidecarBo.gpu_va; }
- (uint64_t)gmSidecarSize { return _sidecarBo.size; }
- (gm::native::NativeBuffer)gmSwapSidecarBoLocked:(const gm::native::NativeBuffer &)bo {
    gm::native::NativeBuffer old = {};
    if (_sidecarBo.bo_opaque && _sidecarBo.bo_opaque != bo.bo_opaque) {
        old = _sidecarBo;
    }
    _sidecarBo = bo;
    return old;
}
- (void)gmSetSidecarBo:(const gm::native::NativeBuffer &)bo {
    gm::native::NativeBuffer old = [self gmSwapSidecarBoLocked:bo];
    if (_core && old.bo_opaque) {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (_core->runner) {
            _core->runner->free_buffer(old);
        }
    }
}
- (BOOL)gmBuilt { return _built; }
- (BOOL)gmRefittable { return _refittable; }
- (BOOL)gmCompacted { return _compacted; }
- (gm::native::NativeRtAsLevel)gmLevel { return _level; }
- (uint32_t)gmLeafNodeCount { return _leafNodeCount; }
- (uint64_t)gmResultBytes { return _resultBytes; }
- (uint64_t)gmCompactedSize { return _compactedSize; }
- (uint32_t)gmCopyDispatchSizeX { return _copyGroupsX; }
- (uint32_t)gmUpdateDispatchSizeX { return _updateThreads; }
- (uint32_t)gmNestingDepth { return _nestingDepth; }
- (void)gmSetNestingDepth:(uint32_t)depth { _nestingDepth = depth; }
- (nullable NSArray<GarnetNativeAccelerationStructure *> *)gmRetainedSidecarChildren { return _retainedSidecarChildren; }
- (void)gmSetRetainedSidecarChildren:(nullable NSArray<GarnetNativeAccelerationStructure *> *)children {
    _retainedSidecarChildren = children;
}
- (nullable NSHashTable<GarnetNativeAccelerationStructure *> *)gmChildStructures { return _childStructures; }
- (void)gmSetChildStructures:(nullable NSHashTable<GarnetNativeAccelerationStructure *> *)children {
    _childStructures = children;
}

- (void)gmSetBuilt:(BOOL)built
        refittable:(BOOL)refittable
         compacted:(BOOL)compacted
             level:(gm::native::NativeRtAsLevel)level
     leafNodeCount:(uint32_t)leafNodeCount
       resultBytes:(uint64_t)resultBytes
     compactedSize:(uint64_t)compactedSize
       copyGroupsX:(uint32_t)copyGroupsX
     updateThreads:(uint32_t)updateThreads {
    _built = built;
    _refittable = refittable;
    _compacted = compacted;
    _level = level;
    _leafNodeCount = leafNodeCount;
    _resultBytes = resultBytes;
    _compactedSize = compactedSize;
    _copyGroupsX = copyGroupsX;
    _updateThreads = updateThreads;
}

@end

/* -------------------------------------------------------------------------
 * GarnetNativeAccelerationStructureCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeAccelerationStructureCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    BOOL _ended;
    std::vector<gm::native::mtl::PassSampleRequest> _endSampleTimestamps;
}

- (void)gmSetEndSampleTimestamps:(std::vector<gm::native::mtl::PassSampleRequest>)endSamples {
    _endSampleTimestamps = std::move(endSamples);
}

- (NSUInteger)getType { return 5u; }
/* Debug groups only label captures; there is no GPU-visible effect. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

+ (void)initialize {
    if (self == [GarnetNativeAccelerationStructureCommandEncoder class]) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            add_rt_protocol(self, "MTLAccelerationStructureCommandEncoder");
        });
    }
}

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device {
    self = [super init];
    if (!self) {
        return nil;
    }
    _cmdBuf = cmdBuf;
    _core = [cmdBuf gmCore];
    _device = device;
    _ended = NO;
    return self;
}

- (void)useResource:(id)resource usage:(MTLResourceUsage)usage {
    (void)usage;
    if (resource) [_cmdBuf gmRetainInFlight:resource];
}

- (void)useResources:(const id _Nonnull __unsafe_unretained * _Nonnull)resources
               count:(NSUInteger)count
               usage:(MTLResourceUsage)usage {
    (void)usage;
    if (!resources) return;
    for (NSUInteger i = 0; i < count; ++i) {
        if (resources[i]) [_cmdBuf gmRetainInFlight:resources[i]];
    }
}

- (void)useHeap:(id)heap {
    if (!heap) return;
    [_cmdBuf gmRetainInFlight:heap];
    if ([heap isKindOfClass:GarnetNativeHeap.class])
        [_cmdBuf gmRetainInFlight:[static_cast<GarnetNativeHeap *>(heap) gmBeginUse]];
}

- (void)useHeaps:(const id _Nonnull __unsafe_unretained * _Nonnull)heaps
           count:(NSUInteger)count {
    if (!heaps) return;
    for (NSUInteger i = 0; i < count; ++i) {
        [self useHeap:heaps[i]];
    }
}

- (void)updateFence:(id)fence {
    if (_ended) return;
    if ([fence isKindOfClass:[GarnetNativeFence class]]) {
        auto *f = static_cast<GarnetNativeFence *>(fence);
        [_cmdBuf gmAppendSignalFence:f generation:[f gmReserveNextGeneration]];
    }
}

- (void)waitForFence:(id)fence {
    if (_ended) return;
    if ([fence isKindOfClass:[GarnetNativeFence class]]) {
        auto *f = static_cast<GarnetNativeFence *>(fence);
        [_cmdBuf gmAppendWaitFence:f generation:[f gmPendingGeneration]];
    }
}

- (void)sampleCountersInBuffer:(id)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    (void)sampleBuffer;
    (void)sampleIndex;
    (void)barrier;
    if (_ended) return;
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        1, @"UNSUPPORTED: sampleCountersInBuffer on acceleration structure encoder")];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    for (const auto &s : std::move(_endSampleTimestamps)) {
        [_cmdBuf gmAppendSampleTimestamp:s.sampleBuffer sampleIndex:s.sampleIndex dstGpuVA:s.dstGpuVA invL2:NO];
    }
    [_cmdBuf gmEndActiveEncoder:self];
}

- (void)buildAccelerationStructure:(id)accelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    if (_ended) return;
    if (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
        ![scratchBuffer isKindOfClass:[GarnetNativeBuffer class]] || !descriptor) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"buildAccelerationStructure: invalid operands")];
        return;
    }
    auto *dstAS = static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    auto *scratch = static_cast<GarnetNativeBuffer *>(scratchBuffer);
    [_cmdBuf gmRetainInFlight:dstAS];
    [_cmdBuf gmRetainInFlight:scratch];

    gm::native::NativeRtBvh8BuildRequest req;
    std::string verr;
    if (!build_bvh8_request_from_descriptor(descriptor, req, verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    gm::native::NativeRtBvh8MemoryPlan plan;
    const auto pst = gm::native::native_rt_bvh8_plan_memory(req, plan);
    if (pst != gm::native::NativeRtBvh8Status::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"BVH8 memory plan failed: %s",
                                          gm::native::native_rt_bvh8_status_name(pst)])];
        return;
    }
    uint64_t alignedScratchOff = 0ull;
    if (!gm::native::rt::validate_as_build(
            static_cast<uint64_t>(dstAS.size), plan.result_bytes,
            static_cast<uint64_t>(scratch.length), static_cast<uint64_t>(scratchBufferOffset),
            plan.build_scratch_bytes, alignedScratchOff, verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }

    /* Retain all descriptor input resources early to survive ARC release before commit. */
    std::vector<gm::native::rt::Bvh8GeomData> geomDatas;
    std::vector<uint32_t> geomPrimCounts;
    std::vector<gm::native::rt::Bvh8VkInstance> packedInstances;
    std::vector<uint64_t> privateInstBlasVAs;
    std::vector<GarnetNativeAccelerationStructure *> tlasChildBlas;
    GarnetNativeBuffer *tlasInstBuf = nil;
    uint64_t tlasInstBufOffset = 0ull;
    uint32_t tlasInstCount = 0u;
    uint32_t tlasInstStride = 0u;
    bool tlasHasUserId = false;
    bool isIndirectTlas = false;
    bool isMotionTlas = false;
    GarnetNativeBuffer *motXformBuf = nil;
    uint64_t motXformBufOffset = 0ull;
    uint32_t motXformCount = 0u;
    uint32_t motXformType = 0u;
    GarnetNativeBuffer *indirectCountBuf = nil;
    uint64_t indirectCountBufOffset = 0ull;
    uint32_t indirectMaxCount = 0u;
    GarnetDevice *asDevice = _device;
    gm::native::rt::NativeRtInstanceTransposeUbo instTransposeUbo{};
    uint64_t privateInstBufVA = 0ull;
    bool usePrivateInstTranspose = false;
    uint32_t vkGeomType = gm::native::rt::kVkGeomTypeTriangles;
    uint32_t vkAsType = gm::native::rt::kVkAsTypeBottomLevel;
    uint32_t geomCount = 1u;

    std::vector<RtCurveBuildItem> curveItems;
    std::vector<RtMotionBuildItem> motionItems;
    gm::native::rt::NativeRtMultiGeomSidecarLayout sidecarLayout;
    uint64_t totalAuxAabbBytes = 0ull;
    uint64_t totalKfTableBytes = 0ull;
    std::vector<gm::native::rt::NativeRtBlasGeomSignature> blasGeomSigs;
    std::vector<uint8_t> blasSidecarKinds;

    if (req.level == gm::native::NativeRtAsLevel::Blas) {
        auto *pd = static_cast<MTLPrimitiveAccelerationStructureDescriptor *>(descriptor);
        Class curveCls = NSClassFromString(@"MTLAccelerationStructureCurveGeometryDescriptor");
        Class motTriCls = NSClassFromString(@"MTLAccelerationStructureMotionTriangleGeometryDescriptor");
        Class motBoxCls = NSClassFromString(@"MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor");
        geomCount = static_cast<uint32_t>(pd.geometryDescriptors.count);
        std::vector<gm::native::rt::NativeRtMultiGeomSidecarEntry> sidecarEntries;
        sidecarEntries.reserve(geomCount);
        blasGeomSigs.reserve(geomCount);
        blasSidecarKinds.reserve(geomCount);
        uint32_t firstId = 0u;
        for (uint32_t gi = 0u; gi < geomCount; ++gi) {
            MTLAccelerationStructureGeometryDescriptor *g = pd.geometryDescriptors[gi];
            blasGeomSigs.push_back({static_cast<uint32_t>(req.geometries[gi].kind),
                                    req.geometries[gi].primitive_count});
            if (curveCls && [g isKindOfClass:curveCls]) {
                RtCurveBuildItem item{};
                if (!parse_curve_geom_desc(g, gi, _cmdBuf, item, verr)) {
                    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                        5, [NSString stringWithUTF8String:verr.c_str()])];
                    return;
                }
                gm::native::rt::Bvh8GeomData gd{};
                gd.geometry_id = gi | (g.opaque ? gm::native::rt::kVkGeomOpaqueFlag : 0u);
                gd.first_id = firstId;
                gd.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
                gd.stride = 24u;
                gd.index_format = gm::native::rt::kVkIndexTypeNone;
                geomDatas.push_back(gd);
                geomPrimCounts.push_back(item.aabbCount);
                firstId += item.aabbCount;
                vkGeomType = gm::native::rt::kVkGeomTypeAabbs;
                sidecarEntries.push_back({gi, item.payloadBytes, true});
                blasSidecarKinds.push_back(1u);
                curveItems.push_back(std::move(item));
                continue;
            }
            const bool isMotTri = (motTriCls && [g isKindOfClass:motTriCls]);
            const bool isMotBox = (motBoxCls && [g isKindOfClass:motBoxCls]);
            if (isMotTri || isMotBox) {
                RtMotionBuildItem item{};
                if (!parse_motion_geom_desc(pd, g, isMotTri, gi, _cmdBuf, item, verr)) {
                    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                        5, [NSString stringWithUTF8String:verr.c_str()])];
                    return;
                }
                gm::native::rt::Bvh8GeomData gd{};
                gd.geometry_id = gi | (g.opaque ? gm::native::rt::kVkGeomOpaqueFlag : 0u);
                gd.first_id = firstId;
                gd.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
                gd.stride = 24u;
                gd.index_format = gm::native::rt::kVkIndexTypeNone;
                geomDatas.push_back(gd);
                geomPrimCounts.push_back(item.aabbCount);
                firstId += item.aabbCount;
                vkGeomType = gm::native::rt::kVkGeomTypeAabbs;
                sidecarEntries.push_back({gi, item.payloadBytes, true});
                blasSidecarKinds.push_back(isMotTri ? 2u : 3u);
                motionItems.push_back(std::move(item));
                continue;
            }
            if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                auto *tg = static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(g);
                if (tg.vertexBuffer) [_cmdBuf gmRetainInFlight:tg.vertexBuffer];
                if (tg.indexBuffer) [_cmdBuf gmRetainInFlight:tg.indexBuffer];
                if (tg.transformationMatrixBuffer) [_cmdBuf gmRetainInFlight:tg.transformationMatrixBuffer];
            } else if ([g isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                auto *bg = static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(g);
                if (bg.boundingBoxBuffer) [_cmdBuf gmRetainInFlight:bg.boundingBoxBuffer];
                vkGeomType = gm::native::rt::kVkGeomTypeAabbs;
            }
            gm::native::rt::Bvh8GeomData gd;
            uint32_t primCount = 0u;
            if (!fill_geom_data(g, gi, firstId, primCount, gd, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.c_str()])];
                return;
            }
            geomDatas.push_back(gd);
            geomPrimCounts.push_back(primCount);
            firstId += primCount;
            sidecarEntries.push_back({gi, 0ull, false});
            blasSidecarKinds.push_back(0u);
        }
        if (!curveItems.empty() || !motionItems.empty()) {
            if (!gm::native::rt::plan_rt_multi_geom_sidecar_layout(
                    sidecarEntries, sidecarLayout, verr) ||
                !assign_sidecar_expand_offsets(
                    curveItems, motionItems, totalAuxAabbBytes, totalKfTableBytes, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.c_str()])];
                return;
            }
        }
    } else {
        Class indirectCls = NSClassFromString(@"MTLIndirectInstanceAccelerationStructureDescriptor");
        vkGeomType = gm::native::rt::kVkGeomTypeInstances;
        vkAsType = gm::native::rt::kVkAsTypeTopLevel;
        if (indirectCls && [descriptor isKindOfClass:indirectCls]) {
            isIndirectTlas = true;
            id rawInstBuf = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(instanceDescriptorBuffer));
            if (![rawInstBuf isKindOfClass:[GarnetNativeBuffer class]]) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"indirect TLAS instanceDescriptorBuffer must be a GarnetNativeBuffer")];
                return;
            }
            auto *instBuf = static_cast<GarnetNativeBuffer *>(rawInstBuf);
            [_cmdBuf gmRetainInFlight:instBuf];
            tlasInstBuf = instBuf;
            tlasInstBufOffset = static_cast<uint64_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(
                descriptor, @selector(instanceDescriptorBufferOffset)));
            indirectMaxCount = req.instances.instance_count;
            tlasInstCount = indirectMaxCount;
            tlasInstStride = req.instances.stride_bytes;
            id rawCntBuf = ((id (*)(id, SEL))objc_msgSend)(descriptor, @selector(instanceCountBuffer));
            if (rawCntBuf) {
                if (![rawCntBuf isKindOfClass:[GarnetNativeBuffer class]]) {
                    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                        5, @"indirect TLAS instanceCountBuffer must be a GarnetNativeBuffer")];
                    return;
                }
                auto *cntBuf = static_cast<GarnetNativeBuffer *>(rawCntBuf);
                const uint64_t cntOff = static_cast<uint64_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(
                    descriptor, @selector(instanceCountBufferOffset)));
                if (cntOff > cntBuf.length || cntBuf.length - cntOff < 4u) {
                    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                        5, @"indirect TLAS instanceCountBuffer too small")];
                    return;
                }
                [_cmdBuf gmRetainInFlight:cntBuf];
                indirectCountBuf = cntBuf;
                indirectCountBufOffset = cntOff;
            }
            if (!instBuf.contents) {
                [instBuf gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
                privateInstBufVA = [instBuf gmBaseGpuVA];
                if (privateInstBufVA == 0ull) {
                    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                        5, @"indirect TLAS Private instanceDescriptorBuffer has zero GPU VA")];
                    return;
                }
            }
        } else {
        auto *id_desc = static_cast<MTLInstanceAccelerationStructureDescriptor *>(descriptor);
        if (![id_desc.instanceDescriptorBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"TLAS instanceDescriptorBuffer must be a GarnetNativeBuffer")];
            return;
        }
        auto *instBuf = static_cast<GarnetNativeBuffer *>(id_desc.instanceDescriptorBuffer);
        [_cmdBuf gmRetainInFlight:instBuf];
        tlasInstBuf = instBuf;
        tlasInstBufOffset = static_cast<uint64_t>(id_desc.instanceDescriptorBufferOffset);
        tlasInstCount = static_cast<uint32_t>(id_desc.instanceCount);
        tlasInstStride = req.instances.stride_bytes;
        std::vector<uint64_t> blasVAs;
        blasVAs.reserve(id_desc.instancedAccelerationStructures.count);
        tlasChildBlas.reserve(id_desc.instancedAccelerationStructures.count);
        for (id childAS in id_desc.instancedAccelerationStructures) {
            if (![childAS isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"TLAS child is not a GarnetNativeAccelerationStructure")];
                return;
            }
            auto *cas = static_cast<GarnetNativeAccelerationStructure *>(childAS);
            [_cmdBuf gmRetainInFlight:cas];
            blasVAs.push_back([cas gmBaseGpuVA]);
            tlasChildBlas.push_back(cas);
        }
        if (has_as_cycle(dstAS, tlasChildBlas)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"acceleration structure cycle or self-reference is not permitted")];
            return;
        }
        {
            uint32_t encMaxChildDepth = 0u;
            for (GarnetNativeAccelerationStructure *cas : tlasChildBlas) {
                const uint32_t cd = [cas gmNestingDepth];
                if (cd > encMaxChildDepth) encMaxChildDepth = cd;
            }
            if (1u + encMaxChildDepth > 3u) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"acceleration structure nesting depth exceeds GFX12 MLAS limit (3)")];
                return;
            }
        }
        const bool hasUserId =
            (id_desc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeUserID);
        tlasHasUserId = hasUserId;
        if (id_desc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeMotion) {
            const bool isWs = gm::native::mtl::is_current_process_window_server();
            if (!gm::native::rt::native_rt_motion_ready(isWs, std::getenv("GARNET_RT_MOTION"), true)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"motion TLAS is disabled")];
                return;
            }
            if (![id_desc.motionTransformBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"motion TLAS motionTransformBuffer must be a GarnetNativeBuffer")];
                return;
            }
            auto *xbuf = static_cast<GarnetNativeBuffer *>(id_desc.motionTransformBuffer);
            const uint64_t xoff = static_cast<uint64_t>(id_desc.motionTransformBufferOffset);
            const NSUInteger xcnt = id_desc.motionTransformCount;
            uint32_t xtype = 0u;
            if ([id_desc respondsToSelector:@selector(motionTransformType)]) {
                xtype = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(
                    id_desc, @selector(motionTransformType)));
            }
            const uint64_t xstride = (xtype == 1u) ? 64ull : 48ull;
            if (xtype > 1u || xcnt == 0u || xcnt > UINT32_MAX ||
                xoff > xbuf.length || static_cast<uint64_t>(xcnt) * xstride > xbuf.length - xoff) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"invalid motion TLAS transform buffer or count")];
                return;
            }
            const uint64_t instSpan = static_cast<uint64_t>(tlasInstCount - 1u) * tlasInstStride + 44ull;
            if (tlasInstBufOffset > instBuf.length || instSpan > instBuf.length - tlasInstBufOffset) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"motion TLAS instanceDescriptorBuffer too small")];
                return;
            }
            [_cmdBuf gmRetainInFlight:xbuf];
            [instBuf gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
            [xbuf gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
            isMotionTlas = true;
            motXformBuf = xbuf;
            motXformBufOffset = xoff;
            motXformCount = static_cast<uint32_t>(xcnt);
            motXformType = xtype;
        } else if (!instBuf.contents) {
            [instBuf gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
            privateInstBufVA = [instBuf gmBaseGpuVA];
            if (privateInstBufVA == 0ull) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"TLAS Private instanceDescriptorBuffer has zero GPU VA")];
                return;
            }
            if (blasVAs.size() > UINT32_MAX ||
                !gm::native::rt::pack_rt_instance_transpose_ubo(
                    static_cast<uint64_t>(instBuf.length),
                    static_cast<uint64_t>(id_desc.instanceDescriptorBufferOffset),
                    static_cast<uint32_t>(id_desc.instanceCount),
                    req.instances.stride_bytes, hasUserId,
                    static_cast<uint32_t>(blasVAs.size()),
                    instTransposeUbo, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.empty() ? "invalid Private instance descriptor" : verr.c_str()])];
                return;
            }
            const uint64_t minStride = hasUserId ? 68ull : 64ull;
            const uint64_t instSpan =
                (instTransposeUbo.instance_count > 0u)
                    ? (static_cast<uint64_t>(instTransposeUbo.instance_count - 1u) *
                           static_cast<uint64_t>(instTransposeUbo.src_stride) +
                       minStride)
                    : 0ull;
            if (instTransposeUbo.src_byte_offset > 0xFFFFFFFFull ||
                instSpan > 0x100000000ull - instTransposeUbo.src_byte_offset) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"TLAS Private instanceDescriptorBuffer range exceeds 32-bit SSBO offset limit")];
                return;
            }
            privateInstBlasVAs = std::move(blasVAs);
            usePrivateInstTranspose = true;
        } else {
            const auto *srcPtr =
                static_cast<const uint8_t *>(instBuf.contents) + id_desc.instanceDescriptorBufferOffset;
            const size_t remLen = (id_desc.instanceDescriptorBufferOffset <= instBuf.length)
                                      ? static_cast<size_t>(instBuf.length - id_desc.instanceDescriptorBufferOffset)
                                      : 0u;
            if (!gm::native::rt::pack_metal_instances_to_vk(
                    srcPtr, remLen,
                    static_cast<uint32_t>(id_desc.instanceCount),
                    req.instances.stride_bytes, hasUserId, blasVAs, packedInstances, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.c_str()])];
                return;
            }
        }
        }
    }

    const bool isRefittable = (req.usage_flags & gm::native::NATIVE_RT_USAGE_ALLOW_REFIT) != 0u;
    const bool isTlas = (req.level == gm::native::NativeRtAsLevel::Tlas);
    const uint32_t leafCount = plan.total_leaf_count;
    [scratch gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
    const uint64_t scratchBaseVA = [scratch gmBaseGpuVA] + alignedScratchOff;
    const uint64_t dstVA = [dstAS gmBaseGpuVA];
    auto core = _core;

    [_cmdBuf gmMarkPendingBuildAS:dstAS];
    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        NSError *rtErr = nil;
        GarnetNativeRtBundleRuntime *rt =
            [GarnetNativeRtBundleRuntime sharedRuntimeForCore:core error:&rtErr];
        if (!rt) return rtErr;

        gm::native::NativeCompiledKernel kLeaf{}, kMorton{}, kLbvh{}, kGenIr{}, kHploc{},
            kEnc{}, kEncTri{}, kEncRetry{}, kHdr{}, kCurves{}, kMotion{}, kMotionTlas{};
        gm::native::NativeCompiledKernel kUbMorton{}, kUbLbvh{}, kUbGenIr{}, kUbEnc{};
        gm::native::NativeRtBvh8Pass mortonPass = gm::native::NativeRtBvh8Pass::MortonSort32;
        bool usesHploc = false;
        gm::native::rt::select_bvh8_sort_and_builder(isTlas, mortonPass, usesHploc);
        const bool isAabb = (!isTlas && vkGeomType == gm::native::rt::kVkGeomTypeAabbs);
        const auto encodePass =
            gm::native::rt::select_bvh8_encode_pass(isTlas, isAabb, isRefittable);
        const bool usesBatchCompact =
            gm::native::rt::bvh8_encode_uses_batch_compact(encodePass);
        const bool needUnitBoxInit = isMotionTlas && ![rt hasUnitBoxBlas];
        if (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::Leaf outKernel:kLeaf error:&rtErr] ||
            ![rt ensureKernelForPass:mortonPass outKernel:kMorton error:&rtErr] ||
            (usesHploc
                 ? ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::Hploc outKernel:kHploc error:&rtErr]
                 : (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::LbvhMain outKernel:kLbvh error:&rtErr] ||
                    ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::LbvhGenerateIr outKernel:kGenIr error:&rtErr])) ||
            ![rt ensureKernelForPass:encodePass outKernel:kEnc error:&rtErr] ||
            (usesBatchCompact &&
             (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::EncodeCompact outKernel:kEncTri error:&rtErr] ||
              ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::EncodeCompactRetry outKernel:kEncRetry error:&rtErr])) ||
            ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::HeaderInit outKernel:kHdr error:&rtErr] ||
            (!curveItems.empty() &&
             ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::CurvesExpand outKernel:kCurves error:&rtErr]) ||
            (!motionItems.empty() &&
             ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::MotionBlasExpand outKernel:kMotion error:&rtErr]) ||
            (isMotionTlas &&
             ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::MotionTlasExpand outKernel:kMotionTlas error:&rtErr]) ||
            (needUnitBoxInit &&
             (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::MortonSort32 outKernel:kUbMorton error:&rtErr] ||
              ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::LbvhMain outKernel:kUbLbvh error:&rtErr] ||
              ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::LbvhGenerateIr outKernel:kUbGenIr error:&rtErr] ||
              ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::EncodeGeneric outKernel:kUbEnc error:&rtErr]))) {
            return rtErr;
        }

        const uint64_t hdrBytes = gm::native::rt::compute_ir_header_buffer_bytes(leafCount);
        if (hdrBytes == 0ull) {
            return gm::native::mtl::make_native_objc_error(
                5, @"BVH8 IR header buffer size overflow");
        }
        const uint64_t instCountForAlloc =
            isMotionTlas ? static_cast<uint64_t>(tlasInstCount)
                         : (isIndirectTlas ? static_cast<uint64_t>(indirectMaxCount)
                                           : (usePrivateInstTranspose ? static_cast<uint64_t>(instTransposeUbo.instance_count)
                                                                      : static_cast<uint64_t>(packedInstances.size())));
        const uint64_t instBytes =
            isTlas ? std::max<uint64_t>(256ull, instCountForAlloc * 64ull) : 256ull;
        const uint64_t countsBytes = 4096ull;
        const uint64_t pcBytes = 4096ull;
        const uint64_t hdrBounceBytes = 256ull;
        const uint64_t hplocRangesBytes =
            usesHploc ? gm::native::rt::compute_hploc_ranges_bytes(plan.ir_internal_node_count) : 0ull;

        gm::native::NativeBuffer bHdr{}, bInst{}, bCounts{}, bPc{}, bBounce{}, bHplocRanges{};
        gm::native::NativeBuffer bSidecar{}, bAuxAabb{}, bKfAddrs{}, bBlasTbl{}, bInstUbo{};
        std::string aerr;
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        auto &runner = *core->runner;
        auto cleanup = [&]() {
            runner.free_buffer(bInstUbo);
            runner.free_buffer(bBlasTbl);
            runner.free_buffer(bKfAddrs);
            runner.free_buffer(bAuxAabb);
            runner.free_buffer(bSidecar);
            runner.free_buffer(bHdr);
            runner.free_buffer(bInst);
            runner.free_buffer(bCounts);
            runner.free_buffer(bPc);
            runner.free_buffer(bBounce);
            runner.free_buffer(bHplocRanges);
        };
        const bool instAllocOk = usePrivateInstTranspose
                                     ? runner.alloc_private_buffer_aligned(instBytes, 256ull, bInst, aerr)
                                     : runner.alloc_buffer(instBytes, true, bInst, aerr);
        /* Allocate bHdr, bCounts, and bBounce in host-coherent system memory (prefer_vram=false)
         * so Step 5/7 CPU readbacks of GPU-written counts and headers never hit stale WC VRAM. */
        if (!runner.alloc_buffer(hdrBytes, false, bHdr, aerr) ||
            !instAllocOk ||
            !runner.alloc_buffer(countsBytes, false, bCounts, aerr) ||
            !runner.alloc_buffer(pcBytes, true, bPc, aerr) ||
            !runner.alloc_buffer(hdrBounceBytes, false, bBounce, aerr) ||
            (usesHploc && !runner.alloc_buffer(hplocRangesBytes, true, bHplocRanges, aerr))) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(
                2, [NSString stringWithFormat:@"RT scratch/staging alloc failed: %s", aerr.c_str()]);
        }

        std::memset(bHdr.cpu, 0, static_cast<size_t>(hdrBytes));
        std::memset(bCounts.cpu, 0, static_cast<size_t>(countsBytes));
        std::memset(bPc.cpu, 0, static_cast<size_t>(pcBytes));
        std::memset(bBounce.cpu, 0, static_cast<size_t>(hdrBounceBytes));
        if (usesHploc) {
            gm::native::rt::init_hploc_ranges(
                static_cast<uint32_t *>(bHplocRanges.cpu),
                static_cast<uint32_t>(hplocRangesBytes / sizeof(uint32_t)));
        }

        uint32_t dstLeafRel = 0u;
        uint32_t dstInternalRel = 0u;
        if (!gm::native::rt::compute_ir_node_offsets(
                usesBatchCompact, plan.bvh_offset, plan.leaf_nodes_offset,
                plan.internal_nodes_offset, dstLeafRel, dstInternalRel)) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(
                5, @"invalid BVH8 leaf/internal node layout offsets");
        }

        gm::native::rt::Bvh8VkIrHeader irHdr;
        gm::native::rt::init_vk_ir_header(irHdr);
        irHdr.dst_node_offset = dstInternalRel;
        irHdr.dst_leaf_node_offset = dstLeafRel;
        std::memcpy(bHdr.cpu, &irHdr, sizeof(irHdr));

        std::vector<GarnetNativeAccelerationStructure *> execTlasChildren = tlasChildBlas;
        uint32_t execLeafCount = leafCount;
        if (isTlas) {
            if (isIndirectTlas) {
                uint32_t liveCount = indirectMaxCount;
                if (indirectCountBuf) {
                    if (indirectCountBuf.contents) {
                        std::memcpy(&liveCount,
                                    static_cast<const uint8_t *>(indirectCountBuf.contents) + indirectCountBufOffset,
                                    sizeof(uint32_t));
                    } else {
                        [indirectCountBuf gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
                        const auto cres = runner.run_sdma_copies(
                            {{[indirectCountBuf gmBaseGpuVA] + indirectCountBufOffset, bBounce.gpu_va, 4ull}});
                        if (!cres.ok) {
                            cleanup();
                            return gm::native::mtl::make_native_objc_error(4, @(cres.error.c_str()));
                        }
                        std::memcpy(&liveCount, bBounce.cpu, sizeof(uint32_t));
                    }
                    if (liveCount > indirectMaxCount) liveCount = indirectMaxCount;
                }
                if (liveCount == 0u) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(5, @"indirect TLAS instanceCount is 0");
                }
                const uint64_t span = static_cast<uint64_t>(liveCount - 1u) * tlasInstStride + 72ull;
                const uint8_t *indPtr = nullptr;
                size_t indLen = 0u;
                gm::native::NativeBuffer bIndBounce{};
                if (tlasInstBuf.contents) {
                    indPtr = static_cast<const uint8_t *>(tlasInstBuf.contents) + tlasInstBufOffset;
                    indLen = (tlasInstBufOffset <= tlasInstBuf.length)
                                 ? static_cast<size_t>(tlasInstBuf.length - tlasInstBufOffset)
                                 : 0u;
                } else {
                    if (!runner.alloc_buffer(std::max<uint64_t>(256ull, span), false, bIndBounce, aerr)) {
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
                    }
                    const auto ires = runner.run_sdma_copies(
                        {{privateInstBufVA + tlasInstBufOffset, bIndBounce.gpu_va, span}});
                    if (!ires.ok) {
                        runner.free_buffer(bIndBounce);
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(4, @(ires.error.c_str()));
                    }
                    indPtr = static_cast<const uint8_t *>(bIndBounce.cpu);
                    indLen = static_cast<size_t>(span);
                }
                if (!indPtr || span > indLen) {
                    if (bIndBounce.bo_opaque) runner.free_buffer(bIndBounce);
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        5, @"indirect TLAS instanceDescriptorBuffer too small");
                }
                std::vector<uint64_t> resolvedVAs(liveCount, 0ull);
                execTlasChildren.clear();
                execTlasChildren.reserve(liveCount);
                for (uint32_t ii = 0u; ii < liveCount; ++ii) {
                    uint64_t rid = 0ull;
                    std::memcpy(&rid, indPtr + static_cast<size_t>(ii) * tlasInstStride + 64u, sizeof(uint64_t));
                    id obj = gm_mtl4_structure_for_id(asDevice, rid);
                    if (!obj || ![obj isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
                        if (bIndBounce.bo_opaque) runner.free_buffer(bIndBounce);
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(
                            5, @"indirect TLAS instance accelerationStructureID not found");
                    }
                    auto *cas = static_cast<GarnetNativeAccelerationStructure *>(obj);
                    resolvedVAs[ii] = [cas gmBaseGpuVA];
                    execTlasChildren.push_back(cas);
                }
                if (has_as_cycle(dstAS, execTlasChildren)) {
                    if (bIndBounce.bo_opaque) runner.free_buffer(bIndBounce);
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        5, @"indirect TLAS cycle or self-reference is not permitted");
                }
                {
                    uint32_t indMaxChildDepth = 0u;
                    for (GarnetNativeAccelerationStructure *cas : execTlasChildren) {
                        const uint32_t cd = [cas gmNestingDepth];
                        if (cd > indMaxChildDepth) indMaxChildDepth = cd;
                    }
                    if (1u + indMaxChildDepth > 3u) {
                        if (bIndBounce.bo_opaque) runner.free_buffer(bIndBounce);
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(
                            5, @"acceleration structure nesting depth exceeds GFX12 MLAS limit (3)");
                    }
                }
                std::vector<gm::native::rt::Bvh8VkInstance> indPacked;
                std::string perr;
                const bool pok = gm::native::rt::pack_metal_indirect_instances_to_vk(
                    indPtr, indLen, liveCount, tlasInstStride, resolvedVAs, indPacked, perr);
                if (bIndBounce.bo_opaque) runner.free_buffer(bIndBounce);
                if (!pok) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(5, @(perr.c_str()));
                }
                std::memcpy(bInst.cpu, indPacked.data(),
                            indPacked.size() * sizeof(gm::native::rt::Bvh8VkInstance));
                execLeafCount = liveCount;
            } else if (isMotionTlas) {
                uint64_t unitBoxVA = 0ull;
                if (![rt ensureUnitBoxBlasVaLocked:unitBoxVA
                                             kLeaf:kLeaf
                                           kMorton:kUbMorton
                                             kLbvh:kUbLbvh
                                            kGenIr:kUbGenIr
                                              kEnc:kUbEnc
                                              kHdr:kHdr
                                             error:&rtErr]) {
                    cleanup();
                    return rtErr;
                }
                const uint64_t xStride = (motXformType == 1u) ? 64ull : 48ull;
                const uint64_t xBytes = static_cast<uint64_t>(motXformCount) * xStride;
                bool anyChildSc = false;
                for (GarnetNativeAccelerationStructure *cas : execTlasChildren) {
                    if ([cas gmSidecarGpuVA] != 0ull) { anyChildSc = true; break; }
                }
                auto alignUp64 = [](uint64_t v, uint64_t a) { return (v + a - 1ull) & ~(a - 1ull); };
                const uint64_t childScOff = anyChildSc ? 64ull : 0ull;
                const uint64_t instMetaOff = anyChildSc
                    ? alignUp64(64ull + static_cast<uint64_t>(execLeafCount) * sizeof(uint64_t), 64ull)
                    : 64ull;
                const uint64_t xformDataOff =
                    alignUp64(instMetaOff + static_cast<uint64_t>(execLeafCount) * sizeof(gm::native::rt::NativeRtMotionTlasInst), 64ull);
                const uint64_t rtmtBytes = std::max<uint64_t>(256ull, alignUp64(xformDataOff + xBytes, 256ull));
                struct MotionBlasEntry { uint64_t blas_bda; uint64_t local_aabb_bda; uint32_t geom_ift_base; uint32_t _pad; };
                const uint64_t entriesBytes =
                    alignUp64(static_cast<uint64_t>(execTlasChildren.size()) * sizeof(MotionBlasEntry), 64ull);
                const uint64_t aabbBytes =
                    static_cast<uint64_t>(execTlasChildren.size()) * 24ull;
                const uint64_t tblBytes = std::max<uint64_t>(256ull, entriesBytes + aabbBytes);
                if (!runner.alloc_buffer(rtmtBytes, false, bSidecar, aerr) || !bSidecar.cpu ||
                    !runner.alloc_buffer(tblBytes, false, bBlasTbl, aerr) || !bBlasTbl.cpu) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
                }
                std::memset(bSidecar.cpu, 0, static_cast<size_t>(rtmtBytes));
                std::memset(bBlasTbl.cpu, 0, static_cast<size_t>(tblBytes));
                auto *rtmtCpu = static_cast<uint8_t *>(bSidecar.cpu);
                gm::native::rt::NativeRtMotionTlasHeader rtmtHdr{};
                std::string herr;
                if (!gm::native::rt::pack_motion_tlas_header(
                        execLeafCount, motXformType, motXformCount, instMetaOff, xformDataOff, rtmtHdr, herr)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(5, @(herr.c_str()));
                }
                std::memcpy(rtmtCpu, &rtmtHdr, sizeof(rtmtHdr));
                std::memcpy(rtmtCpu + 32u, &childScOff, sizeof(uint64_t));
                auto floatToOrd = [](float f) -> uint32_t {
                    uint32_t u = 0u;
                    std::memcpy(&u, &f, sizeof(uint32_t));
                    return (u & 0x80000000u) ? ~u : (u ^ 0x80000000u);
                };
                auto *tblEntries = static_cast<MotionBlasEntry *>(bBlasTbl.cpu);
                auto *ordAabbBase = static_cast<uint8_t *>(bBlasTbl.cpu) + entriesBytes;
                std::vector<gm::native::NativeComputeRunner::NativeSdmaCopySpec> aabbCopies;
                aabbCopies.reserve(execTlasChildren.size());
                for (size_t bi = 0; bi < execTlasChildren.size(); ++bi) {
                    const uint64_t bva = [execTlasChildren[bi] gmBaseGpuVA];
                    aabbCopies.push_back({bva + 8ull, bBlasTbl.gpu_va + entriesBytes + bi * 24ull, 24ull});
                    tblEntries[bi] = {bva, bBlasTbl.gpu_va + entriesBytes + bi * 24ull, 0u, 0u};
                }
                if (!aabbCopies.empty()) {
                    const auto ares = runner.run_sdma_copies(aabbCopies);
                    if (!ares.ok) {
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(4, @(ares.error.c_str()));
                    }
                    std::atomic_thread_fence(std::memory_order_acquire);
                    for (size_t bi = 0; bi < execTlasChildren.size(); ++bi) {
                        float rawAabb[6] = {};
                        std::memcpy(rawAabb, ordAabbBase + bi * 24u, sizeof(rawAabb));
                        uint32_t ordAabb[6];
                        for (int k = 0; k < 6; ++k) ordAabb[k] = floatToOrd(rawAabb[k]);
                        std::memcpy(ordAabbBase + bi * 24u, ordAabb, sizeof(ordAabb));
                    }
                }
                if (anyChildSc) {
                    const uint8_t *instPtr = nullptr;
                    gm::native::NativeBuffer bInstBounce{};
                    const uint64_t instSpan = static_cast<uint64_t>(execLeafCount - 1u) * tlasInstStride + 44ull;
                    if (tlasInstBuf.contents) {
                        instPtr = static_cast<const uint8_t *>(tlasInstBuf.contents) + tlasInstBufOffset;
                    } else {
                        if (!runner.alloc_buffer(std::max<uint64_t>(256ull, instSpan), false, bInstBounce, aerr)) {
                            cleanup();
                            return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
                        }
                        const auto bres = runner.run_sdma_copies(
                            {{[tlasInstBuf gmBaseGpuVA] + tlasInstBufOffset, bInstBounce.gpu_va, instSpan}});
                        if (!bres.ok) {
                            runner.free_buffer(bInstBounce);
                            cleanup();
                            return gm::native::mtl::make_native_objc_error(4, @(bres.error.c_str()));
                        }
                        instPtr = static_cast<const uint8_t *>(bInstBounce.cpu);
                    }
                    auto *scTbl = reinterpret_cast<uint64_t *>(rtmtCpu + childScOff);
                    for (uint32_t ii = 0u; ii < execLeafCount; ++ii) {
                        uint32_t blasIdx = 0u;
                        std::memcpy(&blasIdx, instPtr + static_cast<size_t>(ii) * tlasInstStride + 12u, sizeof(uint32_t));
                        scTbl[ii] = (blasIdx < execTlasChildren.size()) ? [execTlasChildren[blasIdx] gmSidecarGpuVA] : 0ull;
                    }
                    if (bInstBounce.bo_opaque) runner.free_buffer(bInstBounce);
                }
                if (motXformBuf.contents) {
                    std::memcpy(rtmtCpu + xformDataOff,
                                static_cast<const uint8_t *>(motXformBuf.contents) + motXformBufOffset,
                                static_cast<size_t>(xBytes));
                } else {
                    const auto xres = runner.run_sdma_copies(
                        {{[motXformBuf gmBaseGpuVA] + motXformBufOffset, bSidecar.gpu_va + xformDataOff, xBytes}});
                    if (!xres.ok) {
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(4, @(xres.error.c_str()));
                    }
                }
                std::atomic_thread_fence(std::memory_order_release);
                gm::native::rt::NativeRtMotionTlasExpandPc mpc{};
                const uint32_t mflags = (motXformType == 1u ? 1u : 0u) << 1u;
                if (!gm::native::rt::pack_motion_tlas_expand_pc(
                        [tlasInstBuf gmBaseGpuVA] + tlasInstBufOffset,
                        bSidecar.gpu_va + xformDataOff,
                        bBlasTbl.gpu_va,
                        0ull,
                        bInst.gpu_va,
                        bSidecar.gpu_va + instMetaOff,
                        unitBoxVA,
                        0ull,
                        execLeafCount,
                        tlasInstStride,
                        static_cast<uint32_t>(execTlasChildren.size()),
                        motXformCount,
                        mflags,
                        mpc, herr)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(5, @(herr.c_str()));
                }
                std::memcpy(static_cast<uint8_t *>(bPc.cpu) + 2048u, &mpc, sizeof(mpc));
                if (!run_rt_unaligned(runner, kMotionTlas, bPc.gpu_va + 2048u, execLeafCount, herr)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(4, @(herr.c_str()));
                }
            } else if (usePrivateInstTranspose) {
                enum radeon_family gfxFamily = CHIP_GFX1200;
                if (runner.radeon_info()) {
                    gfxFamily = runner.radeon_info()->family;
                }
                std::string kerr;
                const auto *kTranspose = get_rt_instance_transpose_kernel(*core, gfxFamily, kerr);
                if (!kTranspose) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        3, [NSString stringWithFormat:@"RT instance transpose kernel failed: %s", kerr.c_str()]);
                }
                const uint64_t blasTblBytes = std::max<uint64_t>(
                    256ull, static_cast<uint64_t>(privateInstBlasVAs.size()) * sizeof(uint64_t));
                if (!runner.alloc_buffer(blasTblBytes, true, bBlasTbl, aerr) || !bBlasTbl.cpu ||
                    !runner.alloc_buffer(256ull, true, bInstUbo, aerr) || !bInstUbo.cpu) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        2, [NSString stringWithFormat:@"RT instance transpose staging alloc failed: %s", aerr.c_str()]);
                }
                std::memcpy(bBlasTbl.cpu, privateInstBlasVAs.data(),
                            privateInstBlasVAs.size() * sizeof(uint64_t));
                std::memset(bInstUbo.cpu, 0, 256u);
                std::memcpy(bInstUbo.cpu, &instTransposeUbo, sizeof(instTransposeUbo));

                gm::native::NativeDispatchSpec tds{};
                tds.kernel = kTranspose;
                tds.threads[0] = 64u;
                tds.threads[1] = 1u;
                tds.threads[2] = 1u;
                tds.groups[0] = (instTransposeUbo.instance_count + 63u) / 64u;
                tds.groups[1] = 1u;
                tds.groups[2] = 1u;
                tds.ordered = true;
                tds.buffer_vas = {privateInstBufVA, bInst.gpu_va, bBlasTbl.gpu_va, bInstUbo.gpu_va};
                tds.buffer_access_flags = {
                    GM_NATIVE_HAZARD_ACCESS_READ,
                    GM_NATIVE_HAZARD_ACCESS_WRITE,
                    GM_NATIVE_HAZARD_ACCESS_READ,
                    GM_NATIVE_HAZARD_ACCESS_READ,
                };
                const auto tres = runner.run_dispatches({tds});
                if (!tres.ok) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"RT instance transpose dispatch failed: %s",
                                                      tres.error.c_str()]);
                }
            } else {
                std::memcpy(bInst.cpu, packedInstances.data(),
                            packedInstances.size() * sizeof(gm::native::rt::Bvh8VkInstance));
            }
            if (!isIndirectTlas) {
                if (has_as_cycle(dstAS, execTlasChildren)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        5, @"acceleration structure cycle or self-reference is not permitted");
                }
                uint32_t execMaxChildDepth = 0u;
                for (GarnetNativeAccelerationStructure *cas : execTlasChildren) {
                    const uint32_t cd = [cas gmNestingDepth];
                    if (cd > execMaxChildDepth) execMaxChildDepth = cd;
                }
                if (1u + execMaxChildDepth > 3u) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        5, @"acceleration structure nesting depth exceeds GFX12 MLAS limit (3)");
                }
            }
        }

        const uint64_t irVA = scratchBaseVA + plan.scratch_ir_offset;
        const uint64_t ids0VA = scratchBaseVA + plan.scratch_sort_buf0_offset;
        const uint64_t ids1VA = scratchBaseVA + plan.scratch_sort_buf1_offset;
        const uint64_t nodeInfoVA = scratchBaseVA + plan.scratch_sort_internal_offset;
        const uint32_t internalBase = static_cast<uint32_t>(plan.scratch_ir_internal_offset - plan.scratch_ir_offset);
        const uint32_t bvhOffset = static_cast<uint32_t>(plan.bvh_offset);
        const uint32_t leafOffsOff = static_cast<uint32_t>(plan.leaf_node_offsets_offset);
        auto *pcBytesPtr = static_cast<uint8_t *>(bPc.cpu);

        /* 0. Optional Curve / Motion BLAS expansion before Leaf pass (single or 'RTDT' multi-geom). */
        std::vector<gm::native::rt::Bvh8GeomData> localGeomDatas = geomDatas;
        if (!curveItems.empty() || !motionItems.empty()) {
            const uint64_t aabbBytes = std::max<uint64_t>(256ull, totalAuxAabbBytes);
            const uint64_t sidecarBytes = std::max<uint64_t>(256ull, sidecarLayout.total_bytes);
            const uint64_t kfTblBytes =
                motionItems.empty() ? 0ull : std::max<uint64_t>(256ull, totalKfTableBytes);
            if (!runner.alloc_private_buffer_aligned(aabbBytes, 256ull, bAuxAabb, aerr) ||
                !runner.alloc_buffer(sidecarBytes, false, bSidecar, aerr) ||
                !bSidecar.cpu ||
                (kfTblBytes > 0ull && (!runner.alloc_buffer(kfTblBytes, false, bKfAddrs, aerr) || !bKfAddrs.cpu))) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"RT curve/motion sidecar alloc failed: %s", aerr.c_str()]);
            }
            if (!expand_sidecar_items_on_gpu(
                    kCurves, kMotion, runner, curveItems, motionItems, sidecarLayout,
                    bAuxAabb, bSidecar, bKfAddrs, bPc, localGeomDatas, &rtErr)) {
                cleanup();
                return rtErr;
            }
        }

        /* 1. Leaf pass (per geometry for BLAS; single pass for TLAS). */
        std::string derr;
        if (isTlas) {
            gm::native::rt::Bvh8LeafArgs la{};
            la.bvh = irVA;
            la.header = bHdr.gpu_va;
            la.ids = ids0VA;
            la.geom_data.data = bInst.gpu_va;
            la.geom_data.geometry_type = gm::native::rt::kVkGeomTypeInstances;
            la.geom_data.stride = 64u;
            la.geom_data.index_format = gm::native::rt::kVkIndexTypeNone;
            std::memcpy(pcBytesPtr + 0u, &la, sizeof(la));
            if (!run_rt_unaligned(runner, kLeaf, bPc.gpu_va + 0u, execLeafCount, derr)) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
            }
        } else {
            for (size_t gi = 0u; gi < localGeomDatas.size(); ++gi) {
                gm::native::rt::Bvh8LeafArgs la{};
                la.bvh = irVA;
                la.header = bHdr.gpu_va;
                la.ids = ids0VA;
                la.geom_data = localGeomDatas[gi];
                std::memcpy(pcBytesPtr + 0u, &la, sizeof(la));
                if (!run_rt_unaligned(runner, kLeaf, bPc.gpu_va + 0u, geomPrimCounts[gi], derr)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
                }
            }
        }

        /* 2. MortonSort32 (BLAS) / MortonSort64 (TLAS). */
        const uint32_t sortGroups = std::max<uint32_t>(1u, plan.morton_sort_dispatch_groups);
        gm::native::rt::Bvh8MortonSortArgs ma{};
        ma.bvh = irVA;
        ma.header = bHdr.gpu_va;
        ma.ids_even = ids0VA;
        ma.ids_odd = ids1VA;
        ma.counts = bCounts.gpu_va;
        ma.leaf_count = execLeafCount;
        std::memcpy(pcBytesPtr + 256u, &ma, sizeof(ma));
        if (!run_rt_step(runner, kMorton, bPc.gpu_va + 256u,
                         gm::native::kNativeRtMortonWorkgroupSize, sortGroups, derr)) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
        }

        const uint64_t sortedIdsVA = (plan.morton_sort_passes & 1u) ? ids1VA : ids0VA;

        /* 3. HPLOC (TLAS, 64-bit keys) or LBVH + IR box gen (BLAS, 32-bit keys). */
        if (usesHploc) {
            gm::native::rt::Bvh8HplocArgs ha{bHdr.gpu_va, irVA, sortedIdsVA,
                                             bHplocRanges.gpu_va, internalBase, 0u};
            std::memcpy(pcBytesPtr + 512u, &ha, sizeof(ha));
            if (!run_rt_step(runner, kHploc, bPc.gpu_va + 512u,
                             64u, std::max<uint32_t>(1u, (execLeafCount + 63u) / 64u), derr)) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
            }
        } else {
            gm::native::rt::Bvh8LbvhMainArgs lma{irVA, sortedIdsVA, nodeInfoVA, bHdr.gpu_va, internalBase, 0u};
            std::memcpy(pcBytesPtr + 512u, &lma, sizeof(lma));
            if (!run_rt_step(runner, kLbvh, bPc.gpu_va + 512u,
                             64u, std::max<uint32_t>(1u, (execLeafCount + 63u) / 64u), derr)) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
            }
            gm::native::rt::Bvh8LbvhGenIrArgs lga{irVA, nodeInfoVA, bHdr.gpu_va, internalBase, 0u};
            std::memcpy(pcBytesPtr + 768u, &lga, sizeof(lga));
            if (!run_rt_step(runner, kGenIr, bPc.gpu_va + 768u,
                             64u, std::max<uint32_t>(1u, (execLeafCount + 63u) / 64u), derr)) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
            }
        }

        /* 4. Encode GFX12 BVH8 box nodes + triangle compression tasks. */
        gm::native::rt::Bvh8EncodeGfx12Args ea{irVA, dstVA, bHdr.gpu_va, bvhOffset, leafOffsOff, execLeafCount, vkGeomType};
        std::memcpy(pcBytesPtr + 1024u, &ea, sizeof(ea));
        if (!run_rt_step(runner, kEnc, bPc.gpu_va + 1024u,
                         64u, gm::native::rt::compute_encode_dispatch_groups(plan.ir_internal_node_count), derr,
                         /*ordered=*/true)) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
        }

        /* 5. Triangle batch compression + optional retry pass (static triangle BLAS only). */
        if (usesBatchCompact) {
            std::atomic_thread_fence(std::memory_order_acquire);
            std::memcpy(&irHdr, bHdr.cpu, sizeof(irHdr));
            const uint32_t triInvocs = irHdr.driver_internal[0];
            if (triInvocs > 0u) {
                gm::native::rt::Bvh8EncodeTrianglesGfx12Args eta{
                    irVA, dstVA, bHdr.gpu_va, bvhOffset, leafOffsOff,
                    leafCount * gm::native::kNativeRtBvh8TriEncodeTaskBytes, 0u};
                std::memcpy(pcBytesPtr + 1280u, &eta, sizeof(eta));
                if (!run_rt_unaligned(runner, kEncTri, bPc.gpu_va + 1280u, triInvocs, derr)) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                std::memcpy(&irHdr, bHdr.cpu, sizeof(irHdr));
                const uint32_t retryInvocs = irHdr.driver_internal[3];
                if (retryInvocs > 0u) {
                    if (!run_rt_unaligned(runner, kEncRetry, bPc.gpu_va + 1280u, retryInvocs, derr)) {
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
                    }
                }
            }
        }

        /* 6. HeaderInit (exact 1-thread dispatch). */
        const uint32_t buildFlags = isRefittable ? gm::native::rt::kVkBuildFlagAllowUpdate : 0u;
        gm::native::rt::Bvh8HeaderInitData hi{
            bHdr.gpu_va, dstVA, bvhOffset, dstInternalRel,
            execLeafCount, vkAsType, vkGeomType, geomCount, leafOffsOff, buildFlags};
        std::memcpy(pcBytesPtr + 1536u, &hi, sizeof(hi));
        const uint64_t hdrArrVA = bPc.gpu_va + 1536u;
        std::memcpy(pcBytesPtr + 1792u, &hdrArrVA, sizeof(hdrArrVA));
        if (!run_rt_step(runner, kHdr, bPc.gpu_va + 1792u, 1u, 1u, derr)) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
        }

        /* 7. Read back GPU-written header metadata into bBounce via SDMA copy. */
        const auto sres = runner.run_sdma_copies(
            {{dstVA, bBounce.gpu_va, sizeof(gm::native::NativeRtBvh8AccelHeader)}});
        if (!sres.ok) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"RT header readback failed: %s", sres.error.c_str()]);
        }
        gm::native::NativeRtBvh8AccelHeader asHdr = {};
        std::memcpy(&asHdr, bBounce.cpu, sizeof(asHdr));
        const uint64_t compSz = asHdr.compacted_size ? asHdr.compacted_size : plan.result_bytes;
        [dstAS gmSetBuilt:YES
               refittable:isRefittable ? YES : NO
                compacted:NO
                    level:req.level
            leafNodeCount:execLeafCount
              resultBytes:plan.result_bytes
            compactedSize:std::min<uint64_t>(compSz, plan.result_bytes)
              copyGroupsX:asHdr.copy_dispatch_size[0]
            updateThreads:asHdr.update_dispatch_size[0]];
        uint32_t nestingDepth = 0u;
        NSMutableArray<GarnetNativeAccelerationStructure *> *retainedScChildren = nil;
        NSHashTable<GarnetNativeAccelerationStructure *> *childWeakSet = nil;
        if (isTlas) {
            uint32_t maxChildDepth = 0u;
            childWeakSet = [NSHashTable weakObjectsHashTable];
            for (GarnetNativeAccelerationStructure *cas : execTlasChildren) {
                const uint32_t cd = [cas gmNestingDepth];
                if (cd > maxChildDepth) maxChildDepth = cd;
                [childWeakSet addObject:cas];
            }
            nestingDepth = 1u + maxChildDepth;
            if (nestingDepth > 3u) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(
                    5, @"acceleration structure nesting depth exceeds GFX12 MLAS limit (3)");
            }
        }
        [dstAS gmSetNestingDepth:nestingDepth];
        [dstAS gmSetChildStructures:childWeakSet];
        /* For TLAS builds referencing any curve/motion BLAS, populate the 'RTTS' per-instance
         * sidecar indirection table (skipped for motion TLAS which already built 'RTMT'). */
        if (isTlas && !execTlasChildren.empty() && execLeafCount > 0u) {
            std::vector<uint64_t> blasSidecarVAs;
            blasSidecarVAs.reserve(execTlasChildren.size());
            bool anyChildSidecar = false;
            for (GarnetNativeAccelerationStructure *cas : execTlasChildren) {
                const uint64_t scva = [cas gmSidecarGpuVA];
                if (scva != 0ull) {
                    anyChildSidecar = true;
                    if (!retainedScChildren) retainedScChildren = [NSMutableArray array];
                    [retainedScChildren addObject:cas];
                }
                blasSidecarVAs.push_back(scva);
            }
            if (anyChildSidecar && !isMotionTlas) {
                std::vector<uint8_t> rttsTable;
                bool anyUsedSidecar = false;
                bool rttsOk = false;
                if (isIndirectTlas) {
                    const size_t totalBytes =
                        sizeof(gm::native::rt::NativeRtTlasSidecarTableHeader) +
                        static_cast<size_t>(execLeafCount) * sizeof(uint64_t);
                    rttsTable.assign(totalBytes, 0u);
                    gm::native::rt::NativeRtTlasSidecarTableHeader hdr{
                        gm::native::rt::kRtTlasSidecarTableMagic, execLeafCount, 0ull};
                    std::memcpy(rttsTable.data(), &hdr, sizeof(hdr));
                    std::memcpy(rttsTable.data() + sizeof(hdr), blasSidecarVAs.data(),
                                static_cast<size_t>(execLeafCount) * sizeof(uint64_t));
                    anyUsedSidecar = true;
                    rttsOk = true;
                } else {
                    const uint8_t *instSrcPtr = nullptr;
                    size_t instSrcLen = 0u;
                    gm::native::NativeBuffer bInstBounce{};
                    if (tlasInstBuf.contents) {
                        instSrcPtr = static_cast<const uint8_t *>(tlasInstBuf.contents) + tlasInstBufOffset;
                        instSrcLen = (tlasInstBufOffset <= tlasInstBuf.length)
                                         ? static_cast<size_t>(tlasInstBuf.length - tlasInstBufOffset)
                                         : 0u;
                    } else {
                        const uint64_t minStride = tlasHasUserId ? 68ull : 64ull;
                        const uint64_t span = static_cast<uint64_t>(tlasInstCount - 1u) *
                                                  static_cast<uint64_t>(tlasInstStride) + minStride;
                        if (!runner.alloc_buffer(std::max<uint64_t>(256ull, span), false, bInstBounce, aerr)) {
                            cleanup();
                            return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
                        }
                        const auto bres = runner.run_sdma_copies(
                            {{privateInstBufVA + tlasInstBufOffset, bInstBounce.gpu_va, span}});
                        if (!bres.ok) {
                            runner.free_buffer(bInstBounce);
                            cleanup();
                            return gm::native::mtl::make_native_objc_error(4, @(bres.error.c_str()));
                        }
                        instSrcPtr = static_cast<const uint8_t *>(bInstBounce.cpu);
                        instSrcLen = static_cast<size_t>(span);
                    }
                    rttsOk = gm::native::rt::build_tlas_sidecar_table(
                        instSrcPtr, instSrcLen, tlasInstCount, tlasInstStride,
                        tlasHasUserId, blasSidecarVAs, rttsTable, anyUsedSidecar);
                    if (bInstBounce.bo_opaque) runner.free_buffer(bInstBounce);
                }
                if (!rttsOk) {
                    cleanup();
                    return gm::native::mtl::make_native_objc_error(
                        5, @"TLAS RTTS sidecar table build failed");
                }
                if (anyUsedSidecar && !rttsTable.empty()) {
                    if (!runner.alloc_buffer(std::max<uint64_t>(256ull, rttsTable.size()),
                                             false, bSidecar, aerr)) {
                        cleanup();
                        return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
                    }
                    std::memset(bSidecar.cpu, 0, static_cast<size_t>(bSidecar.size));
                    std::memcpy(bSidecar.cpu, rttsTable.data(), rttsTable.size());
                    std::atomic_thread_fence(std::memory_order_release);
                }
            }
        }
        [dstAS gmSetRetainedSidecarChildren:(bSidecar.bo_opaque ? retainedScChildren : nil)];
        /* Always swap bSidecar (including empty {}) so rebuilding without curve/motion
         * clears any stale sidecar BO from a prior build on dstAS; defer free until CB completes. */
        {
            gm::native::NativeBuffer oldSidecar = [dstAS gmSwapSidecarBoLocked:bSidecar];
            bSidecar = {};
            if (oldSidecar.bo_opaque) {
                [_cmdBuf gmRetainInFlight:[[GarnetNativeDeferredSidecarBo alloc] initWithCore:core bo:oldSidecar]];
            }
        }
        if (!isTlas) {
            RtBlasRefitMeta blasMeta;
            blasMeta.geom_signatures = blasGeomSigs;
            blasMeta.sidecar_kinds = blasSidecarKinds;
            blasMeta.sidecar_layout = sidecarLayout;
            set_rt_blas_meta(dstAS, blasMeta);
        } else {
            clear_rt_blas_meta(dstAS);
        }
        cleanup();
        return nil;
    }];
}

- (void)refitAccelerationStructure:(id)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destinationAccelerationStructure
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    [self refitAccelerationStructure:sourceAccelerationStructure
                          descriptor:descriptor
                         destination:destinationAccelerationStructure
                       scratchBuffer:scratchBuffer
                 scratchBufferOffset:scratchBufferOffset
                             options:0];
}

- (void)refitAccelerationStructure:(id)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(nullable id)destinationAccelerationStructure
                     scratchBuffer:(id)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset
                           options:(NSUInteger)options {
    (void)options;
    if (_ended) return;
    if (![sourceAccelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
        ![scratchBuffer isKindOfClass:[GarnetNativeBuffer class]] || !descriptor) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"refitAccelerationStructure: invalid operands")];
        return;
    }
    auto *srcAS = static_cast<GarnetNativeAccelerationStructure *>(sourceAccelerationStructure);
    auto *dstAS = destinationAccelerationStructure
                      ? static_cast<GarnetNativeAccelerationStructure *>(destinationAccelerationStructure)
                      : srcAS;
    if (![dstAS isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"refitAccelerationStructure: invalid destination AS")];
        return;
    }
    auto *scratch = static_cast<GarnetNativeBuffer *>(scratchBuffer);
    [_cmdBuf gmRetainInFlight:srcAS];
    [_cmdBuf gmRetainInFlight:dstAS];
    [_cmdBuf gmRetainInFlight:scratch];

    gm::native::NativeRtBvh8BuildRequest req;
    std::string verr;
    if (!build_bvh8_request_from_descriptor(descriptor, req, verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }
    gm::native::NativeRtBvh8MemoryPlan plan;
    if (gm::native::native_rt_bvh8_plan_memory(req, plan) != gm::native::NativeRtBvh8Status::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"refitAccelerationStructure: memory plan failed")];
        return;
    }
    const bool isTlas = (req.level == gm::native::NativeRtAsLevel::Tlas);
    const uint64_t requiredRefitScratch = gm::native::rt::effective_refit_scratch_bytes(
        isTlas, plan.update_scratch_bytes, plan.build_scratch_bytes);
    const bool srcPending = ![srcAS gmBuilt] && [_cmdBuf gmHasPendingBuildAS:srcAS];
    uint64_t alignedScratchOff = 0ull;
    if (!gm::native::rt::validate_as_refit(
            [srcAS gmBuilt] || srcPending,
            srcPending ? true : [srcAS gmRefittable],
            srcPending ? false : [srcAS gmCompacted], (srcAS == dstAS),
            static_cast<uint64_t>(dstAS.size), plan.result_bytes,
            static_cast<uint64_t>(scratch.length), static_cast<uint64_t>(scratchBufferOffset),
            requiredRefitScratch, alignedScratchOff, verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }

    if (isTlas) {
        /* update_gfx12.comp does not support VK_GEOMETRY_TYPE_INSTANCES_KHR; rebuild TLAS
         * into dstAS using the exact EncodeOffsets path so 256B instance leaves stay valid. */
        [self buildAccelerationStructure:dstAS
                              descriptor:descriptor
                           scratchBuffer:scratch
                     scratchBufferOffset:scratchBufferOffset];
        return;
    }

    auto *pd = static_cast<MTLPrimitiveAccelerationStructureDescriptor *>(descriptor);
    std::vector<gm::native::rt::NativeRtBlasGeomSignature> reqGeomSigs;
    reqGeomSigs.reserve(req.geometries.size());
    for (const auto &gdesc : req.geometries) {
        reqGeomSigs.push_back({static_cast<uint32_t>(gdesc.kind), gdesc.primitive_count});
    }
    RtBlasRefitMeta srcMeta;
    std::vector<uint32_t> primOffsets;
    if (!srcPending) {
        if (!get_rt_blas_meta(srcAS, srcMeta)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"refitAccelerationStructure: missing source BLAS geometry metadata")];
            return;
        }
        if (!gm::native::rt::validate_multi_geom_blas_refit(
                srcMeta.geom_signatures, reqGeomSigs, primOffsets, verr)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()])];
            return;
        }
    } else {
        primOffsets.resize(reqGeomSigs.size(), 0u);
        uint32_t running = 0u;
        for (size_t gi = 0u; gi < reqGeomSigs.size(); ++gi) {
            primOffsets[gi] = running;
            running += reqGeomSigs[gi].primitive_count;
        }
    }

    Class curveCls = NSClassFromString(@"MTLAccelerationStructureCurveGeometryDescriptor");
    Class motTriCls = NSClassFromString(@"MTLAccelerationStructureMotionTriangleGeometryDescriptor");
    Class motBoxCls = NSClassFromString(@"MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor");
    const uint32_t geomCount = static_cast<uint32_t>(pd.geometryDescriptors.count);
    std::vector<gm::native::rt::Bvh8GeomData> geomDatas;
    geomDatas.reserve(geomCount);
    std::vector<RtCurveBuildItem> curveItems;
    std::vector<RtMotionBuildItem> motionItems;
    for (uint32_t gi = 0u; gi < geomCount; ++gi) {
        MTLAccelerationStructureGeometryDescriptor *g = pd.geometryDescriptors[gi];
        const uint8_t expectedSidecarKind =
            (gi < srcMeta.sidecar_kinds.size()) ? srcMeta.sidecar_kinds[gi] : 0u;
        if (curveCls && [g isKindOfClass:curveCls]) {
            if (expectedSidecarKind != 1u) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"refitAccelerationStructure: geometry descriptor kind mismatch (expected curve)")];
                return;
            }
            RtCurveBuildItem item{};
            if (!parse_curve_geom_desc(g, gi, _cmdBuf, item, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.c_str()])];
                return;
            }
            if (gi >= srcMeta.sidecar_layout.slots.size() ||
                !srcMeta.sidecar_layout.slots[gi].active ||
                item.payloadBytes > srcMeta.sidecar_layout.slots[gi].payload_bytes) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"refitAccelerationStructure: curve sidecar slot missing or undersized")];
                return;
            }
            gm::native::rt::Bvh8GeomData gd{};
            gd.geometry_id = gi | (g.opaque ? gm::native::rt::kVkGeomOpaqueFlag : 0u);
            gd.first_id = primOffsets[gi];
            gd.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
            gd.stride = 24u;
            gd.index_format = gm::native::rt::kVkIndexTypeNone;
            geomDatas.push_back(gd);
            curveItems.push_back(std::move(item));
            continue;
        }
        const bool isMotTri = (motTriCls && [g isKindOfClass:motTriCls]);
        const bool isMotBox = (motBoxCls && [g isKindOfClass:motBoxCls]);
        if (isMotTri || isMotBox) {
            const uint8_t reqKind = isMotTri ? 2u : 3u;
            if (expectedSidecarKind != reqKind) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"refitAccelerationStructure: geometry descriptor kind mismatch (expected motion)")];
                return;
            }
            RtMotionBuildItem item{};
            if (!parse_motion_geom_desc(pd, g, isMotTri, gi, _cmdBuf, item, verr)) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, [NSString stringWithUTF8String:verr.c_str()])];
                return;
            }
            if (gi >= srcMeta.sidecar_layout.slots.size() ||
                !srcMeta.sidecar_layout.slots[gi].active ||
                item.payloadBytes > srcMeta.sidecar_layout.slots[gi].payload_bytes) {
                [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                    5, @"refitAccelerationStructure: motion sidecar slot missing or undersized")];
                return;
            }
            gm::native::rt::Bvh8GeomData gd{};
            gd.geometry_id = gi | (g.opaque ? gm::native::rt::kVkGeomOpaqueFlag : 0u);
            gd.first_id = primOffsets[gi];
            gd.geometry_type = gm::native::rt::kVkGeomTypeAabbs;
            gd.stride = 24u;
            gd.index_format = gm::native::rt::kVkIndexTypeNone;
            geomDatas.push_back(gd);
            motionItems.push_back(std::move(item));
            continue;
        }
        if (expectedSidecarKind != 0u) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"refitAccelerationStructure: geometry descriptor kind mismatch (expected sidecar geometry)")];
            return;
        }
        if ([g isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
            auto *tg = static_cast<MTLAccelerationStructureTriangleGeometryDescriptor *>(g);
            if (tg.vertexBuffer) [_cmdBuf gmRetainInFlight:tg.vertexBuffer];
            if (tg.indexBuffer) [_cmdBuf gmRetainInFlight:tg.indexBuffer];
            if (tg.transformationMatrixBuffer) [_cmdBuf gmRetainInFlight:tg.transformationMatrixBuffer];
        } else if ([g isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
            auto *bg = static_cast<MTLAccelerationStructureBoundingBoxGeometryDescriptor *>(g);
            if (bg.boundingBoxBuffer) [_cmdBuf gmRetainInFlight:bg.boundingBoxBuffer];
        }
        gm::native::rt::Bvh8GeomData gd{};
        uint32_t pc = 0u;
        if (!fill_geom_data(g, gi, primOffsets[gi], pc, gd, verr)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()])];
            return;
        }
        if (pc != reqGeomSigs[gi].primitive_count) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"refitAccelerationStructure: geometry primitive count mismatch")];
            return;
        }
        geomDatas.push_back(gd);
    }

    uint64_t totalAuxAabbBytes = 0ull;
    uint64_t totalKfTableBytes = 0ull;
    const bool hasSidecarExpand = (!curveItems.empty() || !motionItems.empty());
    if (hasSidecarExpand) {
        if (!srcPending &&
            ([srcAS gmSidecarGpuVA] == 0ull ||
             [srcAS gmSidecarSize] < srcMeta.sidecar_layout.total_bytes)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"refitAccelerationStructure: source AS missing curve/motion sidecar buffer")];
            return;
        }
        if (!assign_sidecar_expand_offsets(
                curveItems, motionItems, totalAuxAabbBytes, totalKfTableBytes, verr)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()])];
            return;
        }
    }
    const uint64_t geomDataBytes =
        static_cast<uint64_t>(geomDatas.size()) * sizeof(gm::native::rt::Bvh8GeomData);
    if (plan.update_bounds_offset < plan.update_geom_data_offset ||
        geomDataBytes > plan.update_bounds_offset - plan.update_geom_data_offset) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"refitAccelerationStructure: geomDatas table exceeds planned scratch slice")];
        return;
    }

    const uint64_t srcVA = [srcAS gmBaseGpuVA];
    const uint64_t dstVA = [dstAS gmBaseGpuVA];
    const bool needsCopy = gm::native::rt::refit_needs_src_to_dst_copy(false, (srcAS == dstAS));
    [scratch gmPinManagedBda:gm::native::BdaPinSite::RtAccelAndSidecar];
    const uint64_t scratchBaseVA = [scratch gmBaseGpuVA] + alignedScratchOff;
    auto core = _core;

    if (dstAS != srcAS) [_cmdBuf gmMarkPendingBuildAS:dstAS];
    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        RtBlasRefitMeta execSrcMeta = srcMeta;
        if (srcPending) {
            uint64_t dummyOff = 0ull;
            std::string execErr;
            if (!gm::native::rt::validate_as_refit(
                    [srcAS gmBuilt], [srcAS gmRefittable], [srcAS gmCompacted], (srcAS == dstAS),
                    static_cast<uint64_t>(dstAS.size), plan.result_bytes,
                    static_cast<uint64_t>(scratch.length), static_cast<uint64_t>(scratchBufferOffset),
                    requiredRefitScratch, dummyOff, execErr)) {
                return gm::native::mtl::make_native_objc_error(5, @(execErr.c_str()));
            }
            std::vector<uint32_t> execPrimOffsets;
            if (!get_rt_blas_meta(srcAS, execSrcMeta) ||
                !gm::native::rt::validate_multi_geom_blas_refit(
                    execSrcMeta.geom_signatures, reqGeomSigs, execPrimOffsets, execErr)) {
                return gm::native::mtl::make_native_objc_error(
                    5, @(execErr.empty() ? "refitAccelerationStructure: missing source BLAS geometry metadata"
                                         : execErr.c_str()));
            }
            if (hasSidecarExpand &&
                ([srcAS gmSidecarGpuVA] == 0ull ||
                 [srcAS gmSidecarSize] < execSrcMeta.sidecar_layout.total_bytes)) {
                return gm::native::mtl::make_native_objc_error(
                    5, @"refitAccelerationStructure: source AS missing curve/motion sidecar buffer");
            }
        }
        const uint64_t copyBytes = [srcAS gmResultBytes];
        const uint32_t leafCount = [srcAS gmLeafNodeCount];
        const uint32_t updateThreads = [srcAS gmUpdateDispatchSizeX];
        NSError *rtErr = nil;
        GarnetNativeRtBundleRuntime *rt =
            [GarnetNativeRtBundleRuntime sharedRuntimeForCore:core error:&rtErr];
        if (!rt) return rtErr;
        gm::native::NativeCompiledKernel kUpdate{}, kCurves{}, kMotion{};
        if (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::Update outKernel:kUpdate error:&rtErr] ||
            (!curveItems.empty() &&
             ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::CurvesExpand outKernel:kCurves error:&rtErr]) ||
            (!motionItems.empty() &&
             ![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::MotionBlasExpand outKernel:kMotion error:&rtErr])) {
            return rtErr;
        }
        gm::native::NativeBuffer bPc{}, bReady{}, bGeomData{}, bAuxAabb{}, bSidecar{}, bKfAddrs{};
        std::string aerr;
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        auto &runner = *core->runner;
        auto cleanup = [&]() {
            runner.free_buffer(bKfAddrs);
            runner.free_buffer(bSidecar);
            runner.free_buffer(bAuxAabb);
            runner.free_buffer(bGeomData);
            runner.free_buffer(bPc);
            runner.free_buffer(bReady);
        };
        if (needsCopy) {
            /* bvh8_update is baked with UPDATE_IN_PLACE: copy full header+topology+leaves
             * from srcAS to dstAS first, then run in-place update on dstAS. */
            const auto sres = runner.run_sdma_copies({{srcVA, dstVA, copyBytes}});
            if (!sres.ok) {
                return gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"out-of-place refit seed copy failed: %s",
                                                  sres.error.c_str()]);
            }
        }
        if (!runner.alloc_buffer(4096ull, true, bPc, aerr) ||
            !runner.alloc_buffer(std::max<uint64_t>(256ull, static_cast<uint64_t>(leafCount) * 4ull), true, bReady, aerr) ||
            !runner.alloc_buffer(std::max<uint64_t>(256ull, geomDataBytes), true, bGeomData, aerr)) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(2, @(aerr.c_str()));
        }
        std::memset(bPc.cpu, 0, static_cast<size_t>(bPc.size));
        std::memset(bReady.cpu, 0, static_cast<size_t>(bReady.size));

        std::vector<gm::native::rt::Bvh8GeomData> localGeomDatas = geomDatas;
        if (hasSidecarExpand) {
            const uint64_t aabbBytes = std::max<uint64_t>(256ull, totalAuxAabbBytes);
            const uint64_t sidecarBytes = std::max<uint64_t>(256ull, srcMeta.sidecar_layout.total_bytes);
            const uint64_t kfTblBytes =
                motionItems.empty() ? 0ull : std::max<uint64_t>(256ull, totalKfTableBytes);
            if (!runner.alloc_private_buffer_aligned(aabbBytes, 256ull, bAuxAabb, aerr) ||
                !runner.alloc_buffer(sidecarBytes, false, bSidecar, aerr) ||
                !bSidecar.cpu ||
                (kfTblBytes > 0ull && (!runner.alloc_buffer(kfTblBytes, false, bKfAddrs, aerr) || !bKfAddrs.cpu))) {
                cleanup();
                return gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"RT refit sidecar alloc failed: %s", aerr.c_str()]);
            }
            if (!expand_sidecar_items_on_gpu(
                    kCurves, kMotion, runner, curveItems, motionItems, srcMeta.sidecar_layout,
                    bAuxAabb, bSidecar, bKfAddrs, bPc, localGeomDatas, &rtErr)) {
                cleanup();
                return rtErr;
            }
        }

        std::memcpy(bGeomData.cpu, localGeomDatas.data(), static_cast<size_t>(geomDataBytes));
        const auto gres = runner.run_sdma_copies(
            {{bGeomData.gpu_va, scratchBaseVA + plan.update_geom_data_offset, geomDataBytes}});
        if (!gres.ok) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"refit geomDatas upload failed: %s",
                                              gres.error.c_str()]);
        }

        gm::native::rt::Bvh8UpdateGfx12Args ua{};
        ua.src = dstVA;
        ua.dst = dstVA;
        ua.geom_data = scratchBaseVA + plan.update_geom_data_offset;
        ua.bounds = scratchBaseVA + plan.update_bounds_offset;
        ua.internal_ready_count = bReady.gpu_va;
        ua.leaf_node_count = leafCount;
        ua.geom_data0 = localGeomDatas[0];
        std::memcpy(bPc.cpu, &ua, sizeof(ua));

        std::string derr;
        /* update_gfx12.comp computes node_index = node_count - 1 - gid/8; exact unaligned dispatch avoids underflow. */
        const uint32_t exactThreads = updateThreads ? updateThreads : 8u;
        const bool ok = run_rt_unaligned(runner, kUpdate, bPc.gpu_va, exactThreads, derr);
        if (!ok) {
            cleanup();
            return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
        }
        if (bSidecar.bo_opaque || (!hasSidecarExpand && dstAS != srcAS)) {
            gm::native::NativeBuffer oldSidecar = [dstAS gmSwapSidecarBoLocked:bSidecar];
            bSidecar = {};
            if (oldSidecar.bo_opaque) {
                [_cmdBuf gmRetainInFlight:[[GarnetNativeDeferredSidecarBo alloc] initWithCore:core bo:oldSidecar]];
            }
        }
        if (dstAS != srcAS) {
            [dstAS gmSetBuilt:YES
                   refittable:[srcAS gmRefittable]
                    compacted:NO
                        level:[srcAS gmLevel]
                leafNodeCount:[srcAS gmLeafNodeCount]
                  resultBytes:[srcAS gmResultBytes]
                compactedSize:[srcAS gmCompactedSize]
                  copyGroupsX:[srcAS gmCopyDispatchSizeX]
                updateThreads:[srcAS gmUpdateDispatchSizeX]];
            [dstAS gmSetNestingDepth:[srcAS gmNestingDepth]];
            [dstAS gmSetRetainedSidecarChildren:[srcAS gmRetainedSidecarChildren]];
            [dstAS gmSetChildStructures:[srcAS gmChildStructures]];
            set_rt_blas_meta(dstAS, execSrcMeta);
        }
        cleanup();
        return nil;
    }];
}

- (void)copyAccelerationStructure:(id)sourceAccelerationStructure
          toAccelerationStructure:(id)destinationAccelerationStructure {
    [self gmCopyFrom:sourceAccelerationStructure to:destinationAccelerationStructure compact:NO];
}

- (void)copyAndCompactAccelerationStructure:(id)sourceAccelerationStructure
                    toAccelerationStructure:(id)destinationAccelerationStructure {
    [self gmCopyFrom:sourceAccelerationStructure to:destinationAccelerationStructure compact:YES];
}

- (void)gmCopyFrom:(id)srcObj to:(id)dstObj compact:(BOOL)compact {
    if (_ended) return;
    if (![srcObj isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
        ![dstObj isKindOfClass:[GarnetNativeAccelerationStructure class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"copyAccelerationStructure: invalid operands")];
        return;
    }
    auto *src = static_cast<GarnetNativeAccelerationStructure *>(srcObj);
    auto *dst = static_cast<GarnetNativeAccelerationStructure *>(dstObj);
    [_cmdBuf gmRetainInFlight:src];
    [_cmdBuf gmRetainInFlight:dst];

    const bool srcPending = ![src gmBuilt] && [_cmdBuf gmHasPendingBuildAS:src];
    if (srcPending) {
        if (src == dst) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, @"copyAccelerationStructure: source and destination must differ")];
            return;
        }
    } else {
        const uint64_t reqBytes = compact ? [src gmCompactedSize] : [src gmResultBytes];
        std::string verr;
        if (!gm::native::rt::validate_as_copy(
                (src == dst), [src gmBuilt], reqBytes, static_cast<uint64_t>(dst.size), verr)) {
            [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:verr.c_str()])];
            return;
        }
    }
    const uint64_t srcVA = [src gmBaseGpuVA];
    const uint64_t dstVA = [dst gmBaseGpuVA];
    auto core = _core;

    [_cmdBuf gmMarkPendingBuildAS:dst];
    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        const uint64_t reqBytes = compact ? [src gmCompactedSize] : [src gmResultBytes];
        std::string execErr;
        if (!gm::native::rt::validate_as_copy(
                (src == dst), [src gmBuilt], reqBytes, static_cast<uint64_t>(dst.size), execErr)) {
            return gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithUTF8String:execErr.c_str()]);
        }
        const uint32_t copyGroupsX = [src gmCopyDispatchSizeX];
        auto copyBlasRefitStateLocked = [&](gm::native::NativeComputeRunner &runner) -> NSError * {
            const uint64_t sidecarVA = [src gmSidecarGpuVA];
            const uint64_t sidecarSize = [src gmSidecarSize];
            gm::native::NativeBuffer dstSidecar{};
            if (sidecarVA != 0ull && sidecarSize > 0ull) {
                std::string serr;
                if (!runner.alloc_buffer(sidecarSize, false, dstSidecar, serr)) {
                    return gm::native::mtl::make_native_objc_error(
                        2, [NSString stringWithFormat:@"RT sidecar copy alloc failed: %s", serr.c_str()]);
                }
                const auto scRes = runner.run_sdma_copies({{sidecarVA, dstSidecar.gpu_va, sidecarSize}});
                if (!scRes.ok) {
                    runner.free_buffer(dstSidecar);
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"RT sidecar copy failed: %s", scRes.error.c_str()]);
                }
            }
            gm::native::NativeBuffer oldSidecar = [dst gmSwapSidecarBoLocked:dstSidecar];
            if (oldSidecar.bo_opaque) {
                [_cmdBuf gmRetainInFlight:[[GarnetNativeDeferredSidecarBo alloc] initWithCore:core bo:oldSidecar]];
            }
            if (!compact && [src gmLevel] == gm::native::NativeRtAsLevel::Blas) {
                RtBlasRefitMeta srcMeta;
                if (get_rt_blas_meta(src, srcMeta)) {
                    set_rt_blas_meta(dst, srcMeta);
                } else {
                    clear_rt_blas_meta(dst);
                }
            } else {
                clear_rt_blas_meta(dst);
            }
            return nil;
        };
        if (copyGroupsX > 0u) {
            NSError *rtErr = nil;
            GarnetNativeRtBundleRuntime *rt =
                [GarnetNativeRtBundleRuntime sharedRuntimeForCore:core error:&rtErr];
            if (!rt) {
                return rtErr ?: gm::native::mtl::make_native_objc_error(1, @"RT bundle unavailable for copy");
            }
            gm::native::NativeCompiledKernel kCopy{};
            if (![rt ensureKernelForPass:gm::native::NativeRtBvh8Pass::Copy outKernel:kCopy error:&rtErr]) {
                return rtErr ?: gm::native::mtl::make_native_objc_error(3, @"BVH8 Copy kernel unavailable");
            }
            std::lock_guard<std::mutex> runLock(core->runnerMutex);
            auto &runner = *core->runner;
            gm::native::NativeBuffer bPc{};
            std::string aerr;
            if (!runner.alloc_buffer(256ull, true, bPc, aerr)) {
                return gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"BVH8 Copy args alloc failed: %s", aerr.c_str()]);
            }
            gm::native::rt::Bvh8CopyArgs ca{srcVA, dstVA, gm::native::rt::kVkCopyModeCopy, 0u};
            std::memcpy(bPc.cpu, &ca, sizeof(ca));
            std::string derr;
            const bool ok = run_rt_step(runner, kCopy, bPc.gpu_va, 64u, copyGroupsX, derr);
            runner.free_buffer(bPc);
            if (!ok) {
                return gm::native::mtl::make_native_objc_error(4, @(derr.c_str()));
            }
            if (NSError *refitErr = copyBlasRefitStateLocked(runner)) {
                return refitErr;
            }
            [dst gmSetBuilt:YES
                 refittable:(compact ? NO : [src gmRefittable])
                  compacted:compact
                      level:[src gmLevel]
              leafNodeCount:[src gmLeafNodeCount]
                resultBytes:reqBytes
              compactedSize:[src gmCompactedSize]
                copyGroupsX:[src gmCopyDispatchSizeX]
              updateThreads:[src gmUpdateDispatchSizeX]];
            [dst gmSetNestingDepth:[src gmNestingDepth]];
            [dst gmSetRetainedSidecarChildren:[src gmRetainedSidecarChildren]];
            [dst gmSetChildStructures:[src gmChildStructures]];
            return nil;
        }
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        const auto sres = core->runner->run_sdma_copies({{srcVA, dstVA, reqBytes}});
        if (!sres.ok) {
            return gm::native::mtl::make_native_objc_error(4, @(sres.error.c_str()));
        }
        if (NSError *refitErr = copyBlasRefitStateLocked(*core->runner)) {
            return refitErr;
        }
        [dst gmSetBuilt:YES
             refittable:(compact ? NO : [src gmRefittable])
              compacted:compact
                  level:[src gmLevel]
          leafNodeCount:[src gmLeafNodeCount]
            resultBytes:reqBytes
          compactedSize:[src gmCompactedSize]
            copyGroupsX:[src gmCopyDispatchSizeX]
          updateThreads:[src gmUpdateDispatchSizeX]];
        [dst gmSetNestingDepth:[src gmNestingDepth]];
        [dst gmSetRetainedSidecarChildren:[src gmRetainedSidecarChildren]];
        [dst gmSetChildStructures:[src gmChildStructures]];
        return nil;
    }];
}

- (void)writeCompactedAccelerationStructureSize:(id)accelerationStructure
                                       toBuffer:(id)buffer
                                         offset:(NSUInteger)offset {
    [self writeCompactedAccelerationStructureSize:accelerationStructure
                                         toBuffer:buffer
                                           offset:offset
                                     sizeDataType:MTLDataTypeUInt];
}

- (void)writeCompactedAccelerationStructureSize:(id)accelerationStructure
                                       toBuffer:(id)buffer
                                         offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)sizeDataType {
    if (_ended) return;
    if (![accelerationStructure isKindOfClass:[GarnetNativeAccelerationStructure class]] ||
        ![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"writeCompactedAccelerationStructureSize: invalid operands")];
        return;
    }
    const bool isU64 = (sizeDataType == MTLDataTypeULong);
    if (!isU64 && sizeDataType != MTLDataTypeUInt) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"writeCompactedAccelerationStructureSize: sizeDataType must be UInt or ULong")];
        return;
    }
    auto *src = static_cast<GarnetNativeAccelerationStructure *>(accelerationStructure);
    auto *dst = static_cast<GarnetNativeBuffer *>(buffer);
    [_cmdBuf gmRetainInFlight:src];
    [_cmdBuf gmRetainInFlight:dst];

    std::string verr;
    if (!gm::native::rt::validate_write_compacted_size(
            [src gmBuilt] || [_cmdBuf gmHasPendingBuildAS:src],
            static_cast<uint64_t>(dst.length),
            static_cast<uint64_t>(offset), isU64, verr)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithUTF8String:verr.c_str()])];
        return;
    }

    auto core = _core;
    const uint64_t srcHeaderVA = [src gmBaseGpuVA];
    const uint64_t dstVA = [dst gmBaseGpuVA] + static_cast<uint64_t>(offset);
    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        if (![src gmBuilt]) {
            return gm::native::mtl::make_native_objc_error(
                5, @"writeCompactedAccelerationStructureSize requires a built source AS");
        }
        const uint64_t csz = [src gmCompactedSize];
        if (dst.contents) {
            if (isU64) {
                std::memcpy(static_cast<uint8_t *>(dst.contents) + offset, &csz, 8u);
            } else {
                const uint32_t csz32 = static_cast<uint32_t>(csz);
                std::memcpy(static_cast<uint8_t *>(dst.contents) + offset, &csz32, 4u);
            }
            return nil;
        }
        /* Private destination buffer: SDMA copy exact 4 or 8 bytes from compacted_size offset (32). */
        const uint64_t compFieldOffset = offsetof(gm::native::NativeRtBvh8AccelHeader, compacted_size);
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        const auto sres = core->runner->run_sdma_copies(
            {{srcHeaderVA + compFieldOffset, dstVA, isU64 ? 8ull : 4ull}});
        if (!sres.ok) {
            return gm::native::mtl::make_native_objc_error(4, @(sres.error.c_str()));
        }
        return nil;
    }];
}

@end
