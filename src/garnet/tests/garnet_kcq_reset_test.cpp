#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "amdgpu_cp.h"
#include "amdgpu_gmc.h"
#include "amdgpu_mes.h"
#include "garnet_hang_recovery_pure.h"
#include "garnet_multisession_pure.h"
#include "garnet_s3_driver_pure.h"
#include "garnet_submit_pure.h"
#include "garnet_telemetry_pure.h"

namespace {
std::vector<std::string> gKcqLogs;
std::vector<std::vector<uint8_t>> gSysAllocs;
uint64_t gNextGartMc = 0x10000000ull;
uint32_t gSysFreeCount = 0u;
bool gVramFreedBeforeSysFree = false;
amdgpu::VRAMBumpAllocator *gWatchVramAlloc = nullptr;
uint64_t gWatchVramFreeBaseline = 0ull;
}

namespace amdgpu {
void rdna4_logf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    gKcqLogs.emplace_back(buf);
}
kern_return_t sysmem_alloc(SysMem &out, uint64_t size, uint64_t) {
    gSysAllocs.emplace_back(static_cast<size_t>(size), 0u);
    out.cpu = gSysAllocs.back().data();
    out.md = reinterpret_cast<IOBufferMemoryDescriptor *>(out.cpu);
    out.bus = 0x20000000ull + static_cast<uint64_t>(gSysAllocs.size()) * 0x10000ull;
    out.size = size;
    return kIOReturnSuccess;
}
void sysmem_free(SysMem &m) {
    if (m.cpu != nullptr) {
        if (gSysFreeCount == 0u && gWatchVramAlloc != nullptr) {
            gVramFreedBeforeSysFree = (gWatchVramAlloc->bytes_free() == gWatchVramFreeBaseline);
        }
        ++gSysFreeCount;
    }
    m = SysMem{};
}
kern_return_t gmc_bind_existing(DeviceContext &, GMCContext &, uint64_t, uint64_t size, uint64_t *outMc) {
    *outMc = gNextGartMc;
    gNextGartMc += ((size + 0xFFFFull) & ~0xFFFFull);
    return kIOReturnSuccess;
}
kern_return_t mes_add_hw_queue(const DeviceContext &, MESContext &, const MESAddQueueInput &, bool) {
    return kIOReturnSuccess;
}
}

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

void test_mes_compute_reset_wire_layout() {
    using namespace amdgpu;
    expect_u("sizeof(MES_ResetQueue)", sizeof(MES_ResetQueue), 256u);
    expect_u("kResetFlag_reset_queue_only", kResetFlag_reset_queue_only, 1u << 0);
    expect_u("kResetFlag_reset_legacy_gfx", kResetFlag_reset_legacy_gfx, 1u << 3);
    expect_u("kMESQueueType_COMPUTE", kMESQueueType_COMPUTE, 1u);

    MES_ResetQueue pkt;
    std::memset(&pkt, 0xA5, sizeof(pkt));
    constexpr uint32_t kDoorbell = 0x1E0u;
    mes_build_reset_legacy_compute_queue_pkt(pkt, kDoorbell);

    uint32_t words[64] {};
    std::memcpy(words, &pkt, sizeof(words));

    const uint32_t wantHdr = mes_api_header(kMES_API_TYPE_SCHEDULER, MESSchOp::RESET, kMES_API_FRAME_DWORDS);
    expect_u("wire dw0 header", words[0], wantHdr);
    expect_u("wire dw1 flags (reset_queue_only)", words[1], kResetFlag_reset_queue_only);
    expect_u("wire dw2 gang_context_addr lo", words[2], 0u);
    expect_u("wire dw3 gang_context_addr hi", words[3], 0u);
    expect_u("wire dw4 doorbell_offset", words[4], kDoorbell);
    expect_u("wire dw8 queue_type (COMPUTE)", words[8], kMESQueueType_COMPUTE);
    expect_u("legacy gfx pipe_id_lp zeroed", pkt.pipe_id_lp, 0u);
    expect_u("legacy gfx doorbell_offset_lp zeroed", pkt.doorbell_offset_lp, 0u);
    expect_u("legacy gfx mqd_mc_addr_lp zeroed", pkt.mqd_mc_addr_lp, 0u);
    expect_u("legacy gfx wptr_addr_lp zeroed", pkt.wptr_addr_lp, 0u);

    for (size_t i = 0; i < 64; ++i) {
        if (i == 0 || i == 1 || i == 4 || i == 8) continue;
        expect_u("unused reset dword zeroed", words[i], 0u);
    }

    // remove_queue_after_reset requires an acked reset and MES sched version >= 0x5a.
    expect_u("unmap flags sched 0x59",
             mes_remove_after_reset_flags(true, 0x59u),
             kRemoveQueueFlag_unmap_legacy_queue);
    expect_u("unmap flags sched 0x5a",
             mes_remove_after_reset_flags(true, 0x5au),
             kRemoveQueueFlag_unmap_legacy_queue | kRemoveQueueFlag_remove_after_reset);
    expect_u("unmap flags sched 0x1005a masked",
             mes_remove_after_reset_flags(true, 0x1005au),
             kRemoveQueueFlag_unmap_legacy_queue | kRemoveQueueFlag_remove_after_reset);
    expect_u("unmap flags sched 0x10059 masked",
             mes_remove_after_reset_flags(true, 0x10059u),
             kRemoveQueueFlag_unmap_legacy_queue);
    expect_u("unmap flags without acked reset",
             mes_remove_after_reset_flags(false, 0x8bu),
             kRemoveQueueFlag_unmap_legacy_queue);
}

