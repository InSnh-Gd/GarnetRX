#include <cstdio>
#include <cstring>

#include "garnet_jpeg_v5.h"
#include "garnet_irq_wait_pure.h"
#include "garnet_submit_pure.h"
#include "garnet_vt_jpeg_pure.h"

namespace {

bool check(bool cond, const char *name) {
    std::printf("%s %s\n", cond ? "PASS" : "FAIL", name);
    return cond;
}

struct MockJpegState {
    uint32_t userIb[GARNET_JPEG5_MAX_IB_DWORDS] {};
    uint32_t userIbBytes = 0;
    uint64_t ibVa = 0x10000ull;
    uint64_t bsVa = 0x100000ull;
    uint32_t bsMappedBytes = 65536u;
    uint64_t outVa = 0x400000ull;
    uint64_t outMappedBytes = 16ull * 1024ull * 1024ull;
};

amdgpu::vcn5::IbMappings makeMappings(MockJpegState *st) {
    amdgpu::vcn5::IbMappings m {};
    m.context = st;
    m.readIb = [](void *ctx, uint64_t addr, uint32_t bytes, uint32_t *dst) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (addr != s->ibVa || bytes != s->userIbBytes || bytes > sizeof(s->userIb)) return false;
        std::memcpy(dst, s->userIb, bytes);
        return true;
    };
    m.read = [](void *ctx, uint64_t addr, uint32_t bytes) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (bytes == 0 || addr < s->bsVa) return false;
        return (addr - s->bsVa) <= s->bsMappedBytes && bytes <= s->bsMappedBytes - (addr - s->bsVa);
    };
    m.write = [](void *ctx, uint64_t addr, uint32_t bytes) -> bool {
        const auto *s = static_cast<const MockJpegState *>(ctx);
        if (bytes == 0 || addr < s->outVa) return false;
        return (addr - s->outVa) <= s->outMappedBytes && bytes <= s->outMappedBytes - (addr - s->outVa);
    };
    return m;
}

bool testBootGateAndRingPackets() {
    bool ok = true;
    ok &= check(garnet_jpeg_boot_default(0, 0) == 1u, "garnet-jpeg defaults ON when boot-arg absent");
    ok &= check(garnet_jpeg_boot_default(1, 0) == 0u, "garnet-jpeg=0 disables hardware JPEG");
    ok &= check(garnet_jpeg_boot_default(1, 1) == 1u, "garnet-jpeg=1 keeps hardware JPEG enabled");
    ok &= check(garnet_jpeg_boot_default(1, 2) == 1u, "garnet-jpeg=2 keeps hardware JPEG enabled");
    ok &= check(garnet_jpeg_hw_admit(0, 1, 0, 0) == 0, "JPEG hw admit fails closed when opt-in is off");
    ok &= check(garnet_jpeg_hw_admit(1, 0, 0, 0) == 0, "JPEG hw admit fails closed when VCN is not ready");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 1, 0) == 0, "JPEG hw admit fails closed when suspended");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 0, 1) == 0, "JPEG hw admit fails closed when hung");
    ok &= check(garnet_jpeg_hw_admit(1, 1, 0, 0) == 1, "JPEG hw admit succeeds only when opt-in + healthy");

    uint32_t off = 0;
    ok &= check(garnet_jpeg5_ring_reserve(0, 0, 256, 16, &off) == 1 && off == 0,
                "JPEG ring reserve succeeds on empty ring");
    ok &= check(garnet_jpeg5_ring_reserve(0, 240, 256, 16, &off) == 0,
                "JPEG ring reserve preserves empty sentinel slot");
    ok &= check(garnet_jpeg5_ring_reserve(0, 238, 256, 16, &off) == 1 && off == 238,
                "JPEG ring reserve accepts exact fit before sentinel");
    ok &= check(garnet_jpeg5_ring_reserve(1, 0, 256, 16, &off) == 0,
                "JPEG ring reserve rejects odd pointer alignment");

    uint32_t ring[20] {};
    amdgpu::jpeg5::JpegRingPackets pkts(ring, 20);
    ok &= check(pkts.regWait(GARNET_JPEG5_MM_RB_RPTR, 0xFFFFFFFFu) && pkts.fence(0x800000ull, 7u) && pkts.size() == 20,
                "JpegRingPackets encodes wait and fence cleanly");
    amdgpu::jpeg5::JpegRingPackets tight(ring, 17);
    ok &= check(!tight.fence(0x800000ull, 8u) && tight.size() == 0,
                "JpegRingPackets rejects overflowing fence without partial write");
    return ok;
}

