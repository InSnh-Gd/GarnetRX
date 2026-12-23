/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#include "gm_native_fsr3_layout.h"

#include <cstdio>
#include <cstring>

namespace gm::native {

namespace {

inline constexpr uint8_t kGmflMagic[4] = {'G', 'M', 'F', 'L'};
inline constexpr uint32_t kGmflVersion = 1u;
inline constexpr size_t kGmflHeaderBytes = 28u;
inline constexpr size_t kGmflBindingBytes = 12u + kNativeFsr3BindingNameMax;

void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xFFu);
}

uint32_t get_u32_le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

bool valid_desc_kind(uint8_t k) {
    return k >= static_cast<uint8_t>(NativeFsr3DescKind::UniformBuffer) &&
           k <= static_cast<uint8_t>(NativeFsr3DescKind::StorageBuffer);
}

bool valid_image_format(uint8_t f) {
    return f <= static_cast<uint8_t>(NativeFsr3ImageFormat::R8Uint);
}

bool valid_subgroup_size(uint32_t sg) {
    return sg == 0u || sg == 32u || sg == 64u;
}

} // namespace

bool native_fsr3_select(NativeFsr3Effect effect,
                        uint32_t pass,
                        uint32_t options,
                        NativeFsr3Selection &out_sel) {
    out_sel = {};
    char tag = 0;
    bool wave64 = false;
    switch (effect) {
    case NativeFsr3Effect::Upscaler:
        if (pass >= 11u || (options & ~0xFFu) != 0u)
            return false;
        tag = 'u';
        wave64 = (options & 0x40u) != 0u;
        break;
    case NativeFsr3Effect::OpticalFlow:
        if (pass >= 7u || (options & ~0x07u) != 0u)
            return false;
        tag = 'o';
        wave64 = (options & 0x01u) != 0u;
        break;
    case NativeFsr3Effect::Interpolation:
        if (pass >= 11u || (options & ~0x1Fu) != 0u || (options & 0x02u) != 0u)
            return false;
        tag = 'i';
        wave64 = (options & 0x08u) != 0u;
        break;
    default:
        return false;
    }

    char nir_buf[32] = {};
    char meta_buf[32] = {};
    std::snprintf(nir_buf, sizeof(nir_buf), "fsr3:%c:%u:%02x", tag, pass, options);
    std::snprintf(meta_buf, sizeof(meta_buf), "fsr3m:%c:%u:%02x", tag, pass, options);
    out_sel.nir_entry_name = nir_buf;
    out_sel.meta_entry_name = meta_buf;
    out_sel.variant_key = (static_cast<uint64_t>(effect) << 16u) |
                          (static_cast<uint64_t>(pass) << 8u) |
                          static_cast<uint64_t>(options);
    out_sel.required_subgroup_size = wave64 ? 64u : 0u;
    return true;
}

