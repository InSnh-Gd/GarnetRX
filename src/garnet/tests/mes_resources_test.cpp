#include "amdgpu_cp.h"
#include "amdgpu_doorbell.h"
#include "amdgpu_gmc.h"
#include "amdgpu_mes.h"
#include "amdgpu_psp.h"
#include "amdgpu_smu.h"
#include "garnet_native_boot_pure.h"
#include "mes_umq_pure.h"
#include "garnet_pcie_linkloss_pure.h"
#include "rdna4_vmid_pool.h"
#include <IOKit/IOLocks.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

namespace {
amdgpu::MESAddQueueInput gLastAddQueue {};
unsigned gAddQueueCalls = 0u;
std::atomic<unsigned> gDelayCalls {0u};
kern_return_t gFakeGfxOffStatus = kIOReturnSuccess;
// A GFXOFF reference taken while this thread already holds one would be taken under the MES pipe lock.
thread_local unsigned tGfxOffDepth = 0u;
std::atomic<unsigned> gNestedGfxOff {0u};
kern_return_t gInitQueryStatus = kIOReturnSuccess;
bool gInitTimeoutTolerated = false;
}

namespace amdgpu {
void rdna4_logf(const char *, ...) {}
void sysmem_free(SysMem &) {}
kern_return_t sysmem_alloc(SysMem &, uint64_t, uint64_t) { return kIOReturnUnsupported; }
kern_return_t gmc_bind_existing(DeviceContext &, GMCContext &, uint64_t, uint64_t, uint64_t *) {
    return kIOReturnUnsupported;
}
kern_return_t mes_add_hw_queue(const DeviceContext &, MESContext &, const MESAddQueueInput &in, bool) {
    gLastAddQueue = in;
    ++gAddQueueCalls;
    return kIOReturnSuccess;
}
ScopedGfxOffGuard::ScopedGfxOffGuard(const DeviceContext &dev, bool active)
    : dev_(active ? &dev : nullptr), acquired_(active && gFakeGfxOffStatus == kIOReturnSuccess),
      status_(active ? gFakeGfxOffStatus : kIOReturnSuccess) {
    if (acquired_ && tGfxOffDepth++ != 0u) ++gNestedGfxOff;
}
ScopedGfxOffGuard::~ScopedGfxOffGuard() { (void)dev_; if (acquired_) --tGfxOffDepth; }

// Hardware steps around the production mes_init_full; submissions have their own test below.
kern_return_t mes_alloc_storage(DeviceContext &, MESInstance &, GMCContext &, MESPipe) { return kIOReturnSuccess; }
kern_return_t mes_kiq_setting(const DeviceContext &, uint32_t, uint32_t, uint32_t) { return kIOReturnSuccess; }
kern_return_t mes_queue_init(const DeviceContext &, MESContext &, MESPipe) { return kIOReturnSuccess; }
kern_return_t mes_read_sched_version(const DeviceContext &, MESContext &, MESPipe) { return kIOReturnSuccess; }
kern_return_t mes_enable_unmapped_doorbell_handling(const DeviceContext &, bool) { return kIOReturnSuccess; }
kern_return_t mes_init_aggregated_doorbell(const DeviceContext &, const uint32_t *) { return kIOReturnSuccess; }
kern_return_t mes_unmap_sched_queue(const DeviceContext &, MESContext &, bool) { return kIOReturnSuccess; }
kern_return_t mes_set_hw_resources(DeviceContext &, MESContext &, GMCContext &, const MESSetHwResourcesInput &,
                                   MESPipe) { return kIOReturnSuccess; }
kern_return_t mes_query_sched_status(const DeviceContext &, MESContext &, MESPipe) { return gInitQueryStatus; }
kern_return_t mes_set_hw_resources_1(DeviceContext &dev, MESContext &mes, GMCContext &, MESPipe pipe) {
    if (!gInitTimeoutTolerated || pipe != MESPipe::KIQ) return kIOReturnSuccess;
    const uint32_t frame[kMES_API_FRAME_DWORDS] {};
    return mes_submit_pkt(dev, mes, pipe, frame, 2u, 100000u);
}
#define MES_LOG(...) rdna4_logf(__VA_ARGS__)
#define IODelay(us) ((void)(us), ++gDelayCalls, std::this_thread::yield())
#define IOSleep(ms) usleep((ms) * 50u)
#include "mes_resources_actual.inc"
#undef IOSleep
#undef IODelay
#undef MES_LOG
}

