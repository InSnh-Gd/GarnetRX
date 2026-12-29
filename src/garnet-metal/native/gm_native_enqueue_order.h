/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_ENQUEUE_ORDER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_ENQUEUE_ORDER_H

#include <algorithm>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

namespace gm::native {

/* Runs committed work in the order in which -enqueue reserved places, whichever thread commits first.
 * Work without a place joins at the end when it is committed. */
template <typename Item>
class EnqueueOrder {
public:
    uint64_t reserve() {
        std::lock_guard<std::mutex> lock(mu_);
        slots_.push_back({++last_ticket_, false, Item{}});
        return last_ticket_;
    }

    /* False: nothing is waiting, so the caller runs the item itself. True: call drain() next. */
    bool commit(uint64_t ticket, Item item) {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = find(ticket);
        if (it != slots_.end()) {
            it->ready = true;
            it->item = std::move(item);
            return true;
        }
        if (slots_.empty() && !draining_) return false;
        slots_.push_back({++last_ticket_, true, std::move(item)});
        return true;
    }

    /* A place whose command buffer failed or was released without a commit. */
    void drop(uint64_t ticket) {
        std::lock_guard<std::mutex> lock(mu_);
        const auto it = find(ticket);
        if (it != slots_.end()) slots_.erase(it);
    }

    /* Only one thread drains at a time, without the lock held; it also takes what others add meanwhile. */
    template <typename Run>
    void drain(Run &&run) {
        std::unique_lock<std::mutex> lock(mu_);
        if (draining_) return;
        draining_ = true;
        while (!slots_.empty() && slots_.front().ready) {
            Item item = std::move(slots_.front().item);
            slots_.pop_front();
            lock.unlock();
            run(item);
            item = Item{};
            lock.lock();
        }
        draining_ = false;
    }

private:
    struct Slot {
        uint64_t ticket;
        bool     ready;
        Item     item;
    };

    typename std::deque<Slot>::iterator find(uint64_t ticket) {
        return std::find_if(slots_.begin(), slots_.end(), [&](const Slot &s) { return s.ticket == ticket; });
    }

    std::mutex mu_;
    std::deque<Slot> slots_;
    uint64_t last_ticket_ = 0ull;
    bool draining_ = false;
};

} // namespace gm::native

#endif
