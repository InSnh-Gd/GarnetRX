/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tile.mm - Hidden-visibility Objective-C++ Metal Tile Shader
 * and Imageblock pipeline/encoder bridge over gm_native_tile.{h,cpp}.
 * Default-OFF via GARNET_NATIVE_TILE=1; WindowServer always disabled.
 */
#import "gm_native_objc_tile.h"
#import "gm_native_objc_texture.h"

#include <cstdlib>
#include <cstring>
#include <string>

namespace {

static uint32_t tile_pixel_format_bps(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatInvalid:
        return 0u;
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint:
        return 1u;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRG8Sint:
        return 2u;
    case MTLPixelFormatR32Uint:
    case MTLPixelFormatR32Sint:
    case MTLPixelFormatR32Float:
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Snorm:
    case MTLPixelFormatRGBA8Uint:
    case MTLPixelFormatRGBA8Sint:
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatRGB10A2Uint:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatRGB9E5Float:
        return 4u;
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
        return 8u;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float:
        return 16u;
    default:
        return UINT32_MAX; /* Unknown/unsupported format: caller fails closed. */
    }
}

struct TileBufSlot {
    GarnetNativeBuffer *buffer = nil;
    uint64_t gpuVA = 0ull;
    uint64_t length = 0ull;
};

} // namespace

@implementation GarnetNativeTileRenderPipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    GarnetNativeComputePipelineState *_computePso;
    gm::native::TileImageblockLayout _layout;
    NSUInteger _maxThreads;
    NSUInteger _threadWidth;
    BOOL _matchesTileSize;
}

@synthesize device = _device;
@synthesize label = _label;
@synthesize maxTotalThreadsPerThreadgroup = _maxThreads;
@synthesize threadExecutionWidth = _threadWidth;
@synthesize threadgroupSizeMatchesTileSize = _matchesTileSize;

- (NSUInteger)imageblockMemoryLength {
    return static_cast<NSUInteger>(_layout.tile_imageblock_bytes);
}

- (const gm::native::TileImageblockLayout &)gmImageblockLayout {
    return _layout;
}

- (GarnetNativeComputePipelineState *)gmComputePipeline {
    return _computePso;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    self = [super init];
    if (!self) return nil;

    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tile_ready(isWs, std::getenv("GARNET_NATIVE_TILE"))) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                1, @"UNSUPPORTED: pure-native tile pipelines require GARNET_NATIVE_TILE=1 (disabled on WindowServer)");
        }
        return nil;
    }
    if (!core || !device || !descriptor ||
        ![descriptor isKindOfClass:[MTLTileRenderPipelineDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newRenderPipelineStateWithTileDescriptor requires a valid MTLTileRenderPipelineDescriptor");
        }
        return nil;
    }

    MTLTileRenderPipelineDescriptor *td = static_cast<MTLTileRenderPipelineDescriptor *>(descriptor);
    if (!td.tileFunction || ![td.tileFunction isKindOfClass:[GarnetNativeFunction class]] ||
        td.tileFunction.functionType != MTLFunctionTypeKernel) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"MTLTileRenderPipelineDescriptor.tileFunction must be a valid GarnetNativeFunction kernel");
        }
        return nil;
    }

    if (td.rasterSampleCount > UINT32_MAX) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"MTLTileRenderPipelineDescriptor rasterSampleCount exceeds uint32_t");
        }
        return nil;
    }
    const uint32_t samples = static_cast<uint32_t>(td.rasterSampleCount ? td.rasterSampleCount : 1u);
    uint32_t bps = 0u;
    for (NSUInteger i = 0u; i < gm::native::kTileMaxColorAttachments; ++i) {
        MTLTileRenderPipelineColorAttachmentDescriptor *att = td.colorAttachments[i];
        if (!att || att.pixelFormat == MTLPixelFormatInvalid) continue;
        const uint32_t fmtBps = tile_pixel_format_bps(att.pixelFormat);
        if (fmtBps == UINT32_MAX || bps > gm::native::kTileMaxAttachmentBytesPerSample - fmtBps) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    1, [NSString stringWithFormat:@"UNSUPPORTED: tile color attachment %lu pixelFormat=%lu",
                                                  static_cast<unsigned long>(i),
                                                  static_cast<unsigned long>(att.pixelFormat)]);
            }
            return nil;
        }
        bps += fmtBps;
    }

    std::string err;
    gm::native::TileImageblockLayout layout{};
    const gm::native::TileStatus st = gm::native::plan_tile_imageblock_layout(
        16u, 16u, samples, bps, 0u, layout, &err);
    if (st != gm::native::TileStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"invalid tile imageblock layout (%s): %s",
                                              gm::native::tile_status_name(st), err.c_str()]);
        }
        return nil;
    }

    GarnetNativeComputePipelineState *cPso =
        [[GarnetNativeComputePipelineState alloc] initWithCore:core
                                                       device:device
                                                     function:static_cast<GarnetNativeFunction *>(td.tileFunction)
                                                        error:error];
    if (!cPso) {
        return nil;
    }

    if (td.maxTotalThreadsPerThreadgroup > gm::native::kTileMaxThreadsPerThreadgroup) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"MTLTileRenderPipelineDescriptor maxTotalThreadsPerThreadgroup exceeds 1024");
        }
        return nil;
    }

    _core = std::move(core);
    _device = device;
    _computePso = cPso;
    _layout = layout;
    _matchesTileSize = td.threadgroupSizeMatchesTileSize;
    _maxThreads = td.maxTotalThreadsPerThreadgroup
                      ? td.maxTotalThreadsPerThreadgroup
                      : cPso.maxTotalThreadsPerThreadgroup;
    _threadWidth = cPso.threadExecutionWidth ? cPso.threadExecutionWidth : 32u;
    _label = td.label ? [td.label copy] : [cPso.label copy];
    return self;
}