void test_kcq_stall_decision() {
    using namespace rdna4native::g2;
    expect_u("mapped non-WS user session recovers",
             kcq_stall_action_budgeted(true, true, 1u, true, false, false, 0u), kStallRecover);
    expect_u("third attempt still recovers",
             kcq_stall_action_budgeted(true, true, 0u, true, false, false, 2u), kStallRecover);
    expect_u("fourth attempt exhausts budget -> latch",
             kcq_stall_action_budgeted(true, true, 0u, true, false, false, 3u), kStallLatch);
    expect_u("unmapped KCQ -> latch",
             kcq_stall_action_budgeted(false, true, 1u, true, false, false, 0u), kStallLatch);
    expect_u("unknown owner -> latch",
             kcq_stall_action_budgeted(true, false, 1u, true, false, false, 0u), kStallLatch);
    expect_u("kernel probe owner -> latch",
             kcq_stall_action_budgeted(true, true, kOwnerKernel, true, false, false, 0u), kStallLatch);
    expect_u("non-user session -> latch",
             kcq_stall_action_budgeted(true, true, 1u, false, false, false, 0u), kStallLatch);
    expect_u("prior MES timeout -> latch",
             kcq_stall_action_budgeted(true, true, 1u, true, true, false, 0u), kStallLatch);
    expect_u("G1 test holding GPU -> latch",
             kcq_stall_action_budgeted(true, true, 1u, true, false, true, 0u), kStallLatch);
}

struct FakeKcqEnv {
    bool gfxOffOk = true;
    bool resetOk = true;
    bool mqdOk = true;
    bool remapOk = true;
    bool probeEmitOk = true;
    bool probeRetireOk = true;

    bool locked = false;
    bool poisonedGuilty = false;
    bool ringCleared = false;
    std::vector<std::string> trace;

    bool wake_gfxoff() { trace.push_back("gfxoff"); return gfxOffOk; }
    void lock_kcq() { expect(!locked, "lock not double-acquired"); locked = true; trace.push_back("lock"); }
    void unlock_kcq() { expect(locked, "unlock matches lock"); locked = false; trace.push_back("unlock"); }
    void scrub_and_poison_guilty() {
        expect(locked, "poison under kcq lock");
        poisonedGuilty = true;
        trace.push_back("scrub_poison");
    }
    bool reset_and_unmap() {
        expect(poisonedGuilty, "guilty poisoned BEFORE MES RESET");
        trace.push_back("reset_unmap");
        return resetOk;
    }
    void clear_ring_state() {
        ringCleared = true;
        trace.push_back("clear_ring");
    }
    bool init_mqd() {
        expect(ringCleared, "ring cleared BEFORE MQD init");
        trace.push_back("init_mqd");
        return mqdOk;
    }
    bool remap_queue() { trace.push_back("remap"); return remapOk; }
    bool emit_probe() { trace.push_back("emit_probe"); return probeEmitOk; }
    bool wait_probe() { trace.push_back("wait_probe"); return probeRetireOk; }
};

void test_kcq_recover_state_machine() {
    using namespace rdna4native::g2;
    {
        FakeKcqEnv e;
        const uint32_t out = kcq_recovery_exec(e);
        expect_u("happy path outcome", out, kKcqRecOk);
        expect(!e.locked, "happy path releases lock");
        const std::vector<std::string> want = {
            "gfxoff", "lock", "scrub_poison", "reset_unmap",
            "clear_ring", "init_mqd", "remap", "emit_probe", "wait_probe", "unlock"
        };
        expect(e.trace == want, "happy path executes exact ordered sequence");
    }
    {
        FakeKcqEnv e;
        e.gfxOffOk = false;
        expect_u("gfxoff failure", kcq_recovery_exec(e), kKcqRecGfxOffFailed);
        expect(!e.locked && e.trace.size() == 1 && e.trace[0] == "gfxoff",
               "gfxoff failure stops before lock or MES reset");
    }
    {
        FakeKcqEnv e;
        e.resetOk = false;
        expect_u("MES reset/unmap failure", kcq_recovery_exec(e), kKcqRecResetFailed);
        expect(!e.locked && !e.ringCleared && e.trace.back() == "unlock",
               "reset failure never wipes ring or remaps queue and releases lock");
    }
    {
        FakeKcqEnv e;
        e.mqdOk = false;
        expect_u("MQD init failure", kcq_recovery_exec(e), kKcqRecMqdInitFailed);
        expect(!e.locked && e.trace.size() == 7 && e.trace[5] == "init_mqd" && e.trace[6] == "unlock",
               "MQD init failure never calls ADD_QUEUE remap");
    }
    {
        FakeKcqEnv e;
        e.remapOk = false;
        expect_u("ADD_QUEUE remap failure", kcq_recovery_exec(e), kKcqRecRemapFailed);
        expect(!e.locked && e.trace.size() == 8 && e.trace[6] == "remap" && e.trace[7] == "unlock",
               "remap failure never emits probe");
    }
    {
        FakeKcqEnv e;
        e.probeEmitOk = false;
        expect_u("probe emit failure", kcq_recovery_exec(e), kKcqRecProbeEmitFailed);
        expect(!e.locked && e.trace.size() == 9 && e.trace[7] == "emit_probe" && e.trace[8] == "unlock",
               "probe emit failure never waits");
    }
    {
        FakeKcqEnv e;
        e.probeRetireOk = false;
        expect_u("probe timeout -> fail closed", kcq_recovery_exec(e), kKcqRecProbeTimeout);
        expect(!e.locked && e.trace.size() == 10 && e.trace[8] == "wait_probe" && e.trace[9] == "unlock",
               "probe timeout returns timeout and unlocks");
    }
    expect(kcq_recovery_ok(true, true, true, true, true), "kcq_recovery_ok all true");
    expect(!kcq_recovery_ok(false, true, true, true, true), "kcq_recovery_ok requires reset+unmap");
    expect(!kcq_recovery_ok(true, false, true, true, true), "kcq_recovery_ok requires mqd init");
    expect(!kcq_recovery_ok(true, true, false, true, true), "kcq_recovery_ok requires remap");
    expect(!kcq_recovery_ok(true, true, true, false, true), "kcq_recovery_ok requires probe emit");
    expect(!kcq_recovery_ok(true, true, true, true, false), "kcq_recovery_ok requires probe retire");
}

