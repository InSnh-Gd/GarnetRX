// SPDX-License-Identifier: MIT
// Inputs for the render ICB expander parity check. The compiler test runs the
// GPU expander's NIR over them and the driver test runs the CPU reference; both
// must reach kIcbParityDigest. Keep the two copies of this file identical: it
// describes the ABI by offset so that it needs neither side's headers.
#ifndef ICB_PARITY_SCENARIO_H
#define ICB_PARITY_SCENARIO_H

#include <cstdint>
#include <cstring>
#include <vector>

namespace icb_parity {

constexpr uint32_t kIterations = 96u;
constexpr uint64_t kIcbParityDigest = 0xc49ad99531e1a374ull;

constexpr uint32_t kSlotBytes = 640u, kEntryBytes = 192u, kParamsBytes = 144u;
constexpr uint32_t kSlotDw = 384u, kTailDw = 8u;
constexpr uint64_t kSlotsVA = 0x100000000ull, kTableVA = 0x110000000ull;
constexpr uint64_t kRangeVA = 0x118000000ull, kIbVA = 0x120000000ull;
constexpr uint64_t kStagesVA = 0x130000000ull, kZeroVA = 0x140000000ull;
constexpr uint64_t kStateVA = 0x500000000ull, kTemplateVA = 0x600000000ull;

struct Case {
    std::vector<uint8_t> params, slots, table, range, state, templates;
    size_t ib_bytes = 0, stage_bytes = 0;
    uint64_t chunk_stride = 0;
    uint32_t invocations = 0;
};

struct Random {
    uint64_t x;
    uint32_t next() {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        return static_cast<uint32_t>(x >> 16);
    }
    uint32_t below(uint32_t n) { return next() % n; }
};

template <typename T> inline void put(std::vector<uint8_t> &b, size_t off, T v) {
    std::memcpy(b.data() + off, &v, sizeof(v));
}

inline Case make_case(uint32_t iteration) {
    Random r{0x9E3779B97F4A7C15ull ^ (uint64_t(iteration) * 0x2545F4914F6CDD1Dull + 1u)};
    Case c;
    const uint32_t max = 1u + r.below(20u), per = 2u + r.below(8u), npso = 1u + r.below(4u);
    const uint32_t stride = r.below(2u) ? 768u : 6144u;
    const uint32_t flags = (r.below(3u) == 0u ? 1u : 0u) |  /* inherit pipeline */
                           (r.below(3u) == 0u ? 2u : 0u) |  /* inherit buffers */
                           (r.below(3u) == 0u ? 4u : 0u);   /* indirect range */
    const bool indirect = (flags & 4u) != 0u;
    const uint32_t location = indirect ? 0u : r.below(max);
    const uint32_t length = indirect ? 0u : 1u + r.below(max - location);
    const uint32_t count = indirect ? max : length;
    const uint32_t chunks = (count + per - 1u) / per;
    const uint32_t cap = (chunks > 1u ? per : count) * kSlotDw + (chunks > 1u ? kTailDw : 0u);
    c.chunk_stride = (uint64_t(cap) * 4u + 255u) & ~uint64_t(255u);
    c.ib_bytes = chunks * c.chunk_stride;
    c.stage_bytes = size_t(count) * 2u * stride;
    c.invocations = count;

    c.params.assign(kParamsBytes, 0u);
    put<uint32_t>(c.params, 0, 0x4E494342u);
    put<uint32_t>(c.params, 4, flags);
    put<uint32_t>(c.params, 8, location);
    put<uint32_t>(c.params, 12, length);
    put<uint32_t>(c.params, 16, max);
    put<uint32_t>(c.params, 20, chunks > 1u ? per : count);
    put<uint32_t>(c.params, 24, npso);
    put<uint32_t>(c.params, 28, r.below(npso));
    put<uint32_t>(c.params, 32, kSlotDw);
    put<uint32_t>(c.params, 36, chunks);
    put<uint32_t>(c.params, 40, cap);
    put<uint32_t>(c.params, 44, 1u + r.below(3u)); /* draw, indexed draw */
    put<uint64_t>(c.params, 48, kSlotsVA);
    put<uint64_t>(c.params, 56, kTableVA);
    put<uint64_t>(c.params, 64, indirect ? kRangeVA : 0ull);
    put<uint64_t>(c.params, 72, kIbVA);
    put<uint64_t>(c.params, 80, c.ib_bytes);
    put<uint64_t>(c.params, 88, kStagesVA);
    put<uint64_t>(c.params, 96, kZeroVA);
    put<uint32_t>(c.params, 108, 0x000C0000u);
    put<uint32_t>(c.params, 112, 2u);
    put<uint32_t>(c.params, 116, 32u);
    put<uint32_t>(c.params, 120, stride);

    c.slots.assign(size_t(max) * kSlotBytes, 0u);
    for (uint32_t i = 0; i < max; ++i) {
        const size_t s = size_t(i) * kSlotBytes;
        uint32_t slot_flags = 1u; /* pipeline set */
        if (!r.below(10u)) slot_flags = r.below(32u);
        if (!r.below(5u)) slot_flags |= 4u; /* barrier */
        put<uint32_t>(c.slots, s + 0, r.below(8u) == 0u ? r.below(4u) : 1u + r.below(2u));
        put<uint32_t>(c.slots, s + 4, r.below(10u) == 0u ? 5u : r.below(5u));
        put<uint32_t>(c.slots, s + 8, r.below(10u) == 0u ? 2u : r.below(2u));
        put<uint32_t>(c.slots, s + 12, slot_flags);
        put<uint32_t>(c.slots, s + 16, r.below(npso + 1u));
        put<uint32_t>(c.slots, s + 28, r.below(10u) ? r.below(1000u) : 0u);
        put<uint32_t>(c.slots, s + 32, r.below(10u) ? 1u + r.below(9u) : 0u);
        put<uint32_t>(c.slots, s + 36, r.below(100u));
        put<int32_t>(c.slots, s + 40, int32_t(r.below(20u)) - 10);
        put<uint32_t>(c.slots, s + 44, r.below(5u));
        put<uint32_t>(c.slots, s + 48, r.below(2u) ? 0u : 4000u);
        put<uint64_t>(c.slots, s + 56,
                      r.below(10u) ? 0x200000000ull + 4u * r.below(100u) : uint64_t(r.below(3u)));
        for (uint32_t b = 0; b < 31u; ++b) {
            put<uint64_t>(c.slots, s + 80 + b * 8u,
                          r.below(3u) ? 0ull : 0x300000000ull + 16u * r.below(4096u));
            put<uint64_t>(c.slots, s + 328 + b * 8u,
                          r.below(3u) ? 0ull : 0x400000000ull + 16u * r.below(4096u));
        }
    }

    c.state.resize(400u * 4u);
    for (size_t i = 0; i < 400u; ++i) put<uint32_t>(c.state, i * 4u, r.next());
    c.templates.resize(stride);
    for (size_t i = 0; i < stride / 4u; ++i) put<uint32_t>(c.templates, i * 4u, r.next());

    c.table.assign(size_t(npso) * kEntryBytes, 0u);
    for (uint32_t i = 0; i < npso; ++i) {
        const size_t e = size_t(i) * kEntryBytes;
        uint32_t f = r.below(8u) ? 1u : 0u;  /* valid */
        f |= r.next() & (4u | 8u | 16u);     /* stage tables, post-draw event */
        if (!r.below(5u)) f |= r.below(2u) ? 32u : 64u; /* restart override */
        put<uint64_t>(c.table, e + 0, r.below(10u) ? kStateVA : 0ull);
        put<uint64_t>(c.table, e + 8, kTemplateVA);
        put<uint64_t>(c.table, e + 16, kTemplateVA);
        put<uint32_t>(c.table, e + 24, r.below(10u) ? r.below(250u) : 400u);
        put<uint32_t>(c.table, e + 28, f);
        put<uint32_t>(c.table, e + 32, 8u + 2u * r.below(5u));
        put<uint32_t>(c.table, e + 36, r.below(4u) ? 4u + 2u * r.below(6u) : 0u);
        put<uint32_t>(c.table, e + 40, r.below(2u) ? 640u : stride);
        put<uint32_t>(c.table, e + 44, r.below(10u) ? 640u : stride + 64u);
        for (uint32_t k = 0; k < 4u; ++k) put<uint8_t>(c.table, e + 48 + k, uint8_t(r.below(33u)));
        for (uint32_t k = 0; k < 5u; ++k) put<uint8_t>(c.table, e + 52 + k, uint8_t(r.below(33u)));
        for (uint32_t k = 0; k < 16u; ++k) put<uint32_t>(c.table, e + 60 + k * 4u, r.next());
        for (uint32_t k = 0; k < 14u; ++k) put<uint32_t>(c.table, e + 124 + k * 4u, r.next());
        put<uint32_t>(c.table, e + 180, r.below(2u) ? 0u : r.below(20u));
        put<uint32_t>(c.table, e + 184, r.next());
    }

    c.range.assign(8u, 0u);
    put<uint32_t>(c.range, 0, r.below(max + 2u));
    put<uint32_t>(c.range, 4, r.below(max + 2u));
    return c;
}

/* FNV-1a over the expanded command memory and the stage tables. */
inline uint64_t digest(uint64_t h, const uint8_t *data, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) h = (h ^ data[i]) * 0x100000001B3ull;
    return h;
}
constexpr uint64_t kDigestSeed = 0xCBF29CE484222325ull;

} // namespace icb_parity

#endif
