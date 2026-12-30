#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "garnet_m2vrt_bind.h"

int main(void) {
    /* 1. Vertex-pulling shader (no [[stage_in]], 0 set attributes): omit orphan layouts */
    assert(rdna4x_v4_should_forward_vertex_layouts(0u, 0) == 0);

    /* 2. Vertex shader WITH [[stage_in]], 0 set attributes: MUST forward so m2v rejects invalid layout */
    assert(rdna4x_v4_should_forward_vertex_layouts(0u, 1) == 1);

    /* 3. Descriptor with >=1 set attributes, regardless of stage_in: MUST forward for check_layouts() */
    assert(rdna4x_v4_should_forward_vertex_layouts(1u, 0) == 1);
    assert(rdna4x_v4_should_forward_vertex_layouts(1u, 1) == 1);
    assert(rdna4x_v4_should_forward_vertex_layouts(8u, 1) == 1);

    /* 4. Validate resulting empty descriptor is cleanly accepted by ABI validator */
    rdna4x_v4_vertex_descriptor_t empty_vd;
    memset(&empty_vd, 0, sizeof(empty_vd));
    empty_vd.struct_size = (uint32_t)sizeof(empty_vd);
    assert(rdna4x_v4_vertex_descriptor_validate(&empty_vd, 0) == 0);

    printf("PASS: test-empty-vdesc-layout (all 4 forward-policy cases + ABI validate)\n");
    return 0;
}
