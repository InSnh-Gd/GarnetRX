#include "native/gm_native_mesh_tess.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

using namespace gm::native;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *label, const std::string &detail = {}) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s%s%s\n", label,
                     detail.empty() ? "" : ": ", detail.c_str());
    }
}

gm_native_gpu_profile_t make_profile(uint32_t gc_version, uint32_t num_se, uint32_t num_cu) {
    gm_native_gpu_profile_t prof{};
    const bool ok = gm_native_gpu_profile_from_geometry(&prof, gc_version, num_se, num_cu);
    check(ok, "profile geometry", std::to_string(gc_version));
    return prof;
}

struct Packet {
    uint32_t header = 0u;
    uint32_t opcode = 0u;
    uint32_t payload_dw = 0u;
    std::vector<uint32_t> payload;
};

std::vector<Packet> parse_packets(const gm_native_gfx_ib_chain_t &chain) {
    std::vector<Packet> packets;
    if (chain.active_chunk >= chain.chunk_count)
        return packets;
    const gm_native_gfx_ib_chunk_t &chunk = chain.chunks[chain.active_chunk];
    uint32_t i = 0u;
    while (i < chunk.len_dw) {
        const uint32_t hdr = chunk.buf[i];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++i;
            continue;
        }
        if ((hdr >> 30u) != GM_NATIVE_PM4_TYPE3)
            break;
        Packet pkt;
        pkt.header = hdr;
        pkt.opcode = (hdr >> 8u) & 0xFFu;
        pkt.payload_dw = ((hdr >> 16u) & 0x3FFFu) + 1u;
        if (i + 1u + pkt.payload_dw > chunk.len_dw)
            break;
        pkt.payload.assign(chunk.buf + i + 1u, chunk.buf + i + 1u + pkt.payload_dw);
        packets.push_back(std::move(pkt));
        i += 1u + pkt.payload_dw;
    }
    return packets;
}

bool find_ctx_reg(const gm_native_gfx_ib_chain_t &chain, uint32_t reg_addr, uint32_t &out_value) {
    const std::vector<Packet> packets = parse_packets(chain);
    bool found = false;
    for (const Packet &pkt : packets) {
        if (pkt.opcode != GM_NATIVE_PM4_OP_SET_CONTEXT_REG || pkt.payload_dw < 2u)
            continue;
        const uint32_t base_off = pkt.payload[0] & 0xFFFFu;
        for (uint32_t k = 1u; k < pkt.payload_dw; ++k) {
            const uint32_t addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + k - 1u) << 2u);
            if (addr == reg_addr) {
                out_value = pkt.payload[k];
                found = true;
            }
        }
    }
    return found;
}

bool find_ucfg_reg(const gm_native_gfx_ib_chain_t &chain, uint32_t reg_addr, uint32_t &out_value) {
    const std::vector<Packet> packets = parse_packets(chain);
    bool found = false;
    for (const Packet &pkt : packets) {
        if (pkt.opcode == GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX) {
            if (pkt.payload_dw != 2u)
                continue;
            const uint32_t addr =
                GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((pkt.payload[0] & 0xFFFFu) << 2u);
            if (addr == reg_addr) {
                out_value = pkt.payload[1];
                found = true;
            }
            continue;
        }
        if (pkt.opcode != GM_NATIVE_PM4_OP_SET_UCONFIG_REG || pkt.payload_dw < 2u)
            continue;
        const uint32_t base_off = pkt.payload[0] & 0xFFFFu;
        for (uint32_t k = 1u; k < pkt.payload_dw; ++k) {
            const uint32_t addr = GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((base_off + k - 1u) << 2u);
            if (addr == reg_addr) {
                out_value = pkt.payload[k];
                found = true;
            }
        }
    }
    return found;
}

bool find_sh_reg(const gm_native_gfx_ib_chain_t &chain, uint32_t reg_addr, uint32_t &out_value) {
    const std::vector<Packet> packets = parse_packets(chain);
    bool found = false;
    for (const Packet &pkt : packets) {
        if (pkt.opcode != GM_NATIVE_PM4_OP_SET_SH_REG || pkt.payload_dw < 2u)
            continue;
        const uint32_t base_off = pkt.payload[0] & 0xFFFFu;
        for (uint32_t k = 1u; k < pkt.payload_dw; ++k) {
            const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + k - 1u) << 2u);
            if (addr == reg_addr) {
                out_value = pkt.payload[k];
                found = true;
            }
        }
    }
    return found;
}

void emit_packet(std::vector<uint32_t> &out, uint32_t opcode, const std::vector<uint32_t> &payload) {
    out.push_back(gm_native_pm4_pkt3_gfx(opcode, static_cast<uint32_t>(payload.size()) - 1u));
    out.insert(out.end(), payload.begin(), payload.end());
}

