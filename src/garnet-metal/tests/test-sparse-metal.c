/*
 * test-sparse-metal.c - C11 behavioral tests for garnet_sparse.h:
 * 64 KiB GFX12 PRT tile shapes, sparse capability gating, page size validation
 * (64 KiB native, 16 KiB fail-closed), and format lookup.
 */
#include "garnet_sparse.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* 1. Capability gating: requires sparse_binding + sparse_residency_image_2d. */
    rdna4dc_metal3_caps caps = { 0 };
    assert(!rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2D, 1u));
    assert(rdna4sp_tile_size_in_bytes(&caps) == 0u);

    caps.sparse_binding = 1u;
    caps.sparse_residency_image_2d = 1u;
    caps.sparse_residency_image_3d = 1u;
    caps.sparse_residency_4_samples = 1u;
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2D, 1u));
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_3D, 1u));
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2DMS, 4u));
    assert(!rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2DMS, 8u));

    /* 2. Native GFX12 PRT tile granularity is strictly 64 KiB (16 KiB fails closed). */
    assert(rdna4sp_tile_size_in_bytes(&caps) == RDNA4SP_TILE_BYTES);
    assert(rdna4sp_tile_size_in_bytes_for_page_size(&caps, RDNA4SP_PAGE_SIZE_64) == RDNA4SP_TILE_BYTES);
    assert(rdna4sp_tile_size_in_bytes_for_page_size(&caps, RDNA4SP_PAGE_SIZE_16) == 0u);

    /* 3. Vulkan standard 64 KiB sparse block shapes for uncompressed & BC formats. */
    rdna4sp_size sz;
    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_RGBA8Unorm, 1u, &sz));
    assert(sz.width == 128u && sz.height == 128u && sz.depth == 1u);
    assert(sz.width * sz.height * 4u == RDNA4SP_TILE_BYTES);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_RGBA16Float, 1u, &sz));
    assert(sz.width == 128u && sz.height == 64u && sz.depth == 1u);
    assert(sz.width * sz.height * 8u == RDNA4SP_TILE_BYTES);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_BC7_RGBAUnorm, 1u, &sz));
    assert(sz.width == 256u && sz.height == 256u && sz.depth == 1u);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_3D, RDNA4SP_PF_R32Float, 1u, &sz));
    assert(sz.width == 32u && sz.height == 32u && sz.depth == 16u);
    assert(sz.width * sz.height * sz.depth * 4u == RDNA4SP_TILE_BYTES);

    /* BC format with MSAA is invalid. */
    assert(!rdna4sp_tile_size_for_format(RDNA4TD_MTL_2DMS, RDNA4SP_PF_BC7_RGBAUnorm, 4u, &sz));

    /* Empty intersections stay empty. Neither endpoint may wrap. */
    const rdna4sp_size tile = { 16, 8, 1 };
    rdna4sp_region r = { { 3, 4, 0 }, { 5, 2, 1 } };
    assert(rdna4sp_convert_pixel_regions_to_tiles(&r, &r, tile, RDNA4SP_ALIGN_INWARD, 1));
    assert(r.origin.x == 1 && r.origin.y == 1 && !r.size.width && !r.size.height);
    r = (rdna4sp_region){ { UINT64_MAX - 16, 0, 0 }, { 16, 8, 1 } };
    assert(rdna4sp_convert_pixel_regions_to_tiles(&r, &r, tile, RDNA4SP_ALIGN_OUTWARD, 1));
    assert(r.origin.x == UINT64_MAX / 16 - 1 && r.size.width == 2);
    assert(!rdna4sp_convert_tile_regions_to_pixels(&r, &r, tile, 1));
    r.origin.x = UINT64_MAX;
    assert(!rdna4sp_convert_pixel_regions_to_tiles(&r, &r, tile, RDNA4SP_ALIGN_OUTWARD, 1));
    assert(!rdna4sp_convert_tile_regions_to_pixels(&r, &r, tile, 1));
    assert(!rdna4sp_convert_tile_regions_to_pixels(&r, &r, (rdna4sp_size){ 0, 1, 1 }, 1));

    printf("PASS test-sparse-metal\n");
    return 0;
}
