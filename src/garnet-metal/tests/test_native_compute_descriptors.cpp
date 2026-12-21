/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan unit tests for the pure-native compute Stage Table
 * texture and sampler descriptor writers.
 */
#include "native/gm_native_compute_descriptors.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr size_t kTableBytes = 5376u;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

static std::vector<uint8_t> make_table() {
    std::vector<uint8_t> table(kTableBytes, 0xA5u);
    return table;
}

static bool region_matches(const std::vector<uint8_t> &table, size_t offset,
                           const uint32_t *words, size_t word_count) {
    return std::memcmp(table.data() + offset, words, word_count * sizeof(uint32_t)) == 0;
}

static bool table_unchanged(const std::vector<uint8_t> &table,
                            const std::vector<uint8_t> &snapshot) {
    return table.size() == snapshot.size() &&
           std::memcmp(table.data(), snapshot.data(), table.size()) == 0;
}

static int test_texture_first_and_last() {
    std::vector<uint8_t> table = make_table();
    const uint32_t first[8] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u};
    std::vector<uint8_t> before = table;
    CHECK(gm::native::write_texture_descriptor(table.data(), table.size(), 0u, first));
    CHECK(region_matches(table, 1024u, first, 8u));
    CHECK(std::memcmp(table.data(), before.data(), 1024u) == 0);
    CHECK(std::memcmp(table.data() + 1056u, before.data() + 1056u,
                      kTableBytes - 1056u) == 0);

    table = make_table();
    before = table;
    const uint32_t last[8] = {11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u};
    CHECK(gm::native::write_texture_descriptor(table.data(), table.size(), 127u, last));
    CHECK(region_matches(table, 1024u + 127u * 32u, last, 8u));
    CHECK(std::memcmp(table.data(), before.data(), 1024u + 127u * 32u) == 0);
    CHECK(std::memcmp(table.data() + 5120u, before.data() + 5120u, 256u) == 0);
    return 0;
}

static int test_texture_stride_short_table_and_invalid() {
    std::vector<uint8_t> table = make_table();
    const uint32_t words[8] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
                               0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u};
    std::vector<uint8_t> before = table;
    CHECK(gm::native::write_texture_descriptor(table.data(), table.size(), 1u, words));
    CHECK(region_matches(table, 1024u + 32u, words, 8u));
    CHECK(std::memcmp(table.data() + 1024u, before.data() + 1024u, 32u) == 0);

    table = make_table();
    before = table;
    CHECK(!gm::native::write_texture_descriptor(table.data(), 1024u + 127u * 32u + 31u, 127u,
                                                words));
    CHECK(table_unchanged(table, before));
    CHECK(gm::native::write_texture_descriptor(table.data(), 1024u + 127u * 32u + 32u, 127u,
                                               words));
    CHECK(!table_unchanged(table, before));

    table = make_table();
    before = table;
    CHECK(!gm::native::write_texture_descriptor(table.data(), table.size(), 128u, words));
    CHECK(!gm::native::write_texture_descriptor(table.data(), table.size(), SIZE_MAX, words));
    CHECK(!gm::native::write_texture_descriptor(nullptr, table.size(), 0u, words));
    CHECK(!gm::native::write_texture_descriptor(table.data(), table.size(), 0u, nullptr));
    CHECK(table_unchanged(table, before));
    return 0;
}

static int test_sampler_first_last_and_stride() {
    std::vector<uint8_t> table = make_table();
    const uint32_t first[4] = {21u, 22u, 23u, 24u};
    std::vector<uint8_t> before = table;
    CHECK(gm::native::write_sampler_descriptor(table.data(), table.size(), 0u, first));
    CHECK(region_matches(table, 5120u, first, 4u));
    CHECK(std::memcmp(table.data(), before.data(), 5120u) == 0);
    CHECK(std::memcmp(table.data() + 5136u, before.data() + 5136u,
                      kTableBytes - 5136u) == 0);

    const uint32_t middle[4] = {31u, 32u, 33u, 34u};
    CHECK(gm::native::write_sampler_descriptor(table.data(), table.size(), 1u, middle));
    CHECK(region_matches(table, 5120u + 16u, middle, 4u));

    table = make_table();
    before = table;
    const uint32_t last[4] = {41u, 42u, 43u, 44u};
    CHECK(gm::native::write_sampler_descriptor(table.data(), table.size(), 15u, last));
    CHECK(region_matches(table, 5120u + 15u * 16u, last, 4u));
    CHECK(std::memcmp(table.data(), before.data(), 5120u + 15u * 16u) == 0);
    return 0;
}

static int test_sampler_short_table_and_invalid() {
    std::vector<uint8_t> table = make_table();
    const uint32_t words[4] = {0xAAAAAAAAu, 0xBBBBBBBBu, 0xCCCCCCCCu, 0xDDDDDDDDu};
    std::vector<uint8_t> before = table;
    CHECK(!gm::native::write_sampler_descriptor(table.data(), 5120u + 15u * 16u + 15u, 15u,
                                                words));
    CHECK(table_unchanged(table, before));
    CHECK(gm::native::write_sampler_descriptor(table.data(), 5120u + 15u * 16u + 16u, 15u,
                                               words));
    CHECK(!table_unchanged(table, before));

    table = make_table();
    before = table;
    CHECK(!gm::native::write_sampler_descriptor(table.data(), table.size(), 16u, words));
    CHECK(!gm::native::write_sampler_descriptor(table.data(), table.size(), SIZE_MAX, words));
    CHECK(!gm::native::write_sampler_descriptor(nullptr, table.size(), 0u, words));
    CHECK(!gm::native::write_sampler_descriptor(table.data(), table.size(), 0u, nullptr));
    CHECK(table_unchanged(table, before));
    return 0;
}

} // namespace

int main() {
    if (test_texture_first_and_last() != 0) return 1;
    if (test_texture_stride_short_table_and_invalid() != 0) return 1;
    if (test_sampler_first_last_and_stride() != 0) return 1;
    if (test_sampler_short_table_and_invalid() != 0) return 1;
    std::printf("test_native_compute_descriptors: 4/4 suites PASS\n");
    return 0;
}