static unsigned verify_wire_layouts() {
    using namespace amdgpu;
    unsigned fail = 0;
    auto check = [&](const char *name, size_t got, size_t want) {
        if (got != want) {
            ++fail;
            std::printf("FAIL %s: got=%zu want=%zu\n", name, got, want);
        }
    };
    check("sizeof(MES_SetHwResources)", sizeof(MES_SetHwResources), 256);
    check("MES_SetHwResources.api_status", offsetof(MES_SetHwResources, api_status), 200);
    check("sizeof(MES_SetHwResources1)", sizeof(MES_SetHwResources1), 256);
    check("MES_SetHwResources1.api_status", offsetof(MES_SetHwResources1, api_status), 8);
    check("MES_SetHwResources1.cleaner_shader_fence_mc_addr", offsetof(MES_SetHwResources1, cleaner_shader_fence_mc_addr), 64);
    check("sizeof(MES_QuerySchedStatus)", sizeof(MES_QuerySchedStatus), 256);
    check("MES_QuerySchedStatus.api_status", offsetof(MES_QuerySchedStatus, api_status), 8);
    check("sizeof(MES_AddQueue)", sizeof(MES_AddQueue), 256);
    check("MES_AddQueue.trap_handler_addr", offsetof(MES_AddQueue, trap_handler_addr), 136);
    check("MES_AddQueue.api_status", offsetof(MES_AddQueue, api_status), 152);
    check("sizeof(MES_RemoveQueue)", sizeof(MES_RemoveQueue), 256);
    check("MES_RemoveQueue.api_status", offsetof(MES_RemoveQueue, api_status), 24);
    check("sizeof(MES_ResetQueue)", sizeof(MES_ResetQueue), 256);
    check("MES_ResetQueue.api_status", offsetof(MES_ResetQueue, api_status), 112);

    // Upstream mes_v12_0.c / amdgpu_mes.h parity checks.
    check("kMES_VERSION_MASK", kMES_VERSION_MASK, 0x00000FFFu);
    check("kMESQueueType_SCHQ", kMESQueueType_SCHQ, 3u);
    check("kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC_PLUS",
          kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC_PLUS, 2u << 19);
    check("mes_oversubscription_timer(0x4b)", mes_oversubscription_timer(0x0000004bu), 0u);
    check("mes_oversubscription_timer(0x8a)", mes_oversubscription_timer(0x0000008au), 0u);
    check("mes_oversubscription_timer(0x1008a masked)", mes_oversubscription_timer(0x0001008au), 0u);
    check("mes_oversubscription_timer(0x8b)", mes_oversubscription_timer(0x0000008bu), 50u);
    check("mes_oversubscription_timer(0x1008b masked)", mes_oversubscription_timer(0x0001008bu), 50u);
    check("mes_oversubscription_timer(0x1f8a 12-bit mask)", mes_oversubscription_timer(0x00001f8au), 50u);
    return fail;
}

