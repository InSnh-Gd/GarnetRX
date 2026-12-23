// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan tests for PSP TA command builders, container/signature validation,
// session lifecycle management (psp_ta_pure.h), and wired psp_v14_0.cpp ring paths
// across Navi 44 (PSP 14.0.2) and Navi 48 (PSP 14.0.3).

#include <IOKit/IOLib.h>

namespace {
void mock_psp_service_hook();
} // namespace

// Hook IOSleep synchronously before pulling in psp_v14_0.cpp so the single-threaded
// mock PSP hardware services C2PMSG_64 and GPCOM ring frames deterministically.
#define IOSleep(ms) do { (void)(ms); mock_psp_service_hook(); } while (0)

#include "amd/psp_v14_0.cpp"

#undef IOSleep

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
void sysmem_free(SysMem &m) { m = {}; }
} // namespace amdgpu

namespace {

int gPassed = 0;
int gFailed = 0;

void check(bool cond, const char *label) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::fprintf(stderr, "FAIL: %s\n", label);
    }
}

void write_le16(uint8_t *p, uint16_t v) { std::memcpy(p, &v, sizeof(v)); }
void write_le32(uint8_t *p, uint32_t v) { std::memcpy(p, &v, sizeof(v)); }

// Builds a synthetic signed AMD PSP $PS1 TA sub-binary (256 B header + body + sig).
std::vector<uint8_t> make_signed_ta_blob(uint32_t total_size, uint32_t sig_size,
                                         bool set_magic, bool set_signed_flag,
                                         uint8_t fill_seed) {
    std::vector<uint8_t> out(total_size, 0u);
    for (uint32_t i = 0u; i < total_size; ++i) {
        out[i] = static_cast<uint8_t>((fill_seed + i * 17u) & 0xFFu);
    }
    if (total_size >= 0x40u) {
        std::memset(out.data(), 0, 0x40u);
        if (set_magic) {
            write_le32(out.data() + amdgpu::psp_ta::kPspSignedMagicOff,
                       amdgpu::psp_ta::kPspSignedMagicPs1);
        }
        const uint32_t overhead = amdgpu::psp_ta::kPspSignedHeaderBytes + sig_size;
        const uint32_t body_sz  = (total_size > overhead) ? (total_size - overhead) : 0u;
        write_le32(out.data() + amdgpu::psp_ta::kPspSignedSizeOff, body_sz);
        write_le32(out.data() + amdgpu::psp_ta::kPspSignedFlagOff, set_signed_flag ? 1u : 0u);
    }
    return out;
}

struct SynthEntry {
    uint32_t fw_type;
    uint32_t fw_ver;
    std::vector<uint8_t> data;
};

std::vector<uint8_t> make_ta_container_v2(const std::vector<SynthEntry> &entries,
                                          uint16_t hdr_minor = 0u,
                                          uint16_t ip_major = 14u,
                                          uint16_t ip_minor = 0u) {
    constexpr uint32_t kUcodeOff = 256u;
    uint32_t payload_size = 0u;
    for (const auto &e : entries) payload_size += static_cast<uint32_t>(e.data.size());

    std::vector<uint8_t> buf(kUcodeOff + payload_size, 0u);
    const uint32_t hdr_sz = (hdr_minor == 0u) ? 36u : 40u;

    write_le32(buf.data() + 0u, static_cast<uint32_t>(buf.size()));
    write_le32(buf.data() + 4u, hdr_sz);
    write_le16(buf.data() + 8u, 2u);
    write_le16(buf.data() + 10u, hdr_minor);
    write_le16(buf.data() + 12u, ip_major);
    write_le16(buf.data() + 14u, ip_minor);
    write_le32(buf.data() + 20u, payload_size);
    write_le32(buf.data() + 24u, kUcodeOff);
    write_le32(buf.data() + 32u, static_cast<uint32_t>(entries.size()));

    uint32_t rel_off = 0u;
    for (size_t i = 0u; i < entries.size(); ++i) {
        const size_t doff = hdr_sz + i * 16u;
        write_le32(buf.data() + doff + 0u, entries[i].fw_type);
        write_le32(buf.data() + doff + 4u, entries[i].fw_ver);
        write_le32(buf.data() + doff + 8u, rel_off);
        write_le32(buf.data() + doff + 12u, static_cast<uint32_t>(entries[i].data.size()));
        if (!entries[i].data.empty()) {
            std::memcpy(buf.data() + kUcodeOff + rel_off, entries[i].data.data(), entries[i].data.size());
        }
        rel_off += static_cast<uint32_t>(entries[i].data.size());
    }
    return buf;
}

