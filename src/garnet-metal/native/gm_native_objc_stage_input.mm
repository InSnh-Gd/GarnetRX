/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_stage_input.mm - MTLStageInputOutputDescriptor of a compute pipeline.
 */
#import "gm_native_objc_objects_internal.h"

#include "gm_native_air_link.h"
#include "gm_native_mtl_gfx_state.h"

namespace gm::native::mtl {

GarnetNativeFunction *function_with_stage_input(GarnetNativeFunction *function,
                                                MTLStageInputOutputDescriptor *descriptor,
                                                NSError **error) {
    using Step = gm::air::GmAirStageInputStep;
    auto refuse = [&](NSString *why) -> GarnetNativeFunction * {
        if (error) *error = make_native_objc_error(5, [@"stageInputDescriptor: " stringByAppendingString:why]);
        return nil;
    };
    gm::air::GmAirStageInput input;
    uint32_t used = 0u;
    /* Metal creates an empty descriptor for every kernel that asks for one. */
    for (NSUInteger i = 0; descriptor && i < 31; ++i) {
        MTLAttributeDescriptor *a = descriptor.attributes[i];
        if (a.format == MTLAttributeFormatInvalid) continue;
        gm::air::GmAirStageInput::Attribute out;
        out.index = static_cast<uint32_t>(i);
        out.buffer_index = static_cast<uint32_t>(a.bufferIndex);
        out.offset = static_cast<uint32_t>(a.offset);
        /* MTLAttributeFormat and MTLVertexFormat share their values. */
        out.format = static_cast<GmVertexFormat>(
            mtl_vertex_format_to_gm_vtx_fmt(static_cast<uint32_t>(a.format)));
        if (a.bufferIndex >= 31 || out.format == GM_VTX_FMT_INVALID)
            return refuse([NSString stringWithFormat:@"attribute %lu has an invalid buffer index or format",
                                                     static_cast<unsigned long>(i)]);
        used |= 1u << out.buffer_index;
        input.attributes.push_back(out);
    }
    if (input.attributes.empty()) return function;

    uint32_t dynamicStrides = 0u;
    bool indexed = false;
    for (uint32_t i = 0; i < 31u; ++i) {
        if (!(used & (1u << i))) continue;
        MTLBufferLayoutDescriptor *l = descriptor.layouts[i];
        gm::air::GmAirStageInput::Layout out;
        out.buffer_index = i;
        switch (l.stepFunction) {
        case MTLStepFunctionConstant:
        case MTLStepFunctionThreadPositionInGridX:
        case MTLStepFunctionThreadPositionInGridY:
            break;
        case MTLStepFunctionThreadPositionInGridXIndexed:
        case MTLStepFunctionThreadPositionInGridYIndexed:
            indexed = true;
            break;
        default:
            return refuse([NSString stringWithFormat:@"layout %u has a step function of the vertex stage", i]);
        }
        out.step = static_cast<Step>(l.stepFunction);
        out.step_rate = std::max<uint32_t>(1u, static_cast<uint32_t>(l.stepRate));
        out.dynamic_stride = l.stride == MTLBufferLayoutStrideDynamic;
        out.stride = out.dynamic_stride ? 0u : static_cast<uint32_t>(l.stride);
        if (out.dynamic_stride) dynamicStrides |= 1u << i;
        input.layouts.push_back(out);
    }
    if (indexed) {
        if (descriptor.indexBufferIndex >= 31) return refuse(@"invalid index buffer index");
        input.index_buffer_index = static_cast<uint32_t>(descriptor.indexBufferIndex);
        input.index_u32 = descriptor.indexType == MTLIndexTypeUInt32;
        used |= 1u << input.index_buffer_index;
    }

    std::vector<gm::native::NativeFuncConstBinding> constants = [function gmFuncConstants];
    std::vector<FuncConstValue> hashed;
    for (const auto &c : gm::native::stage_input_constants(input)) constants.push_back(c);
    for (const auto &c : constants) {
        FuncConstValue v{};
        v.index = c.index;
        v.air_type = c.type;
        v.size = c.size;
        std::memcpy(v.data, c.data, std::min<size_t>(c.size, sizeof(v.data)));
        hashed.push_back(v);
    }

    uint32_t wg[3] = {};
    [function gmCopyReqdWGSize:wg];
    GarnetNativeFunction *out = [[GarnetNativeFunction alloc] initWithCore:[function gmCore]
                                                                   device:function.device
                                                                     name:function.name
                                                                entryName:[function gmEntryName]
                                                             functionType:function.functionType
                                                              bitcodeData:[function gmBitcodeData]
                                                              reqdWGSize0:wg[0]
                                                              reqdWGSize1:wg[1]
                                                              reqdWGSize2:wg[2]
                                                     maxTotalThreadsPerTG:[function gmMaxTotalThreadsPerTG]
                                                      requiresSimdgroup32:[function gmRequiresSimdgroup32]];
    ComputeResources resources = function.gmComputeResources;
    if (!resources.unsupported && !resources.hasArgumentBuffer)
        resources.bufferReadOnlyMask |= used & ~resources.bufferWriteMask;
    resources.dynamicStrideMask = dynamicStrides;
    out.gmComputeResources = resources;
    out.reflectionData = function.reflectionData;
    out.gmLibraryData = function.gmLibraryData;
    out.gmSpecialization = function.gmSpecialization;
    out.label = function.label;
    [out gmSetFuncConstants:constants hash:compute_func_constants_hash(hashed)];
    return out;
}

} // namespace gm::native::mtl
