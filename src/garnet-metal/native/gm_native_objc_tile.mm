/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_tile.mm - Hidden-visibility Objective-C++ Metal Tile Shader
 * and Imageblock pipeline/encoder bridge over gm_native_tile.{h,cpp}.
 * Default-OFF via GARNET_NATIVE_TILE=1; WindowServer always disabled.
 */
#import "gm_native_objc_tile.h"
#import "gm_native_objc_render.h"
#import "gm_native_objc_render_internal.h"
#import "gm_native_objc_texture.h"
#import "gm_native_objc_vft.h"

#include "gm_native_inline_sampler.h"
#include "gm_air_to_nir.h"

#include <algorithm>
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

namespace gm::native::mtl {
MTLComputePipelineDescriptor *tile_kernel_descriptor(MTLTileRenderPipelineDescriptor *td) {
    MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = td.tileFunction;
    cd.linkedFunctions = td.linkedFunctions;
    cd.preloadedLibraries = td.preloadedLibraries;
    cd.supportAddingBinaryFunctions = td.supportAddingBinaryFunctions;
    cd.maxCallStackDepth = td.maxCallStackDepth;
    cd.binaryArchives = td.binaryArchives;
    return cd;
}
} // namespace gm::native::mtl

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

- (uint32_t)gmSampleCount {
    return _layout.sample_count ? _layout.sample_count : 1u;
}

- (BOOL)gmWriteInlineSamplers:(void *)table
                         core:(gm::native::mtl::GarnetDeviceCore &)core
                        error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    if (!table || !_computePso) return YES;
    const auto &bindings = [_computePso gmBindings];
    std::string samplerError;
    if (bindings && !gm::native::write_inline_samplers(core.surfaceCtx, *bindings, static_cast<uint8_t *>(table),
                                                       gm::native::render_detail::kStVtxStrideBase, samplerError)) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"tile inline sampler build failed: %s",
                                              samplerError.c_str()]);
        }
        return NO;
    }
    return YES;
}

