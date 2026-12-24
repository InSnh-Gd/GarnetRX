// SPDX-License-Identifier: MIT
#pragma once

#include "gm_native_sparse_pages.h"
#include "gm_native_sparse_prt.h"
#include <functional>
#include <memory>

namespace gm::native {
class NativeComputeRunner;
struct NativeBuffer;

// The caller serializes updates and retires GPU users before changing mappings.
class NativeSparseMapping {
public:
    // The callback owns the reservation and backing storage until final CLEAR.
    using Submit = std::function<int(const NativeVmVaOp &)>;
    NativeSparseMapping() = default;
    NativeSparseMapping(const NativeSparseMapping &) = delete;
    NativeSparseMapping &operator=(const NativeSparseMapping &) = delete;
    ~NativeSparseMapping();

    bool init(NativeComputeRunner &, const SparseTextureDesc &,
              std::shared_ptr<const NativeBuffer> heap, std::string &error);
    bool init_with_backend(const SparseTextureDesc &, uint64_t base, uint32_t handle,
                           uint64_t heap_bytes, Submit submit, std::string &error);
    bool update(const SparseTileUpdateRequest *requests, size_t count, std::string &error);
    bool update_tail(uint32_t slice, bool map, std::string &error);
    bool recover(std::string &error);
    bool close(std::string &error);
    const NativeSparsePageTableManager *table() const { return ready_ ? &table_ : nullptr; }

private:
    NativeSparsePageTableManager table_;
    std::vector<uint32_t> pages_;
    std::unique_ptr<Submit> submit_;
    bool ready_ = false;
    bool apply(NativeSparsePageTableManager &&next, SparseBatchPlanResult &&plan, std::string &error);
    bool issue(const NativeVmVaOp &op, std::string &error);
    NativeVmVaOp whole(uint32_t operation) const;
};

struct NativeSparseVa;

/* The VA-operation backend of a SparsePages table over `range`; it keeps the range alive.
 * Empty on failure. */
SparsePages::Submit make_sparse_vm_submit(NativeComputeRunner &, std::shared_ptr<const NativeSparseVa> range,
                                          std::string &error);
} // namespace gm::native
