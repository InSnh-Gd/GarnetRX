// SPDX-License-Identifier: MIT
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_compiler.h"
#import "gm_native_objc_texture.h"
#include "gm_native_sparse_mapping.h"

#include <algorithm>
#include <cstring>
#include <set>

using namespace gm::native;
using gm::native::mtl::make_native_objc_error;
using gm::native::mtl::SparseHeapPool;
using gm::native::mtl::SparseResource;
using gm::native::mtl::SparseTileRequest;

namespace {

/* Holds the memory behind a binding, and the sparse heap slots it occupies. */
struct SparseLease {
    GarnetNativeHeap *heap = nil;
    std::shared_ptr<SparseHeapPool> pool;
    size_t first = 0, count = 0;
    ~SparseLease() {
        if (!pool) return;
        std::lock_guard<std::mutex> lock(pool->mutex);
        for (size_t i = first; i < first + count; ++i) --pool->refs[i];
    }
};

NSError *sparse_error(NSInteger code, const std::string &why) {
    return make_native_objc_error(code, [NSString stringWithUTF8String:why.c_str()]);
}

std::shared_ptr<SparseResource> reserve(std::shared_ptr<gm::native::mtl::GarnetDeviceCore> core,
                                        std::shared_ptr<SparseResource> res, SparseGeometry geometry,
                                        std::string &error) {
    std::lock_guard<std::mutex> lock(core->runnerMutex);
    res->va = core->runner->reserve_sparse_va(geometry.va_bytes, error);
    if (!res->va) return {};
    auto submit = make_sparse_vm_submit(*core->runner, res->va, error);
    if (!submit || !res->pages.init(std::move(geometry), res->va->gpu_va, std::move(submit), error)) return {};
    res->core = core;
    return res;
}

/* SDMA fills wait for completion, so the memory is clear before it is published. */
bool clear_heap_bytes(SparseResource &res, const std::vector<NativeComputeRunner::NativeSdmaFillSpec> &fills,
                      GarnetNativeHeap *heap, std::string &error) {
    std::lock_guard<std::mutex> lock(res.core->runnerMutex);
    for (size_t first = 0; first < fills.size(); first += 256) {
        const std::vector<NativeComputeRunner::NativeSdmaFillSpec> chunk(
            fills.begin() + first, fills.begin() + std::min<size_t>(fills.size(), first + 256));
        const auto result = res.core->runner->run_compute_const_fills(chunk);
        if (!result.ok) {
            (void)CFBridgingRetain(heap); /* a failed wait can leave the write in flight */
            error = result.error;
            return false;
        }
    }
    return true;
}

} // namespace