bool native_fsr3_encode_layout(const NativeFsr3Layout &layout, std::vector<uint8_t> &out_bytes) {
    out_bytes.clear();
    if (layout.local_size[0] == 0u || layout.local_size[1] == 0u || layout.local_size[2] == 0u)
        return false;
    if (!valid_subgroup_size(layout.required_subgroup_size))
        return false;
    if (layout.binding_count > kNativeFsr3MaxBindings)
        return false;

    const size_t total = kGmflHeaderBytes + static_cast<size_t>(layout.binding_count) * kGmflBindingBytes;
    out_bytes.assign(total, 0u);
    uint8_t *hdr = out_bytes.data();
    std::memcpy(hdr + 0, kGmflMagic, 4u);
    put_u32_le(hdr + 4, kGmflVersion);
    put_u32_le(hdr + 8, layout.local_size[0]);
    put_u32_le(hdr + 12, layout.local_size[1]);
    put_u32_le(hdr + 16, layout.local_size[2]);
    put_u32_le(hdr + 20, layout.required_subgroup_size);
    put_u32_le(hdr + 24, layout.binding_count);

    for (uint32_t i = 0; i < layout.binding_count; ++i) {
        const auto &b = layout.bindings[i];
        if (!valid_desc_kind(static_cast<uint8_t>(b.kind)) ||
            !valid_image_format(static_cast<uint8_t>(b.storage_format))) {
            out_bytes.clear();
            return false;
        }
        uint8_t *dst = hdr + kGmflHeaderBytes + static_cast<size_t>(i) * kGmflBindingBytes;
        put_u32_le(dst + 0, b.slot);
        dst[4] = static_cast<uint8_t>(b.kind);
        dst[5] = static_cast<uint8_t>(b.storage_format);
        dst[6] = 0u;
        dst[7] = 0u;
        put_u32_le(dst + 8, b.constant_bytes);
        const size_t nlen = ::strnlen(b.name, kNativeFsr3BindingNameMax - 1u);
        std::memcpy(dst + 12, b.name, nlen);
        dst[12 + nlen] = 0u;
    }

    if (gmnirb1_contains_spirv_magic(out_bytes.data(), out_bytes.size())) {
        out_bytes.clear();
        return false;
    }
    return true;
}

bool native_fsr3_decode_layout(const uint8_t *data, size_t size, NativeFsr3Layout &out_layout) {
    out_layout = {};
    if (!data || size < kGmflHeaderBytes)
        return false;
    if (std::memcmp(data, kGmflMagic, 4u) != 0)
        return false;
    if (get_u32_le(data + 4) != kGmflVersion)
        return false;

    const uint32_t lx = get_u32_le(data + 8);
    const uint32_t ly = get_u32_le(data + 12);
    const uint32_t lz = get_u32_le(data + 16);
    const uint32_t sg = get_u32_le(data + 20);
    const uint32_t bc = get_u32_le(data + 24);
    if (lx == 0u || ly == 0u || lz == 0u || !valid_subgroup_size(sg) || bc > kNativeFsr3MaxBindings)
        return false;

    const size_t expected = kGmflHeaderBytes + static_cast<size_t>(bc) * kGmflBindingBytes;
    if (size != expected)
        return false;

    out_layout.local_size[0] = lx;
    out_layout.local_size[1] = ly;
    out_layout.local_size[2] = lz;
    out_layout.required_subgroup_size = sg;
    out_layout.binding_count = bc;

    for (uint32_t i = 0; i < bc; ++i) {
        const uint8_t *src = data + kGmflHeaderBytes + static_cast<size_t>(i) * kGmflBindingBytes;
        const uint8_t kind = src[4];
        const uint8_t fmt = src[5];
        if (!valid_desc_kind(kind) || !valid_image_format(fmt)) {
            out_layout = {};
            return false;
        }
        auto &b = out_layout.bindings[i];
        b.slot = get_u32_le(src + 0);
        b.kind = static_cast<NativeFsr3DescKind>(kind);
        b.storage_format = static_cast<NativeFsr3ImageFormat>(fmt);
        b.constant_bytes = get_u32_le(src + 8);
        std::memcpy(b.name, src + 12, kNativeFsr3BindingNameMax);
        b.name[kNativeFsr3BindingNameMax - 1u] = '\0';
    }
    return true;
}

bool native_fx_kernel_select(NativeFxKernel kernel, NativeFsr3Selection &out_sel) {
    static constexpr const char *kNames[kNativeFxKernelCount] = {
        "frame_ui", "spatial_denoise", "temporal_denoise", "clear", "convert",
    };
    out_sel = {};
    const uint32_t index = static_cast<uint32_t>(kernel);
    if (index >= kNativeFxKernelCount)
        return false;
    out_sel.nir_entry_name = std::string("fx:") + kNames[index];
    out_sel.meta_entry_name = std::string("fxm:") + kNames[index];
    out_sel.variant_key = (0xFFull << 16u) | index;
    return true;
}