void test_split_windows() {
    const gm_native_gpu_profile_t profs[2] = {
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u),
        make_profile(GM_NATIVE_GC_12_0_1_NAVI48, 4u, 64u),
    };
    static constexpr uint32_t kCounts[] = {1u, 2u, 3u, 128u, 255u, 256u, 257u, 258u, 400u, 511u, 512u};
    const uint32_t expected_stages_w32 = kVgtStagesGsFastLaunch | kVgtStagesGsW32En;
    const uint32_t expected_stages_w64 = kVgtStagesGsFastLaunch;
    const uint32_t expected_meshlet_dim = 63u | (63u << 24u);

    for (const gm_native_gpu_profile_t &prof : profs) {
        for (uint32_t prims : kCounts) {
            MeshDispatchPlanRequest req{};
            req.has_object_stage = true;
            req.object_threads[0] = 32u;
            req.object_threads[1] = 1u;
            req.object_threads[2] = 1u;
            req.mesh_threads[0] = 64u;
            req.mesh_threads[1] = 1u;
            req.mesh_threads[2] = 1u;
            req.grid_dims[0] = 2u;
            req.grid_dims[1] = 1u;
            req.grid_dims[2] = 1u;
            req.payload_bytes = 256u;
            req.max_output_vertices = 128u;
            req.max_output_primitives = prims;
            req.topology = MeshOutputTopology::Triangle;
            req.mesh_wave32 = true;

            MeshDispatchPlan plan{};
            std::string err;
            const MeshTessStatus st = plan_mesh_dispatch(&prof, req, plan, &err);
            check(st == MeshTessStatus::Ok, "plan split boundary", std::to_string(prims) + ": " + err);
            if (st != MeshTessStatus::Ok)
                continue;

            const uint32_t p0 = std::min(prims, 256u);
            const uint32_t p1 = prims - p0;
            check(plan.split_factor == (prims > 256u ? 2u : 1u),
                  "split factor matches 256 window", std::to_string(prims));
            check(p0 + p1 == prims, "split windows preserve total primitive count",
                  std::to_string(prims));
            check(plan.subpasses[0].prim_start == 0u && plan.subpasses[0].prim_count == p0,
                  "subpass 0 is [0..min(P,256))", std::to_string(prims));
            check(plan.subpasses[1].prim_start == p0 && plan.subpasses[1].prim_count == p1,
                  "subpass 1 is [256..P) in global order", std::to_string(prims));
            check(plan.subpasses[0].prim_count <= 256u && plan.subpasses[1].prim_count <= 256u,
                  "subpass primitive caps <= 256", std::to_string(prims));
            if (prims > 256u) {
                check(plan.subpasses[0].vert_start == 0u && plan.subpasses[1].vert_start == 0u &&
                          plan.subpasses[0].vert_count == 128u &&
                          plan.subpasses[1].vert_count == 128u,
                      "primitive split emits all vertices in both passes", std::to_string(prims));
            }
            check(plan.hw_max_prims_per_subgroup == p0, "hw max prims equals 256 window",
                  std::to_string(prims));
            check(plan.hw_max_verts_per_subgroup == 128u, "hw max verts exact",
                  std::to_string(prims));
            check(plan.ge_max_output_per_subgroup == 128u,
                  "GE_MAX_OUTPUT_PER_SUBGROUP is max vertices", std::to_string(prims));
            check(plan.ge_ngg_subgrp_cntl == (p0 & 0x1FFu),
                  "GE_NGG_SUBGRP_CNTL PRIM_AMP_FACTOR matches pass window", std::to_string(prims));
            check(plan.vgt_shader_stages_en == expected_stages_w32,
                  "GFX12 mesh VGT_SHADER_STAGES_EN bits", std::to_string(prims));
            check(plan.vgt_gs_max_vert_out == 128u,
                  "VGT_GS_MAX_VERT_OUT is max vertices", std::to_string(prims));
            check(plan.vgt_gs_instance_cnt == (1u << 2u),
                  "VGT_GS_INSTANCE_CNT CNT=1", std::to_string(prims));
            check(plan.ge_cntl == ((1u << 0u) | (1u << 9u) | (256u << 21u) | (1u << 31u)),
                  "GE_CNTL mesh PRIMS/VERTS/PRIM_GRP_SIZE fields", std::to_string(prims));
            check(plan.vgt_primitiveid_en == 0u,
                  "VGT_PRIMITIVEID_EN default clear", std::to_string(prims));
            check(plan.spi_shader_gs_meshlet_dim == expected_meshlet_dim,
                  "SPI_SHADER_GS_MESHLET_DIM matches API threadgroup dims", std::to_string(prims));
            check(plan.spi_shader_gs_meshlet_exp_alloc == (128u | ((p0 & 0x1FFu) << 9u)),
                  "SPI_SHADER_GS_MESHLET_EXP_ALLOC matches pass 0 caps", std::to_string(prims));
            check(plan.spi_shader_gs_meshlet_ctrl == 0u,
                  "SPI_SHADER_GS_MESHLET_CTRL defaults to zero", std::to_string(prims));
            check(plan.subpasses[0].ge_max_output_per_subgroup == 128u &&
                      plan.subpasses[0].ge_ngg_subgrp_cntl == (p0 & 0x1FFu) &&
                      plan.subpasses[0].spi_shader_gs_meshlet_exp_alloc ==
                          (128u | ((p0 & 0x1FFu) << 9u)),
                  "subpass 0 carries its own limits", std::to_string(prims));
            if (p1 > 0u) {
                check(plan.subpasses[1].ge_max_output_per_subgroup == 128u &&
                          plan.subpasses[1].ge_ngg_subgrp_cntl == (p1 & 0x1FFu) &&
                          plan.subpasses[1].spi_shader_gs_meshlet_exp_alloc ==
                              (128u | ((p1 & 0x1FFu) << 9u)),
                      "subpass 1 carries its own limits", std::to_string(prims));
            }

            req.mesh_wave32 = false;
            const MeshTessStatus st64 = plan_mesh_dispatch(&prof, req, plan, &err);
            check(st64 == MeshTessStatus::Ok && plan.vgt_shader_stages_en == expected_stages_w64,
                  "GFX12 mesh Wave64 clears GS_W32_EN", std::to_string(prims));

            req.mesh_wave32 = true;
            req.mesh_requires_scratch_ring = true;
            const MeshTessStatus st_ring = plan_mesh_dispatch(&prof, req, plan, &err);
            check(st_ring == MeshTessStatus::Ok &&
                      plan.vgt_shader_stages_en == (expected_stages_w32 | kVgtStagesNggWaveIdEn),
                  "GFX12 mesh scratch ring sets NGG_WAVE_ID_EN", std::to_string(prims));
        }
    }
}

void test_ring_boundaries() {
    const gm_native_gpu_profile_t profs[2] = {
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u),
        make_profile(GM_NATIVE_GC_12_0_1_NAVI48, 4u, 64u),
    };
    static constexpr uint32_t kEntries[] = {64u, 1024u, 16384u};
    static constexpr uint32_t kPayloads[] = {16u, 4096u, 16384u};

    for (const gm_native_gpu_profile_t &prof : profs) {
        for (uint32_t entries : kEntries) {
            for (uint32_t payload : kPayloads) {
                MeshTessRingLayoutRequest req{};
                req.task_ring_entries = entries;
                req.max_payload_bytes = payload;
                MeshTessRingLayout lay{};
                std::string err;
                const MeshTessStatus st = derive_mesh_tess_ring_layout(&prof, req, lay, &err);
                check(st == MeshTessStatus::Ok, "ring layout ok", err);
                if (st != MeshTessStatus::Ok)
                    continue;

                const uint32_t draw_bytes = entries * kMeshTaskDrawEntryBytes;
                const uint64_t payload_bytes = static_cast<uint64_t>(entries) * payload;
                check(lay.task_control_block_offset == 0ull,
                      "task control block starts at offset 0");
                check(lay.task_control_block_bytes == kMeshTaskControlBlockBytes,
                      "task control block is 9 DWORDs (36 bytes)");
                check(lay.task_control_block_offset + lay.task_control_block_bytes <=
                          lay.task_draw_ring_offset,
                      "task control block does not overlap draw ring");
                check(lay.task_draw_ring_offset == kMeshTaskDrawRingAlignBytes,
                      "task draw ring starts after control block at 256");
                check(lay.task_draw_ring_bytes == draw_bytes,
                      "task draw ring byte boundary is exact");
                const uint64_t expected_payload_offset = (static_cast<uint64_t>(lay.task_draw_ring_offset) +
                                                          static_cast<uint64_t>(lay.task_draw_ring_bytes) +
                                                          kMeshRingAlignBytes - 1ull) &
                                                         ~(static_cast<uint64_t>(kMeshRingAlignBytes) - 1ull);
                check(lay.task_payload_ring_offset == expected_payload_offset,
                      "task payload ring starts at aligned draw-ring end");
                check((lay.task_payload_ring_offset & (kMeshRingAlignBytes - 1ull)) == 0ull,
                      "task payload ring 64 KiB aligned");
                check(lay.task_payload_ring_bytes == payload_bytes,
                      "task payload ring byte boundary is exact");
                const uint64_t payload_end = lay.task_payload_ring_offset + lay.task_payload_ring_bytes;
                const uint64_t expected_total = (payload_end + kMeshRingAlignBytes - 1ull) &
                                                ~(static_cast<uint64_t>(kMeshRingAlignBytes) - 1ull);
                check(lay.task_total_ring_bytes == expected_total,
                      "task total ring is aligned payload end");
                check((lay.task_total_ring_bytes & (kMeshRingAlignBytes - 1ull)) == 0ull,
                      "task total ring 64 KiB aligned");
            }
        }
    }

    const gm_native_gpu_profile_t prof =
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
    MeshTessRingLayoutRequest bad{};
    MeshTessRingLayout lay{};
    bad.task_ring_entries = 32u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::InvalidArg,
          "ring entries below 64 rejected fail-closed");
    bad.task_ring_entries = 1000u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::InvalidArg,
          "non-power-of-two ring entries rejected");
    bad.task_ring_entries = 32768u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::InvalidArg,
          "ring entries above 16384 rejected fail-closed");
    bad.task_ring_entries = 64u;
    bad.max_payload_bytes = 0u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::PayloadOverflow,
          "zero payload stride rejected fail-closed");
    bad.max_payload_bytes = 16385u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::PayloadOverflow,
          "payload stride above 16 KiB rejected fail-closed");
    bad.max_payload_bytes = 24u;
    check(derive_mesh_tess_ring_layout(&prof, bad, lay) == MeshTessStatus::PayloadOverflow,
          "un-aligned payload stride rejected fail-closed");
}

