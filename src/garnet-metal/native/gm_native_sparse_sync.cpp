// SPDX-License-Identifier: MIT
#include "gm_native_sparse_sync.h"
#include <cstdio>
#include <utility>

namespace gm::native {
NativeSparseQueue::NativeSparseQueue(std::unique_ptr<NativeSparseMapping> mapping, Wait wait)
    : mapping_(std::move(mapping)), wait_(std::move(wait)) {}

#if defined(__APPLE__) && defined(HAVE_AMDGPU_DARWIN)
NativeSparseQueue::NativeSparseQueue(std::unique_ptr<NativeSparseMapping> mapping, NativeComputeRunner &runner)
    : NativeSparseQueue(std::move(mapping), [&runner](Engine engine, uint64_t ticket, std::string &error) {
          // Runner wait helpers treat zero as already retired. A failed meta
          // submission can lose its ticket after commit, so never pass it on.
          if (!ticket) {
              error = "cannot confirm sparse GPU retirement without a sequence";
              return false;
          }
          const auto timeout = NativeSubmitOptions{}.timeout_ns;
          return engine == Engine::Sdma ? runner.wait_sdma_seqno(ticket, timeout, error)
                                       : runner.wait_seqno(ticket, timeout, error);
      }) {}
#endif

bool NativeSparseQueue::retire(std::string &error) {
    if (!mapping_ || !wait_) {
        error = "sparse queue unavailable";
        return false;
    }
    if (pending_ && !wait_(engine_, ticket_, error)) return false;
    pending_ = false;
    ticket_ = 0;
    return true;
}

bool NativeSparseQueue::submit(Engine engine, const Enqueue &enqueue, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!retire(error)) return false;
    const auto *table = mapping_->table();
    if (!enqueue || !table || (engine != Engine::Compute && engine != Engine::Sdma)) {
        error = "invalid sparse submission";
        return false;
    }
    engine_ = engine;
    // Full host-visible GL2 writeback/invalidation on both sides of compute.
    // GEM VA synchronously invalidates UTCL2 on bound and active MES VMIDs.
    NativeSubmitOptions opts;
    opts.skip_start_barrier = false;
    opts.skip_end_host_barrier = false;
    pending_ = true;
    const bool ok = enqueue(*table, opts, ticket_, error);
    if (ok && !ticket_) pending_ = false;
    return ok;
}

bool NativeSparseQueue::update(const SparseTileUpdateRequest *requests, size_t count, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    return retire(error) && mapping_->recover(error) && mapping_->update(requests, count, error);
}

bool NativeSparseQueue::update_tail(uint32_t slice, bool map, std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    return retire(error) && mapping_->recover(error) && mapping_->update_tail(slice, map, error);
}

bool NativeSparseQueue::drain(std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    return retire(error);
}

bool NativeSparseQueue::close(std::string &error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mapping_) return true;
    if (!retire(error) || !mapping_->close(error)) return false;
    mapping_.reset();
    return true;
}

NativeSparseQueue::~NativeSparseQueue() {
    std::string error;
    if (!close(error) && pending_) {
        // The GPU may still be dereferencing the VA. Do not let the mapping
        // destructor clear the page table while retirement is unconfirmed.
        std::fprintf(stderr, "Garnet: retaining in-flight sparse mapping after %s\n", error.c_str());
        (void)mapping_.release();
    }
}
} // namespace gm::native
