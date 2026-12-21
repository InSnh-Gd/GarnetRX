// SPDX-License-Identifier: MIT
#pragma once

#include "gm_native_sparse_mapping.h"

namespace gm::native {

// The public heap allocates Metal tiles in mip order. AddrLib places the mip
// tail first and can distribute a 16 KiB Metal tail across several VM ranges.
class NativeSparseImage {
public:
    NativeSurfaceLayout surface;
    bool init(const NativeSurfaceContext &ctx, const SparseTextureDesc &desc, std::string &error);
    uint64_t virtual_bytes() const { return surface.total_size; }

    // Each run maps a consecutive part of the caller's heap range into the image.
    using Visitor = std::function<bool(uint64_t relative, uint64_t image_offset, uint64_t bytes)>;
    bool spans(uint64_t logical_offset, uint64_t bytes, const Visitor &visit) const;

private:
    std::vector<uint32_t> vm_pages_;
};

bool init_sparse_image_mapping(NativeSparseMapping &mapping, NativeComputeRunner &runner,
                               const SparseTextureDesc &desc, std::shared_ptr<const NativeSparseImage> image,
                               std::shared_ptr<const NativeBuffer> heap, std::string &error);

} // namespace gm::native