void test_mesh_state_and_dispatch_encoding() {
    const gm_native_gpu_profile_t prof =
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);

    MeshDispatchPlanRequest req{};
    req.has_object_stage = true;
    req.object_threads[0] = 32u;
    req.object_threads[1] = 1u;
    req.object_threads[2] = 1u;
    req.mesh_threads[0] = 64u;
    req.mesh_threads[1] = 1u;
    req.mesh_threads[2] = 1u;
    req.grid_dims[0] = 2u;
    req.grid_dims[1] = 3u;
    req.grid_dims[2] = 4u;
    req.payload_bytes = 4096u;
    req.max_output_vertices = 128u;
    req.max_output_primitives = 512u;
    req.topology = MeshOutputTopology::Triangle;
    req.mesh_wave32 = true;

    MeshDispatchPlan plan{};
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok, "plan for PM4 encoding");

    std::vector<uint32_t> ib(1024u, 0u);
    gm_native_gfx_ib_chain_t chain{};
    gm_native_gfx_ib_chain_init(&chain, 64u);
    check(gm_native_gfx_ib_chain_add_chunk(&chain, ib.data(), 0x0000000A00000000ull,
                                           static_cast<uint32_t>(ib.size())),
          "add mesh IB chunk");

    check(emit_mesh_state_pm4(&chain, plan) == MeshTessStatus::Ok, "emit mesh state PM4");
    uint32_t ge_max = 0u, ge_ngg = 0u, stages = 0u, out_prim = 0u;
    uint32_t gs_max_vert = 0u, meshlet_dim = 0u, meshlet_exp = 0u, meshlet_ctrl = 0u;
    uint32_t prim_type = 0u, gs_inst = 0u, ge_cntl = 0u, primid_en = 0u;
    check(find_ctx_reg(chain, GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP, ge_max),
          "mesh state emits GE_MAX_OUTPUT_PER_SUBGROUP");
    check(find_ctx_reg(chain, GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL, ge_ngg),
          "mesh state emits GE_NGG_SUBGRP_CNTL");
    check(find_ctx_reg(chain, GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN, stages),
          "mesh state emits VGT_SHADER_STAGES_EN");
    check(find_ctx_reg(chain, kRegVgtGsInstanceCnt, gs_inst),
          "mesh state emits VGT_GS_INSTANCE_CNT");
    check(find_ctx_reg(chain, kRegVgtGsMaxVertOut, gs_max_vert),
          "mesh state emits VGT_GS_MAX_VERT_OUT");
    check(find_sh_reg(chain, kRegSpiShaderGsMeshletDim, meshlet_dim),
          "mesh state emits SPI_SHADER_GS_MESHLET_DIM");
    check(find_sh_reg(chain, kRegSpiShaderGsMeshletExpAlloc, meshlet_exp),
          "mesh state emits SPI_SHADER_GS_MESHLET_EXP_ALLOC");
    check(find_sh_reg(chain, kRegSpiShaderGsMeshletCtrl, meshlet_ctrl),
          "mesh state emits SPI_SHADER_GS_MESHLET_CTRL");
    check(find_ucfg_reg(chain, GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE, out_prim),
          "mesh state emits VGT_GS_OUT_PRIM_TYPE");
    check(find_ucfg_reg(chain, GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE, prim_type),
          "mesh state emits VGT_PRIMITIVE_TYPE");
    check(find_ucfg_reg(chain, kRegGeCntl, ge_cntl),
          "mesh state emits GE_CNTL");
    check(find_ucfg_reg(chain, kRegVgtPrimitiveIdEn, primid_en),
          "mesh state emits VGT_PRIMITIVEID_EN");
    check(ge_max == 128u, "GE_MAX_OUTPUT_PER_SUBGROUP uses vertex cap",
          std::to_string(ge_max));
    check(ge_ngg == 256u, "GE_NGG_SUBGRP_CNTL uses PRIM_AMP_FACTOR=256",
          std::to_string(ge_ngg));
    check(stages == (kVgtStagesGsFastLaunch | kVgtStagesGsW32En),
          "VGT_SHADER_STAGES_EN GFX12 mesh bits", std::to_string(stages));
    check(out_prim == GM_NATIVE_OUTPRIM_TRISTRIP, "VGT_GS_OUT_PRIM_TYPE tristrip");
    check(prim_type == GM_NATIVE_PRIM_POINTLIST, "VGT_PRIMITIVE_TYPE point list",
          std::to_string(prim_type));
    check(gs_max_vert == 128u, "VGT_GS_MAX_VERT_OUT vertex cap", std::to_string(gs_max_vert));
    check(meshlet_dim == (63u | (63u << 24u)), "SPI_SHADER_GS_MESHLET_DIM 64x1x1",
          std::to_string(meshlet_dim));
    check(meshlet_exp == (128u | (256u << 9u)), "SPI_SHADER_GS_MESHLET_EXP_ALLOC 128/256",
          std::to_string(meshlet_exp));
    check(meshlet_ctrl == 0u, "SPI_SHADER_GS_MESHLET_CTRL zero");
    check(gs_inst == (1u << 2u), "VGT_GS_INSTANCE_CNT CNT=1", std::to_string(gs_inst));
    check(ge_cntl == ((1u << 0u) | (1u << 9u) | (256u << 21u) | (1u << 31u)),
          "GE_CNTL mesh NGG values", std::to_string(ge_cntl));
    check(primid_en == 0u, "VGT_PRIMITIVEID_EN clear", std::to_string(primid_en));

    MeshDispatchPlanRequest req400 = req;
    req400.max_output_primitives = 400u;
    MeshDispatchPlan plan400{};
    check(plan_mesh_dispatch(&prof, req400, plan400) == MeshTessStatus::Ok,
          "plan 400 prims for subpass state");
    gm_native_gfx_ib_chain_t split_chain{};
    gm_native_gfx_ib_chain_init(&split_chain, 64u);
    std::vector<uint32_t> split_ib(1024u, 0u);
    gm_native_gfx_ib_chain_add_chunk(&split_chain, split_ib.data(), 0x0000000E00000000ull,
                                     static_cast<uint32_t>(split_ib.size()));
    check(emit_mesh_state_pm4(&split_chain, plan400) == MeshTessStatus::Ok,
          "emit pass 0 state for 400 prims");
    check(emit_mesh_subpass_state_pm4(&split_chain, plan400, 1u) == MeshTessStatus::Ok,
          "emit pass 1 state for 400 prims");
    check(emit_mesh_subpass_state_pm4(&split_chain, plan400, 2u) == MeshTessStatus::InvalidArg,
          "subpass index out of range rejected");
    uint32_t split_ge_max = 0u, split_ge_ngg = 0u, split_exp = 0u;
    check(find_ctx_reg(split_chain, GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP, split_ge_max) &&
              split_ge_max == 128u,
          "pass 1 GE_MAX_OUTPUT_PER_SUBGROUP stays at vertex cap");
    check(find_ctx_reg(split_chain, GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL, split_ge_ngg) &&
              split_ge_ngg == 144u,
          "pass 1 GE_NGG_SUBGRP_CNTL uses 144-primitive window",
          std::to_string(split_ge_ngg));
    check(find_sh_reg(split_chain, kRegSpiShaderGsMeshletExpAlloc, split_exp) &&
              split_exp == (128u | (144u << 9u)),
          "pass 1 SPI_SHADER_GS_MESHLET_EXP_ALLOC uses 144 prims",
          std::to_string(split_exp));

    MeshTaskGfxDispatchDesc tdesc{};
    tdesc.ring_entry_user_sgpr = 2u;
    tdesc.xyz_dim_user_sgpr = 3u;
    tdesc.linear_dispatch_en = true;
    check(emit_dispatch_taskmesh_gfx_pm4(&chain, plan, tdesc) == MeshTessStatus::Ok,
          "emit DISPATCH_TASKMESH_GFX");

    const std::vector<Packet> after_task = parse_packets(chain);
    std::vector<Packet> task_pkts;
    for (const Packet &pkt : after_task) {
        if (pkt.opcode == kPm4OpDispatchTaskmeshGfx)
            task_pkts.push_back(pkt);
    }
    check(task_pkts.size() == 2u, "split emits two DISPATCH_TASKMESH_GFX packets",
          std::to_string(task_pkts.size()));
    const uint32_t ring_reg =
        gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 2u * 4u);
    const uint32_t xyz_reg =
        gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 3u * 4u);
    if (task_pkts.size() == 2u) {
        for (const Packet &pkt : task_pkts) {
            check((pkt.header & GM_NATIVE_PM4_RESET_FILTER_CAM) != 0u,
                  "DISPATCH_TASKMESH_GFX sets RESET_FILTER_CAM");
            check(pkt.payload_dw == 3u, "DISPATCH_TASKMESH_GFX payload count");
            check(pkt.payload[0] == (((ring_reg & 0xFFFFu) << 16u) | (xyz_reg & 0xFFFFu)),
                  "DISPATCH_TASKMESH_GFX packs RING_ENTRY_REG in [31:16] and XYZ_DIM_REG in [15:0]",
                  std::to_string(pkt.payload[0]));
            check(pkt.payload[1] == ((1u << 30u) | (1u << 28u)),
                  "DISPATCH_TASKMESH_GFX sets XYZ_DIM_ENABLE and LINEAR_DISPATCH_ENABLE",
                  std::to_string(pkt.payload[1]));
            check(pkt.payload[2] == GM_NATIVE_DI_SRC_SEL_AUTO_INDEX,
                  "DISPATCH_TASKMESH_GFX initiator");
        }
        check(task_pkts[0].payload == task_pkts[1].payload,
              "split taskmesh passes keep identical grid and ring entry in order");
    }

    MeshTaskGfxDispatchDesc tdesc_no_xyz{};
    tdesc_no_xyz.ring_entry_user_sgpr = 2u;
    tdesc_no_xyz.xyz_dim_user_sgpr = 99u; /* Ignored when XYZ_DIM is disabled. */
    tdesc_no_xyz.disable_xyz_dim = true;
    gm_native_gfx_ib_chain_t xyz_chain{};
    gm_native_gfx_ib_chain_init(&xyz_chain, 64u);
    std::vector<uint32_t> xyz_ib(256u, 0u);
    gm_native_gfx_ib_chain_add_chunk(&xyz_chain, xyz_ib.data(), 0x0000000B00000000ull,
                                     static_cast<uint32_t>(xyz_ib.size()));
    check(emit_dispatch_taskmesh_gfx_pm4(&xyz_chain, plan, tdesc_no_xyz) == MeshTessStatus::Ok,
          "emit taskmesh with XYZ_DIM disabled");
    const std::vector<Packet> xyz_all = parse_packets(xyz_chain);
    std::vector<Packet> xyz_pkts;
    for (const Packet &pkt : xyz_all) {
        if (pkt.opcode == kPm4OpDispatchTaskmeshGfx)
            xyz_pkts.push_back(pkt);
    }
    check(!xyz_pkts.empty() && xyz_pkts[0].payload[0] == ((ring_reg & 0xFFFFu) << 16u),
          "disabled XYZ_DIM clears XYZ_DIM_REG field");
    check(!xyz_pkts.empty() && xyz_pkts[0].payload[1] == 0u,
          "disabled XYZ_DIM clears flags");

    gm_native_gfx_ib_chain_t direct_chain{};
    gm_native_gfx_ib_chain_init(&direct_chain, 64u);
    std::vector<uint32_t> direct_ib(256u, 0u);
    gm_native_gfx_ib_chain_add_chunk(&direct_chain, direct_ib.data(), 0x0000000C00000000ull,
                                     static_cast<uint32_t>(direct_ib.size()));
    check(emit_dispatch_mesh_direct_pm4(&direct_chain, plan) == MeshTessStatus::Ok,
          "emit DISPATCH_MESH_DIRECT");
    const std::vector<Packet> direct_all = parse_packets(direct_chain);
    std::vector<Packet> direct_pkts;
    std::vector<uint32_t> direct_exp_allocs;
    for (const Packet &pkt : direct_all) {
        if (pkt.opcode == kPm4OpDispatchMeshDirect) {
            direct_pkts.push_back(pkt);
        } else if (pkt.opcode == GM_NATIVE_PM4_OP_SET_SH_REG && pkt.payload_dw >= 2u &&
                   (pkt.payload[0] & 0xFFFFu) ==
                       gm_native_gfx12_sh_reg_off(kRegSpiShaderGsMeshletExpAlloc)) {
            direct_exp_allocs.push_back(pkt.payload[1]);
        }
    }
    check(direct_pkts.size() == 2u, "split emits two DISPATCH_MESH_DIRECT packets");
    check(direct_exp_allocs.size() == 2u &&
              direct_exp_allocs[0] == plan.subpasses[0].spi_shader_gs_meshlet_exp_alloc &&
              direct_exp_allocs[1] == plan.subpasses[1].spi_shader_gs_meshlet_exp_alloc,
          "split DISPATCH_MESH_DIRECT emits per-subpass exp_alloc before each pass");
    for (const Packet &pkt : direct_pkts) {
        check(pkt.opcode == kPm4OpDispatchMeshDirect && pkt.payload_dw == 4u &&
                  pkt.payload[0] == 2u && pkt.payload[1] == 3u && pkt.payload[2] == 4u &&
                  pkt.payload[3] == GM_NATIVE_DI_SRC_SEL_AUTO_INDEX,
              "DISPATCH_MESH_DIRECT preserves grid order x,y,z");
    }

    MeshIndirectMultiDesc idesc{};
    idesc.indirect_buffer_va = 0x0000000300000000ull;
    idesc.data_offset = 16u;
    idesc.draw_count = 128u;
    idesc.stride_bytes = 16u;
    idesc.xyz_dim_user_sgpr = 3u;
    idesc.draw_index_user_sgpr = 4u;
    idesc.draw_index_enable = true;
    idesc.count_indirect_enable = true;
    idesc.count_buffer_va = 0x0000000300010000ull;

    gm_native_gfx_ib_chain_t ind_chain{};
    gm_native_gfx_ib_chain_init(&ind_chain, 64u);
    std::vector<uint32_t> ind_ib(512u, 0u);
    gm_native_gfx_ib_chain_add_chunk(&ind_chain, ind_ib.data(), 0x0000000D00000000ull,
                                     static_cast<uint32_t>(ind_ib.size()));
    check(emit_dispatch_mesh_indirect_multi_pm4(&ind_chain, plan, idesc) == MeshTessStatus::Ok,
          "emit DISPATCH_MESH_INDIRECT_MULTI");
    const std::vector<Packet> ind_all = parse_packets(ind_chain);
    std::vector<Packet> ind_pkts;
    std::vector<uint32_t> ind_exp_allocs;
    for (const Packet &pkt : ind_all) {
        if (pkt.opcode == GM_NATIVE_PM4_OP_SET_BASE ||
            pkt.opcode == kPm4OpDispatchMeshIndirectMulti) {
            ind_pkts.push_back(pkt);
        } else if (pkt.opcode == GM_NATIVE_PM4_OP_SET_SH_REG && pkt.payload_dw >= 2u &&
                   (pkt.payload[0] & 0xFFFFu) ==
                       gm_native_gfx12_sh_reg_off(kRegSpiShaderGsMeshletExpAlloc)) {
            ind_exp_allocs.push_back(pkt.payload[1]);
        }
    }
    check(ind_pkts.size() == 4u, "split emits two SET_BASE+INDIRECT_MULTI pairs",
          std::to_string(ind_pkts.size()));
    check(ind_exp_allocs.size() == 2u &&
              ind_exp_allocs[0] == plan.subpasses[0].spi_shader_gs_meshlet_exp_alloc &&
              ind_exp_allocs[1] == plan.subpasses[1].spi_shader_gs_meshlet_exp_alloc,
          "split INDIRECT_MULTI emits per-subpass exp_alloc before each pass");
    if (ind_pkts.size() == 4u) {
        for (uint32_t pair = 0u; pair < 2u; ++pair) {
            const Packet &base = ind_pkts[pair * 2u];
            const Packet &disp = ind_pkts[pair * 2u + 1u];
            check(base.opcode == GM_NATIVE_PM4_OP_SET_BASE && base.payload_dw == 3u &&
                      base.payload[0] == GM_NATIVE_SET_BASE_DRAW_INDIRECT &&
                      base.payload[1] == 0u &&
                      base.payload[2] == 0x00000003u,
                  "SET_BASE draw indirect VA");
            check(disp.opcode == kPm4OpDispatchMeshIndirectMulti && disp.payload_dw == 8u &&
                      (disp.header & GM_NATIVE_PM4_RESET_FILTER_CAM) != 0u,
                  "DISPATCH_MESH_INDIRECT_MULTI header");
            check(disp.payload[0] == 16u && disp.payload[3] == 128u &&
                      disp.payload[4] == 0x00010000u && disp.payload[5] == 0x00000003u &&
                      disp.payload[6] == 16u &&
                      disp.payload[7] == GM_NATIVE_DI_SRC_SEL_AUTO_INDEX,
                  "DISPATCH_MESH_INDIRECT_MULTI fields");
            check(disp.payload[2] == ((1u << 31u) | (1u << 30u) | (1u << 28u)),
                  "DISPATCH_MESH_INDIRECT_MULTI flag bit positions",
                  std::to_string(disp.payload[2]));
        }
    }

    MeshIndirectMultiDesc idesc_no_xyz = idesc;
    idesc_no_xyz.disable_xyz_dim = true;
    idesc_no_xyz.draw_index_enable = false;
    idesc_no_xyz.draw_index_user_sgpr = 99u; /* Ignored when DRAW_INDEX is disabled. */
    gm_native_gfx_ib_chain_t no_xyz_chain{};
    gm_native_gfx_ib_chain_init(&no_xyz_chain, 64u);
    std::vector<uint32_t> no_xyz_ib(512u, 0u);
    gm_native_gfx_ib_chain_add_chunk(&no_xyz_chain, no_xyz_ib.data(), 0x0000000F00000000ull,
                                     static_cast<uint32_t>(no_xyz_ib.size()));
    check(emit_dispatch_mesh_indirect_multi_pm4(&no_xyz_chain, plan, idesc_no_xyz) == MeshTessStatus::Ok,
          "emit indirect mesh with XYZ_DIM and draw index disabled");
    const std::vector<Packet> no_xyz_all = parse_packets(no_xyz_chain);
    std::vector<Packet> no_xyz_pkts;
    for (const Packet &pkt : no_xyz_all) {
        if (pkt.opcode == GM_NATIVE_PM4_OP_SET_BASE ||
            pkt.opcode == kPm4OpDispatchMeshIndirectMulti) {
            no_xyz_pkts.push_back(pkt);
        }
    }
    if (no_xyz_pkts.size() >= 2u) {
        const Packet &disp = no_xyz_pkts[1];
        check(disp.payload[1] == 0u,
              "disabled XYZ_DIM and draw index clear DW1 register fields");
        check(disp.payload[2] == kMeshIndMultiCountIndirectEn,
              "disabled XYZ_DIM clears XYZ_DIM_ENABLE");
    }

    chain.total_draws_emitted = 0u;
    const MeshTessPm4ValidationResult val = validate_mesh_tess_pm4(ib.data(), chain.chunks[0].len_dw);
    check(val.valid && val.status == MeshTessStatus::Ok, "combined mesh state validates", val.error);
}