struct KcqSession {
    bool open = false;
    bool hello = false;
    bool ws = false;
    bool poisoned = false;
    uint32_t id = 0;
    uint64_t emittedKcq = 0;
};

struct KcqModel {
    KcqSession sess[rdna4native::g2::kMaxSessions] {};
    rdna4native::g2::OwnerLog kcqOwners {};
    uint64_t kcqEmitted = 0;
    uint64_t kcqRetired = 0;
    uint64_t gfxEmitted = 0;
    uint64_t gfxRetired = 0;
    uint64_t attempts = 0;
    uint64_t collateralTotal = 0;
    bool kcqMapped = true;
    bool mesTimedOut = false;
    bool g1Holds = false;
    bool globalHung = false;

    void open(uint32_t slot, uint32_t id, bool ws) {
        sess[slot] = KcqSession{ true, true, ws, false, id, 0ull };
    }

    uint64_t submit_kcq(uint32_t slot) {
        if (globalHung || sess[slot].poisoned) return 0ull;
        const uint64_t seq = ++kcqEmitted;
        rdna4native::g2::owner_note(kcqOwners, seq, static_cast<uint16_t>(slot), sess[slot].id, seq * 12u, 9u);
        sess[slot].emittedKcq = seq;
        return seq;
    }

    uint32_t stall(bool resetOk = true, bool probeRetires = true) {
        using namespace rdna4native::g2;
        const Guilty g = guilty_of(kcqOwners, kcqRetired, kcqEmitted);
        const bool user = g.known && g.slot < kMaxSessions && sess[g.slot].open &&
                          sess[g.slot].id == g.sessId && sess[g.slot].hello;
        const bool ws = user && sess[g.slot].ws;
        const uint32_t act = kcq_stall_action_budgeted(kcqMapped, g.known, g.slot, user,
                                                       mesTimedOut, g1Holds, attempts);
        if (act == kStallRecover) {
            FakeKcqEnv env;
            env.resetOk = resetOk;
            env.probeRetireOk = probeRetires;
            sess[g.slot].poisoned = !ws;
            ++attempts;
            const uint64_t emAt = kcqEmitted;
            if (kcq_recovery_exec(env) == kKcqRecOk) {
                collateralTotal += collateral(g.seq, emAt);
                const uint64_t probe = emAt + 1ull;
                kcqEmitted = probe;
                owner_note(kcqOwners, probe, kOwnerKernel, 0u, 0u, 0u);
                kcqRetired = probe;
                return kStallRecover;
            }
            if (!resetOk) kcqMapped = false;
        }
        globalHung = true;
        return kStallLatch;
    }
};

void test_kcq_isolation_and_budget() {
    using namespace rdna4native::g2;
    // Guilty compute session poisoned while WindowServer (GFX) and healthy compute session continue.
    {
        KcqModel m;
        m.open(0, 1, true);   // WindowServer
        m.open(1, 2, false);  // compute offender
        m.open(2, 3, false);  // healthy compute peer
        m.gfxEmitted = 10; m.gfxRetired = 10;

        const uint64_t badSeq = m.submit_kcq(1);
        const uint64_t peerSeq = m.submit_kcq(2);
        expect(badSeq == 1 && peerSeq == 2, "two interleaved KCQ submits");

        expect_u("stall recovers hung compute session", m.stall(true, true), kStallRecover);
        expect(!m.globalHung, "global GPU HUNG stays clear");
        expect(m.sess[1].poisoned, "guilty compute session is poisoned");
        expect(!m.sess[0].poisoned && !m.sess[2].poisoned, "WindowServer and healthy peer stay unpoisoned");
        expect_u("poisoned session gate returns Aborted", poison_rc(m.sess[1].poisoned), kAborted);
        expect_u("poisoned session QUERY_STATE2 reports RESET|GUILTY",
                 ctx_state2(m.globalHung, m.sess[1].poisoned),
                 static_cast<uint64_t>(RDNA4N_CTX_QUERY2_RESET | RDNA4N_CTX_QUERY2_GUILTY));
        expect_u("healthy session QUERY_STATE2 stays clear",
                 ctx_state2(m.globalHung, m.sess[2].poisoned), 0ull);
        expect_u("collateral submission counted", m.collateralTotal, 1ull);
        expect(m.submit_kcq(1) == 0ull, "poisoned session refused new KCQ submit");
        expect(m.submit_kcq(2) == 4ull, "healthy session continues submitting on KCQ after recovery");
    }

    // Budget exhaustion: 3 KCQ recoveries succeed, 4th latches global GPU HUNG fail-closed.
    {
        KcqModel m;
        m.open(0, 1, true);
        uint32_t recovered = 0;
        for (uint32_t i = 1; i <= 4; ++i) {
            m.open(i, 100u + i, false);
            const uint64_t seq = m.submit_kcq(i);
            m.kcqRetired = seq - 1u;
            if (m.stall(true, true) == kStallRecover) ++recovered;
        }
        expect_u("3 recoveries succeed before budget cap", recovered, 3u);
        expect_u("attempts tracked at 3", m.attempts, 3u);
        expect(m.globalHung, "4th KCQ hang latches global GPU HUNG");
    }

    // Fail-closed fallback when MES reset fails or post-reset probe times out.
    {
        KcqModel m;
        m.open(1, 2, false);
        (void)m.submit_kcq(1);
        expect_u("MES reset failure latches global GPU HUNG", m.stall(false, true), kStallLatch);
        expect(m.globalHung, "global GPU HUNG latched on reset failure");
    }
    {
        KcqModel m;
        m.open(1, 2, false);
        (void)m.submit_kcq(1);
        expect_u("probe timeout latches global GPU HUNG", m.stall(true, false), kStallLatch);
        expect(m.globalHung, "global GPU HUNG latched on probe timeout");
    }
}

