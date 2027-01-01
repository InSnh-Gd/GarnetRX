// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Per-ASIC firmware registry backing fw_get(), fw_find_by_name(), and fw_chip_complete().

#include "../fw/fw_table.h"
#include "amdgpu_asic.h"

#include <string.h>

#ifndef GARNET_EMBED_FW
#define GARNET_EMBED_FW 1
#endif

#if !GARNET_EMBED_FW
#include "garnet_fw_loader_pure.h"
#endif

namespace amdgpu {

namespace {

constexpr uint32_t kChipCount = 2u; // 0 = Navi 48, 1 = Navi 44
constexpr uint32_t kBlobCount = static_cast<uint32_t>(FwId::Count);

inline bool chip_slot_of(const AsicInfo *asic, uint32_t &outSlot) {
    if (!asic) return false;
    if (asic->id == AsicId::Navi48) { outSlot = 0u; return true; }
    if (asic->id == AsicId::Navi44) { outSlot = 1u; return true; }
    return false;
}

constexpr FwId kRequiredChipIds[] = {
    FwId::PSP_SOS,
    FwId::PSP_TA,
    FwId::GC_IMU,
    FwId::GC_PFP,
    FwId::GC_ME,
    FwId::GC_MEC,
    FwId::GC_UNI_MES,
    FwId::GC_RLC,
    FwId::SMU,
    FwId::SDMA,
};

#if GARNET_EMBED_FW

extern "C" {
#define DECL_FW(sym) \
    extern const uint8_t fw_##sym[]; \
    extern const size_t  fw_##sym##_size;

DECL_FW(psp_14_0_3_sos)
DECL_FW(psp_14_0_3_ta)
DECL_FW(gc_12_0_1_imu)
DECL_FW(gc_12_0_1_pfp)
DECL_FW(gc_12_0_1_me)
DECL_FW(gc_12_0_1_mec)
DECL_FW(gc_12_0_1_uni_mes)
DECL_FW(gc_12_0_1_rlc)
DECL_FW(smu_14_0_3)
DECL_FW(sdma_7_0_1)

DECL_FW(psp_14_0_2_sos)
DECL_FW(psp_14_0_2_ta)
DECL_FW(gc_12_0_0_imu)
DECL_FW(gc_12_0_0_pfp)
DECL_FW(gc_12_0_0_me)
DECL_FW(gc_12_0_0_mec)
DECL_FW(gc_12_0_0_uni_mes)
DECL_FW(gc_12_0_0_rlc)
DECL_FW(smu_14_0_2)
DECL_FW(sdma_7_0_0)

DECL_FW(dcn_4_0_1_dmcub)
DECL_FW(vcn_5_0_0)
#undef DECL_FW
}

struct RawSym {
    const uint8_t *data;
    const size_t  *sizePtr;
    const char    *name;
    FwId           id;
};

static const RawSym kEmbeddedRaw[kChipCount][kBlobCount] = {
    // [0] Navi 48
    {
        { fw_psp_14_0_3_sos,  &fw_psp_14_0_3_sos_size,  "psp_14_0_3_sos",  FwId::PSP_SOS },
        { fw_psp_14_0_3_ta,   &fw_psp_14_0_3_ta_size,   "psp_14_0_3_ta",   FwId::PSP_TA },
        { fw_gc_12_0_1_imu,   &fw_gc_12_0_1_imu_size,   "gc_12_0_1_imu",   FwId::GC_IMU },
        { fw_gc_12_0_1_pfp,   &fw_gc_12_0_1_pfp_size,   "gc_12_0_1_pfp",   FwId::GC_PFP },
        { fw_gc_12_0_1_me,    &fw_gc_12_0_1_me_size,    "gc_12_0_1_me",    FwId::GC_ME },
        { fw_gc_12_0_1_mec,   &fw_gc_12_0_1_mec_size,   "gc_12_0_1_mec",   FwId::GC_MEC },
        { nullptr,            nullptr,                  "gc_12_0_1_mes",   FwId::GC_MES },
        { nullptr,            nullptr,                  "gc_12_0_1_mes1",  FwId::GC_MES1 },
        { fw_gc_12_0_1_uni_mes, &fw_gc_12_0_1_uni_mes_size, "gc_12_0_1_uni_mes", FwId::GC_UNI_MES },
        { fw_gc_12_0_1_rlc,   &fw_gc_12_0_1_rlc_size,   "gc_12_0_1_rlc",   FwId::GC_RLC },
        { nullptr,            nullptr,                  "gc_12_0_1_toc",   FwId::GC_TOC },
        { fw_smu_14_0_3,      &fw_smu_14_0_3_size,      "smu_14_0_3",      FwId::SMU },
        { fw_sdma_7_0_1,      &fw_sdma_7_0_1_size,      "sdma_7_0_1",      FwId::SDMA },
        { fw_dcn_4_0_1_dmcub, &fw_dcn_4_0_1_dmcub_size, "dcn_4_0_1_dmcub", FwId::DCN_DMUB },
        { fw_vcn_5_0_0,       &fw_vcn_5_0_0_size,       "vcn_5_0_0",       FwId::VCN },
    },
    // [1] Navi 44
    {
        { fw_psp_14_0_2_sos,  &fw_psp_14_0_2_sos_size,  "psp_14_0_2_sos",  FwId::PSP_SOS },
        { fw_psp_14_0_2_ta,   &fw_psp_14_0_2_ta_size,   "psp_14_0_2_ta",   FwId::PSP_TA },
        { fw_gc_12_0_0_imu,   &fw_gc_12_0_0_imu_size,   "gc_12_0_0_imu",   FwId::GC_IMU },
        { fw_gc_12_0_0_pfp,   &fw_gc_12_0_0_pfp_size,   "gc_12_0_0_pfp",   FwId::GC_PFP },
        { fw_gc_12_0_0_me,    &fw_gc_12_0_0_me_size,    "gc_12_0_0_me",    FwId::GC_ME },
        { fw_gc_12_0_0_mec,   &fw_gc_12_0_0_mec_size,   "gc_12_0_0_mec",   FwId::GC_MEC },
        { nullptr,            nullptr,                  "gc_12_0_0_mes",   FwId::GC_MES },
        { nullptr,            nullptr,                  "gc_12_0_0_mes1",  FwId::GC_MES1 },
        { fw_gc_12_0_0_uni_mes, &fw_gc_12_0_0_uni_mes_size, "gc_12_0_0_uni_mes", FwId::GC_UNI_MES },
        { fw_gc_12_0_0_rlc,   &fw_gc_12_0_0_rlc_size,   "gc_12_0_0_rlc",   FwId::GC_RLC },
        { nullptr,            nullptr,                  "gc_12_0_0_toc",   FwId::GC_TOC },
        { fw_smu_14_0_2,      &fw_smu_14_0_2_size,      "smu_14_0_2",      FwId::SMU },
        { fw_sdma_7_0_0,      &fw_sdma_7_0_0_size,      "sdma_7_0_0",      FwId::SDMA },
        { fw_dcn_4_0_1_dmcub, &fw_dcn_4_0_1_dmcub_size, "dcn_4_0_1_dmcub", FwId::DCN_DMUB },
        { fw_vcn_5_0_0,       &fw_vcn_5_0_0_size,       "vcn_5_0_0",       FwId::VCN },
    },
};

FwBlob gLiveBlobs[kChipCount][kBlobCount] {};
bool   gLiveReady = false;

void ensure_embedded_table() {
    if (gLiveReady) return;
    for (uint32_t c = 0u; c < kChipCount; ++c) {
        for (uint32_t i = 0u; i < kBlobCount; ++i) {
            const RawSym &raw = kEmbeddedRaw[c][i];
            const size_t sz = raw.sizePtr ? *raw.sizePtr : 0u;
            gLiveBlobs[c][i].data = raw.data;
            gLiveBlobs[c][i].size = sz;
            gLiveBlobs[c][i].name = raw.name;
            gLiveBlobs[c][i].id   = raw.id;
        }
    }
    gLiveReady = true;
}

#else // !GARNET_EMBED_FW

extern "C" {
extern const GarnetFwManifestEntry g_garnet_fw_manifest[garnet_fw::kFwChips][garnet_fw::kFwIdCount];
}

FwBlob   gExtBlobs[kChipCount][kBlobCount] {};
bool     gExtInit      = false;
bool     gExtPublished = false;
[[maybe_unused]] uint32_t gExtChip      = 0u;

void ensure_external_table() {
    if (gExtInit) return;
    for (uint32_t c = 0u; c < kChipCount; ++c) {
        for (uint32_t i = 0u; i < kBlobCount; ++i) {
            gExtBlobs[c][i] = FwBlob { nullptr, 0u, g_garnet_fw_manifest[c][i].name, static_cast<FwId>(i) };
        }
    }
    gExtInit = true;
}

#endif

} // namespace

#if !GARNET_EMBED_FW

void fw_table_publish_external(uint32_t chip, const garnet_fw::ExternalCache &cache) {
    if (chip >= kChipCount) return;
    ensure_external_table();
    for (uint32_t i = 0u; i < kBlobCount; ++i) {
        const auto &m = g_garnet_fw_manifest[chip][i];
        const auto &b = cache.slots[i];
        gExtBlobs[chip][i].data = (b.data != nullptr && b.size > 0u) ? b.data : nullptr;
        gExtBlobs[chip][i].size = (b.data != nullptr && b.size > 0u) ? static_cast<uint32_t>(b.size) : 0u;
        gExtBlobs[chip][i].name = m.name;
        gExtBlobs[chip][i].id   = static_cast<FwId>(i);
    }
    gExtChip = chip;
    __atomic_store_n(&gExtPublished, true, __ATOMIC_RELEASE);
}

void fw_table_clear_external() {
    __atomic_store_n(&gExtPublished, false, __ATOMIC_RELEASE);
    for (uint32_t c = 0u; c < kChipCount; ++c) {
        for (uint32_t i = 0u; i < kBlobCount; ++i) {
            gExtBlobs[c][i] = FwBlob { nullptr, 0u, g_garnet_fw_manifest[c][i].name, static_cast<FwId>(i) };
        }
    }
    gExtInit = true;
}

#else

bool fw_ensure_loaded(const AsicInfo *asic, const char **outStatus, const char **outSource, uint32_t maxWaitMs) {
    (void)maxWaitMs;
    const bool ok = fw_chip_complete(asic);
    if (outStatus) *outStatus = ok ? "ready-embedded" : "missing-embedded";
    if (outSource) *outSource = ok ? "embedded" : "unavailable";
    return ok;
}

void fw_release_runtime() {}

const char *fw_status_name() { return "ready-embedded"; }

const char *fw_source_name() { return "embedded"; }

#endif

const FwBlob *fw_get(FwId id) {
    const uint32_t idx = static_cast<uint32_t>(id);
    if (idx >= kBlobCount) return nullptr;
    uint32_t chip = 0u;
    if (!chip_slot_of(asic_current(), chip)) return nullptr;
#if GARNET_EMBED_FW
    ensure_embedded_table();
    return &gLiveBlobs[chip][idx];
#else
    ensure_external_table();
    return &gExtBlobs[chip][idx];
#endif
}

const FwBlob *fw_find_by_name(const char *name) {
    if (!name || name[0] == '\0') return nullptr;
    uint32_t chip = 0u;
    if (!chip_slot_of(asic_current(), chip)) return nullptr;
#if GARNET_EMBED_FW
    ensure_embedded_table();
    for (uint32_t i = 0u; i < kBlobCount; ++i) {
        const FwBlob &b = gLiveBlobs[chip][i];
        if (b.name && strcmp(b.name, name) == 0) return &b;
    }
    return nullptr;
#else
    ensure_external_table();
    for (uint32_t i = 0u; i < kBlobCount; ++i) {
        const FwBlob &b = gExtBlobs[chip][i];
        if (b.name && strcmp(b.name, name) == 0) return &b;
    }
    return nullptr;
#endif
}

bool fw_chip_complete(const AsicInfo *asic) {
    uint32_t chip = 0u;
    if (!chip_slot_of(asic, chip)) return false;
#if GARNET_EMBED_FW
    ensure_embedded_table();
    for (FwId id : kRequiredChipIds) {
        const FwBlob &b = gLiveBlobs[chip][static_cast<uint32_t>(id)];
        if (!b.data || b.size == 0u) return false;
    }
    return true;
#else
    for (FwId id : kRequiredChipIds) {
        const auto &m = g_garnet_fw_manifest[chip][static_cast<uint32_t>(id)];
        if (m.expectedSize == 0u || m.filename[0] == '\0') return false;
    }
    return true;
#endif
}

bool fw_is_externalized() {
#if GARNET_EMBED_FW
    return false;
#else
    return true;
#endif
}

} // namespace amdgpu
