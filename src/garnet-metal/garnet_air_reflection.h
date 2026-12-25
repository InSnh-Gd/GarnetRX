/*
 * Metal reflection objects built from plain AIR argument lists, for functions without the
 * framework's reflection data (OpenGL shaders). Each Metal backend includes this once; it uses
 * RDNA4_DNR from the including file.
 */
#ifndef GARNET_AIR_REFLECTION_H
#define GARNET_AIR_REFLECTION_H

#include "garnet_glir_bridge.h"
#import <Metal/Metal.h>
#include <stdint.h>

/* Matches the layout of the private 64-bit flag structure -usageFlags returns. */
typedef struct { uint64_t bits; } GarnetReflectionUsageFlags;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface RDNA4AirPointerType : MTLPointerType {
    MTLDataType _elemType;
    MTLArgumentAccess _access;
    NSUInteger _align;
    NSUInteger _dataSize;
}
- (instancetype)initWithElementType:(MTLDataType)elemType access:(MTLArgumentAccess)access
                          alignment:(NSUInteger)align dataSize:(NSUInteger)dataSize;
@end

@implementation RDNA4AirPointerType
- (instancetype)initWithElementType:(MTLDataType)elemType access:(MTLArgumentAccess)access
                          alignment:(NSUInteger)align dataSize:(NSUInteger)dataSize {
    self = [super init];
    if (!self) return nil;
    _elemType = elemType;
    _access = access;
    _align = align ?: 1u;
    _dataSize = dataSize;
    return self;
}
- (MTLDataType)dataType { return MTLDataTypePointer; }
- (MTLDataType)elementType { return _elemType; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)alignment { return _align; }
- (NSUInteger)dataSize { return _dataSize; }
- (BOOL)elementIsArgumentBuffer { return NO; }
- (BOOL)elementIsIndirectArgumentBuffer { return NO; }
- (MTLStructType *)structType { return nil; }
- (MTLStructType *)elementStructType { return nil; }
- (MTLArrayType *)elementArrayType { return nil; }
RDNA4_DNR(RDNA4AirPointerType)
@end

@interface RDNA4AirArgument : MTLArgument {
    NSString *_argName;
    MTLArgumentType _argType;
    MTLArgumentAccess _argAccess;
    NSUInteger _argIndex;
    BOOL _argActive;
    NSUInteger _argArrayLen;
    MTLDataType _argBufDataType;
    NSUInteger _argBufAlign;
    NSUInteger _argBufSize;
    RDNA4AirPointerType *_argBufPtr;
    MTLTextureType _argTexType;
    MTLDataType _argTexDataType;
    BOOL _argIsDepth;
    BOOL _argIsVertexDescriptorBuffer;
}
- (instancetype)initWithName:(NSString *)nm type:(MTLArgumentType)tp access:(MTLArgumentAccess)ac
                       index:(NSUInteger)ix active:(BOOL)act arrayLength:(NSUInteger)alen
                 bufDataType:(MTLDataType)bdt bufAlign:(NSUInteger)bal bufSize:(NSUInteger)bsz
                     texType:(MTLTextureType)tt texDataType:(MTLDataType)tdt isDepth:(BOOL)dep;
@end