@end

@implementation GarnetNativeTileEncoderState {
    __weak GarnetNativeCommandBuffer *_cmdBuf;
    __weak GarnetDevice *_device;
    GarnetNativeTileRenderPipelineState *_tilePipeline;
    gm::native::TileImageblockLayout _layout;
    TileBufSlot _tileBuffers[gm::native::mtl::kMaxBufferBindings];
    GarnetNativeTexture *_tileTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeSamplerState *_tileSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    _device = device;
    std::string err;
    (void)gm::native::plan_tile_imageblock_layout(16u, 16u, 1u, 0u, 0u, _layout, &err);
    return self;
}

- (void)setTilePipelineState:(nullable GarnetNativeTileRenderPipelineState *)pipelineState {
    _tilePipeline = pipelineState;
    if (pipelineState) {
        _layout = [pipelineState gmImageblockLayout];
    }
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tile_ready(isWs, std::getenv("GARNET_NATIVE_TILE"))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setImageblockWidth:height: requires GARNET_NATIVE_TILE=1")];
        return;
    }
    if (width > UINT32_MAX || height > UINT32_MAX) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setImageblockWidth:height: dimensions exceed uint32_t")];
        return;
    }
    const uint32_t samples = _layout.valid && _layout.sample_count ? _layout.sample_count : 1u;
    const uint32_t bps = _layout.valid ? _layout.raw_bytes_per_sample : 0u;
    const uint32_t tgMem = _layout.valid ? _layout.threadgroup_memory_bytes : 0u;
    std::string err;
    gm::native::TileImageblockLayout next{};
    const gm::native::TileStatus st = gm::native::plan_tile_imageblock_layout(
        static_cast<uint32_t>(width), static_cast<uint32_t>(height),
        samples, bps, tgMem, next, &err);
    if (st != gm::native::TileStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"invalid setImageblockWidth:height: (%s): %s",
                                          gm::native::tile_status_name(st), err.c_str()])];
        return;
    }
    _layout = next;
}

