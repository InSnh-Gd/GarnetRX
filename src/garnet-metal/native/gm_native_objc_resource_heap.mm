/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#import "gm_native_objc_resource_heap.h"

#import "gm_native_objc_objects.h"
#import "gm_native_objc_sparse.h"
#import "gm_native_objc_texture.h"

#import <objc/runtime.h>

#include <algorithm>
#include <cstring>

namespace gm::native::mtl {

/* Reads return zero and writes are dropped: no address is involved. */
static constexpr uint32_t kNullDescriptor[8] = {0u, 0u, 0u, 0x80000000u, 0u, 0u, 0u, 0u};

static gm::native::MultiRingFence submitted_fence(const GarnetDeviceCore &core) {
    return {
        core.lastSubmittedComputeSeq.load(std::memory_order_acquire),
        core.lastSubmittedSdmaSeq.load(std::memory_order_acquire),
        core.lastSubmittedGfxSeq.load(std::memory_order_acquire),
        core.lastSubmittedGfxCompSeq.load(std::memory_order_acquire),
    };
}

static gm::native::MultiRingFence completed_fence(const GarnetDeviceCore &core) {
    return {
        core.runner ? core.runner->completed_seq() : 0ull,
        core.runner ? core.runner->completed_sdma_seq() : 0ull,
        core.gfxRunner ? core.gfxRunner->completed_seq() : 0ull,
        core.gfxRunner ? core.gfxRunner->completed_comp_seq() : 0ull,
    };
}

void ResourceHeap::mirror(uint32_t slot, const uint32_t desc[8]) {
    /* The newest backing belongs to heap_; older ones keep their last entry as clamp target. */
    for (size_t i = 0u; i + 1u < backings_.size(); ++i) {
        if (slot + 1u < backings_[i].count)
            std::memcpy(static_cast<uint32_t *>(backings_[i].bo.cpu) + size_t{slot} * 8u, desc, 32u);
    }
}

bool ResourceHeap::alloc(GarnetDeviceCore &core, const uint32_t desc[8], uint64_t &out_id,
                         std::string &out_error) {
    if (!alloc_range(core, 1u, out_id, out_error)) return false;
    if (write(out_id, desc)) return true;
    out_error = "resource heap write failed";
    free(out_id);
    return false;
}

bool ResourceHeap::write(uint64_t id, const uint32_t desc[8]) {
    const uint32_t slot = static_cast<uint32_t>(id);
    std::lock_guard<std::mutex> lock(mu_);
    if (!slot || slot >= generation_.size() || retiring_[slot] ||
        generation_[slot] != static_cast<uint32_t>(id >> 32) ||
        !heap_.write_descriptor(slot, desc)) return false;
    mirror(slot, desc);
    std::atomic_thread_fence(std::memory_order_release);
    return true;
}

bool ResourceHeap::alloc_range(GarnetDeviceCore &core, uint32_t count, uint64_t &out_base,
                               std::string &out_error) {
    if (!count || count >= kMaxCount) {
        out_error = "resource heap range size";
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mu_);
        core_ = &core;
    }
    reclaim(core);
    for (;;) {
        uint32_t have = 0u;
        {
            std::lock_guard<std::mutex> lock(mu_);
            uint32_t first = 0u;
            if (heap_.is_initialized() && heap_.alloc_range(count, first)) {
                /* One generation for the whole range keeps the IDs consecutive. */
                const auto begin = generation_.begin() + first;
                const uint32_t generation = *std::max_element(begin, begin + count);
                std::fill(begin, begin + count, generation);
                for (uint32_t i = first; i < first + count; ++i) mirror(i, kNullDescriptor);
                out_base = (static_cast<uint64_t>(generation) << 32) | first;
                return true;
            }
            have = heap_.is_initialized() ? heap_.heap_count() : 0u;
        }
        if (have == kMaxCount) {
            out_error = "resource heap is full";
            return false;
        }
        /* Allocate outside mu_: a resource may be released by a thread that holds runnerMutex. */
        const uint64_t need = (uint64_t{have} + count + 2u * kCountUnit) / kCountUnit * kCountUnit;
        const uint32_t want = static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(have ? uint64_t{have} * 2u : kFirstCount, need), kMaxCount));
        NativeBuffer bo{};
        std::lock_guard<std::mutex> run(core.runnerMutex);
        if (!core.runner || !core.runner->is_initialized() ||
            !core.runner->alloc_buffer(uint64_t{want} * 32u, false, bo, out_error) || !bo.cpu) {
            if (bo.gpu_va) core.runner->free_buffer(bo);
            if (out_error.empty()) out_error = "resource heap allocation failed";
            return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        const uint32_t now = heap_.is_initialized() ? heap_.heap_count() : 0u;
        if (now != have) {
            core.runner->free_buffer(bo); /* Another thread grew it first. */
            continue;
        }
        auto *cpu = static_cast<uint32_t *>(bo.cpu);
        uint32_t reserved = 1u;
        const bool ok = have ? heap_.grow(cpu, bo.gpu_va, want)
                             : heap_.init(cpu, bo.gpu_va, want, 8u, kNullDescriptor, out_error) &&
                                   heap_.alloc_slot(reserved) && reserved == 0u;
        if (!ok) {
            core.runner->free_buffer(bo);
            if (out_error.empty()) out_error = "resource heap setup failed";
            return false;
        }
        generation_.resize(want, 1u);
        retiring_.resize(want, 0u);
        backings_.push_back({bo, want});
        std::atomic_thread_fence(std::memory_order_release);
        user_value_.store(bo.gpu_va | (static_cast<uint64_t>(want / kCountUnit) << 48),
                          std::memory_order_release);
    }
}

