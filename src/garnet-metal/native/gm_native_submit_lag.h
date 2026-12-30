/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace gm::native {

/* Command buffers whose commitAndWaitUntilSubmitted returned before the submission. Their own
 * queue keeps them in order; a commit on another queue waits for them, because the call promises
 * that later work is submitted later. A lagging command buffer never waits for an event and only
 * follows other lagging ones, so that wait always ends. */
class SubmitLagTracker {
public:
    uint64_t begin(const void *queue) {
        std::lock_guard<std::mutex> lock(mu_);
        lagging_.push_back({queue, ++last_});
        count_.store(lagging_.size(), std::memory_order_release);
        return last_;
    }

    void end(uint64_t ticket) {
        std::lock_guard<std::mutex> lock(mu_);
        lagging_.erase(std::remove_if(lagging_.begin(), lagging_.end(),
                                      [ticket](const Entry &e) { return e.ticket == ticket; }),
                       lagging_.end());
        count_.store(lagging_.size(), std::memory_order_release);
        cv_.notify_all();
    }

    /* Everything `pending` counts in the queue is lagging too. */
    bool may_follow(const void *queue, uint64_t pending) const {
        std::lock_guard<std::mutex> lock(mu_);
        return pending == static_cast<uint64_t>(std::count_if(
                              lagging_.begin(), lagging_.end(), [queue](const Entry &e) { return e.queue == queue; }));
    }

    void wait_other_queues(const void *queue) {
        if (count_.load(std::memory_order_acquire) == 0u) return;
        std::unique_lock<std::mutex> lock(mu_);
        const uint64_t limit = last_;
        cv_.wait(lock, [&] {
            return std::none_of(lagging_.begin(), lagging_.end(),
                                [&](const Entry &e) { return e.queue != queue && e.ticket <= limit; });
        });
    }

private:
    struct Entry {
        const void *queue;
        uint64_t ticket;
    };
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<Entry> lagging_;
    uint64_t last_ = 0u;
    std::atomic<size_t> count_{0u};
};

inline SubmitLagTracker &submit_lag_tracker() {
    static SubmitLagTracker *tracker = new SubmitLagTracker; /* outlives late commits at exit */
    return *tracker;
}

} // namespace gm::native