void test_kcq_vram_mqd_publish_and_reset() {
    using namespace amdgpu;
    constexpr uint32_t kFlushReg = 0x0FE0u;
    std::array<uint32_t, 0x2000> regs {};
    std::vector<uint8_t> bar0(64u * 1024u, 0xA5u);

    DeviceContext dev {};
    dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
    dev.ip.version[static_cast<int>(IPBlock::NBIO)] = {6, 3, 1};
    regs[0x100u + NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL] = kFlushReg * 4u;
    dev.rmmio = regs.data();
    dev.rmmioSize = regs.size() * sizeof(uint32_t);
    dev.bar0 = bar0.data();
    dev.bar0Size = bar0.size();

    // Case 1: VRAM available and inside BAR0 -> alloc places MQD in VRAM, init writes shadow with mqd_mc,
    // publish copies shadow into BAR0 + flushes HDP, release frees VRAM before sysmem.
    {
        GMCContext gmc {};
        gmc.vram_start = 0x8000000000ull;
        gmc.vram_alloc.init(gmc.vram_start, bar0.size());
        const uint64_t freeBefore = gmc.vram_alloc.bytes_free();
        gKcqLogs.clear();

        ComputeQueue cq {};
        expect(cp_compute_queue_alloc(dev, gmc, cq, 0u, 0u) == kIOReturnSuccess,
               "kcq alloc succeeds with BAR0 VRAM");
        expect(cq.mqd_vram.size >= kGFX_MQDPageBytes, "kcq alloc allocates VRAM MQD");
        expect(cq.mqd_mc == cq.mqd_vram.gpu_va && cq.mqd_mc != cq.mqd_bus,
               "kcq mqd_mc points to VRAM allocation, not GART shadow");
        expect(gmc.vram_alloc.bytes_free() < freeBefore, "VRAM allocator accounts for MQD");

        // Reset -> re-init -> publish ordering: before publish, BAR0 stays poisoned.
        expect(cp_compute_mqd_init(dev, cq) == kIOReturnSuccess, "kcq mqd_init succeeds");
        const auto *shadow = static_cast<const uint32_t *>(cq.mqd_cpu);
        const uint64_t shadowBase =
            static_cast<uint64_t>(shadow[ComputeMqdOff::cp_mqd_base_addr_lo]) |
            (static_cast<uint64_t>(shadow[ComputeMqdOff::cp_mqd_base_addr_hi]) << 32);
        expect_u("shadow MQD base addr encodes mqd_mc", shadowBase, cq.mqd_mc);
        const uint64_t vramOff = cq.mqd_vram.gpu_va - gmc.vram_start;
        expect(bar0[vramOff] == 0xA5u, "BAR0 VRAM untouched before cp_compute_mqd_publish");

        regs[kFlushReg] = 0xDEADBEEFu;
        expect(cp_compute_mqd_publish(dev, cq) == kIOReturnSuccess, "kcq mqd_publish succeeds");
        expect(std::memcmp(bar0.data() + vramOff, cq.mqd_cpu, kGFX_MQDPageBytes) == 0,
               "BAR0 VRAM matches shadow MQD byte-for-byte after publish");
        expect(regs[kFlushReg] == 0u, "cp_compute_mqd_publish issues HDP flush");

        // Release frees VRAM MQD before sysmem.
        gSysFreeCount = 0u;
        gVramFreedBeforeSysFree = false;
        gWatchVramAlloc = &gmc.vram_alloc;
        gWatchVramFreeBaseline = freeBefore;
        cp_compute_queue_release(gmc, cq);
        gWatchVramAlloc = nullptr;
        expect(gVramFreedBeforeSysFree, "release frees VRAM MQD before sysmem frees");
        expect_u("VRAM allocator fully restored on release", gmc.vram_alloc.bytes_free(), freeBefore);
    }

    // Case 2: VRAM unavailable -> GART fallback with visible log; reset/re-init/publish keeps GART MC.
    {
        GMCContext gmc {};
        gmc.vram_start = 0x8000000000ull;
        gmc.vram_alloc.init(gmc.vram_start, 0u); // empty pool -> VRAM unavailable
        gKcqLogs.clear();
        std::fill(bar0.begin(), bar0.end(), 0x5Au);

        ComputeQueue cq {};
        expect(cp_compute_queue_alloc(dev, gmc, cq, 0u, 0u) == kIOReturnSuccess,
               "kcq alloc falls back to GART when VRAM unavailable");
        expect(cq.mqd_vram.size == 0u, "fallback leaves mqd_vram empty");
        expect_u("fallback sets mqd_mc == mqd_bus", cq.mqd_mc, cq.mqd_bus);
        bool sawFallbackLog = false;
        for (const auto &line : gKcqLogs) {
            if (line.find("kcq mqd: GART (VRAM unavailable)") != std::string::npos) {
                sawFallbackLog = true;
                break;
            }
        }
        expect(sawFallbackLog, "VRAM unavailable fallback emits visible CP_LOG");

        expect(cp_compute_mqd_init(dev, cq) == kIOReturnSuccess, "fallback mqd_init succeeds");
        const auto *shadow = static_cast<const uint32_t *>(cq.mqd_cpu);
        const uint64_t shadowBase =
            static_cast<uint64_t>(shadow[ComputeMqdOff::cp_mqd_base_addr_lo]) |
            (static_cast<uint64_t>(shadow[ComputeMqdOff::cp_mqd_base_addr_hi]) << 32);
        expect_u("fallback shadow MQD base addr keeps GART MC", shadowBase, cq.mqd_bus);

        regs[kFlushReg] = 0xCAFEBABEu;
        expect(cp_compute_mqd_publish(dev, cq) == kIOReturnSuccess, "fallback mqd_publish is a no-op");
        expect(regs[kFlushReg] == 0xCAFEBABEu && bar0[0] == 0x5Au,
               "fallback mqd_publish touches neither BAR0 nor HDP flush");
        cp_compute_queue_release(gmc, cq);
    }
}

} // namespace