void ResourceHeap::free(uint64_t id) {
    GarnetDeviceCore *core = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        core = core_;
    }
    if (core) free(*core, id);
}

void ResourceHeap::reclaim(GarnetDeviceCore &core) {
    const auto completed = completed_fence(core);
    std::lock_guard<std::mutex> lock(mu_);
    uint32_t drained = 0u;
    while (drained < kRetireDrainBudget && !retired_.empty() &&
           retired_.front().first.satisfied_by(completed)) {
        const uint32_t slot = retired_.front().second;
        retired_.pop_front();
        if (slot < retiring_.size() && retiring_[slot] && heap_.free_slot(slot)) {
            retiring_[slot] = 0u;
            mirror(slot, kNullDescriptor);
        }
        ++drained;
    }
}

void ResourceHeap::free(GarnetDeviceCore &core, uint64_t id) {
    reclaim(core);
    const uint32_t slot = static_cast<uint32_t>(id);
    const auto fence = submitted_fence(core);
    {
        std::lock_guard<std::mutex> lock(mu_);
        const uint32_t generation = static_cast<uint32_t>(id >> 32);
        if (!slot || slot >= generation_.size() || generation_[slot] != generation || retiring_[slot]) return;
        if (!heap_.write_descriptor(slot, kNullDescriptor)) return;
        ++generation_[slot];
        retiring_[slot] = 1u;
        retired_.emplace_back(fence, slot);
        std::atomic_thread_fence(std::memory_order_release);
    }
    reclaim(core);
}

uint64_t RetiredHeapIds::begin_use() {
    std::lock_guard<std::mutex> lock(mu_);
    ++users_[epoch_];
    return epoch_;
}

void RetiredHeapIds::end_use(GarnetDeviceCore &core, ResourceHeap &heap, uint64_t use) {
    std::vector<uint64_t> done;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = users_.find(use);
        if (it == users_.end()) return;
        if (--it->second == 0u) users_.erase(it);
        while (!retired_.empty() && (users_.empty() || retired_.front().first < users_.begin()->first)) {
            done.push_back(retired_.front().second);
            retired_.pop_front();
        }
    }
    for (uint64_t id : done) heap.free(core, id);
}

void RetiredHeapIds::retire(GarnetDeviceCore &core, ResourceHeap &heap, uint64_t id) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!users_.empty()) {
            retired_.emplace_back(epoch_++, id);
            return;
        }
    }
    heap.free(core, id);
}

void ResourceHeap::destroy(NativeComputeRunner &runner) {
    std::lock_guard<std::mutex> lock(mu_);
    user_value_.store(0ull, std::memory_order_release);
    core_ = nullptr;
    retired_.clear();
    retiring_.clear();
    for (auto &b : backings_) runner.free_buffer(b.bo);
    backings_.clear();
}

} // namespace gm::native::mtl

