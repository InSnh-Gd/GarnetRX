// SPDX-License-Identifier: MIT
#import "gm_native_objc_sparse.h"
#include "gm_native_sparse_image.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_texture.h"
#include "gm_native_sparse_sync.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>

using namespace gm::native;
using gm::native::mtl::make_native_objc_error;

namespace {
struct SparsePool {
    std::mutex mutex;
    std::vector<uint8_t> used;
    bool quarantined = false;
};

struct TileRange {
    MTLRegion region;
    NSUInteger level;
    NSUInteger slice;
};

using Bindings = std::map<uint64_t, uint32_t>;

// A tail consumes one contiguous run. Ordinary tiles can use fragmented pages.
bool plan(const SparseTextureLayout &layout, const std::vector<TileRange> &ranges, bool map,
          std::vector<uint8_t> &used, Bindings &bindings, std::vector<SparseTileUpdateRequest> &ops) {
    uint64_t remaining = kSparseMaxTrackedTiles;
    size_t freeHint = 0;
    for (const auto &range : ranges) {
        const auto &r = range.region;
        if (range.slice || range.level >= layout.desc.mipmap_levels ||
            range.level > layout.first_mip_in_tail || r.origin.z || r.size.depth != 1 ||
            !r.size.width || !r.size.height) return false;
        const auto &lv = layout.levels[range.level];
        const uint32_t width = lv.in_mip_tail ? 1 : lv.tiles_x;
        const uint32_t height = lv.in_mip_tail ? 1 : lv.tiles_y;
        if (r.origin.x >= width || r.origin.y >= height || r.size.width > width - r.origin.x ||
            r.size.height > height - r.origin.y || r.size.width * r.size.height > remaining) return false;
        remaining -= r.size.width * r.size.height;
        const size_t pages = lv.in_mip_tail ? layout.tail_pages_per_slice : 1;
        for (uint32_t y = r.origin.y; y < r.origin.y + r.size.height; ++y) {
            for (uint32_t x = r.origin.x; x < r.origin.x + r.size.width; ++x) {
                const uint64_t index = lv.in_mip_tail ? layout.tiles_per_slice :
                    lv.first_tile_index + uint64_t(y) * width + x;
                auto it = bindings.find(index);
                if (map == (it != bindings.end())) continue;
                SparseTileUpdateRequest op;
                op.mip_level = range.level;
                op.origin_x = x;
                op.origin_y = y;
                op.width = op.height = 1;
                if (map) {
                    auto slot = std::search_n(used.begin() + freeHint, used.end(), pages, uint8_t(0));
                    if (slot == used.end()) return false;
                    const size_t offset = slot - used.begin();
                    std::fill_n(slot, pages, 1);
                    if (pages == 1) freeHint = offset + 1;
                    bindings.emplace(index, offset);
                    op.use_explicit_heap_offset = true;
                    op.explicit_heap_offset = uint64_t(offset) * layout.page_size_bytes;
                } else {
                    op.mode = SparseMapMode::Unmap;
                    std::fill_n(used.begin() + it->second, pages, 0);
                    bindings.erase(it);
                }
                ops.push_back(op);
            }
        }
    }
    return true;
}
static bool sparse_swizzle_valid(MTLTextureSwizzleChannels s) {
    return s.red <= MTLTextureSwizzleAlpha && s.green <= MTLTextureSwizzleAlpha &&
           s.blue <= MTLTextureSwizzleAlpha && s.alpha <= MTLTextureSwizzleAlpha;
}

static bool sparse_swizzle_is_identity(MTLTextureSwizzleChannels s) {
    return s.red == MTLTextureSwizzleRed && s.green == MTLTextureSwizzleGreen &&
           s.blue == MTLTextureSwizzleBlue && s.alpha == MTLTextureSwizzleAlpha;
}

static MTLTextureSwizzle sparse_compose_ch(MTLTextureSwizzleChannels parent,
                                           MTLTextureSwizzle view) {
    switch (view) {
    case MTLTextureSwizzleRed:   return parent.red;
    case MTLTextureSwizzleGreen: return parent.green;
    case MTLTextureSwizzleBlue:  return parent.blue;
    case MTLTextureSwizzleAlpha: return parent.alpha;
    default:                     return view;
    }
}

static SwizzleChannel sparse_to_ch(MTLTextureSwizzle s) {
    switch (s) {
    case MTLTextureSwizzleZero:  return SwizzleChannel::Zero;
    case MTLTextureSwizzleOne:   return SwizzleChannel::One;
    case MTLTextureSwizzleRed:   return SwizzleChannel::Red;
    case MTLTextureSwizzleGreen: return SwizzleChannel::Green;
    case MTLTextureSwizzleBlue:  return SwizzleChannel::Blue;
    case MTLTextureSwizzleAlpha: return SwizzleChannel::Alpha;
    default:                     return SwizzleChannel::Red;
    }
}

} // namespace

