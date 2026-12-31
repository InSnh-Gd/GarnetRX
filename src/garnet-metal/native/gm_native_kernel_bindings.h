/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_kernel_bindings.h - what a compiled compute kernel reads through
 * its stage table and the resource heap. Comes from the compiler, so it already
 * reflects function constants, arrays and linked functions.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_KERNEL_BINDINGS_H
#define GARNET_METAL_NATIVE_GM_NATIVE_KERNEL_BINDINGS_H

#include <cstdint>
#include <vector>

namespace gm::native {

struct NativeKernelBindings {
    static constexpr uint32_t kDimBuffer = 5u; /* AIR texture_buffer: the slot holds a V#, not a T# */

    struct Image {
        uint8_t slot;
        uint8_t dim;    /* AIR: 1=1D 2=2D 3=3D 4=cube 5=buffer 6=2D MS */
        uint8_t access; /* bit 0 read, bit 1 write */
    };
    struct InlineSampler {
        uint32_t slot;  /* counted from the inline sampler area */
        uint64_t state[2];
    };

    std::vector<Image> images;
    std::vector<InlineSampler> inline_samplers;
    uint32_t sampler_mask = 0u;
    bool uses_heap = false;
    bool reads_pointers = false;  /* through addresses loaded from memory */
    bool writes_pointers = false;
    bool uses_buffer_lengths = false; /* buffer-size loads use the extended table area */
    bool threadgroup_offsets = false; /* two or more [[threadgroup(N)]] arguments sized at run time */
    bool stage_input = false; /* [[stage_in]], [[grid_origin]] or [[grid_size]] */
    bool logs = false; /* os_log: reads the address of the log buffer */
    bool rt_uses_multi_level = false; /* RT shader compiled with MLAS SW stack */
    bool partition_oblivious = false; /* threads may be split into other threadgroups */
    bool serves_any_grid = false;     /* also runs grids that end inside a threadgroup */
    uint32_t imageblock_stride = 0u;  /* bytes per pixel of the compute imageblock, 0 = none */
    uint32_t live_buffer_mask = 0x7FFFFFFFu;    /* post-NIR live Metal buffer slots [0..30] */
    uint32_t written_buffer_mask = 0x7FFFFFFFu; /* post-NIR written Metal buffer slots [0..30] */

    template <typename T>
    auto copy_buffer_masks_from(const T &c, int = 0)
        -> decltype((void)c.live_buffer_mask, (void)c.written_buffer_mask, void()) {
        live_buffer_mask = c.live_buffer_mask & 0x7FFFFFFFu;
        written_buffer_mask = c.written_buffer_mask & 0x7FFFFFFFu;
    }
    template <typename T>
    void copy_buffer_masks_from(const T &, long) {}

    bool needs_table() const { return !images.empty() || !inline_samplers.empty() || sampler_mask != 0u ||
                                      threadgroup_offsets || stage_input || logs || imageblock_stride != 0u ||
                                      uses_buffer_lengths; }

    std::vector<uint32_t> to_words() const {
        const bool has_buf_masks =
            (live_buffer_mask & 0x7FFFFFFFu) != 0x7FFFFFFFu ||
            (written_buffer_mask & 0x7FFFFFFFu) != 0x7FFFFFFFu;
        std::vector<uint32_t> w = {
            sampler_mask,
            (uses_heap ? 1u : 0u) | (reads_pointers ? 2u : 0u) | (writes_pointers ? 4u : 0u) |
                (threadgroup_offsets ? 8u : 0u) | (stage_input ? 16u : 0u) | (logs ? 32u : 0u) |
                (rt_uses_multi_level ? 64u : 0u) | (uses_buffer_lengths ? 128u : 0u) |
                (has_buf_masks ? 256u : 0u) | (partition_oblivious ? 512u : 0u) |
                (serves_any_grid ? 1024u : 0u) | (imageblock_stride << 16),
            static_cast<uint32_t>(images.size()), static_cast<uint32_t>(inline_samplers.size())};
        for (const Image &i : images)
            w.push_back(i.slot | (uint32_t{i.dim} << 8) | (uint32_t{i.access} << 16));
        for (const InlineSampler &s : inline_samplers) {
            w.push_back(s.slot);
            for (uint64_t v : s.state) {
                w.push_back(static_cast<uint32_t>(v));
                w.push_back(static_cast<uint32_t>(v >> 32));
            }
        }
        if (has_buf_masks) {
            w.push_back(live_buffer_mask & 0x7FFFFFFFu);
            w.push_back(written_buffer_mask & 0x7FFFFFFFu);
        }
        return w;
    }

    static bool from_words(const std::vector<uint32_t> &w, NativeKernelBindings &out) {
        out = {};
        if (w.size() < 4u || w[2] > 128u || w[3] > 16u || (w[1] & 0xF800u) != 0u || (w[1] >> 16) > 32768u || w[0] > 0xFFFFu)
            return false;
        const bool has_buf_masks = (w[1] & 256u) != 0u;
        if (w.size() != 4u + w[2] + 5u * size_t{w[3]} + (has_buf_masks ? 2u : 0u))
            return false;
        out.sampler_mask = w[0];
        out.uses_heap = (w[1] & 1u) != 0u;
        out.reads_pointers = (w[1] & 2u) != 0u;
        out.writes_pointers = (w[1] & 4u) != 0u;
        out.threadgroup_offsets = (w[1] & 8u) != 0u;
        out.stage_input = (w[1] & 16u) != 0u;
        out.logs = (w[1] & 32u) != 0u;
        out.rt_uses_multi_level = (w[1] & 64u) != 0u;
        out.uses_buffer_lengths = (w[1] & 128u) != 0u;
        out.partition_oblivious = (w[1] & 512u) != 0u;
        out.serves_any_grid = (w[1] & 1024u) != 0u;
        out.imageblock_stride = w[1] >> 16;
        size_t p = 4u;
        for (uint32_t i = 0u; i < w[2]; ++i, ++p) {
            if ((w[p] & 0xFFu) >= 128u) return false;
            out.images.push_back({static_cast<uint8_t>(w[p]), static_cast<uint8_t>(w[p] >> 8),
                                  static_cast<uint8_t>(w[p] >> 16)});
        }
        for (uint32_t i = 0u; i < w[3]; ++i, p += 5u) {
            if (w[p] >= 16u) return false;
            out.inline_samplers.push_back({w[p], {w[p + 1u] | (uint64_t{w[p + 2u]} << 32),
                                                  w[p + 3u] | (uint64_t{w[p + 4u]} << 32)}});
        }
        if (has_buf_masks) {
            out.live_buffer_mask = w[p] & 0x7FFFFFFFu;
            out.written_buffer_mask = w[p + 1u] & 0x7FFFFFFFu;
        }
        return true;
    }
};

} // namespace gm::native

#endif
