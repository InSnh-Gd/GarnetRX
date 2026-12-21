// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

@interface NSObject (SparseRegionProbe)
+ (id)createDefaultDeviceWithError:(NSError **)error;
@end

static BOOL equalRegion(MTLRegion a, MTLRegion b) {
    return a.origin.x == b.origin.x && a.origin.y == b.origin.y && a.origin.z == b.origin.z &&
           a.size.width == b.size.width && a.size.height == b.size.height && a.size.depth == b.size.depth;
}

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2) return 2;
        BOOL reference = !strcmp(argv[1], "--reference");
        id<MTLDevice> device;
        if (reference) {
            device = MTLCreateSystemDefaultDevice();
        } else {
            NSBundle *bundle = [NSBundle bundleWithPath:@(argv[1])];
            NSError *error = nil;
            CHECK([bundle loadAndReturnError:&error]);
            device = [[bundle classNamed:@"GarnetDevice"] createDefaultDeviceWithError:&error];
        }
        CHECK(device);
        CHECK([device respondsToSelector:@selector(convertSparsePixelRegions:toTileRegions:withTileSize:alignmentMode:numRegions:)]);
        CHECK([device respondsToSelector:@selector(convertSparseTileRegions:toPixelRegions:withTileSize:numRegions:)]);
        MTLSize tile = MTLSizeMake(16, 8, 4);
        MTLRegion px[] = {MTLRegionMake3D(9, 5, 3, 39, 21, 12), MTLRegionMake3D(32, 8, 4, 48, 40, 8)};
        MTLRegion out[2] = {}, in[2] = {}, back[2] = {};
        [device convertSparsePixelRegions:px toTileRegions:out withTileSize:tile
                            alignmentMode:MTLSparseTextureRegionAlignmentModeOutward numRegions:2];
        [device convertSparsePixelRegions:px toTileRegions:in withTileSize:tile
                            alignmentMode:MTLSparseTextureRegionAlignmentModeInward numRegions:2];
        CHECK(equalRegion(out[0], MTLRegionMake3D(0, 0, 0, 3, 4, 4)));
        CHECK(equalRegion(in[0], MTLRegionMake3D(1, 1, 1, 2, 2, 2)));
        CHECK(equalRegion(in[1], MTLRegionMake3D(2, 1, 1, 3, 5, 2)));
        CHECK(equalRegion(in[1], out[1]));
        [device convertSparseTileRegions:in toPixelRegions:back withTileSize:tile numRegions:2];
        CHECK(equalRegion(back[0], MTLRegionMake3D(16, 8, 4, 32, 16, 8)));
        CHECK(equalRegion(back[1], px[1]));
        if (!reference) {
            MTLRegion regions[] = {MTLRegionMake2D(NSUIntegerMax, 0, 1, 1), px[1]};
            [device convertSparsePixelRegions:regions toTileRegions:regions withTileSize:tile
                                alignmentMode:MTLSparseTextureRegionAlignmentModeOutward numRegions:2];
            CHECK(equalRegion(regions[0], (MTLRegion){}));
            CHECK(equalRegion(regions[1], in[1]));
            [device convertSparsePixelRegions:px toTileRegions:regions withTileSize:tile
                                alignmentMode:(MTLSparseTextureRegionAlignmentMode)(1ull << 32) numRegions:2];
            CHECK(equalRegion(regions[0], (MTLRegion){}) && equalRegion(regions[1], (MTLRegion){}));
            regions[0] = MTLRegionMake2D(NSUIntegerMax / 16, 0, 1, 1);
            [device convertSparseTileRegions:regions toPixelRegions:regions withTileSize:tile numRegions:1];
            CHECK(equalRegion(regions[0], (MTLRegion){}));
        }
        printf("PASS sparse regions %s, aligned and partial 3D batch, inward, outward, inverse%s\n",
               reference ? "reference" : "native", reference ? "" : ", invalid inputs and in-place");
        return 0;
    }
}
