/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m3_vft.cpp - Offline ASan+UBSan regression tests for pure-native
 * MTLVisibleFunctionTable / MTLLinkedFunctions / MTLFunctionHandle remap BO ABI,
 * kill-switch/WindowServer policy, dedup, dynamic swap, OOB safety, and bind
 * validation.
 */
#include "native/gm_native_vft_pure.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
            ++g_fail;                                                              \
            return;                                                                \
        }                                                                          \
    } while (0)

using namespace gm::native::vft;

static void test_vft_policy() {
    CHECK(!native_vft_enabled(nullptr), "default NULL env keeps unverified VFT disabled");
    CHECK(!native_vft_enabled(""), "empty env keeps unverified VFT disabled");
    CHECK(!native_vft_enabled("0"), "GARNET_NATIVE_VFT=0 disables VFT");
    CHECK(native_vft_enabled("1"), "GARNET_NATIVE_VFT=1 enables VFT for hardware testing");
    CHECK(!native_vft_enabled("true"), "only exact GARNET_NATIVE_VFT=1 enables VFT");

    CHECK(!native_vft_ready(false, nullptr), "non-WS default env keeps VFT ready=false until live pass");
    CHECK(native_vft_ready(false, "1"), "non-WS GARNET_NATIVE_VFT=1 reports VFT ready");
    CHECK(!native_vft_ready(true, "1"), "WindowServer must force VFT ready=false even with env=1");
    CHECK(!native_vft_ready(false, "0"), "GARNET_NATIVE_VFT=0 must force ready=false");
    ++g_pass;
}

static void test_vft_remap_bo_abi_and_swap() {
    std::string err;
    uint64_t allocBytes = 0ull;
    CHECK(validate_vft_descriptor(0u, allocBytes, err) && allocBytes == 256ull,
          "0-slot VFT allocates 256B aligned header");
    CHECK(validate_vft_descriptor(4u, allocBytes, err) && allocBytes == 256ull,
          "4-slot VFT allocates 256B aligned BO");
    CHECK(validate_vft_descriptor(100u, allocBytes, err) &&
              allocBytes >= kGmNativeVftRemapHeaderBytes + 100ull * 4ull &&
              (allocBytes & 255ull) == 0ull,
          "100-slot VFT aligns up to 256B");
    CHECK(!validate_vft_descriptor(kGmNativeVftMaxFunctionCount + 1ull, allocBytes, err),
          "functionCount > 65536 fails closed");

    std::vector<uint8_t> bo(256u, 0xAAu);
    CHECK(init_vft_remap_buffer(bo.data(), bo.size(), 4u, err), "init remap buffer");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == kGmNativeVftEmptySlot,
          "unpopulated slot returns empty sentinel");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 3u) == kGmNativeVftEmptySlot,
          "slot 3 initialized to empty sentinel");

    /* Populate [0->0, 1->1, 2->2, 3->nil]. */
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 0u, 0u, 3u, err), "write slot 0");
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 1u, 1u, 3u, err), "write slot 1");
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 2u, 2u, 3u, err), "write slot 2");
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 3u, kGmNativeVftEmptySlot, 3u, err),
          "write nil slot 3");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == 0u, "slot 0 -> 0");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 1u) == 1u, "slot 1 -> 1");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 2u) == 2u, "slot 2 -> 2");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 3u) == kGmNativeVftEmptySlot, "slot 3 -> empty");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 4u) == kGmNativeVftEmptySlot, "OOB slot 4 -> empty");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 99u) == kGmNativeVftEmptySlot, "OOB slot 99 -> empty");

    /* Dynamic swap in place: [2, 0, 1]. */
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 0u, 2u, 3u, err), "swap slot 0");
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 1u, 0u, 3u, err), "swap slot 1");
    CHECK(write_vft_remap_slot(bo.data(), bo.size(), 4u, 2u, 1u, 3u, err), "swap slot 2");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == 2u &&
              vft_lookup_slot_sim(bo.data(), bo.size(), 1u) == 0u &&
              vft_lookup_slot_sim(bo.data(), bo.size(), 2u) == 1u,
          "dynamic swap reflected immediately in remap BO");

    /* Fail-closed writes & corrupt magic readback. */
    CHECK(!write_vft_remap_slot(bo.data(), bo.size(), 4u, 4u, 0u, 3u, err),
          "OOB slot write fails closed");
    CHECK(!write_vft_remap_slot(bo.data(), bo.size(), 4u, 0u, 3u, 3u, err),
          "target_id >= target_count fails closed");
    CHECK(!init_vft_remap_buffer(bo.data(), 4u, 4u, err), "short buffer init fails closed");
    CHECK(vft_lookup_slot_sim(nullptr, 0u, 0u) == kGmNativeVftEmptySlot, "null BO lookup safe");
    bo[4] ^= 0xFFu;
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == kGmNativeVftEmptySlot,
          "corrupt GVFT magic returns empty sentinel");
    ++g_pass;
}