// The production kcq_recover, driven against a fake compute queue.
namespace recover_host {
using namespace amdgpu;
using rdna4native::g2::kMaxSessions;

struct Session {
    bool     open = true, ws = false, isApp = false, poisoned = false, guilty = false;
    uint32_t id = 7u, boundVmid = 0u;
    int32_t  ownerPid = 4242;
    uint64_t appKey = 0ull;
};
struct Lock { bool held = false; };
struct ScopedLock {
    explicit ScopedLock(Lock &l) : lock(l) {
        if (lock.held) { std::printf("FAIL: lock taken twice\n"); ++gFail; }
        lock.held = true;
    }
    ~ScopedLock() { lock.held = false; }
    Lock &lock;
};
struct Queue : ComputeQueue {};
struct Ctx { DeviceContext *dev; Queue kcq; MESContext mes; bool kcqMapped; };
struct ResetStat { uint64_t attempts, ok, failRemove, failMap, failProbe; };
struct VmidPool { uintptr_t ownerOf(uint32_t) const { return 0u; } };
struct TimelineMgr {
    unsigned completions = 0u;
    void completeOnRingReset(uint32_t, uint64_t) { ++completions; }
};

DeviceContext gDev {};
Ctx gCtxStorage {};
Ctx *gCtx = &gCtxStorage;
Session gSession {};
Session *gSlot[kMaxSessions] {};
Lock gKcqRingLock, gHangLock, gVmidLock;
uint64_t gKcqEmitted = 0ull, gKcqRetired = 0ull, gKcqRecoverFailCount = 0ull, gKcqRecoverCount = 0ull;
uint64_t gParkRootPa = 0ull, gSeqSlot = 0ull;
rdna4native::s1c::Hang gKcqHang {};
ResetStat gG2Stat {}, gKcqResetStat {};
rdna4native::g2::OwnerLog gKcqOwners {};
rdna4native::g2::ResetImpact gResetImpact {};
VmidPool gVmidPool;
TimelineMgr gTimelineMgr;
garnet_telem::RingAcctState gKcqAcct {};
uint32_t gKcqLastSessionId = 0u, gKcqLastVmid = 0u, gKcqLastNSigs = 0u;
bool gHung = false;
unsigned gResets = 0u;
unsigned gRestartNotifies = 0u;
uint32_t gLastRestartRing = 0xFFFFFFFFu;
uint32_t gLastRestartPid = 0u;
bool gRestartNotifySawLock = false;
void (*gBeforeRingLock)() = nullptr;
constexpr uint32_t kRestartRingKcq = 1u;

struct ScopedGfxOffGuard {
    explicit ScopedGfxOffGuard(const DeviceContext &) {
        if (gBeforeRingLock != nullptr) gBeforeRingLock();
    }
    bool ok() const { return true; }
    kern_return_t status() const { return kIOReturnSuccess; }
};

volatile uint64_t *kcq_seq_slot() { return &gSeqSlot; }
uint64_t kcq_seq_read() { return gSeqSlot; }
uint64_t gNowNs = 1ull;
uint64_t n1c_now_ns() { return gNowNs; }
bool n1c_hung() { return gHung; }
void hang_announce(const char *) { gHung = true; }
unsigned gStateLogs = 0u;
bool gStateLogLate = false;
void hang_log_gpu_state(const char *) {
    ++gStateLogs;
    if (gResets != 0u || gHung || gKcqRingLock.held || gHangLock.held || gVmidLock.held) gStateLogLate = true;
}
void n1c_video_strike(uint64_t) {}
void n1c_irq_notify() {}
void n1c_notify_gpu_restart(uint32_t ringKind, uint32_t guiltyPid, const char *) {
    ++gRestartNotifies;
    gLastRestartRing = ringKind;
    gLastRestartPid = guiltyPid;
    if (gKcqRingLock.held || gHangLock.held || gVmidLock.held) {
        gRestartNotifySawLock = true;
    }
}
kern_return_t program_root_locked(uint32_t, uint64_t) { return kIOReturnSuccess; }
bool mes_timeout_seen() { return false; }
template <class... Args> kern_return_t fake_ok(const Args &...) { return kIOReturnSuccess; }
template <class... Args> kern_return_t fake_reset(const Args &...) { ++gResets; return kIOReturnSuccess; }

// ---- Fake clock and engine for the wait: one job completes every gJobNs until gStopAt.
using namespace rdna4native::s1c;
garnets3::SuspendBarrier gPmBarrier;
uint64_t gJobNs = 0ull, gNextJobNs = 0ull, gStopAt = 0ull, gSuspendAtNs = 0ull;
uint64_t gKcqWaitCount = 0ull, gKcqTimeoutCount = 0ull;
uint64_t gKcqLastWsSeq = 0ull;
uint64_t gComputeHangNs = kComputeHangNs;
constexpr uint32_t kHdpRingKcq = 1u;
uint64_t kcq_hang_threshold_ns(uint64_t retired) {
    const bool wsPending = (gKcqLastWsSeq != 0ull && retired < gKcqLastWsSeq);
    return ring_hang_threshold_ns(true, wsPending, gComputeHangNs);
}
bool n1c_irq_wait_enabled(const Ctx *) { return false; }
uint64_t n1c_irq_epoch() { return 0ull; }
void account_retired_kcq(uint64_t, uint64_t) {}
void n1c_hdp_invalidate_ring(uint32_t, uint64_t) {}
bool link_ok(const DeviceContext &) { return false; }
void n1c_irq_relax(bool, uint64_t, uint64_t, uint64_t) {
    gNowNs += 10000000ull;
    if (gJobNs != 0ull && gNowNs >= gNextJobNs && gSeqSlot < gStopAt) {
        ++gSeqSlot;
        gNextJobNs += gJobNs;
    }
    if (gSuspendAtNs != 0ull && gNowNs >= gSuspendAtNs) (void)gPmBarrier.begin_drain();
}
bool gEvictUserQueue = false;
unsigned gEvictions = 0u;
bool evict_hung_user_queue(const char *, uint32_t) {
    if (!gEvictUserQueue) return false;
    ++gEvictions;
    gEvictUserQueue = false;
    gKcqHang = {};
    gStopAt = UINT64_MAX; // the engine is free again
    return true;
}
IOReturn kcq_recover(const char *why, uint32_t suspectSlot, uint32_t suspectId);
IOReturn hang_from_wait(uint32_t, uint32_t slot, uint32_t id, const char *why) {
    const IOReturn rc = kcq_recover(why, slot, id);
    return rc == kIOReturnSuccess ? kIOReturnTimeout : rc;
}
rdna4native::g2::RecoveryBudget gRecoveryBudget {};
uint64_t gRecoveryRefillNs = rdna4native::g2::kRecoveryRefillNs;
uint64_t recovery_budget_used_now() {
    return rdna4native::g2::recovery_budget_used(gRecoveryBudget, n1c_now_ns(), gRecoveryRefillNs);
}
void recovery_budget_charge_now() {
    gRecoveryBudget = rdna4native::g2::recovery_budget_charge(gRecoveryBudget, n1c_now_ns(), gRecoveryRefillNs);
}
uint64_t gfx_seq_read() { return 0ull; }
IOReturn wait_gfx_seq(uint64_t, uint64_t, uint64_t *) { return kIOReturnSuccess; }
IOReturn kcq_wait(uint64_t, uint64_t, uint64_t *, const bool *abortFlag = nullptr);
IOReturn ring_drain(bool, uint64_t, uint64_t, bool suspending = false);

template <class... Args> void log_sink(const Args &...) {}
#define AMDGPU_LOG(...) log_sink(__VA_ARGS__)
#define trace_ring_emit(...) ((void)0)
#define pcie_link_lost link_ok
#define pcie_poll_link_lost link_ok
#define mes_timeout_seen() recover_host::mes_timeout_seen()
#define mes_reset_legacy_compute_queue fake_reset
#define cp_compute_mqd_init fake_ok
#define cp_compute_mqd_publish fake_ok
#define cp_compute_queue_map_mes fake_ok
#define cp_compute_queue_test fake_ok
#include "kcq_recover_actual.inc"
#undef cp_compute_queue_test
#undef cp_compute_queue_map_mes
#undef cp_compute_mqd_publish
#undef cp_compute_mqd_init
#undef mes_reset_legacy_compute_queue
#undef mes_timeout_seen
#undef pcie_poll_link_lost
#undef pcie_link_lost
#undef trace_ring_emit
#undef AMDGPU_LOG

// Jobs 1..5 were submitted by session 7 in slot 3 and the queue stopped after job 2.
void stall() {
    gCtxStorage = Ctx {};
    gCtx->dev = &gDev;
    gCtx->kcq.inited = gCtx->kcq.mapped = true;
    gSession = Session {};
    gSlot[3] = &gSession;
    gKcqOwners = {};
    for (uint64_t seq = 1u; seq <= 5u; ++seq) rdna4native::g2::owner_note(gKcqOwners, seq, 3u, 7u, 0u);
    gKcqEmitted = 5u;
    gSeqSlot = 2u;
    gG2Stat = gKcqResetStat = ResetStat {};
    gRecoveryBudget = {};
    gRecoveryRefillNs = rdna4native::g2::kRecoveryRefillNs;
    gResetImpact = {};
    gTimelineMgr.completions = 0u;
    gHung = false;
    gResets = 0u;
    gRestartNotifies = 0u;
    gLastRestartRing = 0xFFFFFFFFu;
    gLastRestartPid = 0u;
    gRestartNotifySawLock = false;
    gBeforeRingLock = nullptr;
}

void test_one_reset_per_stall() {
    stall();
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess, "stalled queue recovers");
    expect(gResets == 1u && gSeqSlot == 5u && gTimelineMgr.completions == 1u,
           "a stalled queue is reset once and its jobs are retired");
    expect(gRestartNotifies == 1u && gLastRestartRing == kRestartRingKcq &&
           gLastRestartPid == 4242u && !gRestartNotifySawLock,
           "kcq_recover notifies GPU restart outside all locks with guilty PID");

