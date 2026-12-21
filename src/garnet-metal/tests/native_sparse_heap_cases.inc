// SPDX-License-Identifier: MIT
static BOOL check_shared_heap(id<MTLCommandQueue> queue, id<MTLHeap> heap,
    id<MTLTexture> a, id<MTLTexture> b, NSUInteger page) {
    id<MTLTexture> textures[4] = { a, b, a, b };
    MTLSparseTextureMappingMode modes[4] = {
        MTLSparseTextureMappingModeMap, MTLSparseTextureMappingModeMap,
        MTLSparseTextureMappingModeUnmap, MTLSparseTextureMappingModeUnmap,
    };
    NSUInteger expectedPages[4] = { page, 2 * page, page, 0 };
    MTLRegion region = MTLRegionMake2D(0, 0, 1, 1);
    for (NSUInteger operation = 0; operation < 4; ++operation) {
        id<MTLCommandBuffer> commandBuffer = [queue commandBuffer];
        id<MTLResourceStateCommandEncoder> encoder = [commandBuffer resourceStateCommandEncoder];
        if (encoder == nil) return NO;
        [encoder updateTextureMapping:textures[operation] mode:modes[operation]
            region:region mipLevel:0 slice:0];
        [encoder endEncoding];
        [commandBuffer commit];
        [commandBuffer waitUntilCompleted];
        if (commandBuffer.status != MTLCommandBufferStatusCompleted ||
            heap.usedSize != expectedPages[operation])
            return NO;
    }
    return YES;
}