static unsigned verify_mes_init_order() {
    unsigned fail = 0;
    std::string src;
    for (const char *path : {"../src/amd/mes_v12_1.cpp", "src/garnet/src/amd/mes_v12_1.cpp"}) {
        std::ifstream f(path);
        if (f) {
            std::ostringstream ss;
            ss << f.rdbuf();
            src = ss.str();
            break;
        }
    }
    if (src.empty()) {
        std::printf("FAIL: unable to open mes_v12_1.cpp for init-order check\n");
        return 1;
    }
    const size_t fn = src.find("mes_init_full(DeviceContext");
    if (fn == std::string::npos) {
        std::printf("FAIL: mes_init_full not found\n");
        return 1;
    }
    const size_t p_kiq_q     = src.find("mes_queue_init(dev, mes, MESPipe::KIQ)", fn);
    const size_t p_kiq_rsrc  = src.find("mes_set_hw_resources(dev, mes, gmc, kiqIn, MESPipe::KIQ)", fn);
    const size_t p_kiq_rsrc1 = src.find("mes_set_hw_resources_1(dev, mes, gmc, MESPipe::KIQ)", fn);
    const size_t p_sch_q     = src.find("mes_queue_init(dev, mes, MESPipe::Sched)", fn);
    const size_t p_rsrc      = src.find("mes_set_hw_resources(dev, mes, gmc, in, MESPipe::Sched)", fn);
    const size_t p_rsrc1     = src.find("mes_set_hw_resources_1(dev, mes, gmc, MESPipe::Sched)", fn);
    const size_t p_agg       = src.find("mes_init_aggregated_doorbell(", fn);
    const size_t p_query     = src.find("mes_query_sched_status(", fn);
    if (p_kiq_q == std::string::npos || p_kiq_rsrc == std::string::npos ||
        p_kiq_rsrc1 == std::string::npos || p_sch_q == std::string::npos ||
        p_rsrc == std::string::npos || p_rsrc1 == std::string::npos ||
        p_agg == std::string::npos || p_query == std::string::npos ||
        !(p_kiq_q < p_kiq_rsrc && p_kiq_rsrc < p_kiq_rsrc1 && p_kiq_rsrc1 < p_sch_q &&
          p_sch_q < p_rsrc && p_rsrc < p_rsrc1 && p_rsrc1 < p_agg && p_agg < p_query)) {
        ++fail;
        std::printf("FAIL: mes_init_full order must be KIQ init -> KIQ resources -> SCHED init -> SCHED resources -> init_aggregated_doorbell -> query_sched_status\n");
    }
    if (src.find("ComputeMqdOff::header") == std::string::npos ||
        src.find("kMESQueueType_SCHQ") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_queue_init must use ComputeMqdOff::header and map SCHQ via KIQ\n");
    }
    if (src.find("gmc.vram_alloc.alloc(kMES_Resource1Bytes") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_set_hw_resources_1 must allocate resource_1 in VRAM\n");
    }
    if (src.find("kSetHwRsrcFlag_unmapped_doorbell_handling_BASIC_PLUS") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_set_hw_resources must use BASIC_PLUS (mode 2)\n");
    }
    if (src.find("mes_oversubscription_timer(mes.sched_version)") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_set_hw_resources must gate oversubscription_timer on sched_version\n");
    }
    if (src.find("pkt.trap_handler_addr") == std::string::npos ||
        src.find("kAddQueueFlag_trap_en") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_add_hw_queue must populate trap_handler_addr and kAddQueueFlag_trap_en\n");
    }
    if (src.find("mes_trap_vmid_waves_until(") == std::string::npos ||
        src.find("kGrbmGfxIndexBroadcastAll") == std::string::npos ||
        src.find("GFXRegs::SQ_CMD") == std::string::npos) {
        ++fail;
        std::printf("FAIL: mes_v12_1.cpp must implement SQ_CMD broadcast under rlc_safe_mode + gfx_index_mutex\n");
    }
    return fail;
}