namespace gm::native::mtl {

uint64_t SparseResource::mapped_bytes() {
    std::lock_guard<std::mutex> lock(mutex);
    return pages.mapped_bytes();
}

uint32_t sparse_page_bytes(NSInteger pageSize) {
    if (pageSize == kSparsePageSize16KiB || pageSize == static_cast<NSInteger>(SparsePageSize::Size16KiB))
        return kSparsePageSize16KiB;
    if (pageSize == kSparsePageSize64KiB || pageSize == static_cast<NSInteger>(SparsePageSize::Size64KiB))
        return kSparsePageSize64KiB;
    return 0;
}

std::shared_ptr<SparseResource> make_sparse_texture(std::shared_ptr<GarnetDeviceCore> core,
                                                    const NativeTextureDesc &desc, uint32_t slices,
                                                    uint32_t pageBytes, NativeSurfaceLayout &surface,
                                                    std::string &error) {
    if (!core || !core->runner || !core->surfaceCtxReady || !pageBytes) {
        error = "sparse textures are unavailable or the page size is unsupported";
        return {};
    }
    SparseTextureDesc sparse;
    sparse.texture_type = desc.texture_type;
    sparse.pixel_format = desc.pixel_format;
    sparse.page_size = pageBytes == kSparsePageSize16KiB ? SparsePageSize::Size16KiB : SparsePageSize::Size64KiB;
    sparse.width = desc.width;
    sparse.height = desc.height;
    sparse.depth = desc.depth;
    sparse.mipmap_levels = desc.mipmap_levels;
    sparse.array_length = slices;
    sparse.sample_count = desc.sample_count;
    auto res = std::make_shared<SparseResource>();
    if (compute_sparse_texture_layout(sparse, res->layout, &error) != SparsePrtStatus::Ok) return {};
    SparseGeometry geometry;
    {
        std::lock_guard<std::mutex> lock(core->runnerMutex);
        NativeTextureDesc td = desc;
        td.sparse = true;
        td.allow_dcc = false;
        td.linear = false;
        if (!core->surfaceCtx.compute_layout(td, surface, error)) return {};
        const auto address = [&](uint32_t level, uint32_t x, uint32_t y, uint32_t z, uint32_t sample,
                                 uint64_t &offset) {
            return core->surfaceCtx.sparse_texel_offset(surface, level, x, y, offset, z, sample);
        };
        if (!build_sparse_image_geometry(res->layout, surface.total_size, address, geometry, error)) return {};
    }
    return reserve(std::move(core), std::move(res), std::move(geometry), error);
}

std::shared_ptr<SparseResource> make_sparse_buffer(std::shared_ptr<GarnetDeviceCore> core, uint64_t length,
                                                   uint32_t pageBytes, std::string &error) {
    if (!core || !core->runner) {
        error = "sparse buffers are unavailable";
        return {};
    }
    SparseGeometry geometry;
    if (!build_sparse_buffer_geometry(length, pageBytes, geometry, error)) return {};
    return reserve(std::move(core), std::make_shared<SparseResource>(), std::move(geometry), error);
}

bool append_sparse_region(const SparseResource &res, MTLRegion region, NSUInteger level, NSUInteger slice, bool map,
                          uint64_t *heapTile, std::vector<SparseTileRequest> &out) {
    const auto &g = res.pages.geometry();
    const auto &o = region.origin;
    const auto &s = region.size;
    if (level >= g.levels.size() || level > g.first_tail || slice >= g.slices || !s.width || !s.height || !s.depth)
        return false;
    const bool tail = level == g.first_tail;
    const NSUInteger w = tail ? 1 : g.levels[level].tiles_x, h = tail ? 1 : g.levels[level].tiles_y,
                     d = tail ? 1 : g.levels[level].tiles_z;
    if (o.x >= w || o.y >= h || o.z >= d || s.width > w - o.x || s.height > h - o.y || s.depth > d - o.z ||
        out.size() + s.width * s.height * s.depth > kSparseMaxTrackedTiles)
        return false;
    for (NSUInteger z = o.z; z < o.z + s.depth; ++z)
        for (NSUInteger y = o.y; y < o.y + s.height; ++y)
            for (NSUInteger x = o.x; x < o.x + s.width; ++x) {
                SparseTileRequest r;
                if (!g.tile(level, slice, x, y, z, r.tile)) return false;
                r.map = map;
                if (map && heapTile) {
                    r.explicit_offset = true;
                    r.heap_tile = *heapTile;
                    *heapTile += g.heap_tiles(r.tile);
                }
                out.push_back(r);
            }
    return true;
}

bool append_sparse_range(const SparseResource &res, NSRange tiles, bool map, uint64_t *heapTile,
                         std::vector<SparseTileRequest> &out) {
    const uint64_t count = res.pages.geometry().tile_count();
    if (!tiles.length || tiles.location >= count || tiles.length > count - tiles.location ||
        out.size() + tiles.length > kSparseMaxTrackedTiles)
        return false;
    for (NSUInteger i = 0; i < tiles.length; ++i) {
        SparseTileRequest r;
        r.tile = static_cast<uint32_t>(tiles.location + i);
        r.map = map;
        if (map && heapTile) {
            r.explicit_offset = true;
            r.heap_tile = (*heapTile)++;
        }
        out.push_back(r);
    }
    return true;
}

NSError *update_sparse_tiles(SparseResource &res, GarnetNativeHeap *heap,
                             const std::vector<SparseTileRequest> &requests) {
    std::lock_guard<std::mutex> lock(res.mutex);
    const auto &g = res.pages.geometry();
    const bool mapping = std::any_of(requests.begin(), requests.end(), [](const auto &r) { return r.map; });
    std::shared_ptr<SparseHeapPool> pool;
    const NativeBuffer *bo = nullptr;
    if (mapping) {
        if (![heap isKindOfClass:GarnetNativeHeap.class] || !heap.device || [heap.device gmDeviceCore] != res.core ||
            heap.storageMode != MTLStorageModePrivate)
            return sparse_error(5, "sparse mappings need a private heap of this device");
        pool = [heap gmSparsePool];
        if (pool && heap.gmSparsePageSizeBytes != res.page_bytes())
            return sparse_error(5, "sparse heap and resource page sizes differ");
        bo = &[heap gmBackingBO];
        if (!bo->kms_handle) return sparse_error(4, "sparse heap has no backing memory");
    }
    std::vector<SparseChange> changes;
    std::vector<NativeComputeRunner::NativeSdmaFillSpec> fills;
    std::set<uint32_t> added;
    for (const auto &r : requests) {
        if (r.tile >= g.tile_count()) return sparse_error(5, "sparse tile out of range");
        if (!r.map) {
            changes.push_back({r.tile, {}});
            added.erase(r.tile);
            continue;
        }
        const size_t need = g.heap_tiles(r.tile);
        const uint64_t page = res.page_bytes(), slots = bo->size / page;
        auto lease = std::make_shared<SparseLease>();
        lease->heap = heap;
        lease->count = need;
        if (r.explicit_offset) {
            if (r.heap_tile >= slots || need > slots - r.heap_tile)
                return sparse_error(5, "sparse heap offset out of range");
            lease->first = r.heap_tile;
            if (pool) {
                std::lock_guard<std::mutex> poolLock(pool->mutex);
                for (size_t i = lease->first; i < lease->first + need; ++i) ++pool->refs[i];
                lease->pool = pool;
            }
        } else {
            if (!pool) return sparse_error(5, "automatic placement needs a sparse heap");
            /* A tile keeps its memory, and its contents, when mapped again. */
            if (res.pages.binding(r.tile) || added.count(r.tile)) continue;
            std::lock_guard<std::mutex> poolLock(pool->mutex);
            const auto slot = std::search_n(pool->refs.begin(), pool->refs.end(), need, 0u);
            if (slot == pool->refs.end()) return sparse_error(2, "sparse heap is exhausted");
            lease->first = slot - pool->refs.begin();
            std::fill_n(slot, need, 1u);
            lease->pool = pool;
            fills.push_back({bo->gpu_va + lease->first * page, need * page, 0});
        }
        added.insert(r.tile);
        changes.push_back({r.tile, {bo->kms_handle, lease->first * page, lease}});
    }
    if (changes.empty()) return nil;
    std::string error;
    if (!clear_heap_bytes(res, fills, heap, error)) return sparse_error(4, error);
    return res.pages.apply(changes, error) ? nil : sparse_error(4, error);
}

NSError *copy_sparse_tiles(SparseResource &source, const std::vector<SparseTileRequest> &from,
                           SparseResource &destination, const std::vector<SparseTileRequest> &to) {
    if (from.size() != to.size() || source.page_bytes() != destination.page_bytes())
        return sparse_error(5, "sparse mapping copy needs equal tile counts and page sizes");
    std::vector<SparseChange> changes;
    {
        std::lock_guard<std::mutex> lock(source.mutex);
        for (size_t i = 0; i < from.size(); ++i) {
            if (source.pages.geometry().heap_tiles(from[i].tile) !=
                destination.pages.geometry().heap_tiles(to[i].tile))
                return sparse_error(5, "sparse mapping copy between tiles of different sizes");
            changes.push_back({to[i].tile, source.pages.binding(from[i].tile)});
        }
    }
    std::lock_guard<std::mutex> lock(destination.mutex);
    std::string error;
    return destination.pages.apply(changes, error) ? nil : sparse_error(4, error);
}

NSError *wait_queue_idle(GarnetDeviceCore &core, GarnetNativeCommandQueue *queue) {
    if (!queue) return nil;
    const QueueEngineState state = [queue gmEngineStateSnapshot];
    constexpr uint64_t timeout = 10000000000ull;
    std::string error;
    bool ok = true;
    if (state.last_sdma_seq) ok = core.runner->wait_sdma_seqno(state.last_sdma_seq, timeout, error);
    if (ok && state.last_compute_seq) ok = core.runner->wait_seqno(state.last_compute_seq, timeout, error);
    if (ok && (state.last_gfx_seq || state.last_gfx_comp_seq)) {
        NativeGfxRunner *gfx = nullptr;
        {
            std::lock_guard<std::mutex> lock(core.gfxMutex);
            gfx = core.gfxRunner.get();
        }
        ok = gfx != nullptr;
        if (ok && state.last_gfx_seq) ok = gfx->wait_seqno(state.last_gfx_seq, timeout, error);
        if (ok && state.last_gfx_comp_seq) ok = gfx->wait_seqno(state.last_gfx_comp_seq, timeout, error);
    }
    return ok ? nil : sparse_error(4, "queue did not become idle before a sparse mapping change: " + error);
}

} // namespace gm::native::mtl