- (BOOL)gmBuildTilePlanForLayout:(const gm::native::TileImageblockLayout &)layout
                         threads:(MTLSize)threads
                         outPlan:(gm::native::TilePipelinePlan &)outPlan
                           error:(NSError * _Nullable * _Nullable)error {
    if (error) *error = nil;
    outPlan = {};
    if (!_core || !_computePso) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                2, @"tile pipeline state is missing device core or compiled compute shader");
        }
        return NO;
    }
    if (threads.width == 0u || threads.height == 0u || threads.depth == 0u ||
        threads.width > UINT32_MAX || threads.height > UINT32_MAX || threads.depth > UINT32_MAX) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"dispatchThreadsPerTile dimensions invalid for tile pipeline plan");
        }
        return NO;
    }
    const uint32_t localSz[3] = {
        static_cast<uint32_t>(threads.width),
        static_cast<uint32_t>(threads.height),
        static_cast<uint32_t>(threads.depth),
    };
    gm::native::NativeCompiledKernel kern{};
    if (![_computePso gmGetKernelForLocalSize:localSz partial:NO outKernel:kern error:error]) {
        return NO;
    }

    gm_native_gpu_profile_t prof{};
    uint32_t elfMach = GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
    {
        std::lock_guard<std::mutex> runLock(_core->runnerMutex);
        if (!_core->runner || !_core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, @"compute runner unavailable for tile pipeline planning");
            }
            return NO;
        }
        prof = _core->runner->gpu_profile();
        if (const auto *ri = _core->runner->radeon_info()) {
            elfMach = (ri->family == CHIP_GFX1201) ? GM_NATIVE_EF_AMDGPU_MACH_GFX1201
                                                   : GM_NATIVE_EF_AMDGPU_MACH_GFX1200;
        }
    }

    const uint32_t kLdsAligned =
        (kern.lds_bytes + (gm::native::kTileThreadgroupMemAlignBytes - 1u)) &
        ~(gm::native::kTileThreadgroupMemAlignBytes - 1u);
    gm::native::TilePipelineDescriptor td{};
    td.tile_width = layout.tile_width;
    td.tile_height = layout.tile_height;
    td.raster_sample_count = layout.sample_count;
    td.imageblock_bytes_per_sample = layout.raw_bytes_per_sample;
    td.threadgroup_memory_bytes = std::max(layout.threadgroup_memory_bytes, kLdsAligned);
    td.max_total_threads_per_threadgroup = static_cast<uint32_t>(_maxThreads);
    td.threadgroup_size_matches_tile_size = (_matchesTileSize == YES);
    td.code_va = kern.code_va;
    td.elf_e_flags = elfMach;
    td.num_vgprs = std::max<uint32_t>(kern.num_vgprs, 1u);
    td.num_shared_vgprs = 0u;
    td.float_mode = (kern.rsrc1 >> 12u) & 0xFFu;
    td.wave_size = (kern.wave_size == 64u) ? 64u : 32u;
    td.num_user_sgprs = std::max<uint32_t>(kern.num_user_sgprs, 2u);
    td.scratch_bytes_per_wave = kern.scratch_bytes_per_wave;
    td.exec_size_bytes = kern.code_size ? kern.code_size : 256u;
    td.wgp_mode = ((kern.rsrc1 >> 29u) & 1u) != 0u;
    td.inline_buffer_mask = kern.inline_buffer_mask;
    td.uses_tg_size_sgpr = ((kern.rsrc2 >> 10u) & 1u) != 0u;
    td.has_compiled_rsrc = (kern.rsrc1 != 0u || kern.rsrc2 != 0u);
    td.compiled_rsrc1 = kern.rsrc1;
    td.compiled_rsrc2 = kern.rsrc2;
    td.compiled_rsrc3 = kern.rsrc3;
    td.compiled_lds_bytes = kern.lds_bytes;

    std::string err;
    const gm::native::TileStatus st = gm::native::plan_tile_pipeline(&prof, td, outPlan, &err);
    if (st != gm::native::TileStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, [NSString stringWithFormat:@"plan_tile_pipeline failed (%s): %s",
                                              gm::native::tile_status_name(st), err.c_str()]);
        }
        return NO;
    }
    return YES;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    return [self initWithCore:std::move(core) device:device descriptor:descriptor
                      options:MTLPipelineOptionNone error:error];
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                              options:(MTLPipelineOption)options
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

    /* Built as a kernel, so that linked functions, preloaded libraries and archives resolve the
     * same way. */
    MTLComputePipelineDescriptor *cd = gm::native::mtl::tile_kernel_descriptor(td);
    GarnetNativeComputePipelineState *cPso = static_cast<GarnetNativeComputePipelineState *>(
        [(id<MTLDevice>)device newComputePipelineStateWithDescriptor:cd
                                                           options:options & MTLPipelineOptionFailOnBinaryArchiveMiss
                                                          reflection:nil error:error]);
    if (![cPso isKindOfClass:GarnetNativeComputePipelineState.class]) {
        if (error && !*error) *error = gm::native::mtl::make_native_objc_error(3, @"tile function did not compile");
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
    uint32_t _tileW, _tileH;
    uint32_t _memoryEnds[12]; /* Threadgroup memory: end of the range given to each index */
}

- (instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                               device:(GarnetDevice *)device {
    self = [super init];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    _device = device;
    _tileW = _tileH = 16u;
    (void)[self gmPlanLayout];
    return self;
}

/* The tile size and memory come from the encoder, samples and pixel size from the pipeline. */
- (BOOL)gmPlanLayout {
    const uint32_t samples = _tilePipeline ? [_tilePipeline gmSampleCount] : 1u;
    const uint32_t bps = _tilePipeline ? [_tilePipeline gmImageblockLayout].raw_bytes_per_sample : 0u;
    gm::native::TileImageblockLayout next{};
    std::string err;
    const auto st = gm::native::plan_tile_imageblock_layout(
        _tileW, _tileH, samples, bps, *std::max_element(_memoryEnds, _memoryEnds + 12), next, &err);
    if (st == gm::native::TileStatus::Ok) {
        _layout = next;
        return YES;
    }
    [self gmFail:[NSString stringWithFormat:@"invalid tile layout (%s): %s", gm::native::tile_status_name(st),
                                            err.c_str()]];
    return NO;
}

- (NSUInteger)tileWidth { return _tileW; }
- (NSUInteger)tileHeight { return _tileH; }

- (void)setTilePipelineState:(nullable GarnetNativeTileRenderPipelineState *)pipelineState {
    _tilePipeline = pipelineState;
    if (pipelineState) (void)[self gmPlanLayout];
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    const bool isWs = gm::native::mtl::is_current_process_window_server();
    if (!gm::native::native_tile_ready(isWs, std::getenv("GARNET_NATIVE_TILE"))) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            1, @"UNSUPPORTED: setImageblockWidth:height: requires GARNET_NATIVE_TILE=1")];
        return;
    }
    const uint32_t w = _tileW, h = _tileH;
    _tileW = static_cast<uint32_t>(std::min<NSUInteger>(width, UINT32_MAX));
    _tileH = static_cast<uint32_t>(std::min<NSUInteger>(height, UINT32_MAX));
    if ([self gmPlanLayout]) return;
    _tileW = w;
    _tileH = h;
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