static unsigned verify_kcq_add_queue_mqd_mc() {
    using namespace amdgpu;
    unsigned fail = 0;
    std::array<uint32_t, 0x2000> regs {};
    std::array<uint8_t, kGFX_MQDPageBytes * 2u> bar0 {};
    std::array<uint32_t, kGFX_MQDPageBytes / 4u> shadow {};

    DeviceContext dev {};
    dev.ip.setBase(IPBlock::NBIO, 2, 0x100u);
    dev.ip.version[static_cast<int>(IPBlock::NBIO)] = {6, 3, 1};
    regs[0x100u + NBIORegs::BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL] = 0x0FE0u * 4u;
    dev.rmmio = regs.data();
    dev.rmmioSize = regs.size() * sizeof(uint32_t);
    dev.bar0 = bar0.data();
    dev.bar0Size = bar0.size();

    MESContext mes {};
    mes.pipe[0].inited = true;
    mes.pipe[0].enabled = true;

    // VRAM MQD: ADD_QUEUE must carry cq.mqd_mc (VRAM), not cq.mqd_bus (GART).
    ComputeQueue cq {};
    cq.inited = true;
    cq.pipe = 0u;
    cq.queue = 0u;
    cq.doorbell_index = 0x0006u;
    cq.mqd_cpu = shadow.data();
    cq.mqd_bus = 0x00400000ull;
    cq.mqd_vram = VRAMAllocation{};
    cq.mqd_vram.gpu_va = 0x8002000000ull;
    cq.mqd_vram.size = kGFX_MQDPageBytes;
    cq.mqd_vram_off = 0u;
    cq.mqd_mc = cq.mqd_vram.gpu_va;
    cq.wptr_gpu_addr = 0x00500000ull;

    gLastAddQueue = MESAddQueueInput{};
    gAddQueueCalls = 0u;
    if (cp_compute_queue_map_mes(dev, cq, mes) != kIOReturnSuccess || gAddQueueCalls != 1u ||
        gLastAddQueue.mqd_addr != cq.mqd_mc || gLastAddQueue.mqd_addr == cq.mqd_bus ||
        gLastAddQueue.queue_type != kMESQueueType_COMPUTE) {
        ++fail;
        std::printf("FAIL: KCQ ADD_QUEUE must pass mqd_mc=%#llx (got %#llx, bus=%#llx)\n",
                    (unsigned long long)cq.mqd_mc, (unsigned long long)gLastAddQueue.mqd_addr,
                    (unsigned long long)cq.mqd_bus);
    }

    // GART fallback: mqd_vram empty, mqd_mc == mqd_bus.
    cq.mqd_vram = VRAMAllocation{};
    cq.mqd_vram_off = 0u;
    cq.mqd_mc = cq.mqd_bus;
    gLastAddQueue = MESAddQueueInput{};
    gAddQueueCalls = 0u;
    if (cp_compute_queue_map_mes(dev, cq, mes) != kIOReturnSuccess || gAddQueueCalls != 1u ||
        gLastAddQueue.mqd_addr != cq.mqd_bus) {
        ++fail;
        std::printf("FAIL: KCQ GART fallback ADD_QUEUE must pass mqd_bus=%#llx (got %#llx)\n",
                    (unsigned long long)cq.mqd_bus, (unsigned long long)gLastAddQueue.mqd_addr);
    }
    return fail;
}

static unsigned verify_mes_enable_startup_hardening() {
    using namespace amdgpu;
    unsigned fail = 0;

    if (MESRegs::CP_MES_INSTR_PNTR.offset != 0x2813u || MESRegs::CP_MES_INSTR_PNTR.baseIndex != 1u) {
        ++fail;
        std::printf("FAIL: CP_MES_INSTR_PNTR offset mismatch\n");
    }
    if (mes_instr_pntr_running(0u) || mes_instr_pntr_running(1u) ||
        mes_instr_pntr_running(0xFFFFFFFFu) || !mes_instr_pntr_running(2u)) {
        ++fail;
        std::printf("FAIL: mes_instr_pntr_running boundary check failed\n");
    }

    std::array<uint32_t, 0x8000> regs {};
    DeviceContext dev {};
    dev.ip.setBase(IPBlock::GC, 0, 0x0100u);
    dev.ip.setBase(IPBlock::GC, 1, 0x2000u);
    dev.rmmio = regs.data();
    dev.rmmioSize = regs.size() * sizeof(uint32_t);

    const uint32_t cntlReg = 0x2000u + MESRegs::CP_MES_CNTL.offset;
    const uint32_t pcReg   = 0x2000u + MESRegs::CP_MES_INSTR_PNTR.offset;

    auto makeMes = []() {
        MESContext m {};
        m.pipe[0].inited = true;
        m.pipe[0].uc_start_addr = 0x100000ull;
        m.pipe[1].inited = true;
        m.pipe[1].uc_start_addr = 0x200000ull;
        return m;
    };

    // 1. Healthy startup: CP_MES_INSTR_PNTR > 1 succeeds on attempt 1 and enables both pipes.
    gFakeGfxOffStatus = kIOReturnSuccess;
    gDelayCalls = 0u;
    regs.fill(0u);
    regs[pcReg] = 0x42u;
    MESContext mes = makeMes();
    if (mes_enable(dev, mes, true) != kIOReturnSuccess || !mes.pipe[0].enabled || !mes.pipe[1].enabled ||
        gDelayCalls != 1u) {
        ++fail;
        std::printf("FAIL: healthy mes_enable should succeed on first attempt\n");
    }

    // 2. Stalled PC (<= 1): retries bounded 3 attempts, then fails closed halted with pipes disabled.
    gDelayCalls = 0u;
    regs.fill(0u);
    regs[pcReg] = 1u;
    mes = makeMes();
    if (mes_enable(dev, mes, true) != kIOReturnTimeout || mes.pipe[0].enabled || mes.pipe[1].enabled ||
        (regs[cntlReg] & CP_MES_CNTL__MES_HALT_MASK) == 0u ||
        (regs[cntlReg] & (CP_MES_CNTL__MES_PIPE0_ACTIVE_MASK | CP_MES_CNTL__MES_PIPE1_ACTIVE_MASK)) != 0u ||
        gDelayCalls != kMES_EnableMaxAttempts * 21u) {
        ++fail;
        std::printf("FAIL: stalled mes_enable must retry 3 attempts and leave MES halted\n");
    }

    // 3. Dead MMIO (0xFFFFFFFF) must NOT pass > 1 check and must fail closed halted.
    regs.fill(0u);
    regs[pcReg] = 0xFFFFFFFFu;
    mes = makeMes();
    if (mes_enable(dev, mes, true) != kIOReturnTimeout || mes.pipe[0].enabled || mes.pipe[1].enabled) {
        ++fail;
        std::printf("FAIL: 0xFFFFFFFF CP_MES_INSTR_PNTR must fail closed\n");
    }

    // 4. Failed ScopedGfxOffGuard fails closed with zero MMIO writes.
    gFakeGfxOffStatus = kIOReturnNotReady;
    regs.fill(0u);
    regs[pcReg] = 0x42u;
    mes = makeMes();
    if (mes_enable(dev, mes, true) != kIOReturnNotReady || regs[cntlReg] != 0u ||
        mes.pipe[0].enabled || mes.pipe[1].enabled) {
        ++fail;
        std::printf("FAIL: mes_enable must fail closed when ScopedGfxOffGuard fails\n");
    }
    gFakeGfxOffStatus = kIOReturnSuccess;
    return fail;
}

