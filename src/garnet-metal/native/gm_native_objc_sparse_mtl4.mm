// SPDX-License-Identifier: MIT
// MTL4CommandQueue sparse mapping operations. commit:count: returns only after the GPU has
// finished, so these take effect at once, in queue order.
#import "gm_native_objc_mtl4.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_texture.h"

#include <vector>

using gm::native::mtl::SparseResource;
using gm::native::mtl::SparseTileRequest;

namespace {

[[noreturn]] void invalid(NSString *why) {
    [NSException raise:NSInvalidArgumentException format:@"Metal 4 sparse mapping: %@", why];
    __builtin_unreachable();
}

std::shared_ptr<SparseResource> sparse_of(id resource, Class kind, GarnetDevice *device) {
    if (![resource isKindOfClass:kind] || [(GarnetNativeTexture *)resource device] != device)
        invalid(@"resource is not of this device");
    auto res = [resource gmSparse];
    if (!res) invalid(@"resource is not sparse");
    return res;
}

GarnetNativeHeap *heap_of(id heap) {
    if (heap && ![heap isKindOfClass:GarnetNativeHeap.class]) invalid(@"invalid heap");
    return heap;
}

bool is_map(MTLSparseTextureMappingMode mode) {
    if (mode != MTLSparseTextureMappingModeMap && mode != MTLSparseTextureMappingModeUnmap)
        invalid(@"invalid mapping mode");
    return mode == MTLSparseTextureMappingModeMap;
}

void check(NSError *error) {
    if (!error) return;
    if (error.code == 5) invalid(error.localizedDescription);
    [NSException raise:NSInternalInconsistencyException
                format:@"Metal 4 sparse mapping failed: %@", error.localizedDescription];
}

} // namespace

@implementation GarnetNativeMTL4CommandQueue (SparseMappings)

- (void)updateTextureMappings:(id)texture
                         heap:(nullable id)heap
                   operations:(const MTL4UpdateSparseTextureMappingOperation *)operations
                        count:(NSUInteger)count {
    if (!count) return;
    [self gmWaitUntilIdle]; /* earlier work still uses the old mappings */
    if (!operations) invalid(@"operations is null");
    const auto res = sparse_of(texture, GarnetNativeTexture.class, self.device);
    std::vector<SparseTileRequest> requests;
    for (NSUInteger i = 0; i < count; ++i) {
        const auto &op = operations[i];
        uint64_t heapTile = op.heapOffset;
        if (!gm::native::mtl::append_sparse_region(*res, op.textureRegion, op.textureLevel, op.textureSlice,
                                                   is_map(op.mode), &heapTile, requests))
            invalid(@"tile region outside the texture");
    }
    check(gm::native::mtl::update_sparse_tiles(*res, heap_of(heap), requests));
}

- (void)updateBufferMappings:(id)buffer
                        heap:(nullable id)heap
                  operations:(const MTL4UpdateSparseBufferMappingOperation *)operations
                       count:(NSUInteger)count {
    if (!count) return;
    [self gmWaitUntilIdle]; /* earlier work still uses the old mappings */
    if (!operations) invalid(@"operations is null");
    const auto res = sparse_of(buffer, GarnetNativeBuffer.class, self.device);
    std::vector<SparseTileRequest> requests;
    for (NSUInteger i = 0; i < count; ++i) {
        const auto &op = operations[i];
        uint64_t heapTile = op.heapOffset;
        if (!gm::native::mtl::append_sparse_range(*res, op.bufferRange, is_map(op.mode), &heapTile, requests))
            invalid(@"tile range outside the buffer");
    }
    check(gm::native::mtl::update_sparse_tiles(*res, heap_of(heap), requests));
}

- (void)copyTextureMappingsFromTexture:(id)source
                             toTexture:(id)destination
                            operations:(const MTL4CopySparseTextureMappingOperation *)operations
                                 count:(NSUInteger)count {
    if (!count) return;
    [self gmWaitUntilIdle]; /* earlier work still uses the old mappings */
    if (!operations) invalid(@"operations is null");
    const auto from = sparse_of(source, GarnetNativeTexture.class, self.device);
    const auto to = sparse_of(destination, GarnetNativeTexture.class, self.device);
    std::vector<SparseTileRequest> src, dst;
    for (NSUInteger i = 0; i < count; ++i) {
        const auto &op = operations[i];
        const MTLRegion target = {op.destinationOrigin, op.sourceRegion.size};
        if (!gm::native::mtl::append_sparse_region(*from, op.sourceRegion, op.sourceLevel, op.sourceSlice, false,
                                                   nullptr, src) ||
            !gm::native::mtl::append_sparse_region(*to, target, op.destinationLevel, op.destinationSlice, false,
                                                   nullptr, dst))
            invalid(@"tile region outside a texture");
    }
    check(gm::native::mtl::copy_sparse_tiles(*from, src, *to, dst));
}

- (void)copyBufferMappingsFromBuffer:(id)source
                            toBuffer:(id)destination
                          operations:(const MTL4CopySparseBufferMappingOperation *)operations
                               count:(NSUInteger)count {
    if (!count) return;
    [self gmWaitUntilIdle]; /* earlier work still uses the old mappings */
    if (!operations) invalid(@"operations is null");
    const auto from = sparse_of(source, GarnetNativeBuffer.class, self.device);
    const auto to = sparse_of(destination, GarnetNativeBuffer.class, self.device);
    std::vector<SparseTileRequest> src, dst;
    for (NSUInteger i = 0; i < count; ++i) {
        const auto &op = operations[i];
        if (!gm::native::mtl::append_sparse_range(*from, op.sourceRange, false, nullptr, src) ||
            !gm::native::mtl::append_sparse_range(*to, NSMakeRange(op.destinationOffset, op.sourceRange.length),
                                                  false, nullptr, dst))
            invalid(@"tile range outside a buffer");
    }
    check(gm::native::mtl::copy_sparse_tiles(*from, src, *to, dst));
}

@end