@interface GarnetNativeSparseTexture ()
- (instancetype)initWithHeap:(GarnetNativeSparseHeap *)heap pool:(SparsePool *)pool
                  descriptor:(MTLTextureDescriptor *)desc error:(NSError **)error;
- (NSError *)apply:(const std::vector<TileRange> &)ranges map:(BOOL)map;
@end

@implementation GarnetNativeSparseHeap {
    SparsePool _pool;
}
- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device descriptor:(id)descriptor error:(NSError **)error {
    self = [super initWithCore:core device:device descriptor:descriptor error:error];
    if (!self) return nil;
    const NSUInteger page = self.gmSparsePageSizeBytes;
    if (!page || self.size / page > kSparseMaxHeapPages) return nil;
    _pool.used.resize(self.size / page);
    return self;
}
- (NSUInteger)usedSize {
    std::lock_guard<std::mutex> lock(_pool.mutex);
    return _pool.quarantined ? self.size :
        std::count(_pool.used.begin(), _pool.used.end(), 1) * self.gmSparsePageSizeBytes;
}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    const NSUInteger available = self.size - self.usedSize;
    return alignment ? available - available % alignment : available;
}
- (id)gmNewSparseTextureWithDescriptor:(id)descriptor error:(NSError **)error {
    return [[GarnetNativeSparseTexture alloc] initWithHeap:self pool:&_pool descriptor:descriptor error:error];
}
@end