namespace {

/* `subgroup_override` (0/32/64) wins over the size recorded in the bundle. */
bool plan_selection(const Gmnirb1Bundle &bundle,
                    const NativeFsr3Selection &sel,
                    const uint32_t groups[3],
                    uint32_t subgroup_override,
                    NativeFsr3DispatchPlan &out_plan) {
    if (!bundle.is_loaded() || !groups)
        return false;
    if (groups[0] == 0u || groups[1] == 0u || groups[2] == 0u ||
        groups[0] > kNativeFsr3MaxGroupsPerDim ||
        groups[1] > kNativeFsr3MaxGroupsPerDim ||
        groups[2] > kNativeFsr3MaxGroupsPerDim) {
        return false;
    }
    const Gmnirb1EntryView *nir_view = bundle.find(sel.nir_entry_name);
    const Gmnirb1EntryView *meta_view = bundle.find(sel.meta_entry_name);
    if (!nir_view || !meta_view)
        return false;
    if (nir_view->kind != Gmnirb1ShaderKind::ClassB_Fx ||
        meta_view->kind != Gmnirb1ShaderKind::ClassB_FxMeta) {
        return false;
    }
    if (nir_view->variant_key != sel.variant_key || meta_view->variant_key != sel.variant_key)
        return false;

    NativeFsr3Layout layout;
    if (!native_fsr3_decode_layout(meta_view->nir_data, meta_view->nir_size, layout))
        return false;
    if (layout.local_size[0] != nir_view->workgroup_size[0] ||
        layout.local_size[1] != nir_view->workgroup_size[1] ||
        layout.local_size[2] != nir_view->workgroup_size[2]) {
        return false;
    }

    const uint32_t wave_flags = nir_view->flags & (GMNIRB1_FLAG_REQUIRE_WAVE32 | GMNIRB1_FLAG_REQUIRE_WAVE64);
    if (wave_flags == (GMNIRB1_FLAG_REQUIRE_WAVE32 | GMNIRB1_FLAG_REQUIRE_WAVE64))
        return false;
    uint32_t req_sg = sel.required_subgroup_size;
    if (wave_flags == GMNIRB1_FLAG_REQUIRE_WAVE64)
        req_sg = 64u;
    else if (wave_flags == GMNIRB1_FLAG_REQUIRE_WAVE32)
        req_sg = 32u;

    if (subgroup_override != 0u)
        req_sg = subgroup_override;

    out_plan.nir_entry_name = sel.nir_entry_name;
    out_plan.variant_key = sel.variant_key;
    out_plan.groups[0] = groups[0];
    out_plan.groups[1] = groups[1];
    out_plan.groups[2] = groups[2];
    out_plan.required_subgroup_size = req_sg;
    out_plan.nir_entry = nir_view;
    out_plan.layout = layout;
    return true;
}

} // namespace

bool native_fsr3_plan_dispatch(const Gmnirb1Bundle &bundle,
                               NativeFsr3Effect effect,
                               uint32_t pass,
                               uint32_t options,
                               const uint32_t groups[3],
                               uint32_t optical_search_wave,
                               NativeFsr3DispatchPlan &out_plan) {
    out_plan = {};
    NativeFsr3Selection sel;
    if (!valid_subgroup_size(optical_search_wave) || !native_fsr3_select(effect, pass, options, sel))
        return false;
    /* Only the optical flow search pass can run at either wave size. */
    const bool search = effect == NativeFsr3Effect::OpticalFlow && pass == 4u;
    return plan_selection(bundle, sel, groups, search ? optical_search_wave : 0u, out_plan);
}

bool native_fx_plan_kernel(const Gmnirb1Bundle &bundle,
                           NativeFxKernel kernel,
                           const uint32_t groups[3],
                           NativeFsr3DispatchPlan &out_plan) {
    out_plan = {};
    NativeFsr3Selection sel;
    return native_fx_kernel_select(kernel, sel) && plan_selection(bundle, sel, groups, 0u, out_plan);
}

} // namespace gm::native