void test_command_builders_and_alignment() {
    using namespace amdgpu::psp_ta;

    PspGfxCmdResp cmd {};
    const uint64_t appMc   = 0x0000008001000000ull;
    const uint64_t shmemMc = 0x0000008002004000ull;
    check(build_load_ta_cmd(appMc, 0x6284u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::Ok,
          "build_load_ta_cmd succeeds with 4 KiB-aligned 64-bit addresses");
    check(cmd.hdr.cmd_id == kGfxCmdIdLoadTa &&
          cmd.cmd.load_ta.app_phy_addr_lo == 0x01000000u &&
          cmd.cmd.load_ta.app_phy_addr_hi == 0x00000080u &&
          cmd.cmd.load_ta.app_len == 0x6284u &&
          cmd.cmd.load_ta.cmd_buf_phy_addr_lo == 0x02004000u &&
          cmd.cmd.load_ta.cmd_buf_phy_addr_hi == 0x00000080u &&
          cmd.cmd.load_ta.cmd_buf_len == kTaHdcpSharedMemBytes,
          "build_load_ta_cmd packs exact lo/hi addresses and lengths");

    check(build_load_ta_cmd(0ull, 0x6000u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::InvalidArg,
          "build_load_ta_cmd rejects null app_mc");
    check(build_load_ta_cmd(appMc + 0x100u, 0x6000u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::MisalignedAddress,
          "build_load_ta_cmd rejects non-4KiB-aligned app_mc");
    check(build_load_ta_cmd(appMc, 0x6000u, shmemMc + 0x40u, kTaHdcpSharedMemBytes, cmd) == TaStatus::MisalignedAddress,
          "build_load_ta_cmd rejects non-4KiB-aligned shmem_mc");
    check(build_load_ta_cmd(appMc, 512u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::InvalidBufferSize,
          "build_load_ta_cmd rejects undersized TA binary (<= 512 B)");
    check(build_load_ta_cmd(appMc, kTaMaxSignedBinBytes + 4u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::InvalidBufferSize,
          "build_load_ta_cmd rejects oversized TA binary");
    check(build_load_ta_cmd(0xFFFFFFFFFFFFF000ull, 0x2000u, shmemMc, kTaHdcpSharedMemBytes, cmd) == TaStatus::AddressOverflow,
          "build_load_ta_cmd rejects 64-bit address wrap");
    check(validate_shmem_for_ta(TaFwType::Hdcp, shmemMc, 4096u) == TaStatus::InvalidBufferSize,
          "HDCP TA requires >= 16 KiB shared memory");
    check(validate_shmem_for_ta(TaFwType::Dtm, shmemMc, 4096u) == TaStatus::InvalidBufferSize,
          "DTM TA requires >= 16 KiB shared memory");
    check(validate_shmem_for_ta(TaFwType::Hdcp, shmemMc, kTaHdcpSharedMemBytes) == TaStatus::Ok,
          "HDCP TA accepts 16 KiB 4 KiB-aligned shared memory");

    PspGfxBufDesc descs[2] {};
    descs[0].buf_phy_addr_lo = 0x10000000u;
    descs[0].buf_phy_addr_hi = 0x00000080u;
    descs[0].buf_size        = 4096u;
    descs[1].buf_phy_addr_lo = 0x20000000u;
    descs[1].buf_phy_addr_hi = 0x00000080u;
    descs[1].buf_size        = 8192u;
    check(build_invoke_ta_cmd(0x1001u, TaHdcpCmd::Hdcp2CreateSessionV2, descs, 2u, cmd) == TaStatus::Ok &&
          cmd.hdr.cmd_id == kGfxCmdIdInvokeCmd &&
          cmd.cmd.invoke_cmd.session_id == 0x1001u &&
          cmd.cmd.invoke_cmd.ta_cmd_id == TaHdcpCmd::Hdcp2CreateSessionV2 &&
          cmd.cmd.invoke_cmd.buf.num_desc == 2u &&
          cmd.cmd.invoke_cmd.buf.buf_desc[1].buf_size == 8192u,
          "build_invoke_ta_cmd packs session, ta_cmd_id, and buffer descriptors");
    check(build_invoke_ta_cmd(0u, TaHdcpCmd::Initialize, nullptr, 0u, cmd) == TaStatus::Ok &&
          cmd.hdr.cmd_id == kGfxCmdIdInvokeCmd &&
          cmd.cmd.invoke_cmd.session_id == 0u,
          "build_invoke_ta_cmd accepts 0-based session_id=0");
    check(build_invoke_ta_cmd(0xFFFFFFFFu, TaHdcpCmd::Initialize, nullptr, 0u, cmd) == TaStatus::InvalidSessionId,
          "build_invoke_ta_cmd rejects 0xFFFFFFFF session_id");
    check(build_invoke_ta_cmd(0x1001u, TaHdcpCmd::Initialize, nullptr, 0u, cmd) == TaStatus::Ok &&
          cmd.hdr.cmd_id == kGfxCmdIdInvokeCmd &&
          cmd.cmd.invoke_cmd.ta_cmd_id == 0u,
          "build_invoke_ta_cmd accepts TaHdcpCmd::Initialize (ta_cmd_id=0)");
    check(build_invoke_ta_cmd(0x1001u, 0xFFFFFFFFu, nullptr, 0u, cmd) == TaStatus::InvalidArg,
          "build_invoke_ta_cmd rejects 0xFFFFFFFF sentinel ta_cmd_id");
    check(build_invoke_ta_cmd(0x1001u, TaHdcpCmd::Initialize, descs, 5u, cmd) == TaStatus::TooManyDescs,
          "build_invoke_ta_cmd rejects > 4 buffer descriptors");
    check(build_invoke_ta_cmd(0x1001u, TaHdcpCmd::Initialize, nullptr, 1u, cmd) == TaStatus::InvalidArg,
          "build_invoke_ta_cmd rejects null desc array when num_descs > 0");

    check(build_unload_ta_cmd(0x1001u, cmd) == TaStatus::Ok &&
          cmd.hdr.cmd_id == kGfxCmdIdUnloadTa &&
          cmd.cmd.unload_ta.session_id == 0x1001u,
          "build_unload_ta_cmd packs session_id");
    check(build_unload_ta_cmd(0u, cmd) == TaStatus::Ok &&
          cmd.hdr.cmd_id == kGfxCmdIdUnloadTa &&
          cmd.cmd.unload_ta.session_id == 0u,
          "build_unload_ta_cmd accepts 0-based session_id=0");
    check(build_unload_ta_cmd(0xFFFFFFFFu, cmd) == TaStatus::InvalidSessionId,
          "build_unload_ta_cmd rejects 0xFFFFFFFF session_id");
    check(validate_load_response(0u, 0x1001u) == TaStatus::Ok &&
          validate_load_response(0u, 0u) == TaStatus::Ok,
          "validate_load_response accepts status=0 with 0-based or non-zero session_id");
    check(validate_load_response(0x307u, 0x1001u) == TaStatus::PspError,
          "validate_load_response fails closed on non-zero PSP status");
    check(validate_load_response(0u, 0xFFFFFFFFu) == TaStatus::InvalidSessionId,
          "validate_load_response rejects 0xFFFFFFFF sentinel session_id");

    check(hdcp_policy_enabled(false, 0u) && hdcp_policy_enabled(true, 1u) &&
          !hdcp_policy_enabled(true, 0u),
          "garnet-hdcp policy is default-ON and disabled only on explicit =0");
}

void test_container_parsing_and_rejection() {
    using namespace amdgpu::psp_ta;

    const auto asd  = make_signed_ta_blob(4096u, 256u, true, true, 0x11u);
    const auto hdcp = make_signed_ta_blob(25220u, 256u, true, true, 0x22u);
    const auto dtm  = make_signed_ta_blob(5704u, 256u, true, true, 0x33u);
    const auto ras  = make_signed_ta_blob(12608u, 512u, true, true, 0x44u);

    const auto c44 = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Asd),  0x21000119u, asd  },
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, hdcp },
        { static_cast<uint32_t>(TaFwType::Dtm),  0x1200001Fu, dtm  },
    });
    const auto c48 = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Asd),  0x21000119u, asd  },
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, hdcp },
        { static_cast<uint32_t>(TaFwType::Dtm),  0x1200001Fu, dtm  },
        { static_cast<uint32_t>(TaFwType::Ras),  0x1B3A0001u, ras  },
    });

    TaContainerView v44 {}, v48 {};
    check(parse_ta_container(c44.data(), c44.size(), v44) == TaStatus::Ok &&
          v44.entry_count == 3u && v44.hdcp() != nullptr && v44.dtm() != nullptr &&
          v44.hdcp()->size == 25220u && v44.hdcp()->fw_version == 0x17000053u &&
          v44.dtm()->size == 5704u && v44.dtm()->fw_version == 0x1200001Fu,
          "parse_ta_container parses Navi 44 (ASD+HDCP+DTM) container zero-copy");
    check(parse_ta_container(c48.data(), c48.size(), v48) == TaStatus::Ok &&
          v48.entry_count == 4u && v48.find(TaFwType::Ras) != nullptr &&
          v48.find(TaFwType::Ras)->signed_body_size == 12608u - 768u,
          "parse_ta_container parses Navi 48 (+RAS with 512 B sig) container");

    TaBinarySlice single {};
    check(extract_ta_binary(c44.data(), c44.size(), TaFwType::Hdcp, single) == TaStatus::Ok &&
          single.data == v44.hdcp()->data && single.size == 25220u,
          "extract_ta_binary returns exact zero-copy HDCP TA slice");
    check(extract_ta_binary(c44.data(), c44.size(), TaFwType::Ras, single) == TaStatus::NotFound,
          "extract_ta_binary fails closed with NotFound for absent TA type");

    check(parse_ta_container(c44.data(), c44.size() - 1u, v44) == TaStatus::TruncatedContainer &&
          v44.entry_count == 0u,
          "truncated container fails closed and clears view");
    check(parse_ta_container(nullptr, 0u, v44) == TaStatus::TruncatedContainer,
          "null container fails closed");

    auto badVer = c44;
    write_le16(badVer.data() + 8u, 1u);
    check(parse_ta_container(badVer.data(), badVer.size(), v44) == TaStatus::UnsupportedVersion,
          "unsupported TA container header major version rejected");

    const auto unsignedHdcp = make_signed_ta_blob(4096u, 256u, true, false, 0x55u);
    const auto cUnsigned = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, unsignedHdcp },
    });
    check(parse_ta_container(cUnsigned.data(), cUnsigned.size(), v44) == TaStatus::UnsignedOrCorruptTa,
          "unsigned TA sub-binary (is_signed=0) rejected fail-closed");

    const auto badMagic = make_signed_ta_blob(4096u, 256u, false, true, 0x66u);
    const auto cBadMagic = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, badMagic },
    });
    check(parse_ta_container(cBadMagic.data(), cBadMagic.size(), v44) == TaStatus::UnsignedOrCorruptTa,
          "TA sub-binary missing $PS1 header magic rejected fail-closed");

    const auto cDup = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, hdcp },
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000054u, hdcp },
    });
    check(parse_ta_container(cDup.data(), cDup.size(), v44) == TaStatus::DuplicateEntry,
          "duplicate TA type entry in TOC rejected fail-closed");

    auto badDesc = c44;
    write_le32(badDesc.data() + 36u + 12u, 0x00FFFFFFu);
    check(parse_ta_container(badDesc.data(), badDesc.size(), v44) == TaStatus::TruncatedContainer,
          "TOC entry extending past ucode_size rejected fail-closed");
}