    expect(gResetImpact.resets == 1u && gResetImpact.jobs == 3u && gResetImpact.sessions == 1u &&
           gResetImpact.sessId[3] == 7u && gResetImpact.sessJobs[3] == 3u, "the reset records the 3 jobs it dropped");

    // A second waiter saw the same stall, but the first one finished its reset and new
    // work is already queued by the time the second gets the ring lock.
    stall();
    gBeforeRingLock = [] {
        gBeforeRingLock = nullptr;
        expect(kcq_recover("poll", UINT32_MAX, 0u) == kIOReturnSuccess, "first waiter recovers");
        gKcqEmitted = 9u;
    };
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess, "second waiter reports recovery");
    expect(gResets == 1u, "the second waiter does not reset the queue again");
    expect(gResetImpact.jobs == 3u, "dropped jobs are recorded once");
    expect(gSeqSlot == 5u && gTimelineMgr.completions == 1u,
           "work submitted after the first reset is not retired");

    // The first waiter failed: the second one must not touch the queue.
    stall();
    gBeforeRingLock = [] { gHung = true; };
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnAborted && gResets == 0u,
           "a failed first recovery stops the second waiter");
}

void test_state_is_logged_first() {
    stall();
    gStateLogs = 0u;
    gStateLogLate = false;
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess && gStateLogs == 1u,
           "a stall logs the GPU state once");
    stall();
    gKcqOwners = {}; // nobody to blame: latches without a reset
    (void)kcq_recover("wait", UINT32_MAX, 0u);
    expect(gStateLogs == 2u && !gStateLogLate, "the state is logged unlocked, before a reset or a latch");
    stall();
    gSeqSlot = gKcqEmitted;
    (void)kcq_recover("wait", UINT32_MAX, 0u);
    expect(gStateLogs == 2u, "a queue that caught up logs nothing");
}

