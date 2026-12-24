/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_air_link.h - Hands function constants and linked functions to the AIR compiler,
 * for compute and render stages alike.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_AIR_LINK_H
#define GARNET_METAL_NATIVE_GM_NATIVE_AIR_LINK_H

#include "gm_air_to_nir.h"
#include "gm_native_compute_runner.h"

namespace gm::native {

std::unordered_map<uint32_t, gm::air::GmAirFuncConstBinding> lowering_constants(
    const std::vector<NativeFuncConstBinding> &constants);

/* The stage input layout of a kernel pipeline travels with its function constants, above every
 * index MSL allows, so each pipeline cache key covers it. */
std::vector<NativeFuncConstBinding> stage_input_constants(const gm::air::GmAirStageInput &input);
gm::air::GmAirStageInput stage_input_from_constants(const std::vector<NativeFuncConstBinding> &constants);

/* Fill the linked, visible and intersection function targets of a stage in `mod`. */
bool link_air_functions(const std::shared_ptr<gm::air::AirModule> &mod,
                        const std::vector<std::string> *linked_function_names,
                        const std::vector<NativeExternalLinkedTarget> *external_linked_targets,
                        const std::unordered_map<std::string, std::vector<std::string>> *linked_function_groups,
                        gm::air::GmAirLoweringOptions &low_opts, std::string &out_error);

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_AIR_LINK_H */
