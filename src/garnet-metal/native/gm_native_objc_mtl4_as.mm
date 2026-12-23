// SPDX-License-Identifier: MIT
// Metal 4 acceleration structure descriptors for the Metal 3 builder.
#import "gm_native_objc_mtl4_internal.h"

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

using gm::native::mtl::make_native_objc_error;

namespace {
std::mutex g_structureMutex;

NSMapTable<NSNumber *, id> *structure_table() {
    static NSMapTable<NSNumber *, id> *table = [NSMapTable strongToWeakObjectsMapTable];
    return table;
}

struct RangeResolver {
    GarnetDevice *device;
    BOOL forBuild;
    bool failed = false;

    /* A zero address leaves an optional buffer unset. */
    GarnetNativeBuffer *operator()(MTL4BufferRange range, NSUInteger *offset) {
        *offset = 0;
        if (!forBuild || !range.bufferAddress) return nil;
        GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(
            device, range.bufferAddress, range.length, offset, nullptr);
        if (!buffer) failed = true;
        return buffer;
    }
};

API_AVAILABLE(macos(26.0))
MTLAccelerationStructureGeometryDescriptor *convert_geometry(
    MTL4AccelerationStructureGeometryDescriptor *source, RangeResolver &resolve) {
    MTLAccelerationStructureGeometryDescriptor *result = nil;
    NSUInteger offset = 0;
    if ([source isKindOfClass:MTL4AccelerationStructureTriangleGeometryDescriptor.class]) {
        auto *s = (MTL4AccelerationStructureTriangleGeometryDescriptor *)source;
        auto *d = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
        d.vertexBuffer = (id<MTLBuffer>)resolve(s.vertexBuffer, &offset);
        d.vertexBufferOffset = offset;
        d.vertexFormat = s.vertexFormat;
        d.vertexStride = s.vertexStride;
        d.indexBuffer = (id<MTLBuffer>)resolve(s.indexBuffer, &offset);
        d.indexBufferOffset = offset;
        d.indexType = s.indexType;
        d.triangleCount = s.triangleCount;
        d.transformationMatrixBuffer = (id<MTLBuffer>)resolve(s.transformationMatrixBuffer, &offset);
        d.transformationMatrixBufferOffset = offset;
        d.transformationMatrixLayout = s.transformationMatrixLayout;
        result = d;
    } else if ([source isKindOfClass:MTL4AccelerationStructureBoundingBoxGeometryDescriptor.class]) {
        auto *s = (MTL4AccelerationStructureBoundingBoxGeometryDescriptor *)source;
        auto *d = [MTLAccelerationStructureBoundingBoxGeometryDescriptor descriptor];
        d.boundingBoxBuffer = (id<MTLBuffer>)resolve(s.boundingBoxBuffer, &offset);
        d.boundingBoxBufferOffset = offset;
        d.boundingBoxStride = s.boundingBoxStride;
        d.boundingBoxCount = s.boundingBoxCount;
        result = d;
    } else {
        return nil;
    }
    result.intersectionFunctionTableOffset = source.intersectionFunctionTableOffset;
    result.opaque = source.opaque;
    result.allowDuplicateIntersectionFunctionInvocation =
        source.allowDuplicateIntersectionFunctionInvocation;
    result.primitiveDataBuffer = (id<MTLBuffer>)resolve(source.primitiveDataBuffer, &offset);
    result.primitiveDataBufferOffset = offset;
    result.primitiveDataStride = source.primitiveDataStride;
    result.primitiveDataElementSize = source.primitiveDataElementSize;
    result.label = source.label;
    return result;
}

/* Metal 4 instances name their structure by resource ID, the builder by array index.
 * The instance data is read now, like the builder reads Metal 3 instance buffers. */
API_AVAILABLE(macos(26.0))
bool convert_instances(GarnetDevice *device, MTL4InstanceAccelerationStructureDescriptor *source,
                       MTLInstanceAccelerationStructureDescriptor *result, NSString **why) {
    const NSUInteger count = source.instanceCount;
    const NSUInteger stride = source.instanceDescriptorStride
        ?: sizeof(MTLIndirectAccelerationStructureInstanceDescriptor);
    const MTL4BufferRange range = source.instanceDescriptorBuffer;
    NSUInteger offset = 0;
    uint64_t available = 0;
    GarnetNativeBuffer *buffer = gm_mtl4_buffer_for_address(
        device, range.bufferAddress, range.length, &offset, &available);
    if (!buffer || !buffer.contents) {
        *why = @"instance descriptor buffer must be a CPU-visible buffer on this device";
        return false;
    }
    if (stride < sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) || (stride & 3u) ||
        available < sizeof(MTLIndirectAccelerationStructureInstanceDescriptor) ||
        count - 1 > (available - sizeof(MTLIndirectAccelerationStructureInstanceDescriptor)) / stride) {
        *why = @"instance descriptor range is too small for instanceCount and stride";
        return false;
    }
    id<MTLBuffer> converted = [(id<MTLDevice>)device
        newBufferWithLength:count * sizeof(MTLAccelerationStructureUserIDInstanceDescriptor)
                    options:MTLResourceStorageModeShared];
    if (!converted) {
        *why = @"instance descriptor allocation failed";
        return false;
    }
    NSMutableArray *structures = [NSMutableArray array];
    std::unordered_map<uint64_t, uint32_t> indices;
    const auto *bytes = static_cast<const uint8_t *>(buffer.contents) + offset;
    auto *out = static_cast<MTLAccelerationStructureUserIDInstanceDescriptor *>(converted.contents);
    for (NSUInteger i = 0; i < count; ++i) {
        MTLIndirectAccelerationStructureInstanceDescriptor in;
        std::memcpy(&in, bytes + i * stride, sizeof(in));
        const uint64_t rid = in.accelerationStructureID._impl;
        auto found = indices.find(rid);
        if (found == indices.end()) {
            id structure = gm_mtl4_structure_for_id(device, rid);
            if (!structure) {
                *why = @"instance references an unknown acceleration structure";
                return false;
            }
            found = indices.emplace(rid, static_cast<uint32_t>(structures.count)).first;
            [structures addObject:structure];
        }
        out[i].transformationMatrix = in.transformationMatrix;
        out[i].options = in.options;
        out[i].mask = in.mask;
        out[i].intersectionFunctionTableOffset = in.intersectionFunctionTableOffset;
        out[i].accelerationStructureIndex = found->second;
        out[i].userID = in.userID;
    }
    result.instanceDescriptorBuffer = converted;
    result.instanceDescriptorBufferOffset = 0;
    result.instanceDescriptorStride = sizeof(MTLAccelerationStructureUserIDInstanceDescriptor);
    result.instancedAccelerationStructures = structures;
    return true;
}
} // namespace