void test_window_server_recovers() {
    stall();
    gSession.ws = true;
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess && !gHung && gResets == 1u && gSeqSlot == 5u,
           "a stalled WindowServer job costs a queue reset, not the GPU");
    expect(!gSession.poisoned && !gSession.guilty, "WindowServer may go on submitting");
}

void stage_next_stall(uint32_t sessId) {
    gCtx->kcq.inited = gCtx->kcq.mapped = true;
    gSession = Session {};
    gSession.id = sessId;
    gSlot[3] = &gSession;
    gKcqOwners = {};
    for (uint64_t seq = 1u; seq <= 5u; ++seq) rdna4native::g2::owner_note(gKcqOwners, seq, 3u, sessId, 0u);
    gKcqEmitted = 5u;
    gSeqSlot = 2u;
    gHung = false;
    gBeforeRingLock = nullptr;
}

void test_kcq_recovery_budget_refill() {
    using rdna4native::g2::kRecoveryRefillNs;

    // Refill enabled: sliding-window expiry at t0, t0+0.6R, t0+0.9R exhausts budget at t0+0.9R,
    // and the first stamp expires at t0+R even though the latest reset was only 0.1R ago.
    stall();
    const uint64_t t0 = 1000000000ull;
    gRecoveryRefillNs = kRecoveryRefillNs;
    const uint64_t faultTimes[3] = {
        t0,
        t0 + (kRecoveryRefillNs * 6ull) / 10ull,
        t0 + (kRecoveryRefillNs * 9ull) / 10ull,
    };
    for (uint32_t i = 0u; i < 3u; ++i) {
        gNowNs = faultTimes[i];
        stage_next_stall(11u + i);
        expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess,
               "hang within sliding-window budget recovers");
        expect_u("recovery budget charged on reset", recovery_budget_used_now(), i + 1u);
        expect_u("reset count tracks recovery", gResets, i + 1u);
    }
    stage_next_stall(14u);
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnAborted,
           "4th hang within window exhausts budget and aborts");
    expect(gHung && gResets == 3u, "exhausted budget latches GPU without a 4th reset");

    gNowNs = t0 + kRecoveryRefillNs;
    expect_u("oldest stamp expires independently at t0+R", recovery_budget_used_now(), 2u);
    stage_next_stall(15u);
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess && gResets == 4u,
           "expired oldest stamp allows one more recovery despite recent 3rd fault");
    expect_u("post-refill recovery re-fills budget to 3", recovery_budget_used_now(), 3u);

    stage_next_stall(16u);
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnAborted && gHung && gResets == 4u,
           "immediate hang after refill charge is spent latches again");

    // Refill disabled (refillNs == 0): budget stays latched regardless of elapsed time.
    stall();
    gNowNs = 1000000000ull;
    gRecoveryRefillNs = 0ull;
    for (uint32_t i = 1u; i <= 3u; ++i) {
        stage_next_stall(20u + i);
        expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnSuccess,
               "no-refill hang within budget recovers");
    }
    gNowNs += 10ull * kRecoveryRefillNs;
    expect_u("disabled refill keeps budget saturated", recovery_budget_used_now(), 3u);
    stage_next_stall(24u);
    expect(kcq_recover("wait", UINT32_MAX, 0u) == kIOReturnAborted && gHung && gResets == 3u,
           "disabled refill keeps GPU latched after budget exhaustion");
}

// `jobs` are queued on an idle ring; one finishes every jobNs, up to job stopAt.
void queue_jobs(uint64_t jobs, uint64_t jobNs, uint64_t stopAt) {
    stall();
    gNowNs = 1000000000ull;
    gKcqHang = {};
    hang_kick(gKcqHang, 0u, 0u, gNowNs);
    gKcqEmitted = jobs;
    gSeqSlot = 0u;
    gJobNs = jobNs;
    gNextJobNs = gNowNs + jobNs;
    gStopAt = stopAt;
    gSuspendAtNs = 0ull;
    gKcqLastWsSeq = 0ull;
    gComputeHangNs = kComputeHangNs;
    gPmBarrier.reset();
}