void test_session_lifecycle_and_s3_order() {
    using namespace amdgpu::psp_ta;

    TaSessionTable tbl {};
    const uint64_t shmDtm  = 0x8003000000ull;
    const uint64_t shmHdcp = 0x8003010000ull;
    const uint64_t shmAsd  = 0x8003020000ull;

    check(!tbl.has_active_sessions() && !tbl.hdcp_and_dtm_ready(),
          "fresh TaSessionTable has zero active sessions");
    check(tbl.record_loaded(TaFwType::Dtm, 0x101u, 0x1200001Fu, shmDtm, kTaDtmSharedMemBytes) == TaStatus::Ok,
          "DTM TA session loads cleanly");
    check(!tbl.hdcp_and_dtm_ready(),
          "hdcp_and_dtm_ready stays false until HDCP is also loaded");
    check(tbl.record_loaded(TaFwType::Hdcp, 0x102u, 0x17000053u, shmHdcp, kTaHdcpSharedMemBytes) == TaStatus::Ok,
          "HDCP TA session loads cleanly");
    check(tbl.hdcp_and_dtm_ready() && tbl.active_count() == 2u,
          "hdcp_and_dtm_ready becomes true when both HDCP and DTM are loaded");
    check(tbl.record_loaded(TaFwType::Hdcp, 0x103u, 0x17000053u, shmHdcp, kTaHdcpSharedMemBytes) == TaStatus::AlreadyLoaded,
          "double-loading HDCP TA fails closed without leaking previous session ID");
    check(tbl.get(TaFwType::Hdcp)->session_id == 0x102u,
          "failed double-load preserves original HDCP session ID");

    check(tbl.record_loaded(TaFwType::Asd, 0x104u, 0x21000119u, shmAsd, kTaMinSharedMemBytes) == TaStatus::Ok,
          "ASD TA session loads cleanly");

    TaFwType order[kMaxTaSlots] {};
    const uint32_t n = tbl.build_unload_order(order);
    check(n == 3u && order[0] == TaFwType::Hdcp && order[1] == TaFwType::Dtm && order[2] == TaFwType::Asd,
          "S3 teardown order strictly unloads HDCP before DTM before ASD");

    const uint32_t genBefore = tbl.get(TaFwType::Hdcp)->generation;
    tbl.invalidate_all_after_reset();
    check(!tbl.has_active_sessions() && tbl.active_count() == 0u &&
          tbl.get(TaFwType::Hdcp)->session_id == kInvalidTaSessionId &&
          tbl.get(TaFwType::Hdcp)->generation == genBefore + 1u,
          "invalidate_all_after_reset clears all session IDs to kInvalidTaSessionId and increments generation");
}

