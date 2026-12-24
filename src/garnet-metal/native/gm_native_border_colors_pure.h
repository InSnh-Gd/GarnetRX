/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_border_colors_pure.h - custom sampler border colors. A sampler names its color by index;
 * the graphics and compute queues find the table through TA_BC_BASE_ADDR and TA_CS_BC_BASE_ADDR.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_BORDER_COLORS_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_BORDER_COLORS_PURE_H

#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

namespace gm::native {

/* The sampler descriptor has 12 bits for the index. */
inline constexpr uint32_t kBorderColorCount = 4096u;
inline constexpr uint64_t kBorderColorTableBytes = kBorderColorCount * 16ull;

class BorderColorTable : public std::enable_shared_from_this<BorderColorTable> {
public:
    /* Raw 32-bit channels: the texture unit reads them as the view's format does. */
    using Color = std::array<uint32_t, 4>;

    /* Holds one table entry for as long as a sampler can be used. */
    class Ref {
    public:
        Ref(std::shared_ptr<BorderColorTable> table, uint32_t index) : table_(std::move(table)), index_(index) {}
        ~Ref() { table_->release(index_); }
        Ref(const Ref &) = delete;
        Ref &operator=(const Ref &) = delete;
        uint32_t index() const { return index_; }

    private:
        std::shared_ptr<BorderColorTable> table_;
        uint32_t index_;
    };

    explicit BorderColorTable(void *cpu) : cpu_(static_cast<uint8_t *>(cpu)) {}

    /* Equal colors share an entry. Null when the table has no room or no memory. */
    std::shared_ptr<Ref> acquire(const Color &color) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!cpu_) return nullptr;
        uint32_t index = 0u;
        if (auto it = by_color_.find(color); it != by_color_.end()) {
            index = it->second;
        } else {
            if (next_ < kBorderColorCount) {
                index = next_++;
            } else if (!free_.empty()) {
                /* The entry unused for longest, so submitted work is done with it. */
                index = free_.front();
                free_.pop_front();
            } else {
                return nullptr;
            }
            std::memcpy(cpu_ + index * 16u, color.data(), 16u);
            by_color_.emplace(color, index);
            entries_[index].color = color;
        }
        ++entries_[index].refs;
        return std::make_shared<Ref>(shared_from_this(), index);
    }

    /* The memory goes away with the runner; samplers may outlive it. */
    void detach() {
        std::lock_guard<std::mutex> lock(mu_);
        cpu_ = nullptr;
    }

private:
    void release(uint32_t index) {
        std::lock_guard<std::mutex> lock(mu_);
        Entry &e = entries_[index];
        if (--e.refs != 0u) return;
        by_color_.erase(e.color);
        free_.push_back(index);
    }

    struct Entry {
        Color    color{};
        uint32_t refs = 0u;
    };
    std::mutex mu_;
    uint8_t *cpu_ = nullptr;
    uint32_t next_ = 0u;
    std::map<Color, uint32_t> by_color_;
    std::deque<uint32_t> free_;
    std::array<Entry, kBorderColorCount> entries_{};
};

} // namespace gm::native

#endif