@implementation GarnetNativeSparseTexture {
    SparsePool *_pool;
    SparseTextureLayout _layout;
    std::shared_ptr<NativeSparseImage> _image;
    uint64_t _baseVA;
    GarnetNativeSparseTexture *_parent;
    NSUInteger _firstLevel;
    NSUInteger _levelCount;
    Bindings _bindings;
    std::unique_ptr<NativeSparseQueue> _queue;
    MTLTextureUsage _usage;
    MTLTextureSwizzleChannels _swizzle;
}
- (instancetype)initWithHeap:(GarnetNativeSparseHeap *)heap pool:(SparsePool *)pool
                  descriptor:(MTLTextureDescriptor *)td error:(NSError **)error {
    self = [super init];
    if (!self) return nil;
    if (error) *error = nil;
    if (![td isKindOfClass:MTLTextureDescriptor.class]) {
        if (error) *error = make_native_objc_error(5, @"sparse texture requires MTLTextureDescriptor");
        return nil;
    }
    if (td.storageMode != MTLStorageModePrivate || td.textureType != MTLTextureType2D ||
        td.pixelFormat != MTLPixelFormatRGBA8Unorm || td.sampleCount != 1 ||
        td.arrayLength != 1 || td.depth != 1) {
        if (error) {
            *error = make_native_objc_error(
                1, @"UNSUPPORTED: sparse texture requires private 2D RGBA8Unorm sampleCount=1 array=1 depth=1");
        }
        return nil;
    }
    if (td.width > kSparseMaxTextureDim || td.height > kSparseMaxTextureDim ||
        td.mipmapLevelCount > kSparseMaxMipLevels || td.cpuCacheMode != heap.cpuCacheMode ||
        (td.usage & ~(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite))) {
        if (error) {
            *error = make_native_objc_error(
                5, @"sparse texture descriptor exceeds dimension/mip/usage limits or mismatches heap cache mode");
        }
        return nil;
    }
    GarnetDevice *device = heap.device;
    if (!device) {
        if (error) *error = make_native_objc_error(2, @"sparse heap device has been released");
        return nil;
    }
    auto core = [device gmDeviceCore];
    if (!core || !core->runner) {
        if (error) *error = make_native_objc_error(2, @"sparse texture runner is unavailable");
        return nil;
    }
    SparseTextureDesc desc;
    desc.width = td.width;
    desc.height = td.height;
    desc.mipmap_levels = td.mipmapLevelCount;
    desc.page_size = heap.gmSparsePageSizeBytes == 16384 ? SparsePageSize::Size16KiB : SparsePageSize::Size64KiB;
    std::string err;
    auto vm = std::make_unique<NativeSparseMapping>();
    // The aliasing pointer owns the parent heap, never a second copy of its BO.
    auto backing = std::shared_ptr<const NativeBuffer>(&[heap gmBackingBO], [heap](const NativeBuffer *) {
        (void)heap;
    });
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        _image = std::make_shared<NativeSparseImage>();
        if (!_image->init(core->surfaceCtx, desc, err) ||
            !init_sparse_image_mapping(*vm, *core->runner, desc, _image, backing, err)) {
            if (error) *error = make_native_objc_error(4, @(err.c_str()));
            return nil;
        }
    }
    _layout = vm->table()->layout();
    _baseVA = vm->table()->virtual_va_base();
    _levelCount = td.mipmapLevelCount;
    _heap = heap;
    _pool = pool;
    _usage = td.usage;
    _swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                             MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
    _queue = std::make_unique<NativeSparseQueue>(std::move(vm), *core->runner);
    return self;
}
- (void)dealloc {
    if (!_queue) return;
    std::lock_guard<std::mutex> lock(_pool->mutex);
    std::string error;
    if (!_queue->close(error)) {
        _pool->quarantined = true;
        return;
    }
    for (const auto &[tile, offset] : _bindings) {
        size_t pages = tile == _layout.tiles_per_slice ? _layout.tail_pages_per_slice : 1;
        std::fill_n(_pool->used.begin() + offset, pages, 0);
    }
}
- (GarnetDevice *)device { return _heap.device; }
- (BOOL)isSparse { return YES; }
- (NSUInteger)firstMipmapInTail { return _layout.first_mip_in_tail; }
- (NSUInteger)tailSizeInBytes { return _layout.tail_size_in_bytes; }
- (NSUInteger)width { return std::max(1u, _layout.desc.width >> _firstLevel); }
- (NSUInteger)height { return std::max(1u, _layout.desc.height >> _firstLevel); }
- (NSUInteger)depth { return 1; }
- (NSUInteger)arrayLength { return 1; }
- (NSUInteger)sampleCount { return 1; }
- (NSUInteger)mipmapLevelCount { return _levelCount; }
- (MTLTextureType)textureType { return MTLTextureType2D; }
- (MTLPixelFormat)pixelFormat { return MTLPixelFormatRGBA8Unorm; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLStorageMode)storageMode { return _heap.storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _heap.cpuCacheMode; }
- (MTLResourceOptions)resourceOptions { return _heap.resourceOptions; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _heap.hazardTrackingMode; }
- (GarnetNativeSparseTexture *)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _firstLevel; }
- (NSUInteger)parentRelativeSlice { return 0; }
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type
                              levels:(NSRange)levels slices:(NSRange)slices
                             swizzle:(MTLTextureSwizzleChannels)swizzle {
    if (!sparse_swizzle_valid(swizzle)) return nil;
    if (format != self.pixelFormat || type != self.textureType || slices.location || slices.length != 1 ||
        !levels.length || levels.location >= _levelCount || levels.length > _levelCount - levels.location)
        return nil;
    const bool identity = sparse_swizzle_is_identity(swizzle);
    if (!identity && !(_usage & MTLTextureUsageShaderRead)) return nil;
    GarnetNativeSparseTexture *view = [GarnetNativeSparseTexture new];
    view->_parent = _parent ?: self;
    view->_heap = _heap;
    view->_pool = _pool;
    view->_image = _image;
    view->_layout = _layout;
    view->_baseVA = _baseVA;
    view->_firstLevel = _firstLevel + levels.location;
    view->_levelCount = levels.length;
    view->_usage = identity ? _usage : (_usage & ~(MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget));
    view->_swizzle = MTLTextureSwizzleChannelsMake(
        sparse_compose_ch(_swizzle, swizzle.red),
        sparse_compose_ch(_swizzle, swizzle.green),
        sparse_compose_ch(_swizzle, swizzle.blue),
        sparse_compose_ch(_swizzle, swizzle.alpha));
    return view;
}
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type
                              levels:(NSRange)levels slices:(NSRange)slices {
    return [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices
                                       swizzle:MTLTextureSwizzleChannelsMake(
                                                   MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                                   MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha)];
}
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)format {
    return [self newTextureViewWithPixelFormat:format textureType:self.textureType
                                        levels:NSMakeRange(0, _levelCount) slices:NSMakeRange(0, 1)];
}
- (BOOL)gmBuildSqImgRsrc:(uint32_t *)words error:(NSError **)error {
    auto core = [self.device gmDeviceCore];
    if (!core || !_image || !_baseVA) return NO;
    NativeTextureViewDesc view;
    view.first_level = _firstLevel;
    view.level_count = _levelCount;
    view.allow_dcc = false;
    view.swizzle.r = sparse_to_ch(_swizzle.red);
    view.swizzle.g = sparse_to_ch(_swizzle.green);
    view.swizzle.b = sparse_to_ch(_swizzle.blue);
    view.swizzle.a = sparse_to_ch(_swizzle.alpha);
    std::string err;
    if (!core->surfaceCtx.build_image_descriptor(_image->surface, _baseVA, view, words, err)) {
        if (error) *error = make_native_objc_error(4, @(err.c_str()));
        return NO;
    }
    return YES;
}
- (SparsePool *)gmPool { return _pool; }
- (NativeSparseQueue *)gmQueue { return _queue.get(); }
- (NSUInteger)allocatedSize {
    if (_parent) return _parent.allocatedSize;
    std::lock_guard<std::mutex> lock(_pool->mutex);
    const auto extra = _bindings.count(_layout.tiles_per_slice) ? _layout.tail_pages_per_slice - 1 : 0;
    return (_bindings.size() + extra) * _layout.page_size_bytes;
}
- (NSError *)apply:(const std::vector<TileRange> &)ranges map:(BOOL)map {
    std::lock_guard<std::mutex> lock(_pool->mutex);
    if (_parent) return make_native_objc_error(5, @"sparse mapping requires a base texture");
    if (_pool->quarantined) return make_native_objc_error(4, @"sparse heap is quarantined");
    auto used = _pool->used;
    auto bindings = _bindings;
    std::vector<SparseTileUpdateRequest> ops;
    if (!plan(_layout, ranges, map, used, bindings, ops))
        return make_native_objc_error(5, @"invalid sparse region or exhausted heap");
    if (ops.empty()) return nil;
    std::string err;
    if (map) {
        // Clear newly assigned physical storage before publishing its VA.
        // Repeated mappings never reach this loop and retain their contents.
        GarnetDevice *device = self.device;
        if (!device) return make_native_objc_error(4, @"device unavailable");
        auto core = [device gmDeviceCore];
        if (!core || !core->runner) return make_native_objc_error(4, @"device unavailable");
        const uint64_t base = [_heap gmBackingBO].gpu_va;
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        std::vector<NativeComputeRunner::NativeSdmaFillSpec> fills;
        for (const auto &op : ops) {
            const uint64_t bytes = op.mip_level == _layout.first_mip_in_tail
                ? _layout.tail_size_in_bytes : _layout.page_size_bytes;
            fills.push_back({base + op.explicit_heap_offset, bytes, 0});
            if (fills.size() < 256 && &op != &ops.back()) continue;
            auto result = core->runner->run_sdma_const_fills(fills);
            if (!result.ok) {
                _pool->quarantined = true;
                // A failed wait can leave writes in flight without a ticket.
                (void)CFBridgingRetain(_heap);
                return make_native_objc_error(4, @(result.error.c_str()));
            }
            fills.clear();
        }
    }
    if (!_queue->update(ops.data(), ops.size(), err)) {
        // Failed rollback can leave new PTEs live. Never recycle a possible alias.
        _pool->quarantined = true;
        return make_native_objc_error(4, @(err.c_str()));
    }
    _pool->used.swap(used);
    _bindings.swap(bindings);
    return nil;
}