// ---- Deterministic Single-Threaded Wired psp_v14_0.cpp Ring Harness ----

struct RecordedRingCmd {
    uint32_t cmd_id;
    uint32_t session_id;
    uint32_t ta_cmd_id;
    uint32_t app_len;
    uint32_t shmem_len;
    uint32_t num_descs;
};

struct MockPspHardware {
    static constexpr size_t kBar0Size     = 26u * 1024u * 1024u;
    static constexpr size_t kMmioDwords   = 0x20000u;
    static constexpr uint32_t kMp0Base    = 0x00016000u;
    static constexpr uint32_t kMmhubBase  = 0x00001000u;
    static constexpr uint32_t kNbio2Base  = 0x00002000u;
    static constexpr uint64_t kVramMcBase = 0x0000008000000000ull;

    std::vector<uint8_t>  bar0;
    std::vector<uint32_t> mmio;
    amdgpu::DeviceContext dev {};
    amdgpu::PSPContext    psp {};

    uint32_t lastWptr           = 0u;
    uint32_t nextRespStatus     = 0u;
    uint32_t forcedSessionId    = 0u; // 0 = auto, 0xFFFFFFFE = force 0
    uint32_t nextAutoSessionId  = 0x4000u;
    uint32_t destroyRingsCount  = 0u;
    bool     dropNextFence      = false;
    std::vector<RecordedRingCmd> cmds;