static unsigned verify_cp_doorbell_ranges_disjoint_page0() {
    using namespace amdgpu;
    unsigned fail = 0;

    std::array<uint32_t, 0x4000> regs {};
    uint8_t dummyBar2[4096] {};
    CPContext cp {};
    cp.doorbell_index = 0x116u;

    auto runCase = [&](uint64_t bar2Size, bool legacy,
                       uint32_t wantRbLo, uint32_t wantRbHi,
                       uint32_t wantMecLo, uint32_t wantMecHi,
                       uint32_t wantKernelDbs,
                       const char *label) {
        regs.fill(0u);
        DeviceContext dev {};
        dev.ip.setBase(IPBlock::GC, 0, 0x0100u);
        dev.rmmio = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);
        dev.bar2 = dummyBar2;
        dev.bar2Phys = 0x100000000ull;
        dev.bar2Size = bar2Size;

        DoorbellState db {};
        db.index.legacy_map = legacy;
        if (doorbell_init(dev, db) != kIOReturnSuccess) {
            ++fail;
            std::printf("FAIL %s: doorbell_init failed\n", label);
            return;
        }
        // Kernel doorbells must remain strictly bounded inside BAR2 Page 0 (<= 1024 dwords).
        if (db.num_kernel_doorbells != wantKernelDbs || db.num_kernel_doorbells > 1024u) {
            ++fail;
            std::printf("FAIL %s: num_kernel_doorbells=%u want=%u\n",
                        label, db.num_kernel_doorbells, wantKernelDbs);
        }
        if (cp_set_doorbell_range(dev, cp, dev.doorbell.index.kiq, dev.doorbell.index.userqueue_end) != kIOReturnSuccess) {
            ++fail;
            std::printf("FAIL %s: cp_set_doorbell_range failed\n", label);
            return;
        }
        const uint32_t rbLo  = regs[0x0100u + CPRegs::CP_RB_DOORBELL_RANGE_LOWER.offset];
        const uint32_t rbHi  = regs[0x0100u + CPRegs::CP_RB_DOORBELL_RANGE_UPPER.offset];
        const uint32_t mecLo = regs[0x0100u + CPRegs::CP_MEC_DOORBELL_RANGE_LOWER.offset];
        const uint32_t mecHi = regs[0x0100u + CPRegs::CP_MEC_DOORBELL_RANGE_UPPER.offset];
        if (rbLo != wantRbLo || rbHi != wantRbHi || mecLo != wantMecLo || mecHi != wantMecHi) {
            ++fail;
            std::printf("FAIL %s: rb=[%#x..%#x] want=[%#x..%#x], mec=[%#x..%#x] want=[%#x..%#x]\n",
                        label, rbLo, rbHi, wantRbLo, wantRbHi, mecLo, mecHi, wantMecLo, wantMecHi);
        }
        if (!legacy) {
            if (rbLo <= mecHi || rbHi >= ((dev.doorbell.index.sdma_engine[0] * 2u) << 2)) {
                ++fail;
                std::printf("FAIL %s: CP ranges overlap MEC or SDMA\n", label);
            }
            for (uint32_t k = 0; k < 5u; ++k) {
                const uint32_t aggByte = dev.doorbell.index.mes_aggregated[k] << 2;
                if (aggByte < 0xD00u || aggByte >= 0x1000u ||
                    (aggByte >= rbLo && aggByte <= rbHi) ||
                    (aggByte >= mecLo && aggByte <= mecHi)) {
                    ++fail;
                    std::printf("FAIL %s: mes_aggregated[%u]=%#x overlaps CP or leaves Page 0\n",
                                label, k, aggByte);
                }
            }
        }
    };

    // Across every BAR2 size (4 KiB..1 GiB), CP_MEC and CP_RB stay strictly disjoint on Page 0
    // matching Linux gfx_v12_0.c, while MES aggregated doorbells sit at 0xD00..0xD20 outside CP.
    runCase(2ull << 20, false, 0x458u, 0x7F8u, 0x000u, 0x450u, 0x34Au, "2MiB soc24");
    runCase(2ull << 20, true, cp.doorbell_index << 2, 0x7F8u, 0x000u, 0x450u, (0x190u << 1) + 1u, "2MiB legacy");
    runCase(16ull * 1024ull, false, 0x458u, 0x7F8u, 0x000u, 0x450u, 0x34Au, "16KiB soc24");
    runCase(4096ull, false, 0x458u, 0x7F8u, 0x000u, 0x450u, 0x34Au, "4KiB page0-only");
    runCase(1ull << 30, false, 0x458u, 0x7F8u, 0x000u, 0x450u, 0x34Au, "1GiB soc24");
    return fail;
}