// Copy one resident physical page, without treating a tile as a linear pixel array.
- (BOOL)gmTransferPageAtLevel:(NSUInteger)level x:(NSUInteger)x y:(NSUInteger)y
                       buffer:(GarnetNativeBuffer *)buffer upload:(BOOL)upload {
    std::lock_guard<std::mutex> lock(_pool->mutex);
    GarnetDevice *device = self.device;
    if (!device || _pool->quarantined || ![buffer isKindOfClass:GarnetNativeBuffer.class] ||
        buffer.device != device || buffer.isAliasable || buffer.length < _layout.page_size_bytes ||
        level >= _layout.desc.mipmap_levels || level > _layout.first_mip_in_tail) return NO;
    const auto &lv = _layout.levels[level];
    if (lv.in_mip_tail ? (x || y) : (x >= lv.tiles_x || y >= lv.tiles_y)) return NO;
    const uint64_t index = lv.in_mip_tail ? _layout.tiles_per_slice : lv.first_tile_index + y * lv.tiles_x + x;
    if (!_bindings.count(index)) return NO;
    auto core = [device gmDeviceCore];
    std::lock_guard<std::mutex> runnerLock(core->runnerMutex);
    std::string error;
    bool ok = _queue->submit(NativeSparseQueue::Engine::Sdma,
        [&](const auto &table, const auto &opts, uint64_t &ticket, std::string &err) {
            std::vector<NativeComputeRunner::NativeSdmaCopySpec> copies;
            const uint64_t page = _layout.page_size_bytes;
            if (!_image->spans(index * page, page, [&](uint64_t relative, uint64_t offset, uint64_t bytes) {
                const uint64_t va = table.virtual_va_base() + offset;
                const uint64_t other = buffer.gpuAddress + relative;
                copies.push_back({upload ? other : va, upload ? va : other, bytes});
                return true;
            })) return false;
            auto result = core->runner->run_sdma_copies_async(copies, opts.timeout_ns, ticket);
            err = result.error;
            return result.ok;
        }, error);
    if (!_queue->drain(error)) {
        _pool->quarantined = true;
        // The external endpoint must also outlive an unconfirmed transfer.
        (void)CFBridgingRetain(buffer);
        return NO;
    }
    return ok;
}
@end

