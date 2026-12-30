/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#import "gm_native_objc_reflection.h"
#import "gm_native_objc_mesh.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_tile.h"

#import <objc/message.h>
#import <objc/runtime.h>

#include "garnet_airr_synth.h"
#include "gm_native_airr_reflection.h"
#define RDNA4_DNR(cls)
#include "garnet_air_reflection.h"
#undef RDNA4_DNR
#include "nm_air_metadata.h"
#include "nm_bitcode_reader.h"
#include "nm_mtlb_parser.h"

#include <algorithm>

namespace gm::native::mtl {

namespace {

constexpr NSUInteger kMaxLayoutBytes = 64u << 20;
constexpr NSUInteger kMaxFields = 4096u;
constexpr unsigned kMaxDepth = 16u;

struct ReflectionFlags { uint64_t bits; }; /* {?=b1b1...}: every bit off */

bool scalar_layout(MTLDataType type, NSUInteger &size, NSUInteger &alignment) {
    static const struct { MTLDataType first; NSUInteger bytes; } vectors[] = {
        {MTLDataTypeFloat, 4}, {MTLDataTypeHalf, 2}, {MTLDataTypeInt, 4}, {MTLDataTypeUInt, 4},
        {MTLDataTypeShort, 2}, {MTLDataTypeUShort, 2}, {MTLDataTypeChar, 1}, {MTLDataTypeUChar, 1},
        {MTLDataTypeBool, 1}, {MTLDataTypeLong, 8}, {MTLDataTypeULong, 8}};
    for (const auto &v : vectors) {
        if (type < v.first || type > v.first + 3) continue;
        const NSUInteger count = type - v.first + 1;
        size = alignment = v.bytes * (count == 3 ? 4 : count);
        return true;
    }
    const bool half = type >= MTLDataTypeHalf2x2 && type <= MTLDataTypeHalf4x4;
    const MTLDataType first = half ? MTLDataTypeHalf2x2 : MTLDataTypeFloat2x2;
    if (type >= first && type <= first + 8) {
        const NSUInteger columns = (type - first) / 3 + 2, rows = (type - first) % 3 + 2;
        alignment = (half ? 2 : 4) * (rows == 3 ? 4 : rows);
        size = columns * alignment;
        return true;
    }
    switch (type) {
    case MTLDataTypePointer: case MTLDataTypeTexture: case MTLDataTypeSampler:
    case static_cast<MTLDataType>(140): /* MTLDataTypeTensor, macOS 26 */
    case MTLDataTypeRenderPipeline: case MTLDataTypeComputePipeline: case MTLDataTypeIndirectCommandBuffer:
    case MTLDataTypeVisibleFunctionTable: case MTLDataTypeIntersectionFunctionTable:
    case MTLDataTypePrimitiveAccelerationStructure: case MTLDataTypeInstanceAccelerationStructure:
    case kDataTypeDepthStencilState:
        size = alignment = 8;
        return true;
    default:
        return false;
    }
}

bool add_field(ArgumentLayout &out, MTLDataType type, MTLArrayType *array, MTLStructType *structure,
               MTLPointerType *pointer, NSUInteger offset, NSUInteger index, unsigned depth,
               NSUInteger &size, NSUInteger &alignment) {
    if (depth > kMaxDepth || offset > kMaxLayoutBytes || index == NSUIntegerMax || out.fields.size() >= kMaxFields)
        return false;
    if (type == MTLDataTypeArray) {
        if (!array || !array.arrayLength || array.arrayLength > kMaxFields || !array.stride ||
            !array.argumentIndexStride || array.arrayLength > (kMaxLayoutBytes - offset) / array.stride)
            return false;
        NSUInteger element = 0;
        for (NSUInteger n = 0; n < array.arrayLength; ++n) {
            if (n > (NSUIntegerMax - index) / array.argumentIndexStride ||
                !add_field(out, array.elementType, array.elementArrayType, array.elementStructType,
                           array.elementPointerType, offset + n * array.stride,
                           index + n * array.argumentIndexStride, depth + 1, element, alignment) ||
                element > array.stride)
                return false;
        }
        size = array.arrayLength * array.stride;
        return true;
    }
    if (type == MTLDataTypeStruct) {
        const auto members = ArgumentLayout::from_struct(structure, depth + 1);
        if (!members || members->length > kMaxLayoutBytes - offset) return false;
        size = members->length;
        alignment = members->alignment;
        for (const auto &[key, member] : members->fields) {
            if (key >= NSUIntegerMax - index || out.fields.size() >= kMaxFields) return false;
            ArgumentLayout::Field field = member;
            field.offset += offset;
            if (!out.fields.emplace(index + key, field).second) return false;
        }
        return true;
    }
    ArgumentLayout::Field field;
    if (!scalar_layout(type, size, alignment) || size > kMaxLayoutBytes - offset) return false;
    if (type == MTLDataTypePointer && pointer.elementIsArgumentBuffer) {
        if (pointer.elementType != MTLDataTypeStruct) return false;
        field.nested = ArgumentLayout::from_struct(pointer.elementStructType, depth + 1);
        if (!field.nested) return false;
    }
    field.offset = offset;
    field.size = size;
    field.type = type;
    return out.fields.emplace(index, std::move(field)).second;
}

std::shared_ptr<const ArgumentLayout> finish(std::shared_ptr<ArgumentLayout> layout) {
    layout->length = (layout->length + layout->alignment - 1) & ~(layout->alignment - 1);
    return layout->length ? layout : nullptr;
}

/* The framework reports pointers to argument buffers with the source type's minimum
 * alignment; clients size their allocations from it, so give them the encoded layout. */
void fix_pointers(MTLDataType type, MTLStructType *structure, MTLArrayType *array, MTLPointerType *pointer,
                  unsigned depth) {
    if (depth > kMaxDepth) return;
    if (type == MTLDataTypeStruct) {
        for (MTLStructMember *m in structure.members)
            fix_pointers(m.dataType, m.structType, m.arrayType, m.pointerType, depth + 1);
    } else if (type == MTLDataTypeArray && array) {
        fix_pointers(array.elementType, array.elementStructType, array.elementArrayType, array.elementPointerType,
                     depth + 1);
    } else if (type == MTLDataTypePointer && pointer.elementIsArgumentBuffer) {
        const auto nested = ArgumentLayout::from_struct(pointer.elementStructType, depth + 1);
        const SEL setter = sel_registerName("setAlignment:dataSize:");
        if (nested && [pointer respondsToSelector:setter])
            ((void (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)(pointer, setter, nested->alignment, nested->length);
        fix_pointers(MTLDataTypeStruct, pointer.elementStructType, nil, nil, depth + 1);
    }
}

void fix_bindings(NSArray<id<MTLBinding>> *bindings) {
    for (id<MTLBinding> b in bindings) {
        if (b.type != MTLBindingTypeBuffer) continue;
        id<MTLBufferBinding> buffer = (id<MTLBufferBinding>)b;
        if (buffer.bufferPointerType.elementIsArgumentBuffer)
            fix_pointers(MTLDataTypeStruct, buffer.bufferStructType, nil, nil, 0);
    }
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
MTLTextureType texture_type(const nm::air::AirArgMeta &arg) {
    switch (arg.tex_dim) {
    case 1: return arg.tex_array ? MTLTextureType1DArray : MTLTextureType1D;
    case 3: return MTLTextureType3D;
    case 4: return arg.tex_array ? MTLTextureTypeCubeArray : MTLTextureTypeCube;
    case 5: return MTLTextureTypeTextureBuffer;
    case 6: return arg.tex_array ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample;
    default: return arg.tex_array ? MTLTextureType2DArray : MTLTextureType2D;
    }
}

/* The arguments of a function that carries no framework reflection data, read from its AIR. */
NSArray<MTLArgument *> *air_arguments(GarnetNativeFunction *function) {
    NSData *bc = [function gmBitcodeData];
    const uint8_t *raw = nullptr;
    size_t size = 0;
    std::string err;
    nm::air::AirModule mod;
    if (!bc.length || !nm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes), bc.length, raw, size, err) ||
        !nm::air::parse_air_bitcode(raw, size, mod, err) || !nm::air::parse_air_metadata(mod, err))
        return nil;
    const std::string name = [function gmEntryName].UTF8String ?: "";
    for (const auto &entry : mod.entries) {
        if (entry.func_name != name) continue;
        NSMutableArray<MTLArgument *> *out = [NSMutableArray array];
        for (const auto &arg : entry.inputs) {
            MTLArgumentType type;
            switch (arg.kind) {
            case nm::air::AirArgKind::Buffer:
                type = arg.address_space == 3u ? MTLArgumentTypeThreadgroupMemory : MTLArgumentTypeBuffer;
                break;
            case nm::air::AirArgKind::Texture: type = MTLArgumentTypeTexture; break;
            case nm::air::AirArgKind::Sampler: type = MTLArgumentTypeSampler; break;
            default: continue;
            }
            /* "texture2d<float, sample>" names the sampled type first. */
            std::string element = arg.type_name;
            if (const size_t open = element.find('<'); open != std::string::npos)
                element = element.substr(open + 1u, element.find_first_of(",>", open) - open - 1u);
            MTLDataType data = gm_glir_to_mtl_dtype(garnet_glir_parse_data_type(element.c_str()));
            if (data == MTLDataTypeNone && type == MTLArgumentTypeBuffer) data = MTLDataTypeStruct;
            const MTLArgumentAccess access = arg.access == 3u   ? MTLArgumentAccessReadWrite
                                             : arg.access == 2u ? MTLArgumentAccessWriteOnly
                                                                : MTLArgumentAccessReadOnly;
            [out addObject:[[RDNA4AirArgument alloc] initWithName:@(arg.arg_name.c_str())
                                                            type:type
                                                          access:access
                                                           index:arg.location_index
                                                          active:!arg.unused
                                                     arrayLength:arg.array_length
                                                     bufDataType:data
                                                        bufAlign:arg.type_align
                                                         bufSize:arg.buffer_size ?: arg.type_size
                                                         texType:texture_type(arg)
                                                     texDataType:data
                                                         isDepth:arg.tex_depth]];
        }
        return out;
    }
    return nil;
}
#pragma clang diagnostic pop

id serialized(id descriptor) {
    const SEL s = sel_registerName("newSerializedDescriptor");
    typedef id (*NewDescriptor)(id, SEL) __attribute__((ns_returns_retained)); /* else it leaks */
    return [descriptor respondsToSelector:s] ? ((NewDescriptor)objc_msgSend)(descriptor, s) : nil;
}

template <typename Make> id make_reflection(NSError **error, Make make) {
    id out = nil;
    @try {
        out = make();
    } @catch (NSException *e) {
        if (error) *error = make_native_objc_error(3, [NSString stringWithFormat:@"reflection failed: %@", e.reason]);
        return nil;
    }
    if (!out && error) *error = make_native_objc_error(3, @"function carries no usable reflection data");
    return out;
}

} // namespace

std::shared_ptr<const ArgumentLayout> ArgumentLayout::from_struct(MTLStructType *type, unsigned depth) {
    if (!type || depth > kMaxDepth || !type.members.count) return nullptr;
    auto out = std::make_shared<ArgumentLayout>();
    for (MTLStructMember *m in type.members) {
        NSUInteger size = 0, align = 1;
        if (!add_field(*out, m.dataType, m.arrayType, m.structType, m.pointerType, m.offset, m.argumentIndex, depth,
                       size, align))
            return nullptr;
        out->length = std::max(out->length, m.offset + size);
        out->alignment = std::max(out->alignment, align);
    }
    return finish(out);
}

std::shared_ptr<const ArgumentLayout> ArgumentLayout::from_descriptors(NSArray<MTLArgumentDescriptor *> *arguments) {
    if (!arguments.count || arguments.count > kMaxFields) return nullptr;
    NSArray *ordered = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
        return a.index < b.index ? NSOrderedAscending : a.index > b.index ? NSOrderedDescending : NSOrderedSame;
    }];
    auto out = std::make_shared<ArgumentLayout>();
    for (MTLArgumentDescriptor *a in ordered) {
        NSUInteger size = 0, align = 1;
        const NSUInteger count = std::max<NSUInteger>(a.arrayLength, 1);
        if (!scalar_layout(a.dataType, size, align) || count > kMaxFields || count > NSUIntegerMax - a.index)
            return nullptr;
        out->length = (out->length + align - 1) & ~(align - 1);
        out->alignment = std::max(out->alignment, align);
        for (NSUInteger n = 0; n < count; ++n) {
            if (!add_field(*out, a.dataType, nil, nil, nil, out->length, a.index + n, 0, size, align)) return nullptr;
            out->length += size;
        }
    }
    return finish(out);
}