/* Associated with the resource; returns the slot when the resource goes away. */
@interface GarnetNativeHeapSlot : NSObject {
@public
    std::weak_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::shared_ptr<gm::native::mtl::RetiredHeapIds> _retired; /* textures of an MTLHeap */
    uint64_t _rid;
}
@end
@implementation GarnetNativeHeapSlot
- (void)dealloc {
    auto core = _core.lock();
    if (!core) return;
    if (_retired) _retired->retire(*core, core->resourceHeap, _rid);
    else core->resourceHeap.free(*core, _rid);
}
@end

@interface GarnetNativeHeapUse : NSObject {
@public
    std::weak_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    std::shared_ptr<gm::native::mtl::RetiredHeapIds> _retired;
    uint64_t _use;
}
@end
@implementation GarnetNativeHeapUse
- (void)dealloc {
    if (auto core = _core.lock()) _retired->end_use(*core, core->resourceHeap, _use);
}
@end

namespace gm::native::mtl {

id begin_heap_use(const std::shared_ptr<GarnetDeviceCore> &core, const std::shared_ptr<RetiredHeapIds> &retired) {
    GarnetNativeHeapUse *use = [GarnetNativeHeapUse new];
    use->_core = core;
    use->_retired = retired;
    use->_use = retired->begin_use();
    return use;
}

uint64_t resource_heap_id(const std::shared_ptr<GarnetDeviceCore> &core, id object) {
    static char key;
    if (!core || !object) return 0ull;
    @synchronized(object) {
        GarnetNativeHeapSlot *slot = objc_getAssociatedObject(object, &key);
        if (slot) return slot->_rid;
        uint32_t desc[8] = {};
        NSError *error = nil;
        if ([object isKindOfClass:GarnetNativeSamplerState.class]) {
            [static_cast<GarnetNativeSamplerState *>(object) gmCopySqImgSamp:desc];
        } else if (![static_cast<GarnetNativeTexture *>(object) gmBuildSqImgRsrc:desc error:&error]) {
            NSLog(@"GarnetMetal: no resource ID for texture: %@", error.localizedDescription);
            return 0ull;
        }
        uint64_t rid = 0ull;
        std::string err;
        if ([object isKindOfClass:GarnetNativeSamplerState.class]) {
            const std::array<uint32_t, 4> words = {desc[0], desc[1], desc[2], desc[3]};
            {
                std::lock_guard<std::mutex> lock(core->imageMutex);
                auto it = core->samplerIds.find(words);
                if (it != core->samplerIds.end()) return it->second;
            }
            /* alloc() may take runnerMutex, so it runs without imageMutex. */
            if (!core->resourceHeap.alloc(*core, desc, rid, err)) {
                NSLog(@"GarnetMetal: no resource ID: %s", err.c_str());
                return 0ull;
            }
            std::lock_guard<std::mutex> lock(core->imageMutex);
            auto [it, inserted] = core->samplerIds.emplace(words, rid);
            if (!inserted) {
                core->resourceHeap.free(*core, rid); /* Another thread added the same sampler first. */
                return it->second;
            }
            if (!core->samplerObjects) core->samplerObjects = [NSMutableDictionary dictionary];
            core->samplerObjects[@(rid)] = [static_cast<GarnetNativeSamplerState *>(object) gmStandIn];
            return rid;
        }
        if (!core->resourceHeap.alloc(*core, desc, rid, err)) {
            NSLog(@"GarnetMetal: no resource ID: %s", err.c_str());
            return 0ull;
        }
        slot = [GarnetNativeHeapSlot new];
        slot->_core = core;
        slot->_rid = rid;
        id owner = [static_cast<GarnetNativeTexture *>(object) heap];
        if ([owner isKindOfClass:GarnetNativeHeap.class]) slot->_retired = [static_cast<GarnetNativeHeap *>(owner) gmRetiredIds];
        {
            std::lock_guard<std::mutex> lock(core->imageMutex);
            if (!core->images) core->images = [NSMapTable strongToWeakObjectsMapTable];
            [core->images setObject:object forKey:@(rid)];
        }
        objc_setAssociatedObject(object, &key, slot, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return rid;
    }
}

id resource_heap_object(GarnetDeviceCore &core, uint64_t rid) {
    if (!rid) return nil;
    std::lock_guard<std::mutex> lock(core.imageMutex);
    return core.samplerObjects[@(rid)] ?: [core.images objectForKey:@(rid)];
}

} // namespace gm::native::mtl