    explicit MockPspHardware(uint8_t pspMinor)
        : bar0(kBar0Size, 0u), mmio(kMmioDwords, 0u) {
        dev.rmmio         = mmio.data();
        dev.rmmioSize     = mmio.size() * sizeof(uint32_t);
        dev.bar0          = bar0.data();
        dev.bar0Size      = bar0.size();
        dev.vramSizeBytes = kBar0Size;
        dev.vramBase      = 0ull;
        dev.vramMcBase    = kVramMcBase;
        dev.ip.set(amdgpu::IPBlock::MP0, kMp0Base);
        dev.ip.setVersion(amdgpu::IPBlock::MP0, { 14u, pspMinor, 0u });
        dev.ip.set(amdgpu::IPBlock::MMHUB, kMmhubBase);
        dev.ip.setBase(amdgpu::IPBlock::NBIO, 2, kNbio2Base);
        mmio[kMp0Base + amdgpu::MP0Regs::C2PMSG_81] = 0x1u;
        mmio[kMp0Base + amdgpu::MP0Regs::C2PMSG_64] = amdgpu::kPSPMboxRespFlag;
    }

    void service() {
        const uint32_t regWptr = kMp0Base + amdgpu::MP0Regs::C2PMSG_67;
        const uint32_t reg64   = kMp0Base + amdgpu::MP0Regs::C2PMSG_64;

        const uint32_t c64 = mmio[reg64];
        if ((c64 & amdgpu::kPSPGfxCmdResponseMask) == 0u && c64 != 0u) {
            if (c64 == amdgpu::PSPCtrlCmd::DESTROY_RINGS) {
                destroyRingsCount += 1u;
                mmio[regWptr] = 0u;
                lastWptr      = 0u;
            }
            mmio[reg64] = amdgpu::kPSPMboxRespFlag;
        }

        const uint32_t wptr = mmio[regWptr];
        if (wptr != lastWptr && psp.ringSize > 0ull) {
            const uint32_t ringSizeDw  = static_cast<uint32_t>(psp.ringSize) / 4u;
            const uint32_t frameSizeDw = 16u;
            const uint32_t prevSlot    = ((lastWptr % ringSizeDw) == 0u) ? 0u : (lastWptr / frameSizeDw);
            const uint64_t frameOff    = psp.ringVramOff + static_cast<uint64_t>(prevSlot) * 64ull;

            uint32_t fenceVal = 0u;
            std::memcpy(&fenceVal, bar0.data() + frameOff + 20u, sizeof(fenceVal));

            amdgpu::psp_ta::PspGfxCmdResp cmd {};
            std::memcpy(&cmd, bar0.data() + psp.cmdVramOff, sizeof(cmd));

            RecordedRingCmd rec {};
            rec.cmd_id = cmd.hdr.cmd_id;
            if (cmd.hdr.cmd_id == amdgpu::psp_ta::kGfxCmdIdLoadTa) {
                rec.app_len   = cmd.cmd.load_ta.app_len;
                rec.shmem_len = cmd.cmd.load_ta.cmd_buf_len;
            } else if (cmd.hdr.cmd_id == amdgpu::psp_ta::kGfxCmdIdInvokeCmd) {
                rec.session_id = cmd.cmd.invoke_cmd.session_id;
                rec.ta_cmd_id  = cmd.cmd.invoke_cmd.ta_cmd_id;
                rec.num_descs  = cmd.cmd.invoke_cmd.buf.num_desc;
            } else if (cmd.hdr.cmd_id == amdgpu::psp_ta::kGfxCmdIdUnloadTa) {
                rec.session_id = cmd.cmd.unload_ta.session_id;
            }
            cmds.push_back(rec);
            lastWptr = wptr;

            if (dropNextFence) {
                dropNextFence = false;
                return;
            }

            const uint32_t status = nextRespStatus;
            nextRespStatus = 0u;
            uint32_t outSid = 0u;
            if (cmd.hdr.cmd_id == amdgpu::psp_ta::kGfxCmdIdLoadTa && status == 0u) {
                const uint32_t forced = forcedSessionId;
                forcedSessionId = 0u;
                if (forced == 0xFFFFFFFEu) {
                    outSid = 0u;
                } else if (forced != 0u) {
                    outSid = forced;
                } else {
                    outSid = nextAutoSessionId++;
                }
            }
            write_le32(bar0.data() + psp.cmdVramOff + amdgpu::psp_ta::kPspGfxRespOffset, status);
            write_le32(bar0.data() + psp.cmdVramOff + amdgpu::psp_ta::kPspGfxRespSessionOff, outSid);
            if (cmd.hdr.cmd_id == amdgpu::PSPGfxCmd::LOAD_IP_FW) {
                // Placement address: derived from the source address so callers can tell answers apart.
                uint32_t src[2] {};
                std::memcpy(src, bar0.data() + psp.cmdVramOff + sizeof(amdgpu::psp_ta::PspGfxCmdHeader), sizeof(src));
                write_le32(bar0.data() + psp.cmdVramOff + 864u + 8u, src[0] + 0x100u);
                write_le32(bar0.data() + psp.cmdVramOff + 864u + 12u, src[1]);
            }
            write_le32(bar0.data() + psp.fenceVramOff, fenceVal);
        }
    }
};