NSData *function_reflection_data(GarnetNativeFunction *function) {
    if (!function) return nil;
    /* The framework's reflection initializers map their input as dispatch data and crash on
     * any other NSData. */
    auto store = [&](const void *bytes, size_t length) -> NSData * {
        dispatch_data_t mapped = dispatch_data_create(bytes, length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        function.reflectionData = (NSData *)mapped;
        return function.reflectionData;
    };
    if (NSData *data = function.reflectionData; data.length)
        return [data conformsToProtocol:@protocol(OS_dispatch_data)] ? data : store(data.bytes, data.length);
    /* OpenCL kernels arrive as bare bitcode. */
    NSData *bc = [function gmBitcodeData];
    uint8_t *bytes = nullptr;
    size_t length = 0;
    if (!bc.length || !gm_airr_synthesize_from_bitcode(static_cast<const uint8_t *>(bc.bytes), bc.length,
                                                       [function gmEntryName].UTF8String, &bytes, &length))
        return nil;
    NSData *data = store(bytes, length);
    free(bytes);
    return data;
}

MTLStructType *function_buffer_struct(GarnetNativeFunction *function, NSUInteger index) {
    NSData *data = function_reflection_data(function);
    Class cls = NSClassFromString(@"MTLFunctionReflectionInternal");
    const SEL init = sel_registerName("initWithDevice:reflectionData:functionType:options:");
    if (!data || ![cls instancesRespondToSelector:init]) return nil;
    NSError *error = nil;
    const NSUInteger options = MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo;
    id reflection = make_reflection(&error, [&] {
        return ((id (*)(id, SEL, id, NSData *, NSUInteger, NSUInteger))objc_msgSend)(
            [cls alloc], init, function.device, data, function.functionType, options);
    });
    for (id<MTLBinding> b in [reflection bindings]) {
        if (b.type == MTLBindingTypeBuffer && b.index == index) return [(id<MTLBufferBinding>)b bufferStructType];
    }
    return nil;
}

bool airr_function_signature(GarnetNativeFunction *function, id *outReturnType, NSArray **outArguments) {
    if (outReturnType) *outReturnType = nil;
    if (outArguments) *outArguments = nil;
    NSData *data = function_reflection_data(function);
    if (!data.length) return false;
    AirrFunctionSignature sig{};
    const char *ename = [function gmEntryName].UTF8String;
    if (!parse_airr_function_signature(static_cast<const uint8_t *>(data.bytes), data.length,
                                       ename ? std::string(ename) : std::string(), sig)) {
        return false;
    }
    Class typeCls = NSClassFromString(@"MTLTypeInternal");
    Class structCls = NSClassFromString(@"MTLStructTypeInternal");
    Class memberCls = NSClassFromString(@"MTLStructMemberInternal");
    Class ptrCls = NSClassFromString(@"MTLPointerTypeInternal");
    Class arrayCls = NSClassFromString(@"MTLArrayTypeInternal");
    Class texRefCls = NSClassFromString(@"MTLTextureReferenceTypeInternal");
    Class bindCls = NSClassFromString(@"MTLBindingInternal");
    if (!typeCls || !structCls || !bindCls) return false;

    const SEL initTypeSel = sel_registerName("initWithDataType:");
    const SEL initStructSel = sel_registerName("initWithMembers:count:typeName:");
    const SEL initMemSel = sel_registerName(
        "initWithName:offset:dataType:pixelFormat:aluType:indirectArgumentIndex:render_target:raster_order_group:details:");
    const SEL initPtrSel = sel_registerName(
        "initWithElementType:elementTypeDescription:access:alignment:dataSize:elementIsIndirectArgumentBuffer:isConstantBuffer:");
    const SEL initArrSel = sel_registerName(
        "initWithArrayLength:elementType:stride:pixelFormat:aluType:details:");
    const SEL initTexSel = sel_registerName("initWithDataType:textureType:access:isDepthTexture:");
    const SEL initBindSel = sel_registerName("initWithName:type:access:index:active:arrayLength:typeDescription:");

    auto isComposite = [&](id obj) -> BOOL {
        if (!obj) return NO;
        if ([obj isKindOfClass:structCls]) return YES;
        if (ptrCls && [obj isKindOfClass:ptrCls]) return YES;
        if (arrayCls && [obj isKindOfClass:arrayCls]) return YES;
        if (texRefCls && [obj isKindOfClass:texRefCls]) return YES;
        return NO;
    };

    auto buildType = [&](auto &self, const std::shared_ptr<AirrTypeDesc> &td, uint32_t depth) -> id {
        if (!td || depth >= 16u) return nil;
        switch (td->kind) {
        case AirrTypeDesc::Kind::Struct: {
            NSMutableArray *strongMems = [NSMutableArray arrayWithCapacity:td->members.size()];
            std::vector<__unsafe_unretained id> rawMems;
            rawMems.reserve(td->members.size());
            if (memberCls && [memberCls instancesRespondToSelector:initMemSel]) {
                for (const auto &m : td->members) {
                    id mObj = self(self, m.type, depth + 1u);
                    const NSUInteger mDt = m.type ? m.type->data_type : MTLDataTypeNone;
                    id mDet = isComposite(mObj) ? mObj : nil;
                    id mem = ((id (*)(id, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger,
                                      NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
                        [memberCls alloc], initMemSel, @(m.name.c_str()), m.offset, mDt, 0u, 0u, 0u, 0u, 0u, mDet);
                    if (mem) {
                        [strongMems addObject:mem];
                        rawMems.push_back(mem);
                    }
                }
            }
            return ((id (*)(id, SEL, const void *, NSUInteger, NSString *))objc_msgSend)(
                [structCls alloc], initStructSel, rawMems.empty() ? nullptr : rawMems.data(),
                rawMems.size(), @(td->struct_name.c_str()));
        }
        case AirrTypeDesc::Kind::Pointer:
            if (ptrCls && [ptrCls instancesRespondToSelector:initPtrSel]) {
                id elemObj = self(self, td->elem_type, depth + 1u);
                const NSUInteger elemDt = td->elem_type ? td->elem_type->data_type : MTLDataTypeNone;
                return ((id (*)(id, SEL, NSUInteger, id, NSUInteger, NSUInteger, NSUInteger, BOOL, BOOL))objc_msgSend)(
                    [ptrCls alloc], initPtrSel, elemDt, elemObj, MTLBindingAccessReadOnly,
                    td->align, td->size, NO, NO);
            }
            break;
        case AirrTypeDesc::Kind::Array:
            if (arrayCls && [arrayCls instancesRespondToSelector:initArrSel]) {
                id elemObj = self(self, td->elem_type, depth + 1u);
                const NSUInteger elemDt = td->elem_type ? td->elem_type->data_type : MTLDataTypeNone;
                return ((id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, id))objc_msgSend)(
                    [arrayCls alloc], initArrSel, td->array_length, elemDt, td->array_stride, 0u, 0u,
                    isComposite(elemObj) ? elemObj : nil);
            }
            break;
        case AirrTypeDesc::Kind::Texture:
            if (texRefCls && [texRefCls instancesRespondToSelector:initTexSel]) {
                return ((id (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, BOOL))objc_msgSend)(
                    [texRefCls alloc], initTexSel, td->tex_data_type, td->tex_type, td->tex_access,
                    td->tex_is_depth ? YES : NO);
            }
            break;
        case AirrTypeDesc::Kind::Sampler:
        case AirrTypeDesc::Kind::Void:
        case AirrTypeDesc::Kind::Primitive:
            break;
        }
        if ([typeCls instancesRespondToSelector:initTypeSel]) {
            return ((id (*)(id, SEL, NSUInteger))objc_msgSend)([typeCls alloc], initTypeSel, td->data_type);
        }
        return nil;
    };

    if (outReturnType) *outReturnType = buildType(buildType, sig.return_type, 0u);
    if (outArguments && [bindCls instancesRespondToSelector:initBindSel]) {
        NSMutableArray *arr = [NSMutableArray arrayWithCapacity:sig.params.size()];
        for (const auto &p : sig.params) {
            id mtype = buildType(buildType, p.type, 0u);
            if (!mtype && [typeCls instancesRespondToSelector:initTypeSel]) {
                mtype = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([typeCls alloc], initTypeSel, MTLDataTypeNone);
            }
            id bindDesc = (p.binding_type == kAirrBindTypeSampler) ? nil : mtype;
            id binding = ((id (*)(id, SEL, NSString *, NSUInteger, NSUInteger, NSUInteger, BOOL,
                                  NSUInteger, id))objc_msgSend)(
                [bindCls alloc], initBindSel, @(p.name.c_str()), p.binding_type, p.access, 0u, NO, 0u, bindDesc);
            if (binding) [arr addObject:binding];
        }
        *outArguments = arr;
    }
    return true;
}

MTLComputePipelineReflection *compute_reflection(GarnetDevice *device, id function,
                                                 MTLStageInputOutputDescriptor *stage_in,
                                                 MTLPipelineOption options, NSError **error) {
    NSData *data = [function isKindOfClass:GarnetNativeFunction.class] ? function_reflection_data(function) : nil;
    MTLComputePipelineReflection *r = make_reflection(error, [&]() -> id {
        if (!data) return nil;
        return ((id (*)(id, SEL, NSData *, id, id, NSUInteger, ReflectionFlags))objc_msgSend)(
            [NSClassFromString(@"MTLComputePipelineReflectionInternal") alloc],
            sel_registerName("initWithSerializedData:serializedStageInputDescriptor:device:options:flags:"), data,
            serialized(stage_in), device, options, ReflectionFlags{0});
    });
    fix_bindings(r.bindings);
    return r;
}

MTLRenderPipelineReflection *render_reflection(GarnetDevice *device, id descriptor, MTLPipelineOption options,
                                               NSError **error) {
    Class cls = NSClassFromString(@"MTLRenderPipelineReflectionInternal");
    auto data = [](id fn) {
        return [fn isKindOfClass:GarnetNativeFunction.class] ? function_reflection_data(fn) : nil;
    };
    if ([descriptor isKindOfClass:MTLRenderPipelineDescriptor.class]) {
        MTLRenderPipelineDescriptor *d = descriptor;
        if (d.vertexFunction && (!data(d.vertexFunction) || (d.fragmentFunction && !data(d.fragmentFunction)))) {
            NSArray *vs = air_arguments((GarnetNativeFunction *)d.vertexFunction);
            NSArray *fs = d.fragmentFunction ? air_arguments((GarnetNativeFunction *)d.fragmentFunction) : @[];
            if (vs && fs)
                return [[RDNA4AirRenderPipelineReflection alloc] initWithVertexArguments:vs fragmentArguments:fs];
        }
    }
    MTLRenderPipelineReflection *r = make_reflection(error, [&]() -> id {
        if ([descriptor isKindOfClass:MTLRenderPipelineDescriptor.class]) {
            MTLRenderPipelineDescriptor *d = descriptor;
            NSData *vs = data(d.vertexFunction), *fs = data(d.fragmentFunction);
            if (!vs || (d.fragmentFunction && !fs)) return nil;
            return ((id (*)(id, SEL, id, id, id, id, NSUInteger, ReflectionFlags))objc_msgSend)(
                [cls alloc],
                sel_registerName("initWithVertexData:fragmentData:serializedVertexDescriptor:device:options:flags:"),
                vs, fs, serialized(d.vertexDescriptor), device, options, ReflectionFlags{0});
        }
        if ([descriptor isKindOfClass:MTLTileRenderPipelineDescriptor.class]) {
            id<MTLFunction> fn = [(MTLTileRenderPipelineDescriptor *)descriptor tileFunction];
            NSData *ts = data(fn);
            if (!ts) return nil;
            return ((id (*)(id, SEL, id, NSUInteger, id, NSUInteger, ReflectionFlags))objc_msgSend)(
                [cls alloc], sel_registerName("initWithTileData:functionType:device:options:flags:"), ts,
                fn.functionType, device, options, ReflectionFlags{0});
        }
        if (@available(macOS 13.0, *)) {
            if ([descriptor isKindOfClass:MTLMeshRenderPipelineDescriptor.class]) {
                MTLMeshRenderPipelineDescriptor *d = descriptor;
                NSData *os = data(d.objectFunction), *ms = data(d.meshFunction), *fs = data(d.fragmentFunction);
                if (!ms || (d.objectFunction && !os) || (d.fragmentFunction && !fs)) return nil;
                return ((id (*)(id, SEL, id, id, id, id, NSUInteger, ReflectionFlags))objc_msgSend)(
                    [cls alloc], sel_registerName("initWithObjectData:meshData:fragmentData:device:options:flags:"),
                    os, ms, fs, device, options, ReflectionFlags{0});
            }
        }
        return nil;
    });
    fix_bindings(r.vertexBindings);
    fix_bindings(r.fragmentBindings);
    fix_bindings(r.tileBindings);
    if (@available(macOS 13.0, *)) {
        fix_bindings(r.objectBindings);
        fix_bindings(r.meshBindings);
    }
    return r;
}

} // namespace gm::native::mtl

static char gReflectionKey;
#define GM_PIPELINE_REFLECTION(cls)                                                            \
    @implementation cls (Reflection)                                                           \
    - (id)reflection { return objc_getAssociatedObject(self, &gReflectionKey); }               \
    - (void)gmSetReflection:(id)value {                                                        \
        objc_setAssociatedObject(self, &gReflectionKey, value, OBJC_ASSOCIATION_RETAIN);       \
    }                                                                                          \
    @end
GM_PIPELINE_REFLECTION(GarnetNativeComputePipelineState)
GM_PIPELINE_REFLECTION(GarnetNativeRenderPipelineState)
GM_PIPELINE_REFLECTION(GarnetNativeMeshRenderPipelineState)
GM_PIPELINE_REFLECTION(GarnetNativeTileRenderPipelineState)