// Use the existing blit encoder's command-buffer slot and fence generations.
namespace gm::native::mtl {
NativeSubmitResult submit_sparse_images(const std::vector<GarnetNativeSparseTexture *> &textures,
                                        const std::function<NativeSubmitResult()> &submit, uint64_t &ticket) {
    // Lock distinct heaps in a stable order through submission and ticket publication.
    // Views of one texture share its queue. No runner lock is held while retiring old work.
    std::set<SparsePool *> pools;
    std::set<NativeSparseQueue *> queues;
    for (auto tex : textures) {
        auto base = tex.parentTexture ?: tex;
        pools.insert([base gmPool]);
        queues.insert([base gmQueue]);
    }
    NativeSubmitResult res;
    std::vector<std::unique_lock<std::mutex>> locks;
    for (auto pool : pools) {
        locks.emplace_back(pool->mutex);
        if (pool->quarantined) {
            res.error = "sparse heap is quarantined";
            return res;
        }
    }
    for (auto queue : queues)
        if (!queue->drain(res.error)) return res;
    res = submit();
    for (auto queue : queues) {
        std::string err;
        bool ok = queue->submit(NativeSparseQueue::Engine::Compute,
            [&](const auto &, const auto &, uint64_t &pending, std::string &) {
                pending = ticket;
                return res.ok && ticket != 0;
            }, err);
        if (!ok) {
            for (auto pool : pools) pool->quarantined = true;
            res.ok = false;
            if (res.error.empty()) res.error = err.empty() ? "unconfirmed sparse submission" : err;
        }
    }
    return res;
}
} // namespace gm::native::mtl

__attribute__((visibility("hidden")))
@interface GarnetNativeResourceStateEncoder : NSObject
@property(nonatomic, strong) GarnetNativeBlitCommandEncoder *slot;
@property(nonatomic, strong) GarnetNativeCommandBuffer *command;
@property(nonatomic, copy) NSString *label;
@end

@implementation GarnetNativeResourceStateEncoder
- (id)device { return _command.device; }
- (NSUInteger)getType { return 4u; }
/* Debug groups only label captures; there is no GPU-visible effect. */
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    [_slot endEncoding];
    _slot = nil;
    _command = nil;
}
- (void)updateFence:(id)fence { [_slot updateFence:fence]; }
- (void)waitForFence:(id)fence { [_slot waitForFence:fence]; }