namespace {
struct TileRange {
    MTLRegion region;
    NSUInteger level;
    NSUInteger slice;
};

NSError *update_texture(GarnetNativeTexture *texture, GarnetNativeCommandQueue *queue,
                        const std::vector<TileRange> &ranges, bool map) {
    const auto res = [texture gmSparse];
    std::vector<SparseTileRequest> requests;
    for (const auto &r : ranges)
        if (!gm::native::mtl::append_sparse_region(*res, r.region, r.level, r.slice, map, nullptr, requests))
            return sparse_error(5, "invalid sparse tile region");
    if (NSError *idle = gm::native::mtl::wait_queue_idle(*res->core, queue)) return idle;
    return gm::native::mtl::update_sparse_tiles(*res, texture.heap, requests);
}
} // namespace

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

/* Mapping changes of a sparse heap texture: the heap chooses the memory. */
- (BOOL)gmAcceptsMapping:(id)texture mode:(MTLSparseTextureMappingMode)mode {
    if ([texture isKindOfClass:GarnetNativeTexture.class] && [(GarnetNativeTexture *)texture gmSparse] &&
        [(GarnetNativeTexture *)texture device] == _command.device && [(GarnetNativeTexture *)texture heap] &&
        (mode == MTLSparseTextureMappingModeMap || mode == MTLSparseTextureMappingModeUnmap))
        return YES;
    [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid sparse mapping request")];
    return NO;
}
- (void)updateTextureMappings:(id)texture mode:(MTLSparseTextureMappingMode)mode
                     regions:(const MTLRegion *)regions mipLevels:(const NSUInteger *)levels
                      slices:(const NSUInteger *)slices numRegions:(NSUInteger)count {
    if (!_command || !count || ![self gmAcceptsMapping:texture mode:mode]) return;
    if (!regions || !levels || !slices || count > kSparseMaxTrackedTiles) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid sparse mapping request")];
        return;
    }
    std::vector<TileRange> ranges;
    ranges.reserve(count);
    for (NSUInteger i = 0; i < count; ++i)
        ranges.push_back({regions[i], levels[i], slices[i]});
    GarnetNativeCommandQueue *queue = _command.commandQueue;
    [_command gmAppendExternalBatch:^NSError * {
        return update_texture(texture, queue, ranges, mode == MTLSparseTextureMappingModeMap);
    }];
}
- (void)updateTextureMapping:(id)texture mode:(MTLSparseTextureMappingMode)mode
                     region:(MTLRegion)region mipLevel:(NSUInteger)level slice:(NSUInteger)slice {
    [self updateTextureMappings:texture mode:mode regions:&region mipLevels:&level slices:&slice numRegions:1];
}
- (void)updateTextureMapping:(id)texture mode:(MTLSparseTextureMappingMode)mode
              indirectBuffer:(GarnetNativeBuffer *)buffer indirectBufferOffset:(NSUInteger)offset {
    if (!_command || ![self gmAcceptsMapping:texture mode:mode]) return;
    if (![buffer isKindOfClass:GarnetNativeBuffer.class] || buffer.device != _command.device ||
        buffer.storageMode != MTLStorageModeShared || (offset & 3) ||
        offset > buffer.length || sizeof(uint32_t) > buffer.length - offset) {
        [_command gmRecordEncodeError:make_native_objc_error(5, @"invalid indirect sparse mapping")];
        return;
    }
    GarnetNativeCommandQueue *queue = _command.commandQueue;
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
        return update_texture(texture, queue, ranges, mode == MTLSparseTextureMappingModeMap);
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

@implementation GarnetNativeSparseHeap {
    std::shared_ptr<SparseHeapPool> _pool;
}
- (instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                      device:(GarnetDevice *)device descriptor:(id)descriptor error:(NSError **)error {
    self = [super initWithCore:core device:device descriptor:descriptor error:error];
    if (!self) return nil;
    const NSUInteger page = self.gmSparsePageSizeBytes;
    if (!page || self.size / page > kSparseMaxHeapPages) return nil;
    _pool = std::make_shared<SparseHeapPool>();
    _pool->refs.resize(self.size / page);
    return self;
}
- (std::shared_ptr<SparseHeapPool>)gmSparsePool { return _pool; }
- (NSUInteger)usedSize {
    std::lock_guard<std::mutex> lock(_pool->mutex);
    return (_pool->refs.size() - std::count(_pool->refs.begin(), _pool->refs.end(), 0u)) *
           self.gmSparsePageSizeBytes;
}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    const NSUInteger available = self.size - self.usedSize;
    return alignment ? available - available % alignment : available;
}
- (id)gmNewSparseTextureWithDescriptor:(id)descriptor error:(NSError **)error {
    GarnetDevice *device = self.device;
    if (!device) {
        if (error) *error = make_native_objc_error(2, @"sparse heap device has been released");
        return nil;
    }
    MTLTextureDescriptor *td = static_cast<MTLTextureDescriptor *>(descriptor);
    if (![td isKindOfClass:MTLTextureDescriptor.class] || td.cpuCacheMode != self.cpuCacheMode) {
        if (error) *error = make_native_objc_error(5, @"descriptor does not match the sparse heap");
        return nil;
    }
    return [[GarnetNativeTexture alloc] initSparseWithCore:[device gmDeviceCore] device:device descriptor:td
                                                      heap:self pageSize:self.gmSparsePageSizeBytes error:error];
}
@end