MockPspHardware *gActiveMockPsp = nullptr;
std::mutex gMockPspMutex;

void mock_psp_service_hook() {
    {
        std::lock_guard<std::mutex> firmware(gMockPspMutex);
        if (gActiveMockPsp) gActiveMockPsp->service();
    }
    std::this_thread::yield();
}

// Content protection loads and unloads its TA while a video engine reloads its firmware.
void test_concurrent_ta_and_firmware_loads() {
    using namespace amdgpu;
    using namespace amdgpu::psp_ta;

    MockPspHardware hw(2u);
    gActiveMockPsp = &hw;
    check(psp_init(hw.dev, hw.psp) == kIOReturnSuccess && psp_adopt_sos_alive(hw.dev, hw.psp) == kIOReturnSuccess &&
          psp_ring_create(hw.dev, hw.psp) == kIOReturnSuccess && psp_setup_tmr(hw.dev, hw.psp) == kIOReturnSuccess,
          "PSP ring for concurrent callers is ready");
    const auto container = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, make_signed_ta_blob(8192u, 256u, true, true, 0xA1u) },
    });
    const uint64_t shmem = hw.kVramMcBase + 0x00410000ull;

    constexpr unsigned kRounds = 200u;
    unsigned taOk = 0u, fwOk = 0u;
    std::thread ta([&] {
        for (unsigned i = 0u; i < kRounds; ++i) {
            uint32_t sid = 0u;
            if (psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, container.data(), container.size(), shmem,
                            kTaHdcpSharedMemBytes, &sid, nullptr) != kIOReturnSuccess) continue;
            const bool idOk = sid == 0x4000u + i;
            if (psp_ta_unload(hw.dev, hw.psp, TaFwType::Hdcp) == kIOReturnSuccess && idOk) ++taOk;
        }
    });
    std::thread video([&] {
        for (unsigned i = 0u; i < kRounds; ++i) {
            const uint32_t type = (i & 1u) ? PSPGfxFwType::VCN1_RAM : PSPGfxFwType::VCN0_RAM;
            const uint64_t src  = hw.kVramMcBase + 0x00500000ull + i * 0x1000ull;
            if (psp_load_ip_fw(hw.dev, hw.psp, src, 4096u, type) == kIOReturnSuccess &&
                hw.psp.tmr_fw_addr_by_type[type] == src + 0x100ull) ++fwOk;
        }
    });
    ta.join();
    video.join();
    if (taOk != kRounds || fwOk != kRounds) {
        std::fprintf(stderr, "  TA rounds %u/%u, firmware loads %u/%u\n", taOk, kRounds, fwOk, kRounds);
    }
    check(taOk == kRounds && fwOk == kRounds, "each PSP caller reads the answer to its own command");
    check(!hw.psp.ringUnconfirmed && hw.cmds.size() == 3u * kRounds,
          "no PSP command is lost or left without its fence");
    gActiveMockPsp = nullptr;
}