void test_threadgroup_and_split_edges() {
    const gm_native_gpu_profile_t prof =
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);

    auto base_req = []() {
        MeshDispatchPlanRequest req{};
        req.has_object_stage = true;
        req.object_threads[0] = 32u;
        req.object_threads[1] = 1u;
        req.object_threads[2] = 1u;
        req.mesh_threads[0] = 64u;
        req.mesh_threads[1] = 1u;
        req.mesh_threads[2] = 1u;
        req.grid_dims[0] = 1u;
        req.grid_dims[1] = 1u;
        req.grid_dims[2] = 1u;
        req.payload_bytes = 64u;
        req.max_output_vertices = 128u;
        req.max_output_primitives = 128u;
        req.topology = MeshOutputTopology::Triangle;
        return req;
    };

    MeshDispatchPlan plan{};
    MeshDispatchPlanRequest req = base_req();
    req.mesh_threads[0] = 256u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok,
          "mesh 256x1x1 threadgroup accepted");
    req.mesh_threads[0] = 16u;
    req.mesh_threads[1] = 16u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok,
          "mesh 16x16x1 (256 threads) accepted");
    req.mesh_threads[0] = 16u;
    req.mesh_threads[1] = 17u;
    req.mesh_threads[2] = 1u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
          "mesh 272-thread group rejected fail-closed");
    req = base_req();
    req.mesh_threads[0] = 257u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
          "mesh axis > 256 rejected fail-closed");

    req = base_req();
    req.object_threads[0] = 32u;
    req.object_threads[1] = 32u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok,
          "object 1024-thread ACE group accepted with mesh 64");
    req.object_threads[1] = 33u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
          "object 1056-thread group rejected fail-closed");
    req = base_req();
    req.object_threads[0] = 0x80000000u;
    req.object_threads[1] = 0x80000000u;
    req.object_threads[2] = 4u; /* 2^31 * 2^31 * 4 wraps to 0 in uint64_t. */
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::ThreadgroupOutOfBounds,
          "object threadgroup product overflow rejected fail-closed");

    req = base_req();
    req.max_output_primitives = 128u;
    req.max_output_vertices = 384u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::VertexCountOverflow,
          "vertex-only >256 split rejected (compiler unsupported)");

    req.max_output_primitives = 512u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::VertexCountOverflow,
          "512 prim / 384 vert rejected (compiler caps max_output_vertices <= 256)");
    req.max_output_vertices = 256u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::Ok,
          "512 prim / 256 vert split accepted");
    check(plan.split_factor == 2u && plan.uses_ngg_split_emulation,
          "512/256 activates 2-pass split");
    check(plan.subpasses[0].prim_start == 0u && plan.subpasses[0].prim_count == 256u &&
              plan.subpasses[1].prim_start == 256u && plan.subpasses[1].prim_count == 256u,
          "512/256 primitive windows stay [0..255] and [256..511]");
    check(plan.subpasses[0].vert_count == 256u && plan.subpasses[1].vert_count == 256u,
          "512/256 keeps all 256 vertices in both primitive subpasses");

    int failures_before = g_fail;
    for (uint32_t prims = 1u; prims <= 512u; ++prims) {
        req = base_req();
        req.max_output_vertices = 256u;
        req.max_output_primitives = prims;
        MeshDispatchPlan plan_iter{};
        const MeshTessStatus st = plan_mesh_dispatch(&prof, req, plan_iter);
        const uint32_t expect_p0 = std::min(prims, 256u);
        const uint32_t expect_p1 = prims - expect_p0;
        const bool ok =
            st == MeshTessStatus::Ok &&
            plan_iter.split_factor == (prims > 256u ? 2u : 1u) &&
            plan_iter.subpasses[0].prim_start == 0u &&
            plan_iter.subpasses[0].prim_count == expect_p0 &&
            plan_iter.subpasses[1].prim_start == expect_p0 &&
            plan_iter.subpasses[1].prim_count == expect_p1 &&
            plan_iter.hw_max_prims_per_subgroup == expect_p0 &&
            plan_iter.subpasses[0].ge_ngg_subgrp_cntl == expect_p0 &&
            (expect_p1 == 0u ||
             plan_iter.subpasses[1].ge_ngg_subgrp_cntl == expect_p1);
        if (!ok) {
            check(false, "exhaustive primitive window",
                  std::to_string(prims) + ": " + mesh_tess_status_name(st));
            break;
        }
    }
    if (g_fail == failures_before) {
        check(true, "exhaustive prim counts 1..512 preserve 256-window order");
    }

    req = base_req();
    req.max_output_primitives = 512u;
    req.grid_dims[0] = 4096u;
    req.grid_dims[1] = 4096u;
    req.grid_dims[2] = 1u;
    check(plan_mesh_dispatch(&prof, req, plan) == MeshTessStatus::GridOutOfBounds,
          "split dispatch exceeding 2^24 total threadgroups rejected fail-closed");
}

