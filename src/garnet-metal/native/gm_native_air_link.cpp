/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_air_link.cpp - See gm_native_air_link.h.
 */
#include "gm_native_air_link.h"

#include "gm_air_metadata.h"
#include "gm_bitcode_reader.h"
#include "gm_mtlb_parser.h"
#include "gm_native_dynlib_pure.h"

#include <algorithm>
#include <cstring>

namespace gm::native {

namespace {
constexpr uint32_t kFirstStageInputConstant = 0x10000u; /* MSL function constants end at 65535 */
constexpr uint32_t kStageInputLayoutConstant = 0x10100u;
constexpr uint32_t kStageInputIndexConstant = 0x10200u;
} // namespace

std::vector<NativeFuncConstBinding> stage_input_constants(const gm::air::GmAirStageInput &input) {
    std::vector<NativeFuncConstBinding> out;
    auto add = [&](uint32_t index, std::initializer_list<uint32_t> words) {
        NativeFuncConstBinding b{};
        b.index = index;
        b.size = static_cast<uint32_t>(words.size() * sizeof(uint32_t));
        std::memcpy(b.data, words.begin(), b.size);
        out.push_back(b);
    };
    for (const auto &a : input.attributes)
        add(kFirstStageInputConstant + a.index, {a.buffer_index, a.offset, a.format});
    for (const auto &l : input.layouts)
        add(kStageInputLayoutConstant + l.buffer_index,
            {l.stride, l.step_rate, l.step, l.dynamic_stride ? 1u : 0u});
    if (!input.attributes.empty())
        add(kStageInputIndexConstant, {input.index_buffer_index, input.index_u32 ? 1u : 0u});
    return out;
}

gm::air::GmAirStageInput stage_input_from_constants(const std::vector<NativeFuncConstBinding> &constants) {
    gm::air::GmAirStageInput out;
    for (const auto &c : constants) {
        if (c.index < kFirstStageInputConstant) continue;
        uint32_t w[4] = {};
        std::memcpy(w, c.data, std::min<size_t>(c.size, sizeof(w)));
        if (c.index >= kStageInputIndexConstant) {
            out.index_buffer_index = w[0];
            out.index_u32 = w[1] != 0u;
        } else if (c.index >= kStageInputLayoutConstant) {
            out.layouts.push_back({c.index - kStageInputLayoutConstant, w[0], w[1],
                                   static_cast<gm::air::GmAirStageInputStep>(w[2]), w[3] != 0u});
        } else {
            out.attributes.push_back({c.index - kFirstStageInputConstant, w[0], w[1],
                                      static_cast<GmVertexFormat>(w[2])});
        }
    }
    return out;
}

std::unordered_map<uint32_t, gm::air::GmAirFuncConstBinding> lowering_constants(
    const std::vector<NativeFuncConstBinding> &constants) {
    std::unordered_map<uint32_t, gm::air::GmAirFuncConstBinding> out;
    for (const auto &fc : constants) {
        if (fc.index >= kFirstStageInputConstant) continue;
        gm::air::GmAirFuncConstBinding b{};
        b.index = fc.index;
        b.type = fc.type;
        b.size = fc.size;
        std::memcpy(b.data, fc.data, std::min<size_t>(fc.size, sizeof(b.data)));
        out[fc.index] = b;
    }
    return out;
}

bool link_air_functions(const std::shared_ptr<gm::air::AirModule> &mod,
                        const std::vector<std::string> *linked_function_names,
                        const std::vector<NativeExternalLinkedTarget> *external_linked_targets,
                        const std::unordered_map<std::string, std::vector<std::string>> *linked_function_groups,
                        gm::air::GmAirLoweringOptions &low_opts, std::string &out_error) {
    if (external_linked_targets && !external_linked_targets->empty()) {
        struct ParsedExtMod {
            const std::vector<uint8_t> *bitcode = nullptr;
            std::shared_ptr<gm::air::AirModule> mod;
        };
        std::unordered_map<uint64_t, std::vector<ParsedExtMod>> parsed_mod_cache;
        for (const auto &ext : *external_linked_targets) {
            if (ext.bitcode.empty() || ext.entry_name.empty()) {
                out_error = "external linked target missing bitcode or entry name";
                return false;
            }
            const uint64_t bhash = dynlib::fnv1a_bitcode_hash(ext.bitcode.data(), ext.bitcode.size());
            std::shared_ptr<gm::air::AirModule> emod;
            auto &bucket = parsed_mod_cache[bhash];
            for (const auto &pm : bucket) {
                if (pm.bitcode->size() == ext.bitcode.size() &&
                    std::memcmp(pm.bitcode->data(), ext.bitcode.data(), ext.bitcode.size()) == 0) {
                    emod = pm.mod;
                    break;
                }
            }
            if (!emod) {
                const uint8_t *ext_raw = nullptr;
                size_t ext_size = 0u;
                if (!gm::air::unwrap_bitcode(ext.bitcode.data(), ext.bitcode.size(),
                                             ext_raw, ext_size, out_error)) {
                    return false;
                }
                emod = std::make_shared<gm::air::AirModule>();
                if (!gm::air::parse_air_bitcode(ext_raw, ext_size, *emod, out_error) ||
                    !gm::air::parse_air_metadata(*emod, out_error)) {
                    return false;
                }
                bucket.push_back({&ext.bitcode, emod});
            }
            const std::string wantBase = gm::air::extract_itanium_base_name(ext.entry_name);
            std::string matchedEntry;
            for (const auto &ep : emod->entries) {
                if (ep.func_name == ext.entry_name ||
                    (!wantBase.empty() &&
                     gm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
                    matchedEntry = ep.func_name;
                    break;
                }
            }
            /* Plain functions exported by a dynamic library carry no entry metadata. */
            for (const auto &fn : emod->functions) {
                if (!matchedEntry.empty()) break;
                if (!fn.is_declaration &&
                    (fn.name == ext.entry_name ||
                     (!wantBase.empty() && gm::air::extract_itanium_base_name(fn.name) == wantBase)))
                    matchedEntry = fn.name;
            }
            if (matchedEntry.empty()) {
                out_error = "external linked function not found in module: " + ext.entry_name;
                return false;
            }
            gm::air::GmAirLinkedFunctionTarget t{};
            t.module = emod;
            t.entry_name = matchedEntry;
            t.func_constants = lowering_constants(ext.func_constants);
            const std::string &regName = ext.link_name.empty() ? ext.entry_name : ext.link_name;
            low_opts.linked_functions[regName] = t;
            if (ext.entry_name != regName) {
                low_opts.linked_functions[ext.entry_name] = t;
            }
            if (matchedEntry != regName && matchedEntry != ext.entry_name) {
                low_opts.linked_functions[matchedEntry] = std::move(t);
            }
        }
    }
    if (linked_function_names && !linked_function_names->empty()) {
        /* Enable GVFT runtime remap table ABI for dynamic slot swaps, nil, and OOB safety. */
        low_opts.rt_vft_use_remap_table = true;
        std::vector<gm::air::GmAirLinkedFunctionTarget> targets;
        targets.reserve(linked_function_names->size());
        for (const auto &lname : *linked_function_names) {
            auto eit = low_opts.linked_functions.find(lname);
            if (eit != low_opts.linked_functions.end()) {
                targets.push_back(eit->second);
            } else {
                gm::air::GmAirLinkedFunctionTarget t{};
                t.module = mod;
                t.entry_name = lname;
                targets.push_back(std::move(t));
            }
        }
        for (uint32_t slot = 0u; slot < 31u; ++slot) {
            low_opts.visible_function_tables[slot] = targets;
            low_opts.intersection_function_tables[slot] = targets;
        }
    }
    if (linked_function_groups && !linked_function_groups->empty()) {
        low_opts.linked_function_groups = *linked_function_groups;
    }
    return true;
}

} // namespace gm::native