- (void)setTileBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= gm::native::mtl::kMaxBufferBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileBuffer index out of range")];
        return;
    }
    if (!buffer) {
        _tileBuffers[index] = {};
        return;
    }
    if (![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileBuffer requires GarnetNativeBuffer")];
        return;
    }
    GarnetNativeBuffer *nb = static_cast<GarnetNativeBuffer *>(buffer);
    if (nb.device != _device || offset > nb.length) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileBuffer device mismatch or offset out of bounds")];
        return;
    }
    _tileBuffers[index].buffer = nb;
    _tileBuffers[index].gpuVA = nb.gpuAddress + offset;
    _tileBuffers[index].length = nb.length - offset;
}

- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= gm::native::mtl::kMaxBufferBindings || (!bytes && length > 0u)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileBytes invalid arguments")];
        return;
    }
    if (length == 0u) {
        _tileBuffers[index] = {};
        return;
    }
    uint64_t va = 0ull;
    NSError *err = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes length:static_cast<uint64_t>(length) outGpuVA:va error:&err]) {
        [_cmdBuf gmRecordEncodeError:err ?: gm::native::mtl::make_native_objc_error(
            4, @"setTileBytes transient allocation failed")];
        return;
    }
    _tileBuffers[index].buffer = nil;
    _tileBuffers[index].gpuVA = va;
    _tileBuffers[index].length = static_cast<uint64_t>(length);
}

- (void)setTileTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (index >= gm::native::mtl::kGfx12MaxTexBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileTexture index out of range")];
        return;
    }
    if (!texture) {
        _tileTextures[index] = nil;
        return;
    }
    if (![texture isKindOfClass:[GarnetNativeTexture class]] ||
        static_cast<GarnetNativeTexture *>(texture).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileTexture requires matching GarnetNativeTexture")];
        return;
    }
    _tileTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}

- (void)setTileSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (index >= gm::native::mtl::kGfx12MaxSamplerBindings) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileSamplerState index out of range")];
        return;
    }
    if (!sampler) {
        _tileSamplers[index] = nil;
        return;
    }
    if (![sampler isKindOfClass:[GarnetNativeSamplerState class]] ||
        static_cast<GarnetNativeSamplerState *>(sampler).device != _device) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setTileSamplerState requires matching GarnetNativeSamplerState")];
        return;
    }
    _tileSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tile_ready(isWs, std::getenv("GARNET_NATIVE_TILE"))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: dispatchThreadsPerTile requires GARNET_NATIVE_TILE=1")];
        return;
    }
    if (!_tilePipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreadsPerTile requires an active GarnetNativeTileRenderPipelineState")];
        return;
    }
    if (threadsPerTile.width > UINT32_MAX ||
        threadsPerTile.height > UINT32_MAX ||
        threadsPerTile.depth > UINT32_MAX) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"dispatchThreadsPerTile dimensions exceed uint32_t")];
        return;
    }
    std::string err;
    const gm::native::TileStatus st = gm::native::validate_tile_dispatch_threads(
        _layout,
        static_cast<uint32_t>(threadsPerTile.width),
        static_cast<uint32_t>(threadsPerTile.height),
        static_cast<uint32_t>(threadsPerTile.depth),
        &err);
    if (st != gm::native::TileStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"dispatchThreadsPerTile rejected (%s): %s",
                                          gm::native::tile_status_name(st), err.c_str()])];
        return;
    }
    uint8_t stageTable[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES] = {};
    const gm::native::TileStatus pst =
        gm::native::pack_tile_stage_table_imageblock(stageTable, _layout, &err);
    if (pst != gm::native::TileStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, [NSString stringWithFormat:@"tile stage-table pack failed (%s): %s",
                                          gm::native::tile_status_name(pst), err.c_str()])];
        return;
    }
    /* Fail closed honestly until live GFX12 render-pass tile/imageblock lowering
     * and silicon verification are wired; never silently drop or fake success. */
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
        1, @"UNSUPPORTED: live GFX12 tile dispatch execution awaits imageblock lowering and hardware verification")];
}

@end