void test_busy_queue_is_not_reset() {
    constexpr uint64_t kMs = 1000000ull;
    uint64_t retired = 0ull;

    queue_jobs(40u, 100u * kMs, 40u);
    expect(kcq_wait(40u, kWaitCapNs, &retired) == kIOReturnTimeout && gResets == 0u && !gSession.poisoned,
           "a capped wait on a busy queue times out without a reset");
    expect(ring_drain(true, 40u, gNowNs + kBusyDrainCapNs) == kIOReturnSuccess && gResets == 0u,
           "the longer wait lets 4 s of queued work finish");

    // A WS-pending KCQ that dies after job 3 still trips the 2 s hang threshold quickly.
    queue_jobs(40u, 100u * kMs, 3u);
    gKcqLastWsSeq = 40u;
    uint64_t start = gNowNs;
    expect(ring_drain(true, 40u, gNowNs + kBusyDrainCapNs) == kIOReturnTimeout && gResets == 1u && gSeqSlot == 40u,
           "a WS-pending queue that stops is reset once and reported as a timeout");
    expect(gNowNs - start <= 3u * kWaitCapNs, "a dead WS-pending queue is found within three capped waits");

    // A non-WS single compute op taking 10 s survives five 2 s interruptible wait slices without reset.
    queue_jobs(1u, 10000u * kMs, 1u);
    start = gNowNs;
    expect(ring_drain(true, 1u, gNowNs + kBusyDrainCapNs) == kIOReturnSuccess && gResets == 0u && !gSession.poisoned,
           "a 10 s non-WS single compute op completes across 2 s slices without false hang");

    // A non-WS KCQ that genuinely stalls for 30 s resets once at the compute hang threshold.
    queue_jobs(40u, 100u * kMs, 3u);
    start = gNowNs;
    expect(ring_drain(true, 40u, gNowNs + kComputeHangNs + 2u * kWaitCapNs) == kIOReturnTimeout &&
               gResets == 1u && gSeqSlot == 40u,
           "a dead non-WS KCQ resets once after the 30 s compute hang threshold");
    expect(gNowNs - start >= kComputeHangNs, "non-WS KCQ does not reset before 30 s");

    // The ring only waits behind a hung user queue: evict that one, reset nothing, finish the work.
    queue_jobs(40u, 100u * kMs, 3u);
    gEvictUserQueue = true;
    gEvictions = 0u;
    expect(ring_drain(true, 40u, gNowNs + kComputeHangNs + kBusyDrainCapNs) == kIOReturnSuccess &&
               gEvictions == 1u && gResets == 0u && gSeqSlot == 40u && !gSession.poisoned,
           "evicting a hung user queue lets the kernel ring finish without a reset");

    queue_jobs(1000u, 100u * kMs, 1000u);
    start = gNowNs;
    expect(ring_drain(true, 1000u, gNowNs + kBusyDrainCapNs) == kIOReturnTimeout && gResets == 0u &&
           gNowNs - start <= kBusyDrainCapNs + kWaitCapNs, "endless work ends the wait without a reset");

    queue_jobs(1000u, 100u * kMs, 1000u);
    start = gNowNs;
    expect(ring_drain(true, 1000u, 0ull) == kIOReturnTimeout && gNowNs - start <= kWaitCapNs + 10u * kMs,
           "without a deadline only one capped wait is made");

    queue_jobs(1000u, 100u * kMs, 1000u);
    start = gNowNs;
    gSuspendAtNs = gNowNs + 500u * kMs;
    expect(ring_drain(true, 1000u, gNowNs + kBusyDrainCapNs) == kIOReturnTimeout &&
           gNowNs - start <= kWaitCapNs + 10u * kMs, "a pending suspend ends the longer wait");

    queue_jobs(60u, 100u * kMs, 60u);
    (void)gPmBarrier.begin_drain();
    expect(ring_drain(true, 60u, gNowNs + kBusyDrainCapNs, true) == kIOReturnSuccess && gResets == 0u,
           "the suspend itself waits for queued work");
}
} // namespace recover_host

// The production restart notification, against an accelerator that goes away while it is told.
namespace restart_host {
struct IOLock { bool held { false }; };
struct ScopedLock {
    IOLock *lock;
    explicit ScopedLock(IOLock *l) : lock(l) { lock->held = true; }
    ~ScopedLock() { lock->held = false; }
};
struct OSObject {
    int refs { 1 };
    void retain() { ++refs; }
    void release() { --refs; }
};
using GpuRestartNotifyFn = void (*)(void *, uint32_t, uint32_t, const char *);
IOLock gHangStorage;
IOLock *gHangLock = &gHangStorage;
GpuRestartNotifyFn gGpuRestartFn = nullptr;
void *gGpuRestartCtx = nullptr;

#include "restart_notify_actual.inc"

int gRefsInCallback = 0, gCalls = 0;
bool gLockedInCallback = false;

void test_accelerator_unloads_during_notification() {
    OSObject accel;
    n1c_set_gpu_restart_callback([](void *ctx, uint32_t, uint32_t, const char *) {
        auto *self = static_cast<OSObject *>(ctx);
        ++gCalls;
        gLockedInCallback = gHangLock->held;
        n1c_set_gpu_restart_callback(nullptr, nullptr);
        self->release(); // the last reference of its owner
        gRefsInCallback = self->refs;
    }, &accel);
    n1c_notify_gpu_restart(0u, 0u, nullptr);
    expect(gCalls == 1 && !gLockedInCallback && gRefsInCallback == 1,
           "the accelerator stays alive until its restart callback returns");
    expect(accel.refs == 0, "the notification drops its reference afterwards");
    n1c_notify_gpu_restart(0u, 0u, nullptr);
    expect(gCalls == 1, "an unregistered callback is not called");
}
} // namespace restart_host

int main() {
    restart_host::test_accelerator_unloads_during_notification();
    recover_host::test_busy_queue_is_not_reset();
    recover_host::test_one_reset_per_stall();
    recover_host::test_state_is_logged_first();
    recover_host::test_window_server_recovers();
    recover_host::test_kcq_recovery_budget_refill();
    test_mes_compute_reset_wire_layout();
    test_kcq_stall_decision();
    test_kcq_recover_state_machine();
    test_kcq_isolation_and_budget();
    test_kcq_vram_mqd_publish_and_reset();
    std::printf("garnet_kcq_reset: %d checks, %d failed\n", gRun, gFail);
    return gFail == 0 ? 0 : 1;
}