// One MES pipe with real rings and write-back memory; consume() answers packets the way firmware does.
struct FakeMesPipe {
    std::array<uint32_t, 0x8000> regs {};
    std::array<uint8_t, 0x1000> bar2 {};
    std::array<uint32_t, 1024> ring {};
    alignas(64) std::array<uint8_t, 4096> wb {};
    amdgpu::DeviceContext dev {};
    amdgpu::MESContext mes {};
    std::atomic<bool> stop {false};
    std::atomic<bool> blocked {false}; // the firmware waits for a job that never ends
    unsigned malformed = 0u;

    FakeMesPipe() {
        using namespace amdgpu;
        dev.ip.setBase(IPBlock::GC, 0, 0x0100u);
        dev.ip.setBase(IPBlock::GC, 1, 0x2000u);
        dev.rmmio = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);
        dev.bar2 = bar2.data();
        dev.bar2Size = bar2.size();
        regs[0x2000u + MESRegs::CP_MES_INSTR_PNTR.offset] = 0x42u;
        for (MESInstance &inst : mes.pipe) {
            inst.inited = inst.enabled = true;
            inst.wb_cpu = wb.data();
            inst.wb_bus = 0x100000ull;
            inst.ring_cpu = ring.data();
            inst.ring_size_dwords = static_cast<uint32_t>(ring.size());
            inst.uc_start_addr = 0x100000ull;
        }
        mes.sched_ucode_loaded = mes.kiq_ucode_loaded = true;
        mes.sched_version = mes.kiq_version = amdgpu::kMES_VERSION_MASK;
    }

    void consume() {
        uint64_t rptr = 0u;
        auto *wptrSlot = reinterpret_cast<uint64_t *>(wb.data() + 0x40u);
        while (!stop.load()) {
            const uint64_t wptr = __atomic_load_n(wptrSlot, __ATOMIC_ACQUIRE);
            if (rptr >= wptr || blocked.load()) { std::this_thread::yield(); continue; }
            amdgpu::MES_QuerySchedStatus pkt {};
            for (uint32_t i = 0; i < amdgpu::kMES_API_FRAME_DWORDS; ++i) {
                const uint32_t v = __atomic_load_n(&ring[(rptr + i) & (ring.size() - 1u)], __ATOMIC_RELAXED);
                memcpy(reinterpret_cast<uint8_t *>(&pkt) + i * 4u, &v, sizeof(v));
            }
            rptr += amdgpu::kMES_API_FRAME_DWORDS;
            const uint64_t off = pkt.api_status.fence_addr - 0x100000ull;
            if (off != 0xC0u && off != 0xD0u) { ++malformed; continue; }
            __atomic_store_n(reinterpret_cast<uint64_t *>(wb.data() + off), pkt.api_status.fence_value,
                             __ATOMIC_RELEASE);
        }
    }

    kern_return_t submit(uint64_t timeoutUs, bool callerHolds = false,
                         const amdgpu::MesStuckQueue *stuck = nullptr) {
        const uint32_t frame[amdgpu::kMES_API_FRAME_DWORDS] {};
        return amdgpu::mes_submit_pkt(dev, mes, amdgpu::MESPipe::Sched, frame,
                                      offsetof(amdgpu::MES_QuerySchedStatus, api_status) / 4u,
                                      timeoutUs, callerHolds, /*teardownOwnsGfxOff=*/false, stuck);
    }
};