void test_tess_gfx12_stage_bits() {
    const gm_native_gpu_profile_t prof =
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
    TessPipelineConfig cfg{};
    cfg.hs_wave32 = true;
    cfg.gs_wave32 = true;
    TessEncodedRegs regs{};
    check(encode_tess_pipeline_regs(&prof, cfg, regs) == MeshTessStatus::Ok,
          "tess pipeline encode for GFX12 stage bits");
    const uint32_t expected = kVgtStagesHsEn | kVgtStagesHsW32En |
                              kVgtStagesGsW32En | kVgtStagesPrimgenPassthruNoMsg;
    check(regs.vgt_shader_stages_en == expected,
          "GFX12 TES default stages use HS/GS_W32/PRIMGEN_PASSTHRU_NO_MSG",
          std::to_string(regs.vgt_shader_stages_en));
}

void test_validator_strictness() {
    const uint32_t ring_reg =
        gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0);
    const uint32_t xyz_reg =
        gm_native_gfx12_sh_reg_off(GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + 4u);

    auto validate_one = [](const std::vector<uint32_t> &stream) {
        return validate_mesh_tess_pm4(stream.data(), static_cast<uint32_t>(stream.size()));
    };

    std::vector<uint32_t> task_ok;
    emit_packet(task_ok, kPm4OpDispatchTaskmeshGfx,
                {((ring_reg & 0xFFFFu) << 16u) | (xyz_reg & 0xFFFFu),
                 (1u << 30u), GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(task_ok).valid, "valid GFX12 taskmesh packet accepts XYZ_DIM_ENABLE bit 30");

    std::vector<uint32_t> task_bad_reserved;
    emit_packet(task_bad_reserved, kPm4OpDispatchTaskmeshGfx,
                {((ring_reg & 0xFFFFu) << 16u) | (xyz_reg & 0xFFFFu),
                 1u, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(task_bad_reserved).status == MeshTessStatus::MalformedPm4,
          "taskmesh rejects reserved low flag bit");

    std::vector<uint32_t> task_bad_mode1;
    emit_packet(task_bad_mode1, kPm4OpDispatchTaskmeshGfx,
                {((ring_reg & 0xFFFFu) << 16u) | (xyz_reg & 0xFFFFu),
                 (1u << 29u), GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(task_bad_mode1).status == MeshTessStatus::MalformedPm4,
          "taskmesh rejects MODE1_ENABLE on GFX12");

    auto make_ind_stream = [&](uint32_t set_base_kind, uint32_t flags, uint64_t count_va) {
        std::vector<uint32_t> stream;
        const uint32_t xyz_off = (flags & kMeshIndMultiXyzDimEn) ? xyz_reg : 0u;
        const uint32_t draw_off = (flags & kMeshIndMultiDrawIndexEn) ? ring_reg : 0u;
        emit_packet(stream, GM_NATIVE_PM4_OP_SET_BASE,
                    {set_base_kind, 0x00000000u, 0x00000003u});
        emit_packet(stream, kPm4OpDispatchMeshIndirectMulti,
                    {0u, (xyz_off & 0xFFFFu) | ((draw_off & 0xFFFFu) << 16u), flags, 1u,
                     static_cast<uint32_t>(count_va & 0xFFFFFFFFull),
                     static_cast<uint32_t>(count_va >> 32u), 12u,
                     GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
        return stream;
    };

    const std::vector<uint32_t> ind_ok =
        make_ind_stream(GM_NATIVE_SET_BASE_DRAW_INDIRECT,
                        (1u << 30u) | (1u << 28u), 0x0000000300010000ull);
    check(validate_one(ind_ok).valid, "indirect multi accepts hardware flag bits");

    const std::vector<uint32_t> ind_missing_count =
        make_ind_stream(GM_NATIVE_SET_BASE_DRAW_INDIRECT, (1u << 30u) | (1u << 28u), 0ull);
    check(validate_one(ind_missing_count).status == MeshTessStatus::NonCanonicalAddress,
          "indirect multi rejects COUNT_INDIRECT_ENABLE without count VA");

    const std::vector<uint32_t> ind_legacy_flag =
        make_ind_stream(GM_NATIVE_SET_BASE_DRAW_INDIRECT, 1u, 0ull);
    check(validate_one(ind_legacy_flag).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects reserved low flag bit");

    const std::vector<uint32_t> ind_mode1 =
        make_ind_stream(GM_NATIVE_SET_BASE_DRAW_INDIRECT, (1u << 27u) | (1u << 28u), 0ull);
    check(validate_one(ind_mode1).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects MODE1_ENABLE on GFX12");

    const std::vector<uint32_t> bad_base =
        make_ind_stream(0u, (1u << 28u), 0ull);
    check(validate_one(bad_base).status == MeshTessStatus::MalformedPm4,
          "SET_BASE rejects non-draw-indirect index");

    auto ctx_stream = [](uint32_t addr, uint32_t val) {
        std::vector<uint32_t> s;
        emit_packet(s, GM_NATIVE_PM4_OP_SET_CONTEXT_REG,
                    {gm_native_gfx12_ctx_reg_off(addr), val});
        return s;
    };
    auto ucfg_stream = [](uint32_t addr, uint32_t val) {
        std::vector<uint32_t> s;
        emit_packet(s, GM_NATIVE_PM4_OP_SET_UCONFIG_REG,
                    {gm_native_gfx12_ucfg_reg_off(addr), val});
        return s;
    };
    auto sh_stream = [](uint32_t addr, uint32_t val) {
        std::vector<uint32_t> s;
        emit_packet(s, GM_NATIVE_PM4_OP_SET_SH_REG,
                    {gm_native_gfx12_sh_reg_off(addr), val});
        return s;
    };

    check(validate_one(ctx_stream(GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL,
                                  (1u << 9u) | 256u)).status == MeshTessStatus::MalformedPm4,
          "validator rejects THDS_PER_SUBGRP on fast-launch mesh");
    check(validate_one(ctx_stream(GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN,
                                  kVgtStagesGsFastLaunch | kVgtStagesGsEn)).status ==
              MeshTessStatus::MalformedPm4,
          "validator rejects GS_EN with GS_FAST_LAUNCH");
    check(validate_one(ctx_stream(kRegVgtGsMaxVertOut, 300u)).status ==
              MeshTessStatus::VertexCountOverflow,
          "validator rejects VGT_GS_MAX_VERT_OUT > 256");
    check(validate_one(sh_stream(kRegSpiShaderGsMeshletExpAlloc, 300u)).status ==
              MeshTessStatus::PrimitiveCountOverflow,
          "validator rejects MESHLET_EXP_ALLOC > 256");
    check(validate_one(ucfg_stream(kRegGeCntl, 1u)).status == MeshTessStatus::MalformedPm4,
          "validator rejects GE_CNTL PRIM_GRP_SIZE=0");
    check(validate_one(ctx_stream(GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                                  256u | (1u << 10u))).status ==
              MeshTessStatus::PrimitiveCountOverflow,
          "validator rejects GE_MAX_OUTPUT reserved high bits");

    std::vector<uint32_t> ind_bad_xyz;
    emit_packet(ind_bad_xyz, GM_NATIVE_PM4_OP_SET_BASE,
                {GM_NATIVE_SET_BASE_DRAW_INDIRECT, 0u, 3u});
    emit_packet(ind_bad_xyz, kPm4OpDispatchMeshIndirectMulti,
                {0u, 0u, kMeshIndMultiXyzDimEn, 1u, 0u, 0u, 12u,
                 GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(ind_bad_xyz).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects XYZ_DIM_ENABLE with zero register");
    std::vector<uint32_t> ind_missing_draw_idx;
    emit_packet(ind_missing_draw_idx, GM_NATIVE_PM4_OP_SET_BASE,
                {GM_NATIVE_SET_BASE_DRAW_INDIRECT, 0u, 3u});
    emit_packet(ind_missing_draw_idx, kPm4OpDispatchMeshIndirectMulti,
                {0u, (xyz_reg & 0xFFFFu), kMeshIndMultiDrawIndexEn | kMeshIndMultiXyzDimEn,
                 1u, 0u, 0u, 12u, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(ind_missing_draw_idx).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects DRAW_INDEX_ENABLE with zero register");

    std::vector<uint32_t> ind_xyz_without_flag;
    emit_packet(ind_xyz_without_flag, GM_NATIVE_PM4_OP_SET_BASE,
                {GM_NATIVE_SET_BASE_DRAW_INDIRECT, 0u, 3u});
    emit_packet(ind_xyz_without_flag, kPm4OpDispatchMeshIndirectMulti,
                {0u, (xyz_reg & 0xFFFFu), 0u, 1u, 0u, 0u, 12u,
                 GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(ind_xyz_without_flag).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects XYZ_DIM_REG set without XYZ_DIM_ENABLE");

    std::vector<uint32_t> ind_idx_without_flag;
    emit_packet(ind_idx_without_flag, GM_NATIVE_PM4_OP_SET_BASE,
                {GM_NATIVE_SET_BASE_DRAW_INDIRECT, 0u, 3u});
    emit_packet(ind_idx_without_flag, kPm4OpDispatchMeshIndirectMulti,
                {0u, ((ring_reg & 0xFFFFu) << 16u), 0u, 1u, 0u, 0u, 12u,
                 GM_NATIVE_DI_SRC_SEL_AUTO_INDEX});
    check(validate_one(ind_idx_without_flag).status == MeshTessStatus::MalformedPm4,
          "indirect multi rejects DRAW_INDEX_REG set without DRAW_INDEX_ENABLE");

    MeshDispatchPlanRequest req{};
    req.has_object_stage = true;
    req.object_threads[0] = 32u;
    req.object_threads[1] = 1u;
    req.object_threads[2] = 1u;
    req.mesh_threads[0] = 64u;
    req.mesh_threads[1] = 1u;
    req.mesh_threads[2] = 1u;
    req.grid_dims[0] = 1u;
    req.grid_dims[1] = 1u;
    req.grid_dims[2] = 1u;
    req.payload_bytes = 64u;
    req.max_output_vertices = 128u;
    req.max_output_primitives = 400u;
    MeshDispatchPlan good_plan{};
    const gm_native_gpu_profile_t prof =
        make_profile(GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
    check(plan_mesh_dispatch(&prof, req, good_plan) == MeshTessStatus::Ok,
          "plan for fail-closed mutation test");
    MeshDispatchPlan bad_plan = good_plan;
    bad_plan.subpasses[1].prim_count = 100u;
    std::vector<uint32_t> dummy_ib(64u, 0u);
    gm_native_gfx_ib_chain_t dummy_chain{};
    gm_native_gfx_ib_chain_init(&dummy_chain, 8u);
    gm_native_gfx_ib_chain_add_chunk(&dummy_chain, dummy_ib.data(), 0x0000001000000000ull,
                                     static_cast<uint32_t>(dummy_ib.size()));
    check(emit_mesh_state_pm4(&dummy_chain, bad_plan) == MeshTessStatus::InvalidArg,
          "emitter rejects inconsistent split plan fail-closed");

    MeshDispatchPlan wrong_window = good_plan;
    wrong_window.subpasses[0].prim_count = 200u;
    wrong_window.subpasses[0].ge_ngg_subgrp_cntl = 200u;
    wrong_window.subpasses[0].spi_shader_gs_meshlet_exp_alloc = 128u | (200u << 9u);
    wrong_window.subpasses[1].prim_start = 200u;
    wrong_window.subpasses[1].prim_count = 200u;
    wrong_window.subpasses[1].ge_ngg_subgrp_cntl = 200u;
    wrong_window.subpasses[1].spi_shader_gs_meshlet_exp_alloc = 128u | (200u << 9u);
    wrong_window.hw_max_prims_per_subgroup = 200u;
    wrong_window.ge_ngg_subgrp_cntl = 200u;
    wrong_window.spi_shader_gs_meshlet_exp_alloc = 128u | (200u << 9u);
    check(emit_mesh_state_pm4(&dummy_chain, wrong_window) ==
              MeshTessStatus::PrimitiveCountOverflow,
          "emitter rejects non-256 first split window fail-closed");

    MeshDispatchPlan bad_stages = good_plan;
    bad_stages.vgt_shader_stages_en |= kVgtStagesHsEn;
    check(emit_mesh_state_pm4(&dummy_chain, bad_stages) == MeshTessStatus::InvalidArg,
          "emitter rejects non-mesh stage bits in mesh plan");

    MeshDispatchPlan bad_primid = good_plan;
    bad_primid.vgt_primitiveid_en = 1u;
    check(emit_mesh_state_pm4(&dummy_chain, bad_primid) == MeshTessStatus::InvalidArg,
          "emitter rejects reserved VGT_PRIMITIVEID_EN bits");

    MeshDispatchPlan huge_grid = good_plan;
    huge_grid.effective_grid_dims[0] = 4096u;
    huge_grid.effective_grid_dims[1] = 4096u;
    huge_grid.effective_grid_dims[2] = 1u;
    const MeshTessStatus huge_grid_st = emit_mesh_state_pm4(&dummy_chain, huge_grid);
    check(huge_grid_st == MeshTessStatus::GridOutOfBounds,
          "emitter rejects split plan exceeding 2^24 total threadgroups",
          mesh_tess_status_name(huge_grid_st));

    MeshDispatchPlan max_unsplit_grid = good_plan;
    max_unsplit_grid.split_factor = 1u;
    max_unsplit_grid.uses_ngg_split_emulation = false;
    max_unsplit_grid.subpasses[1].prim_start = 0u;
    max_unsplit_grid.subpasses[1].prim_count = 0u;
    max_unsplit_grid.subpasses[1].vert_count = 0u;
    max_unsplit_grid.subpasses[1].ge_max_output_per_subgroup = 0u;
    max_unsplit_grid.subpasses[1].ge_ngg_subgrp_cntl = 0u;
    max_unsplit_grid.subpasses[1].spi_shader_gs_meshlet_exp_alloc = 0u;
    max_unsplit_grid.subpasses[0].prim_count = 256u;
    max_unsplit_grid.subpasses[0].ge_ngg_subgrp_cntl = 256u;
    max_unsplit_grid.subpasses[0].spi_shader_gs_meshlet_exp_alloc =
        128u | (256u << 9u);
    max_unsplit_grid.hw_max_prims_per_subgroup = 256u;
    max_unsplit_grid.ge_ngg_subgrp_cntl = 256u;
    max_unsplit_grid.spi_shader_gs_meshlet_exp_alloc = 128u | (256u << 9u);
    max_unsplit_grid.effective_grid_dims[0] = 4096u;
    max_unsplit_grid.effective_grid_dims[1] = 4096u;
    max_unsplit_grid.effective_grid_dims[2] = 1u;
    const MeshTessStatus max_unsplit_st = emit_mesh_state_pm4(&dummy_chain, max_unsplit_grid);
    check(max_unsplit_st == MeshTessStatus::Ok,
          "emitter accepts exact 2^24 single-pass grid",
          mesh_tess_status_name(max_unsplit_st));

    huge_grid.split_factor = 2u;
    huge_grid.uses_ngg_split_emulation = true;
    huge_grid.effective_grid_dims[0] = 4096u;
    huge_grid.effective_grid_dims[1] = 4096u;
    huge_grid.effective_grid_dims[2] = 1u;
    const MeshTessStatus huge_grid_split_st = emit_mesh_state_pm4(&dummy_chain, huge_grid);
    check(huge_grid_split_st == MeshTessStatus::GridOutOfBounds,
          "emitter rejects split-amplified grid above 2^24",
          mesh_tess_status_name(huge_grid_split_st));
}

} // namespace

int main() {
    test_split_windows();
    test_ring_boundaries();
    test_mesh_state_and_dispatch_encoding();
    test_threadgroup_and_split_edges();
    test_tess_gfx12_stage_bits();
    test_validator_strictness();
    std::printf("SUMMARY: passed=%d failed=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