@implementation RDNA4AirArgument
- (instancetype)initWithName:(NSString *)nm type:(MTLArgumentType)tp access:(MTLArgumentAccess)ac
                       index:(NSUInteger)ix active:(BOOL)act arrayLength:(NSUInteger)alen
                 bufDataType:(MTLDataType)bdt bufAlign:(NSUInteger)bal bufSize:(NSUInteger)bsz
                     texType:(MTLTextureType)tt texDataType:(MTLDataType)tdt isDepth:(BOOL)dep {
    self = [super init];
    if (!self) return nil;
    _argName = [nm copy] ?: @"";
    _argType = tp;
    _argAccess = ac;
    _argIndex = ix;
    _argActive = act;
    _argArrayLen = alen ?: 1u;
    _argBufDataType = bdt;
    _argBufAlign = bal;
    _argBufSize = bsz;
    if (tp == MTLArgumentTypeBuffer) {
        _argBufPtr = [[RDNA4AirPointerType alloc] initWithElementType:bdt access:ac
                                                            alignment:bal dataSize:bsz];
    }
    _argTexType = tt;
    _argTexDataType = tdt;
    _argIsDepth = dep;
    return self;
}
- (NSString *)name { return _argName; }
- (MTLArgumentType)type { return _argType; }
- (MTLArgumentAccess)access { return _argAccess; }
- (NSUInteger)index { return _argIndex; }
- (BOOL)isActive { return _argActive; }
- (BOOL)isUsed { return _argActive; }
- (BOOL)isArgument { return YES; }
- (BOOL)isVertexDescriptorBuffer { return _argIsVertexDescriptorBuffer; }
- (void)setVertexDescriptorBuffer:(BOOL)flag { _argIsVertexDescriptorBuffer = flag; }
- (BOOL)isArray {
    return (_argTexType == MTLTextureType1DArray ||
            _argTexType == MTLTextureType2DArray ||
            _argTexType == MTLTextureType2DMultisampleArray ||
            _argTexType == MTLTextureTypeCubeArray) ? YES : NO;
}
- (NSUInteger)arrayLength { return _argArrayLen; }
- (MTLDataType)bufferDataType { return _argBufDataType; }
- (NSUInteger)bufferAlignment { return _argBufAlign; }
- (NSUInteger)bufferDataSize { return _argBufSize; }
- (MTLStructType *)structType { return nil; }
- (MTLStructType *)bufferStructType { return nil; }
- (MTLPointerType *)bufferPointerType { return _argBufPtr; }
- (MTLDataType)bufferIndirectArgumentType { return MTLDataTypeNone; }
- (MTLTextureType)textureType { return _argTexType; }
- (MTLDataType)textureDataType { return _argTexDataType; }
- (BOOL)isDepthTexture { return _argIsDepth; }
- (NSUInteger)threadgroupMemoryAlignment { return _argBufAlign; }
- (NSUInteger)threadgroupMemoryDataSize { return _argBufSize; }
- (NSUInteger)indirectConstantAlignment { return 0u; }
- (NSUInteger)indirectConstantDataSize { return 0u; }
- (MTLDataType)indirectConstantDataType { return MTLDataTypeNone; }
- (NSUInteger)imageblockDataSize { return 0u; }
- (MTLStructType *)imageblockMasterStructMembers { return nil; }
- (NSUInteger)objectPayloadAlignment { return 0u; }
- (NSUInteger)objectPayloadDataSize { return 0u; }
RDNA4_DNR(RDNA4AirArgument)
@end

@interface RDNA4AirRenderPipelineReflection : MTLRenderPipelineReflection {
    NSArray<MTLArgument *> *_vArgs;
    NSArray<MTLArgument *> *_fArgs;
}
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va
                      fragmentArguments:(NSArray<MTLArgument *> *)fa;
@end

@implementation RDNA4AirRenderPipelineReflection
- (instancetype)initWithVertexArguments:(NSArray<MTLArgument *> *)va
                      fragmentArguments:(NSArray<MTLArgument *> *)fa {
    self = [super init];
    if (!self) return nil;
    _vArgs = [va copy] ?: @[];
    _fArgs = [fa copy] ?: @[];
    return self;
}
- (NSArray<MTLArgument *> *)vertexArguments { return _vArgs; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fArgs; }
- (NSArray<MTLArgument *> *)vertexBuiltInArguments { return @[]; }
- (NSArray<MTLArgument *> *)fragmentBuiltInArguments { return @[]; }
- (NSArray<MTLArgument *> *)tileArguments { return @[]; }
- (NSArray<MTLArgument *> *)objectArguments { return @[]; }
- (NSArray<MTLArgument *> *)meshArguments { return @[]; }
- (NSArray<id<MTLBinding>> *)vertexBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_vArgs; }
- (NSArray<id<MTLBinding>> *)fragmentBindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_fArgs; }
- (NSArray<id<MTLBinding>> *)tileBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSArray<id<MTLBinding>> *)objectBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSArray<id<MTLBinding>> *)meshBindings API_AVAILABLE(macos(13.0)) { return @[]; }
- (NSUInteger)postVertexDumpStride { return 0u; }
- (NSArray *)postVertexDumpElements { return @[]; }
- (NSArray *)inferredInputs { return @[]; }
- (NSArray *)constantSamplerUniqueIdentifiers { return @[]; }
- (NSArray *)constantSamplerDescriptors { return @[]; }
- (NSDictionary *)performanceStatistics { return nil; }
- (GarnetReflectionUsageFlags)usageFlags { GarnetReflectionUsageFlags f = { 0 }; return f; }
- (NSData *)vertexPluginReturnData { return nil; }
- (NSData *)fragmentPluginReturnData { return nil; }
- (NSData *)meshPluginReturnData { return nil; }
- (NSData *)objectPluginReturnData { return nil; }
- (NSData *)pluginReturnData { return nil; }
RDNA4_DNR(RDNA4AirRenderPipelineReflection)
@end

@interface RDNA4AirComputePipelineReflection : MTLComputePipelineReflection {
    NSArray<MTLArgument *> *_cArgs;
}
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args;
@end

