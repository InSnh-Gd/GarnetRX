/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_resource_heap.h - device-wide descriptor heap behind
 * gpuResourceID. Shaders index it with the IDs stored in argument buffers.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RESOURCE_HEAP_H
#define GARNET_METAL_NATIVE_GM_NATIVE_OBJC_RESOURCE_HEAP_H

#import <Foundation/Foundation.h>

#include "gm_native_compute_runner.h"
#include "gm_native_surface.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace gm::native::mtl {

struct GarnetDeviceCore;

class ResourceHeap {
public:
    /* The heap size travels in 16 bits, in units of 16 descriptors. */
    static constexpr uint32_t kCountUnit = 16u;
    static constexpr uint32_t kFirstCount = 65536u;
    static constexpr uint32_t kMaxCount = 65535u * kCountUnit;

    /* Slot 0 is never handed out, so a zeroed argument buffer reads the null descriptor.
     * Must not be called with runnerMutex held: the backing may have to grow. */
    bool alloc(GarnetDeviceCore &core, const uint32_t desc[8], uint64_t &out_id, std::string &out_error);
    /* `count` slots whose IDs are out_base + i, holding null descriptors. Same locking rule. */
    bool alloc_range(GarnetDeviceCore &core, uint32_t count, uint64_t &out_base, std::string &out_error);
    /* Replace the descriptor of a live ID. */
    bool write(uint64_t id, const uint32_t desc[8]);
    void free(uint64_t id);
    void free(GarnetDeviceCore &core, uint64_t id);
    void reclaim(GarnetDeviceCore &core);
    void destroy(NativeComputeRunner &runner);

    /* User-data value: address in the low 48 bits, size above. While nothing has an ID, the
     * first kCountUnit entries of the zero page serve as null descriptors. */
    uint64_t user_value(uint64_t zero_page_va) const {
        const uint64_t v = user_value_.load(std::memory_order_acquire);
        return v ? v : zero_page_va | (1ull << 48);
    }

private:
    void mirror(uint32_t slot, const uint32_t desc[8]);

    static constexpr uint32_t kRetireDrainBudget = 64u;
    std::mutex mu_;
    NativeDescriptorHeap heap_;
    struct Backing { NativeBuffer bo; uint32_t count; };
    std::vector<Backing> backings_; /* Submitted work may still use an older, smaller one. */
    std::vector<uint32_t> generation_;
    std::vector<uint8_t> retiring_;
    std::deque<std::pair<gm::native::MultiRingFence, uint32_t>> retired_;
    GarnetDeviceCore *core_ = nullptr;
    std::atomic<uint64_t> user_value_{0ull};
};

/* IDs of released textures of one MTLHeap. A command that declared the heap with useHeap: may
 * still read them through an argument buffer, so they wait for the commands that began before
 * the release. */
class RetiredHeapIds {
public:
    uint64_t begin_use();
    void end_use(GarnetDeviceCore &core, ResourceHeap &heap, uint64_t use);
    void retire(GarnetDeviceCore &core, ResourceHeap &heap, uint64_t id);

private:
    std::mutex mu_;
    uint64_t epoch_ = 0ull;
    std::map<uint64_t, uint32_t> users_;               /* start epoch -> running uses */
    std::deque<std::pair<uint64_t, uint64_t>> retired_; /* release epoch, ID */
};

/* The use lasts as long as the returned object. */
id begin_heap_use(const std::shared_ptr<GarnetDeviceCore> &core, const std::shared_ptr<RetiredHeapIds> &retired);

/* Low half: heap slot. High half: reuse generation, so a stale ID never names a new resource. */
uint64_t resource_heap_id(const std::shared_ptr<GarnetDeviceCore> &core, id object);
id _Nullable resource_heap_object(GarnetDeviceCore &core, uint64_t rid);

} // namespace gm::native::mtl

#endif