bool buildUserPlanAndIb(enum garnet_vt_jpeg_subsampling sub,
                        enum garnet_vt_jpeg_output_format fmt,
                        uint32_t swizzle,
                        const struct garnet_vt_jpeg_roi *crop,
                        MockJpegState *st,
                        uint32_t bsBytes) {
    struct garnet_vt_jpeg_info info {};
    info.width = 1920u;
    info.height = 1080u;
    info.precision = 8u;
    info.componentCount = (sub == GARNET_VT_JPEG_SUBSAMPLING_400) ? 1u : 3u;
    info.subsampling = sub;

    struct garnet_vt_jpeg_plan plan {};
    if (garnet_vt_jpeg_plan_decode(&info, fmt, swizzle, crop, &plan) != GARNET_VT_JPEG_OK) return false;

    size_t dwords = 0;
    if (garnet_vt_jpeg_build_ib(&plan, st->bsVa, bsBytes, st->outVa,
                                st->userIb, GARNET_JPEG5_MAX_IB_DWORDS, &dwords) != GARNET_VT_JPEG_OK) {
        return false;
    }
    st->userIbBytes = static_cast<uint32_t>(dwords * sizeof(uint32_t));
    return true;
}

bool testKernelIbValidation() {
    bool ok = true;
    MockJpegState st {};
    const auto maps = makeMappings(&st);
    uint32_t staged[GARNET_JPEG5_MAX_IB_DWORDS] {};
    amdgpu::jpeg5::JpegIbSummary sum {};

    // 1. Cross-test userspace VCN 5.0 IB builder against kernel validator across all chroma & FC modes
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 4096u),
                "userspace builds 4:2:0 NV12 linear JPEG 5.0 IB");
    size_t n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.bitstreamVa == st.bsVa && sum.bitstreamBytes == 4096u &&
                sum.outputVa == st.outVa && sum.pitchBytes == 2048u && sum.uvPitchBytes == 2048u &&
                !sum.fcEnabled && !sum.cropEnabled,
                "kernel stages valid 4:2:0 NV12 linear JPEG 5.0 IB");

    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_444, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_4KB_2D, nullptr, &st, 2048u),
                "userspace builds 4:4:4 3-plane 8x8-tiled JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.chromaOffset > 0 && sum.chromaVOffset > sum.chromaOffset,
                "kernel stages valid 4:4:4 3-plane tiled JPEG 5.0 IB");

    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_400, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 1024u),
                "userspace builds 4:0:0 grayscale JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.uvPitchBytes == 0 && sum.chromaOffset == 0 && sum.chromaVOffset == 0,
                "kernel stages valid 4:0:0 grayscale JPEG 5.0 IB");

    const struct garnet_vt_jpeg_roi roi {64u, 32u, 320u, 240u};
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_RGBA8,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, &roi, &st, 4096u),
                "userspace builds FC RGBA8 + ROI crop JPEG 5.0 IB");
    n = amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum);
    ok &= check(n == st.userIbBytes / 4 && sum.fcEnabled && sum.cropEnabled && sum.pitchBytes == 1280u,
                "kernel stages valid FC RGBA8 + ROI crop JPEG 5.0 IB");

    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 4097u) &&
                amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps, &sum) != 0 &&
                sum.bitstreamBytes == 4224u,
                "bitstream size is rounded up to the 128-byte fetch block");

    // 2. Adversarial fail-closed rejections (starting from valid 4:2:0 IB)
    ok &= check(buildUserPlanAndIb(GARNET_VT_JPEG_SUBSAMPLING_420, GARNET_VT_JPEG_FMT_NATIVE_YUV,
                                   GARNET_JPEG5_SWIZZLE_LINEAR, nullptr, &st, 4096u),
                "prepare baseline valid IB for negative mutation checks");
    const uint32_t savedBytes = st.userIbBytes;
    uint32_t savedIb[GARNET_JPEG5_MAX_IB_DWORDS] {};
    std::memcpy(savedIb, st.userIb, savedBytes);

    const auto restore = [&] {
        std::memcpy(st.userIb, savedIb, savedBytes);
        st.userIbBytes = savedBytes;
    };

    // Unlisted register write (e.g. legacy UVD_CTX_INDEX / MMHUB register)
    restore();
    st.userIb[14] = GARNET_JPEG5_PKTJ_ENCODE(0x0528u, GARNET_JPEG5_PKTJ_COND0, GARNET_JPEG5_PKTJ_TYPE0);
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unlisted / legacy register write in JPEG 5.0 IB");

    // Non-zero PKTJ reserved bits [23:18]
    restore();
    st.userIb[0] |= (1u << 19);
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects non-zero PKTJ reserved bits");

    // Missing engine stop at end of IB
    restore();
    st.userIbBytes -= 8u;
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects JPEG 5.0 IB missing engine stop");

    // Odd dword count
    restore();
    ok &= check(!amdgpu::jpeg5::validate_jpeg5_ib(st.userIb, st.userIbBytes / 4 - 1, maps),
                "kernel rejects odd-dword JPEG 5.0 IB");

    // Unmapped bitstream read VA
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_LMI_RD_BAR_LO_1) {
            st.userIb[i + 1] = 0x900000u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unmapped bitstream read BAR");

    // Unmapped output write VA
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_LMI_WR_BAR_LO_1) {
            st.userIb[i + 1] = 0x90000000u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects unmapped output write BAR");

    // Tampered RB_RPTR poll ref_data mismatch against RB_WPTR
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_RB_WPTR) {
            st.userIb[i + 1] += 4u;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects RB_WPTR / RB_RPTR poll mismatch");

    // Mismatched tiling addrMode vs swizzleMode
    restore();
    for (size_t i = 0; i < st.userIbBytes / 4; i += 2) {
        if ((st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_DEC_Y_TILING_1 ||
            (st.userIb[i] & GARNET_JPEG5_PKTJ_REG_MASK) == GARNET_JPEG5_MM_DEC_UV_TILING_1) {
            st.userIb[i + 1] = GARNET_JPEG5_SWIZZLE_4KB_2D;
        }
    }
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects linear addrMode paired with tiled swizzle");

    // Missing soft-reset sequence (corrupt initial soft reset value)
    restore();
    st.userIb[1] = 0u;
    ok &= check(amdgpu::jpeg5::stage_jpeg5_ib({st.ibVa, st.userIbBytes}, staged, GARNET_JPEG5_MAX_IB_DWORDS, maps) == 0,
                "kernel rejects JPEG 5.0 IB missing soft-reset assert");

    return ok;
}

bool testJrbcBringupPowerGatingAndAbi() {
    bool ok = true;

    // 1. VRAM layout & doorbell control
    garnet_jpeg5_vram_layout_t lay {};
    ok &= check(garnet_jpeg5_make_vram_layout(0x100000ull, GARNET_JPEG5_VRAM_BYTES, &lay) == 1 &&
                lay.ring == 0x100000ull &&
                lay.fence == 0x100000ull + GARNET_JPEG5_RING_BYTES &&
                lay.scratch == lay.fence + GARNET_JPEG5_FENCE_BYTES,
                "JPEG 5.0 VRAM layout packs ring/fence/scratch cleanly");
    ok &= check(garnet_jpeg5_make_vram_layout(0x100004ull, GARNET_JPEG5_VRAM_BYTES, &lay) == 0,
                "JPEG 5.0 VRAM layout rejects unaligned base");
    ok &= check(lay.ibs == lay.scratch + GARNET_JPEG5_SCRATCH_BYTES &&
                lay.ibs + GARNET_JPEG5_IB_SLOTS * GARNET_JPEG5_IB_SLOT_BYTES == 0x100000ull + GARNET_JPEG5_VRAM_BYTES,
                "JPEG 5.0 VRAM layout holds one kernel IB per ring block");
    ok &= check(garnet_jpeg5_doorbell_ctrl(0x311u) == ((0x311u << 2) | GARNET_JPEG5_DOORBELL_ENABLE),
                "JPEG 5.0 doorbell control encodes index and enable bit");

    // 2. Ring blocks, word for word. A JRBC address used as an MMIO offset (or the
    // other way round) writes into another block, so the literals stay literal here.
    static const uint32_t fenceWords[] = {
        0x0000404eu, 9u, 0x0000404fu, 9u, 0x000040abu, 0x45678000u, 0x000040acu, 0x00000012u,
        0x0000404du, 8u, 0x4000404du, 0u, 0x60000000u, 0u, 0x60000000u, 0u, 0x70000000u, 0u,
    };
    static const uint32_t ibWords[] = {
        0x0001bfffu, 0x00069004u, 0x00018000u, 0x80010000u,
        0x000040a4u, 0u, 0x000040a6u, 0x00000888u, 0x000040b6u, 0x00200200u, 0x000040b7u, 0x00000003u,
        0x00004082u, 64u, 0x000042d4u, 0x00100000u, 0x000042d5u, 0x00000003u, 0x20000000u, 0u,
        0x00004085u, 0x01400200u, 0x00004084u, 2u, 0x33004089u, 2u,
    };
    static const uint32_t endWords[] = { 0x0001bfffu, 0x00069004u, 0x00018000u, 0x00010000u };
    constexpr size_t kIb = sizeof(ibWords) / 4u, kFence = sizeof(fenceWords) / 4u, kEnd = sizeof(endWords) / 4u;
    const auto padded = [](const uint32_t *words, size_t from) {
        for (size_t i = from; i < GARNET_JPEG5_SUBMIT_BLOCK_DWORDS; i += 2u) {
            if (words[i] != 0x60000000u || words[i + 1u] != 0u) return false;
        }
        return true;
    };
    uint32_t block[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS] {};
    ok &= check(amdgpu::jpeg5::build_jpeg5_fence_probe(0x1245678000ull, 9u, block) &&
                std::memcmp(block, fenceWords, sizeof(fenceWords)) == 0 && padded(block, kFence),
                "fence probe block matches the JPEG 5.0 ring format");
    ok &= check(amdgpu::jpeg5::build_jpeg5_ring_submission(8u, 0x300200200ull, 64u, 0x300100000ull, 0x1245678000ull, 9u, block) &&
                std::memcmp(block, ibWords, sizeof(ibWords)) == 0 &&
                std::memcmp(block + kIb, fenceWords, sizeof(fenceWords)) == 0 &&
                std::memcmp(block + kIb + kFence, endWords, sizeof(endWords)) == 0 &&
                padded(block, kIb + kFence + kEnd),
                "decode block runs the kernel IB at VMID 0 and its data at the client VMID");
    ok &= check(!amdgpu::jpeg5::build_jpeg5_ring_submission(16u, 0x200000ull, 64u, 0x100000ull, lay.fence, 1u, block) &&
                !amdgpu::jpeg5::build_jpeg5_ring_submission(8u, 0x200004ull, 64u, 0x100000ull, lay.fence, 1u, block) &&
                !amdgpu::jpeg5::build_jpeg5_ring_submission(8u, 0x200000ull, 40u, 0x100000ull, lay.fence, 1u, block),
                "decode block rejects a bad VMID, IB alignment, and IB size");
    uint32_t ib[GARNET_JPEG5_MAX_IB_DWORDS] {};
    ok &= check(amdgpu::jpeg5::pad_jpeg5_ib(ib, 42u, GARNET_JPEG5_MAX_IB_DWORDS) == 48u && ib[41] == 0u &&
                ib[42] == 0x60000000u && ib[46] == 0x60000000u && ib[48] == 0u &&
                amdgpu::jpeg5::pad_jpeg5_ib(ib, 48u, GARNET_JPEG5_MAX_IB_DWORDS) == 48u &&
                amdgpu::jpeg5::pad_jpeg5_ib(ib, 42u, 44u) == 0u,
                "IB padding fills the fetch block and respects the capacity");

    // 3. Refcounted SMU PowerUpJpeg (0x2C) / PowerDownJpeg (0x2D) state machine
    garnet_jpeg_pg_state_t pg {};
    garnet_jpeg_pg_init(&pg);
    int needUp = 0;
    ok &= check(garnet_jpeg_pg_acquire(&pg, &needUp) == 1 && needUp == 1 && pg.refcount == 0u,
                "first JPEG acquire requests SMU PowerUpJpeg");
    garnet_jpeg_pg_commit_powerup(&pg, 1);
    ok &= check(pg.powered == 1u && pg.refcount == 1u && pg.power_up_count == 1u,
                "PowerUpJpeg commit sets powered=1 and refcount=1");
    ok &= check(garnet_jpeg_pg_acquire(&pg, &needUp) == 1 && needUp == 0 && pg.refcount == 2u,
                "second concurrent JPEG acquire reuses power without duplicate SMU msg");
    garnet_jpeg_pg_release(&pg, 1000ull, 500ull);
    ok &= check(pg.refcount == 1u && pg.idle_deadline == 0ull,
                "releasing 1 of 2 refs does not arm idle power-down");
    garnet_jpeg_pg_release(&pg, 1000ull, 500ull);
    ok &= check(pg.refcount == 0u && pg.idle_deadline == 1500ull,
                "releasing last ref arms idle power-down deadline");
    ok &= check(garnet_jpeg_pg_idle_ready(&pg, 1499ull, 5u, 5u) == 0 &&
                garnet_jpeg_pg_idle_ready(&pg, 1500ull, 4u, 5u) == 0 &&
                garnet_jpeg_pg_idle_ready(&pg, 1500ull, 5u, 5u) == 1,
                "idle power-down fires only after deadline and fence retirement");
    garnet_jpeg_pg_commit_powerdown(&pg, 1);
    ok &= check(pg.powered == 0u && pg.power_down_count == 1u,
                "PowerDownJpeg commit clears powered and increments counter");
    garnet_jpeg_pg_suspend(&pg);
    ok &= check(garnet_jpeg_pg_acquire(&pg, &needUp) == 0,
                "JPEG acquire fails closed while suspended");
    garnet_jpeg_pg_resume(&pg, 1);
    ok &= check(garnet_jpeg_pg_acquire(&pg, &needUp) == 1 && needUp == 1,
                "JPEG acquire after S3 hwReset re-requests PowerUpJpeg");

    // 4. RDNA4N_HW_IP_VCN_JPEG submit/wait ABI & IH wakeup
    const uint64_t jseq = rdna4native::s1c::seq_with_jpeg(17ull);
    ok &= check(rdna4native::s1c::seq_is_jpeg(jseq) &&
                !rdna4native::s1c::seq_is_vcn(jseq) &&
                !rdna4native::s1c::seq_is_compute(jseq) &&
                rdna4native::s1c::seq_tags_valid(jseq) &&
                rdna4native::s1c::seq_raw(jseq) == 17ull &&
                rdna4native::s1c::seq_ring_index(jseq) == 3u,
                "RDNA4N_SEQ_RING_JPEG tagging is disjoint from GFX/Compute/VCN");
    ok &= check(!rdna4native::s1c::seq_tags_valid(RDNA4N_SEQ_RING_JPEG | RDNA4N_SEQ_RING_VCN),
                "combined JPEG+VCN seq tag rejected");
    ok &= check(rdna4native::irqwait::should_wake_on_jpeg_iv(0x10u, GARNET_JPEG5_IH_SRCID_DECODE) &&
                rdna4native::irqwait::should_wake_on_vcn_iv(0x0eu, GARNET_JPEG5_IH_SRCID_DECODE) &&
                !rdna4native::irqwait::should_wake_on_jpeg_iv(0x14u, GARNET_JPEG5_IH_SRCID_DECODE),
                "IH VCN0/VCN1 JPEG decode trap (src 153) wakes waiters");

    struct {
        rdna4n_cs_in hdr;
        rdna4n_cs_ib ib;
    } cs {};
    cs.hdr.abi = RDNA4N_ABI_VERSION;
    cs.hdr.ctx_id = 1u;
    cs.hdr.num_ibs = 1u;
    cs.ib.va_start = 0x100000ull;
    cs.ib.ib_bytes = 256u;
    cs.ib.ip_type = RDNA4N_HW_IP_VCN_JPEG;
    rdna4native::s1c::CsView view {};
    ok &= check(rdna4native::s1c::cs_parse(&cs, sizeof(cs), &view, false, true, false) != rdna4native::s1c::kOk &&
                rdna4native::s1c::cs_parse(&cs, sizeof(cs), &view, false, false, true) == rdna4native::s1c::kOk &&
                view.ipType == RDNA4N_HW_IP_VCN_JPEG,
                "cs_parse gates RDNA4N_HW_IP_VCN_JPEG on allowJpeg");
    return ok;
}

} // namespace

int main() {
    bool ok = true;
    ok &= testBootGateAndRingPackets();
    ok &= testKernelIbValidation();
    ok &= testJrbcBringupPowerGatingAndAbi();
    return ok ? 0 : 1;
}
