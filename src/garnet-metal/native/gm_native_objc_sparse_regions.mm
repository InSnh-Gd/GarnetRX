// SPDX-License-Identifier: MIT
#import "gm_native_objc_shell.h"
#include "garnet_sparse_regions.h"

namespace {
// Snapshot one input before writing its output so in-place batches work.
// Invalid regions become empty without discarding valid neighbors.
template <typename Convert>
void convert_regions(const MTLRegion *src, MTLRegion *dst, MTLSize tile, NSUInteger count,
                     Convert convert) {
    if (!src || !dst) return;
    const rdna4sp_size size{tile.width, tile.height, tile.depth};
    for (NSUInteger i = 0; i < count; ++i) {
        const MTLRegion &r = src[i];
        const rdna4sp_region in{{r.origin.x, r.origin.y, r.origin.z},
                                {r.size.width, r.size.height, r.size.depth}};
        rdna4sp_region out;
        const bool ok = convert(&in, &out, size);
        dst[i] = ok ? MTLRegionMake3D(out.origin.x, out.origin.y, out.origin.z,
                                      out.size.width, out.size.height, out.size.depth) : MTLRegion{};
    }
}
} // namespace

@implementation GarnetDevice (SparseRegions)
- (void)convertSparsePixelRegions:(const MTLRegion *)pixels toTileRegions:(MTLRegion *)tiles
                     withTileSize:(MTLSize)size alignmentMode:(MTLSparseTextureRegionAlignmentMode)mode
                       numRegions:(NSUInteger)count {
    convert_regions(pixels, tiles, size, count, [mode](auto in, auto out, auto tile) {
        if (mode != MTLSparseTextureRegionAlignmentModeOutward &&
            mode != MTLSparseTextureRegionAlignmentModeInward) return false;
        const auto align = mode == MTLSparseTextureRegionAlignmentModeOutward
            ? RDNA4SP_ALIGN_OUTWARD : RDNA4SP_ALIGN_INWARD;
        return rdna4sp_convert_pixel_regions_to_tiles(in, out, tile, align, 1) != 0;
    });
}
- (void)convertSparseTileRegions:(const MTLRegion *)tiles toPixelRegions:(MTLRegion *)pixels
                    withTileSize:(MTLSize)size numRegions:(NSUInteger)count {
    convert_regions(tiles, pixels, size, count, [](auto in, auto out, auto tile) {
        return rdna4sp_convert_tile_regions_to_pixels(in, out, tile, 1);
    });
}
@end