- (void)gmFail:(NSString *)why {
    [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(5, why)];
}

- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    GarnetNativeBuffer *bound = index < gm::native::mtl::kMaxBufferBindings ? _tileBuffers[index].buffer : nil;
    if (!bound) {
        [self gmFail:@"setTileBufferOffset needs a bound buffer"];
        return;
    }
    [self setTileBuffer:bound offset:offset atIndex:index];
}

- (void)setTileTable:(nullable id)table ofClass:(Class)cls atIndex:(NSUInteger)index {
    if (index >= gm::native::mtl::kMaxBufferBindings ||
        (table && (![table isKindOfClass:cls] || [(GarnetNativeVisibleFunctionTable *)table device] != _device))) {
        [self gmFail:@"invalid function table or acceleration structure, or index, for the tile stage"];
        return;
    }
    _tileBuffers[index] = {};
    if (!table) return;
    _tileBuffers[index].gpuVA = [(GarnetNativeVisibleFunctionTable *)table gmBaseGpuVA];
    _tileBuffers[index].length = [(id<MTLResource>)table allocatedSize];
    [_cmdBuf gmRetainInFlight:table];
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    constexpr NSUInteger kMax = gm::native::kTileMaxLdsBytes;
    if (index >= 12u || (length & 15u) || (offset & 15u) || length > kMax || offset > kMax - length) {
        [self gmFail:@"invalid tile threadgroup memory length, offset or index"];
        return;
    }
    const uint32_t previous = _memoryEnds[index];
    _memoryEnds[index] = length ? static_cast<uint32_t>(offset + length) : 0u;
    if (![self gmPlanLayout]) _memoryEnds[index] = previous;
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
    [self dispatchThreadsPerTile:threadsPerTile encoder:nil];
}

- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile
                       encoder:(nullable GarnetNativeRenderCommandEncoder *)encoder {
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
    if ([_tilePipeline threadgroupSizeMatchesTileSize] &&
        (threadsPerTile.width != _layout.tile_width ||
         threadsPerTile.height != _layout.tile_height ||
         threadsPerTile.depth != 1u)) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"dispatchThreadsPerTile must equal tile size when threadgroupSizeMatchesTileSize is YES")];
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
    if (!encoder) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"dispatchThreadsPerTile requires an active render command encoder")];
        return;
    }
    gm::native::TilePipelinePlan plan{};
    NSError *planErr = nil;
    if (![_tilePipeline gmBuildTilePlanForLayout:_layout
                                         threads:threadsPerTile
                                         outPlan:plan
                                           error:&planErr]) {
        [_cmdBuf gmRecordEncodeError:planErr ?: gm::native::mtl::make_native_objc_error(
            3, @"dispatchThreadsPerTile failed to build GFX12 tile pipeline plan")];
        return;
    }

    uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t bufLens[gm::native::mtl::kMaxBufferBindings] = {};
    NSMutableArray<GarnetNativeBuffer *> *retainedBufs = [NSMutableArray array];
    for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        bufVAs[i] = _tileBuffers[i].gpuVA;
        bufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_tileBuffers[i].length, UINT32_MAX));
        if (_tileBuffers[i].buffer) {
            [retainedBufs addObject:_tileBuffers[i].buffer];
        }
    }
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> texPairs;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_tileTextures[i]) {
            texPairs.emplace_back(i, _tileTextures[i]);
        }
    }
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> sampPairs;
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_tileSamplers[i]) {
            sampPairs.emplace_back(i, _tileSamplers[i]);
        }
    }

    gm::native::TileDispatchRequest req{};
    req.threads_per_tile[0] = static_cast<uint32_t>(threadsPerTile.width);
    req.threads_per_tile[1] = static_cast<uint32_t>(threadsPerTile.height);
    req.threads_per_tile[2] = static_cast<uint32_t>(threadsPerTile.depth);
    req.num_user_sgprs = std::max<uint32_t>(plan.num_user_sgprs, 2u);
    req.require_imageblock_barrier = true;
    req.partial_tg_requested = false;

    [encoder gmRecordTileDispatch:plan
                              req:req
                           bufVAs:bufVAs
                          bufLens:bufLens
                  retainedBuffers:retainedBufs
                         textures:texPairs
                         samplers:sampPairs
                 retainedPipeline:_tilePipeline];
}

@end