void test_wired_psp_v14_ta_lifecycle(uint8_t pspMinor, const char *skuTag) {
    using namespace amdgpu;
    using namespace amdgpu::psp_ta;

    MockPspHardware hw(pspMinor);
    gActiveMockPsp = &hw;

    check(psp_init(hw.dev, hw.psp) == kIOReturnSuccess, "wired psp_init succeeds");
    check(psp_adopt_sos_alive(hw.dev, hw.psp) == kIOReturnSuccess, "wired psp_adopt_sos_alive succeeds");
    check(psp_ring_create(hw.dev, hw.psp) == kIOReturnSuccess, "wired psp_ring_create succeeds");
    check(psp_setup_tmr(hw.dev, hw.psp) == kIOReturnSuccess, "wired psp_setup_tmr succeeds");

    const auto asdBin  = make_signed_ta_blob(4096u, 256u, true, true, 0x90u);
    const auto hdcpBin = make_signed_ta_blob(8192u, 256u, true, true, 0xA1u);
    const auto dtmBin  = make_signed_ta_blob(4096u, 256u, true, true, 0xB2u);
    const auto container = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Asd),  0x21000119u, asdBin  },
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, hdcpBin },
        { static_cast<uint32_t>(TaFwType::Dtm),  0x1200001Fu, dtmBin  },
    });
    const uint64_t dtmShm  = hw.kVramMcBase + 0x00400000ull;
    const uint64_t hdcpShm = hw.kVramMcBase + 0x00410000ull;

    // 1. Missing TA firmware blob fails closed with zero ring commands
    uint32_t sid = 0u, resp = 0u;
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, nullptr, 0u, hdcpShm, kTaHdcpSharedMemBytes, &sid, &resp) == kIOReturnNotFound &&
          sid == kInvalidTaSessionId && hw.cmds.empty(),
          "wired psp_ta_load fails closed when TA blob is absent");

    // 2. Kill-switch garnet-hdcp=0 blocks HDCP/DTM TA load with zero ring commands
    psp_ta_set_hdcp_policy(hw.psp, true, 0u);
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, container.data(), container.size(), hdcpShm, kTaHdcpSharedMemBytes, &sid, &resp) == kIOReturnNotPermitted &&
          hw.cmds.empty(),
          "wired psp_ta_load blocks HDCP TA when garnet-hdcp=0 kill-switch is set");
    psp_ta_set_hdcp_policy(hw.psp, false, 0u);

    // 3. Unsigned TA blob rejected before touching PSP ring
    const auto badUnsigned = make_ta_container_v2({
        { static_cast<uint32_t>(TaFwType::Hdcp), 0x17000053u, make_signed_ta_blob(4096u, 256u, true, false, 0xC3u) },
    });
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, badUnsigned.data(), badUnsigned.size(), hdcpShm, kTaHdcpSharedMemBytes, &sid, &resp) == kIOReturnBadArgument &&
          hw.cmds.empty(),
          "wired psp_ta_load rejects unsigned TA binary before ring submit");

    // 4. PSP error status on LOAD_TA fails closed and leaves slot unloaded
    hw.nextRespStatus = 0x00000307u;
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Dtm, container.data(), container.size(), dtmShm, kTaDtmSharedMemBytes, &sid, &resp) == kIOReturnError &&
          resp == 0x00000307u && !hw.psp.taSessions.is_loaded(TaFwType::Dtm),
          "wired psp_ta_load fails closed on non-zero PSP response status");

    // 5. PSP invalid sentinel session_id (0xFFFFFFFF) on status=0 fails closed
    hw.forcedSessionId = kInvalidTaSessionId;
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Dtm, container.data(), container.size(), dtmShm, kTaDtmSharedMemBytes, &sid, &resp) == kIOReturnBadArgument &&
          !hw.psp.taSessions.is_loaded(TaFwType::Dtm),
          "wired psp_ta_load fails closed when PSP returns 0xFFFFFFFF session_id");

    // 5b. Wired psp_asd_initialize stages ASD from ta_fw_blob and submits LOAD_ASD once (idempotent)
    hw.psp.ta_fw_blob      = container.data();
    hw.psp.ta_fw_blob_size = container.size();
    const size_t cmdsBeforeAsd = hw.cmds.size();
    check(psp_asd_initialize(hw.dev, hw.psp) == kIOReturnSuccess &&
          hw.psp.asd.loaded && hw.cmds.size() == cmdsBeforeAsd + 1u &&
          hw.cmds[cmdsBeforeAsd].cmd_id == PSPGfxCmd::LOAD_ASD &&
          std::memcmp(hw.bar0.data() + hw.psp.fwPriVramOff, asdBin.data(), asdBin.size()) == 0,
          "wired psp_asd_initialize stages signed ASD from TA container and submits LOAD_ASD");
    check(psp_asd_initialize(hw.dev, hw.psp) == kIOReturnSuccess &&
          hw.cmds.size() == cmdsBeforeAsd + 1u,
          "wired psp_asd_initialize is idempotent once loaded");

    // 6. Clean DTM (including 0-based session_id=0) + HDCP TA load and staged VRAM verification
    uint32_t dtmSid = kInvalidTaSessionId, hdcpSid = kInvalidTaSessionId;
    hw.forcedSessionId = 0xFFFFFFFEu; // mock returns 0-based session_id=0
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Dtm, container.data(), container.size(), dtmShm, kTaDtmSharedMemBytes, &dtmSid, &resp) == kIOReturnSuccess &&
          dtmSid == 0u && hw.psp.taSessions.is_loaded(TaFwType::Dtm),
          "wired psp_ta_load accepts 0-based session_id=0 for DTM TA");
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, container.data(), container.size(), hdcpShm, kTaHdcpSharedMemBytes, &hdcpSid, &resp) == kIOReturnSuccess &&
          hdcpSid != kInvalidTaSessionId && hdcpSid != dtmSid && hw.psp.taSessions.hdcp_and_dtm_ready(),
          "wired psp_ta_load succeeds for HDCP TA and marks HDCP+DTM ready");
    check(std::memcmp(hw.bar0.data() + hw.psp.fwPriVramOff, hdcpBin.data(), hdcpBin.size()) == 0,
          "wired psp_ta_load staged exact HDCP binary bytes into fwPriVramOff");
    check(psp_ta_load(hw.dev, hw.psp, TaFwType::Hdcp, container.data(), container.size(), hdcpShm, kTaHdcpSharedMemBytes, &sid, &resp) == kIOReturnBusy,
          "wired psp_ta_load refuses double-load on active HDCP session");

    // 7. Invoke DTM & HDCP commands + PSP error + fence timeout handling
    check(psp_ta_invoke(hw.dev, hw.psp, TaFwType::Dtm, TaDtmCmd::TopologyUpdateV3, nullptr, 0u, &resp) == kIOReturnSuccess &&
          hw.psp.taSessions.get(TaFwType::Dtm)->invoke_count == 1u,
          "wired psp_ta_invoke succeeds for DTM TopologyUpdateV3");
    check(psp_ta_invoke(hw.dev, hw.psp, TaFwType::Hdcp, TaHdcpCmd::Initialize, nullptr, 0u, &resp) == kIOReturnSuccess &&
          hw.psp.taSessions.get(TaFwType::Hdcp)->invoke_count == 1u,
          "wired psp_ta_invoke succeeds for HDCP Initialize");
    hw.nextRespStatus = 0x00000105u;
    check(psp_ta_invoke(hw.dev, hw.psp, TaFwType::Hdcp, TaHdcpCmd::Hdcp2CreateSessionV2, nullptr, 0u, &resp) == kIOReturnError &&
          resp == 0x00000105u && hw.psp.taSessions.get(TaFwType::Hdcp)->invoke_count == 1u,
          "wired psp_ta_invoke propagates PSP error without incrementing invoke_count");
    hw.dropNextFence = true;
    check(psp_ta_invoke(hw.dev, hw.psp, TaFwType::Hdcp, TaHdcpCmd::Hdcp2CreateSessionV2, nullptr, 0u, &resp) == kIOReturnTimeout &&
          hw.psp.taSessions.get(TaFwType::Hdcp)->invoke_count == 1u,
          "wired psp_ta_invoke propagates fence timeout without incrementing invoke_count");

    // 8. S3 / reset ring destroy unloads HDCP before DTM before DESTROY_RINGS
    const size_t cmdsBeforeDestroy = hw.cmds.size();
    check(psp_ring_destroy(hw.dev, hw.psp) == kIOReturnSuccess,
          "wired psp_ring_destroy succeeds with active TAs");
    check(!hw.psp.ringCreated && !hw.psp.taSessions.has_active_sessions() &&
          hw.destroyRingsCount == 1u,
          "wired psp_ring_destroy clears ring and all TA sessions");
    check(hw.cmds.size() == cmdsBeforeDestroy + 2u &&
          hw.cmds[cmdsBeforeDestroy].cmd_id == kGfxCmdIdUnloadTa &&
          hw.cmds[cmdsBeforeDestroy].session_id == hdcpSid &&
          hw.cmds[cmdsBeforeDestroy + 1u].cmd_id == kGfxCmdIdUnloadTa &&
          hw.cmds[cmdsBeforeDestroy + 1u].session_id == dtmSid,
          "wired psp_ring_destroy automatically unloads HDCP before DTM");

    // 9. Calling psp_ta_invoke after S3 ring teardown fails closed
    check(psp_ta_invoke(hw.dev, hw.psp, TaFwType::Hdcp, TaHdcpCmd::Initialize) == kIOReturnNotReady,
          "wired psp_ta_invoke after S3 teardown fails closed");

    // 10. Recreate ring with zero TAs loaded -> psp_ring_destroy sends zero UNLOAD_TA commands
    check(psp_ring_create(hw.dev, hw.psp) == kIOReturnSuccess,
          "wired psp_ring_create succeeds on S3 resume");
    const size_t cmdsNoTa = hw.cmds.size();
    check(psp_ring_destroy(hw.dev, hw.psp) == kIOReturnSuccess &&
          hw.cmds.size() == cmdsNoTa && hw.destroyRingsCount == 2u,
          "wired psp_ring_destroy with no loaded TAs preserves untouched DESTROY_RINGS path");

    gActiveMockPsp = nullptr;
    std::printf("  [wired %s PSP 14.0.%u] OK\n", skuTag, static_cast<unsigned>(pspMinor));
}

void test_optional_real_ta_blobs(int argc, char **argv) {
    using namespace amdgpu::psp_ta;
    for (int i = 1; i < argc; ++i) {
        std::ifstream f(argv[i], std::ios::binary);
        if (!f) {
            check(false, "real TA firmware path readable");
            continue;
        }
        std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
        TaContainerView view {};
        const TaStatus st = parse_ta_container(bytes.data(), bytes.size(), view);
        check(st == TaStatus::Ok && view.ip_version_major == 14u &&
              view.hdcp() != nullptr && view.dtm() != nullptr && view.asd() != nullptr,
              "real RDNA4 TA firmware blob validates cleanly (ASD+HDCP+DTM)");
    }
}

} // namespace

int main(int argc, char **argv) {
    test_command_builders_and_alignment();
    test_container_parsing_and_rejection();
    test_session_lifecycle_and_s3_order();
    test_wired_psp_v14_ta_lifecycle(2u, "Navi44");
    test_wired_psp_v14_ta_lifecycle(3u, "Navi48");
    test_concurrent_ta_and_firmware_loads();
    test_optional_real_ta_blobs(argc, argv);

    std::printf("psp_ta_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed == 0 ? 0 : 1;
}