static FakeMesPipe *gBlockedPipe = nullptr;
static uint32_t gHqdResets = 0u;
static uint32_t gHqdDoorbell = 0u;

namespace amdgpu {
kern_return_t mes_reset_user_hqd(const DeviceContext &, uint32_t, uint32_t doorbell) {
    ++gHqdResets;
    gHqdDoorbell = doorbell;
    if (gBlockedPipe) gBlockedPipe->blocked = false;
    return kIOReturnSuccess;
}
} // namespace amdgpu

// Removing a queue whose job never ends: the queue is reset from outside and the remove completes.
static unsigned verify_stuck_queue_is_reset() {
    static FakeMesPipe pipe;
    gBlockedPipe = &pipe;
    std::thread firmware([] { pipe.consume(); });
    const amdgpu::MesStuckQueue stuck { amdgpu::kMESQueueType_COMPUTE, 0x456u };
    unsigned fail = 0;
    if (pipe.submit(1000000u, false, &stuck) != kIOReturnSuccess || gHqdResets != 0u) ++fail;
    pipe.blocked = true;
    if (pipe.submit(1000000u, false, &stuck) != kIOReturnSuccess || gHqdResets != 1u || gHqdDoorbell != 0x456u) ++fail;
    pipe.stop = true;
    firmware.join();
    if (fail) printf("FAIL: a remove that waits for a hung queue\n");
    return fail;
}

static unsigned verify_concurrent_submissions() {
    unsigned fail = 0;
    static FakeMesPipe pipe;
    std::atomic<unsigned> ok {0u};
    std::thread firmware([] { pipe.consume(); });
    auto caller = [&ok] {
        for (unsigned i = 0; i < 200u; ++i) {
            if (pipe.submit(200000u) == kIOReturnSuccess) ++ok;
        }
    };
    std::thread a(caller), b(caller);
    a.join();
    b.join();
    pipe.stop = true;
    firmware.join();
    if (ok != 400u || pipe.malformed != 0u || pipe.mes.pipe[0].sw_wptr != 400u * 2u * amdgpu::kMES_API_FRAME_DWORDS) {
        ++fail;
        std::printf("FAIL: two callers on one MES pipe: %u/400 succeeded, %u malformed packets, wptr=%llu\n",
                    ok.load(), pipe.malformed, (unsigned long long)pipe.mes.pipe[0].sw_wptr);
    }
    return fail;
}