static void test_vft_dedup_bind_and_ownership() {
    std::vector<std::string> names;
    std::string err;
    CHECK(collect_linked_function_names(
              {"op_add", "op_mul", "op_add", "op_xor"},
              {"op_mul", "priv_helper"},
              names, err),
          "collect_linked_function_names succeeds");
    CHECK(names.size() == 4u && names[0] == "op_add" && names[1] == "op_mul" &&
              names[2] == "op_xor" && names[3] == "priv_helper",
          "dedup preserves deterministic first-seen order across public+private");
    CHECK(!collect_linked_function_names({""}, {}, names, err),
          "empty linked function name rejected fail-closed");

    uint64_t outVa = 0xDEADBEEFull;
    uint64_t outLen = 0xCAFEBABEull;
    CHECK(validate_vft_bind_slot(0ull, 0ull, 3u, 31u, outVa, outLen) &&
              outVa == 0ull && outLen == 0ull,
          "nil VFT clears slot");
    CHECK(validate_vft_bind_slot(0x200000ull, 256ull, 3u, 31u, outVa, outLen) &&
              outVa == 0x200000ull && outLen == 256ull,
          "valid VFT bind succeeds");
    CHECK(!validate_vft_bind_slot(0x200000ull, 256ull, 31u, 31u, outVa, outLen),
          "slot == max_slots rejected");
    CHECK(!validate_vft_bind_slot(0x200080ull, 256ull, 3u, 31u, outVa, outLen),
          "non-256B-aligned VFT VA rejected");
    CHECK(!validate_vft_bind_slot(0x0001000000000000ull, 256ull, 3u, 31u, outVa, outLen),
          "non-canonical 48-bit VFT VA rejected");
    CHECK(!validate_vft_bind_slot(0x200000ull, 4ull, 3u, 31u, outVa, outLen),
          "VFT buffer < 8B header rejected");
    CHECK(!validate_vft_bind_slot(0x200000ull, 0ull, 3u, 31u, outVa, outLen),
          "non-zero VFT VA with zero size rejected");

    int psoA = 1, psoB = 2;
    CHECK(validate_vft_handle_ownership(&psoA, &psoA), "matching PSO handle allowed");
    CHECK(!validate_vft_handle_ownership(&psoA, &psoB), "cross-PSO handle rejected");
    CHECK(!validate_vft_handle_ownership(nullptr, &psoA), "null handle owner rejected");
    ++g_pass;
}

static void test_ift_remap_opaque_and_empty_slots() {
    std::string err;
    std::vector<uint8_t> bo(256u, 0xAAu);
    CHECK(init_vft_remap_buffer(bo.data(), bo.size(), 3u, err), "init 3-slot IFT remap BO");
    CHECK(write_ift_remap_slot(bo.data(), bo.size(), 3u, 0u, 0u, 2u, err), "IFT slot 0 -> AABB sphere");
    CHECK(write_ift_remap_slot(bo.data(), bo.size(), 3u, 1u, 1u, 2u, err), "IFT slot 1 -> tri any-hit");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == 0u, "IFT lookup slot 0");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 1u) == 1u, "IFT lookup slot 1");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 2u) == kGmNativeVftEmptySlot, "IFT slot 2 empty");

    /* Swap slot 1 to opaque triangle sentinel and slot 0 to nil on the same PSO table. */
    CHECK(write_ift_remap_slot(bo.data(), bo.size(), 3u, 1u, kGmNativeIftOpaqueTriSlot, 2u, err),
          "IFT slot 1 opaque-triangle swap");
    CHECK(write_ift_remap_slot(bo.data(), bo.size(), 3u, 0u, kGmNativeVftEmptySlot, 2u, err),
          "IFT slot 0 clear to empty");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 1u) == kGmNativeIftOpaqueTriSlot,
          "IFT slot 1 returns 0xFFFFFFFEu opaque sentinel");
    CHECK(vft_lookup_slot_sim(bo.data(), bo.size(), 0u) == kGmNativeVftEmptySlot,
          "IFT slot 0 returns 0xFFFFFFFFu empty sentinel");
    CHECK(!write_ift_remap_slot(bo.data(), bo.size(), 3u, 0u, 2u, 2u, err),
          "IFT out-of-range target_id rejected");
    CHECK(!write_ift_remap_slot(bo.data(), bo.size(), 3u, 0u, 0xFFFFFFFDu, 2u, err),
          "IFT unknown sentinel rejected");
    CHECK(!write_ift_remap_slot(bo.data(), bo.size(), 3u, 3u, kGmNativeIftOpaqueTriSlot, 2u, err),
          "IFT OOB slot write rejected");

    /* 0-slot empty IFT always returns empty sentinel on any SBT offset. */
    std::vector<uint8_t> emptyBo(256u, 0u);
    CHECK(init_vft_remap_buffer(emptyBo.data(), emptyBo.size(), 0u, err), "init 0-slot IFT");
    CHECK(vft_lookup_slot_sim(emptyBo.data(), emptyBo.size(), 0u) == kGmNativeVftEmptySlot,
          "0-slot IFT lookup 0 returns empty sentinel");
    CHECK(vft_lookup_slot_sim(emptyBo.data(), emptyBo.size(), 5u) == kGmNativeVftEmptySlot,
          "0-slot IFT lookup 5 returns empty sentinel");
    ++g_pass;
}

int main() {
    test_vft_policy();
    test_vft_remap_bo_abi_and_swap();
    test_vft_dedup_bind_and_ownership();
    test_ift_remap_opaque_and_empty_slots();
    std::printf("test_native_m3_vft: pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