void gm_mtl4_register_acceleration_structure(id structure, uint64_t resourceID) {
    if (!structure || !resourceID) return;
    std::lock_guard<std::mutex> lock(g_structureMutex);
    [structure_table() setObject:structure forKey:@(resourceID)];
}

id gm_mtl4_structure_for_id(GarnetDevice *device, uint64_t resourceID) {
    std::lock_guard<std::mutex> lock(g_structureMutex);
    GarnetNativeAccelerationStructure *as = [structure_table() objectForKey:@(resourceID)];
    return as && as.device == device ? as : nil;
}

MTLAccelerationStructureDescriptor *gm_mtl4_as_descriptor(
    GarnetDevice *device, MTL4AccelerationStructureDescriptor *descriptor, BOOL forBuild,
    NSError **error) {
    auto fail = [error](NSString *why) -> MTLAccelerationStructureDescriptor * {
        if (error) *error = make_native_objc_error(5, why);
        return nil;
    };
    if ([descriptor isKindOfClass:MTL4PrimitiveAccelerationStructureDescriptor.class]) {
        auto *source = (MTL4PrimitiveAccelerationStructureDescriptor *)descriptor;
        if (source.motionKeyframeCount > 1) return fail(@"Metal 4 motion structures are not supported");
        RangeResolver resolve{device, forBuild};
        NSMutableArray *geometries = [NSMutableArray array];
        for (MTL4AccelerationStructureGeometryDescriptor *g in source.geometryDescriptors) {
            MTLAccelerationStructureGeometryDescriptor *converted = convert_geometry(g, resolve);
            if (!converted) return fail(@"only triangle and bounding box geometry is supported");
            [geometries addObject:converted];
        }
        if (resolve.failed) return fail(@"geometry buffer range is not inside a buffer on this device");
        auto *result = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
        result.geometryDescriptors = geometries;
        result.usage = source.usage;
        return result;
    }
    if ([descriptor isKindOfClass:MTL4InstanceAccelerationStructureDescriptor.class]) {
        auto *source = (MTL4InstanceAccelerationStructureDescriptor *)descriptor;
        if (source.instanceDescriptorType != MTLAccelerationStructureInstanceDescriptorTypeIndirect ||
            source.instanceTransformationMatrixLayout != MTLMatrixLayoutColumnMajor ||
            source.motionTransformCount || !source.instanceCount || source.instanceCount > UINT32_MAX)
            return fail(@"unsupported Metal 4 instance descriptor layout or count");
        auto *result = [MTLInstanceAccelerationStructureDescriptor descriptor];
        result.usage = source.usage;
        result.instanceCount = source.instanceCount;
        result.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
        NSString *why = nil;
        if (forBuild && !convert_instances(device, source, result, &why)) return fail(why);
        return result;
    }
    return fail(@"unsupported Metal 4 acceleration structure descriptor");
}
