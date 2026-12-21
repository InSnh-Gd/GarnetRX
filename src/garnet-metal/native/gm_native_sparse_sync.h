// SPDX-License-Identifier: MIT
#pragma once
#include "gm_native_sparse_mapping.h"
#include "gm_native_compute_runner.h"
#include <mutex>

namespace gm::native {

// A sparse resource shares one submission order across all its queues.
// Enqueue must not re-enter this resource. A nonzero ticket keeps the resource
// busy until the originating runner confirms retirement, including on errors.
class NativeSparseQueue {
public:
    enum class Engine { Compute, Sdma };
    // On a failed submission without a ticket, Wait receives zero. Only a
    // backend with independent proof of GPU idle may report success then.
    using Wait = std::function<bool(Engine, uint64_t, std::string &)>;
    using Enqueue = std::function<bool(const NativeSparsePageTableManager &,
                                       const NativeSubmitOptions &, uint64_t &, std::string &)>;
    NativeSparseQueue(std::unique_ptr<NativeSparseMapping> mapping, Wait wait);
    NativeSparseQueue(std::unique_ptr<NativeSparseMapping> mapping, NativeComputeRunner &runner);
    ~NativeSparseQueue();

    bool submit(Engine engine, const Enqueue &enqueue, std::string &error);
    bool update(const SparseTileUpdateRequest *requests, size_t count, std::string &error);
    bool update_tail(uint32_t slice, bool map, std::string &error);
    bool drain(std::string &error);
    bool close(std::string &error);
private:
    bool retire(std::string &error);
    std::mutex mutex_;
    std::unique_ptr<NativeSparseMapping> mapping_;
    Wait wait_;
    Engine engine_ = Engine::Compute;
    uint64_t ticket_ = 0;
    bool pending_ = false;
};
} // namespace gm::native