static unsigned verify_submit_timeout() {
    using namespace amdgpu;
    unsigned fail = 0;
    static FakeMesPipe pipe;  // nothing consumes the ring
    static PSPContext psp {};
    static GMCContext gmc {};
    auto expect = [&](const char *what, bool cond) {
        if (!cond) { ++fail; std::printf("FAIL: %s\n", what); }
    };

    gNestedGfxOff = 0u;
    expect("an unanswered MES packet times out", pipe.submit(100000u) == kIOReturnTimeout);
    expect("the timeout is latched", mes_timeout_seen());
    expect("the timeout dump takes no GFXOFF reference under the pipe lock", gNestedGfxOff == 0u);

    // A failed re-init says nothing good about the firmware: recovery must keep escalating.
    gInitQueryStatus = kIOReturnTimeout;
    expect("failed init reports its error", mes_init_full(pipe.dev, psp, gmc, pipe.mes) == kIOReturnTimeout);
    expect("failed init keeps the timeout latched", mes_timeout_seen());

    // KIQ SET_HW_RESOURCES_1 is allowed to fail; a new timeout there still counts.
    gInitQueryStatus = kIOReturnSuccess;
    gInitTimeoutTolerated = true;
    expect("init tolerates the KIQ timeout", mes_init_full(pipe.dev, psp, gmc, pipe.mes) == kIOReturnSuccess);
    expect("a timeout during init stays latched", mes_timeout_seen());

    gInitTimeoutTolerated = false;
    expect("clean init succeeds", mes_init_full(pipe.dev, psp, gmc, pipe.mes) == kIOReturnSuccess);
    expect("restarted firmware clears the old timeout", !mes_timeout_seen());

    expect("a later timeout latches again", pipe.submit(100000u) == kIOReturnTimeout && mes_timeout_seen());
    return fail;
}

int main() {
    const auto resources = amdgpu::queue_resources();
    unsigned failures = verify_wire_layouts() + verify_mes_init_order() +
                        verify_kcq_add_queue_mqd_mc() + verify_mes_enable_startup_hardening() +
                        verify_cp_doorbell_ranges_disjoint_page0() +
                        verify_concurrent_submissions() + verify_stuck_queue_is_reset() +
                        verify_submit_timeout();
    // GC 12.0.0 and 12.0.1: two MEC pipes, four queues per pipe.
    // Reserve queue 0 per pipe (pipe 0 queue 0 hosts KCQ), matching Linux amdgpu_mes_get_hqd_mask(2, 4, 1).
    for (unsigned pipe = 0; pipe < 8; ++pipe) {
        const unsigned expected = pipe < 2 ? 0xeu : 0u;
        if (resources.compute_hqd_mask[pipe] != expected) {
            ++failures;
            std::printf("FAIL pipe%u mask=%#x expected=%#x\n", pipe,
                        resources.compute_hqd_mask[pipe], expected);
        }
    }
    if (resources.gfx_hqd_mask[0] != 0xfe || resources.gfx_hqd_mask[1] != 0 ||
        resources.vmid_mask_gfxhub != 0xfe || resources.vmid_mask_mmhub != 0xfe)
        ++failures;

    // Symmetric disjoint VMID split: GFXHUB app pool (9..15), WS (8), MES (1..7), Kernel (0),
    // and MMHUB VCN pool (8..14) disjoint from MES (1..7) and dedicated DCN HUBP VMID (15).
    const uint32_t gfxPoolMask = rdna4vmid::usable_mask(rdna4vmid::kGfxhubReserved);
    const uint32_t mmPoolMask  = rdna4vmid::usable_mask(rdna4vmid::kMmhubReserved);
    const uint32_t wsBit       = 1u << rdna4native::kNativeVmid;
    if (gfxPoolMask != 0xFE00u ||
        mmPoolMask != 0x7F00u ||
        (gfxPoolMask & resources.vmid_mask_gfxhub) != 0u ||
        (gfxPoolMask & wsBit) != 0u ||
        (resources.vmid_mask_gfxhub & wsBit) != 0u ||
        (mmPoolMask & resources.vmid_mask_mmhub) != 0u ||
        (mmPoolMask & rdna4vmid::kDcnMmhubVmidMask) != 0u) {
        ++failures;
        std::printf("FAIL: VMID split overlap (gfxPool=%#x mesGfx=%#x ws=%#x mmPool=%#x mesMm=%#x dcnMm=%#x)\n",
                    gfxPoolMask, resources.vmid_mask_gfxhub, wsBit, mmPoolMask,
                    resources.vmid_mask_mmhub, rdna4vmid::kDcnMmhubVmidMask);
    }

    std::printf("MES resources & wire layouts: %u failed; production mask, no hardware access\n", failures);
    return failures ? 1 : 0;
}