- (void)updateTextureMappings:(id)texture mode:(MTLSparseTextureMappingMode)mode
                     regions:(const MTLRegion *)regions mipLevels:(const NSUInteger *)levels
                      slices:(const NSUInteger *)slices numRegions:(NSUInteger)count {
    if (!_command || !count) return;
    if (![texture isKindOfClass:GarnetNativeSparseTexture.class] ||
        [(GarnetNativeSparseTexture *)texture device] != _command.device ||
        (mode != MTLSparseTextureMappingModeMap && mode != MTLSparseTextureMappingModeUnmap) ||
        !regions || !levels || !slices || count > kSparseMaxTrackedTiles) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid sparse mapping request")];
        return;
    }
    std::vector<TileRange> ranges;
    ranges.reserve(count);
    for (NSUInteger i = 0; i < count; ++i)
        ranges.push_back({regions[i], levels[i], slices[i]});
    [_command gmAppendExternalBatch:^NSError * {
        return [(GarnetNativeSparseTexture *)texture apply:ranges map:mode == MTLSparseTextureMappingModeMap];
    }];
}
- (void)updateTextureMapping:(id)texture mode:(MTLSparseTextureMappingMode)mode
                     region:(MTLRegion)region mipLevel:(NSUInteger)level slice:(NSUInteger)slice {
    [self updateTextureMappings:texture mode:mode regions:&region mipLevels:&level slices:&slice numRegions:1];
}
- (void)updateTextureMapping:(id)texture mode:(MTLSparseTextureMappingMode)mode
              indirectBuffer:(GarnetNativeBuffer *)buffer indirectBufferOffset:(NSUInteger)offset {
    if (!_command) return;
    if (![texture isKindOfClass:GarnetNativeSparseTexture.class] ||
        [(GarnetNativeSparseTexture *)texture device] != _command.device ||
        (mode != MTLSparseTextureMappingModeMap && mode != MTLSparseTextureMappingModeUnmap) ||
        ![buffer isKindOfClass:GarnetNativeBuffer.class] || buffer.device != _command.device ||
        buffer.storageMode != MTLStorageModeShared || (offset & 3) ||
        offset > buffer.length || sizeof(uint32_t) > buffer.length - offset) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid indirect sparse mapping")];
        return;
    }
    [_command gmAppendExternalBatch:^NSError * {
        if (buffer.isAliasable || !buffer.contents)
            return make_native_objc_error(5, @"indirect mapping buffer unavailable");
        const auto *bytes = static_cast<const uint8_t *>(buffer.contents) + offset;
        uint32_t count;
        std::memcpy(&count, bytes, sizeof(count));
        if (!count) return nil;
        const size_t available = buffer.length - offset - sizeof(count);
        if (count > kSparseMaxTrackedTiles || count > available / sizeof(MTLMapIndirectArguments))
            return make_native_objc_error(5, @"truncated indirect sparse mappings");
        std::vector<TileRange> ranges;
        ranges.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            MTLMapIndirectArguments args;
            std::memcpy(&args, bytes + sizeof(count) + i * sizeof(args), sizeof(args));
            const auto region = MTLRegionMake3D(args.regionOriginX, args.regionOriginY, args.regionOriginZ,
                                                args.regionSizeWidth, args.regionSizeHeight, args.regionSizeDepth);
            ranges.push_back({region, args.mipMapLevel, args.sliceId});
        }
        return [(GarnetNativeSparseTexture *)texture apply:ranges map:mode == MTLSparseTextureMappingModeMap];
    }];
}
@end

@implementation GarnetNativeCommandBuffer (SparseResources)
- (id)resourceStateCommandEncoder {
    GarnetNativeBlitCommandEncoder *slot = [self blitCommandEncoder];
    if (!slot) return nil;
    GarnetNativeResourceStateEncoder *encoder = [GarnetNativeResourceStateEncoder new];
    encoder.slot = slot;
    encoder.command = self;
    return encoder;
}
@end

@implementation GarnetNativeTexture (SparseResources)
- (BOOL)isSparse { return NO; }
@end