@implementation RDNA4AirComputePipelineReflection
- (instancetype)initWithArguments:(NSArray<MTLArgument *> *)args {
    self = [super init];
    if (!self) return nil;
    _cArgs = [args copy] ?: @[];
    return self;
}
- (NSArray<MTLArgument *> *)arguments { return _cArgs; }
- (NSArray<MTLArgument *> *)builtInArguments { return @[]; }
- (NSArray<id<MTLBinding>> *)bindings API_AVAILABLE(macos(13.0)) { return (NSArray<id<MTLBinding>> *)_cArgs; }
- (NSArray *)constantSamplerUniqueIdentifiers { return @[]; }
- (NSArray *)constantSamplerDescriptors { return @[]; }
- (NSDictionary *)performanceStatistics { return nil; }
- (GarnetReflectionUsageFlags)usageFlags { GarnetReflectionUsageFlags f = { 0 }; return f; }
- (NSData *)pluginReturnData { return nil; }
RDNA4_DNR(RDNA4AirComputePipelineReflection)
@end

static MTLDataType gm_glir_to_mtl_dtype(garnet_glir_data_type_t dt) {
    switch (dt) {
    case GARNET_GLIR_DTYPE_STRUCT: return MTLDataTypeStruct;
    case GARNET_GLIR_DTYPE_FLOAT:  return MTLDataTypeFloat;
    case GARNET_GLIR_DTYPE_FLOAT2: return MTLDataTypeFloat2;
    case GARNET_GLIR_DTYPE_FLOAT3: return MTLDataTypeFloat3;
    case GARNET_GLIR_DTYPE_FLOAT4: return MTLDataTypeFloat4;
    case GARNET_GLIR_DTYPE_HALF:   return MTLDataTypeHalf;
    case GARNET_GLIR_DTYPE_HALF2:  return MTLDataTypeHalf2;
    case GARNET_GLIR_DTYPE_HALF3:  return MTLDataTypeHalf3;
    case GARNET_GLIR_DTYPE_HALF4:  return MTLDataTypeHalf4;
    case GARNET_GLIR_DTYPE_INT:    return MTLDataTypeInt;
    case GARNET_GLIR_DTYPE_INT2:   return MTLDataTypeInt2;
    case GARNET_GLIR_DTYPE_INT3:   return MTLDataTypeInt3;
    case GARNET_GLIR_DTYPE_INT4:   return MTLDataTypeInt4;
    case GARNET_GLIR_DTYPE_UINT:   return MTLDataTypeUInt;
    case GARNET_GLIR_DTYPE_UINT2:  return MTLDataTypeUInt2;
    case GARNET_GLIR_DTYPE_UINT3:  return MTLDataTypeUInt3;
    case GARNET_GLIR_DTYPE_UINT4:  return MTLDataTypeUInt4;
    case GARNET_GLIR_DTYPE_SHORT:  return MTLDataTypeShort;
    case GARNET_GLIR_DTYPE_USHORT: return MTLDataTypeUShort;
    case GARNET_GLIR_DTYPE_CHAR:   return MTLDataTypeChar;
    case GARNET_GLIR_DTYPE_UCHAR:  return MTLDataTypeUChar;
    default:                       return MTLDataTypeNone;
    }
}

static MTLTextureType gm_glir_to_mtl_textype(garnet_glir_tex_type_t tt) {
    switch (tt) {
    case GARNET_GLIR_TEX_1D:          return MTLTextureType1D;
    case GARNET_GLIR_TEX_1D_ARRAY:    return MTLTextureType1DArray;
    case GARNET_GLIR_TEX_2D_ARRAY:    return MTLTextureType2DArray;
    case GARNET_GLIR_TEX_2D_MS:       return MTLTextureType2DMultisample;
    case GARNET_GLIR_TEX_CUBE:        return MTLTextureTypeCube;
    case GARNET_GLIR_TEX_CUBE_ARRAY:  return MTLTextureTypeCubeArray;
    case GARNET_GLIR_TEX_3D:          return MTLTextureType3D;
    case GARNET_GLIR_TEX_2D_MS_ARRAY: return MTLTextureType2DMultisampleArray;
    case GARNET_GLIR_TEX_BUFFER:      return MTLTextureTypeTextureBuffer;
    default:                          return MTLTextureType2D;
    }
}

static MTLArgumentAccess gm_glir_to_mtl_access(garnet_glir_access_t a) {
    switch (a) {
    case GARNET_GLIR_ACCESS_READ_WRITE: return MTLArgumentAccessReadWrite;
    case GARNET_GLIR_ACCESS_WRITE:      return MTLArgumentAccessWriteOnly;
    default:                            return MTLArgumentAccessReadOnly;
    }
}
#pragma clang diagnostic pop

#endif
