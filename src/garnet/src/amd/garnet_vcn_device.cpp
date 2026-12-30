#include "garnet_vcn_device.h"
#include "garnet_trace_ring.hpp"
#include "garnet_trace_ring_pure.h"
#include "garnet_telemetry_pure.h"
#include "amdgpu_init.h"
#include "amdgpu_log.h"
#include "garnet_native_boot_pure.h"
#include "garnet_vcn_pstate_guard_pure.h"
#include "garnet_vcn_ring.h"
#include "../dcn/dcn41_hazard_pure.h"
#include "../vcn/garnet_jpeg_v5.h"
#include "../vcn/garnet_jpeg_v5_pure.h"
#include "nbif_v6_3_1.h"
#include "native_s1c.h"
#include "../webkit_mmap_hook.hpp"
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>

namespace amdgpu::vcn5 {
namespace {

enum Register : uint32_t {
    DldoConfig = 0, DldoStatus = 1,
    PowerStatus = 0x0002, DpgPause = 0x0014,
    DoorbellControl = 0x0072, RingEnable = 0x0085, RingRead = 0x00ac, RingWrite = 0x00ad,
    MasterInterrupt = 0x0121, RingBaseLo = 0x012a, RingBaseHi = 0x012b, RingSize = 0x012c,
    RingArb = 0x0146, Status = 0x0183, SoftReset = 0x0187, VcpuControl = 0x01d6,
    LmiControl2 = 0x032e, LmiControl = 0x0330, LmiStatus = 0x0331,
};
constexpr uint32_t kTilesOff = 1, kDpgMode = 4, kPowerGate = 1u << 8;
constexpr uint32_t kPauseRequest = 1u << 2, kPauseAck = 1u << 3;
constexpr uint32_t kRing1Enable = 1u << 2, kDoorbellEnable = 1u << 30;
constexpr uint32_t kVcpuReady = 2, kVcpuBusy = 4, kVcpuDisable = 8, kVcpuInterrupt = 2;
constexpr uint32_t kVcpuClockEnable = 1u << 9, kVcpuReset = 1u << 28;
constexpr uint32_t kLmiStallUmc = 1u << 8, kLmiReset = 0x2004;
constexpr uint32_t kLmiCoherency = 0x203100, kLmiClean = 0xf, kUmcClean = 0x240;
constexpr uint32_t kWaitMs = 100, kIdleMs = 1000;
constexpr uint64_t kJobTimeoutNs = RDNA4N_WAIT_CAP_NS;
IOLock *gVideoLock;
volatile uint32_t gPrefixMode = GARNET_VCN_PREFIX_ZERO_CLEAN;
volatile uint32_t gWorkloadSwitch = 0u;
volatile uint32_t gVtEnabled = 1u;
volatile uint32_t gVtBootLatched = 0u;
volatile uint32_t gJpegEnabled = 1u;
volatile uint32_t gJpegBootLatched = 0u;
uint64_t gVtDenySlots[GARNET_VT_DENY_MAX] {};
volatile uint64_t gVtDenyHits = 0ull;
constexpr uint64_t kProbeIbVa = 0x200000;
constexpr uint64_t kProbeScratchVa = kProbeIbVa + 4096;
constexpr uint32_t kFirmwareTypes[] = {PSPGfxFwType::VCN, PSPGfxFwType::VCN1};
constexpr uint32_t kSramTypes[] = {PSPGfxFwType::VCN0_RAM, PSPGfxFwType::VCN1_RAM};

void ensure_vt_boot_latched() {
    if (__atomic_load_n(&gVtBootLatched, __ATOMIC_ACQUIRE) != 0u) return;
    uint32_t argVal = 1u;
    const bool present = PE_parse_boot_argn("garnet-vt", &argVal, sizeof(argVal));
    const uint32_t defVal = garnet_vt_boot_default(present ? 1 : 0, argVal);
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gVtBootLatched, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gVtEnabled, defVal, __ATOMIC_RELEASE);
        if (!defVal) AMDGPU_LOG("vcn", "garnet-vt=0 boot-arg: VideoToolbox routing disabled at boot");
    }
}

void ensure_jpeg_boot_latched() {
    if (__atomic_load_n(&gJpegBootLatched, __ATOMIC_ACQUIRE) != 0u) return;
    uint32_t argVal = 1u;
    const bool present = PE_parse_boot_argn("garnet-jpeg", &argVal, sizeof(argVal));
    const uint32_t defVal = garnet_jpeg_boot_default(present ? 1 : 0, argVal);
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gJpegBootLatched, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gJpegEnabled, defVal, __ATOMIC_RELEASE);
        if (!defVal) AMDGPU_LOG("vcn", "garnet-jpeg=0 boot-arg: hardware JPEG 5.0 disabled at boot");
    }
}

void sync_workload_mask(BringupContext &ctx);
void sync_vcn_perf_hints(BringupContext &ctx, bool forceRestore = false);
void detach_idle_vmids_for_powerdown(BringupContext &ctx);

uint32_t read(const DeviceContext &dev, const Device::Instance &instance, Register reg) {
    return RREG32(dev, instance.base + reg);
}

void write(const DeviceContext &dev, const Device::Instance &instance, uint32_t reg, uint32_t value) {
    WREG32(dev, instance.base + reg, value);
}

bool update(const DeviceContext &dev, const Device::Instance &instance, Register reg,
            uint32_t mask, uint32_t value) {
    const uint32_t before = read(dev, instance, reg);
    if (before == UINT32_MAX) return false;
    write(dev, instance, reg, (before & ~mask) | value);
    return true;
}

bool wait(const DeviceContext &dev, const Device::Instance &instance, Register reg,
          uint32_t mask, uint32_t value) {
    for (uint32_t elapsed = 0; elapsed <= kWaitMs; ++elapsed) {
        const uint32_t sample = read(dev, instance, reg);
        if (sample == UINT32_MAX) return false;
        if ((sample & mask) == value) return true;
        if (elapsed != kWaitMs) IOSleep(1);
    }
    return false;
}

uint64_t vram_offset(const BringupContext &ctx, uint64_t mc) {
    return mc - ctx.gmc.vram_start;
}

void write_queue_mode(const BringupContext &ctx, const Device::Instance &instance, uint8_t mode) {
    const uint64_t offset = vram_offset(ctx, instance.memory.shared) + offsetof(FwShared, queueMode);
    ctx.dev->bar0[offset] = mode;
    storeFence();
    amdgpu_hdp_flush(*ctx.dev);
}

bool static_pg(const DeviceContext &dev, const Device::Instance &instance, bool on) {
    if (!on && !update(dev, instance, PowerStatus, kTilesOff, kTilesOff)) return false;
    for (uint32_t step = 0; step < kStaticPgSteps; ++step) {
        const auto tile = static_pg_step(on, step);
        write(dev, instance, DldoConfig, tile.config);
        if (!wait(dev, instance, DldoStatus, tile.mask, tile.status)) return false;
    }
    return !on || update(dev, instance, PowerStatus, 0x103, 2 | kPowerGate);
}

kern_return_t send_vcn_power_msg(const DeviceContext &dev, uint32_t msg, uint32_t index, const char *label) {
    SmuSeq smuSeq;
    const bool dmuReady = smuSeq.held && dev.rmmio != nullptr &&
                          dev.ip.isResolved(IPBlock::DMU, 1) &&
                          dev.ip.isResolved(IPBlock::DMU, 2);
    struct GuardCtx {
        const DeviceContext *dev;
        uint32_t seg1Base;
        uint32_t seg2Base;
    } guardCtx {
        &dev,
        dmuReady ? dev.ip.getBase(IPBlock::DMU, 1) : 0u,
        dmuReady ? dev.ip.getBase(IPBlock::DMU, 2) : 0u,
    };
    PstateGuardHw guardHw {};
    if (dmuReady) {
        guardHw.ctx = &guardCtx;
        guardHw.readSeg1 = [](void *c, uint32_t off) -> uint32_t {
            const auto *g = static_cast<const GuardCtx *>(c);
            return RREG32(*g->dev, g->seg1Base + off);
        };
        guardHw.readSeg2 = [](void *c, uint32_t off) -> uint32_t {
            const auto *g = static_cast<const GuardCtx *>(c);
            return RREG32(*g->dev, g->seg2Base + off);
        };
        guardHw.writeSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
            const auto *g = static_cast<const GuardCtx *>(c);
            const uint32_t absReg = g->seg2Base + off;
            if (absReg == rdna4dcn_hazard::kAbsOdmMemPwrCtrl2 ||
                static_cast<uint64_t>(absReg) * 4ull + 4ull > g->dev->rmmioSize) {
                return false;
            }
            WREG32(*g->dev, absReg, val);
            return true;
        };
        if (dev.smuOnline && !dev.graphicsPowerQuarantined()) {
            guardHw.isUclkUnpinned = [](void *c) -> bool {
                const auto *g = static_cast<const GuardCtx *>(c);
                return smu_uclk_is_unpinned(*g->dev);
            };
            guardHw.pinUclkTop = [](void *c) -> bool {
                const auto *g = static_cast<const GuardCtx *>(c);
                return smu_pin_uclk_top(*g->dev) == kIOReturnSuccess;
            };
            guardHw.unpinUclk = [](void *c) -> bool {
                const auto *g = static_cast<const GuardCtx *>(c);
                return smu_set_uclk_hard_min(*g->dev, 0u) == kIOReturnSuccess;
            };
        }
    }
    ScopedPowerUpPstateGuard pstateGuard(guardHw);
    const kern_return_t result = smu_send_msg_with_param(dev, msg, index << 16, nullptr);
    pstateGuard.restore();
    if (pstateGuard.engaged()) {
        AMDGPU_LOG("vcn", "short-vblank guard on OTG%u (%u us < %u us): uclkPin=%u uclkUnpin=%u dramState=%#x->%#x %s=%#x",
                   pstateGuard.probe().triggerPipe,
                   pstateGuard.probe().minVblankUs,
                   pstateGuard.probe().watermarkUs,
                   pstateGuard.uclkPinned() ? 1u : 0u,
                   pstateGuard.uclkUnpinned() ? 1u : 0u,
                   pstateGuard.savedReg(),
                   pstateGuard.guardedReg(),
                   label,
                   result);
    }
    return result;
}

kern_return_t stop_instance(BringupContext &ctx, uint32_t index, bool recovering = false) {
    auto &instance = ctx.vcn.instances[index];
    constexpr uint32_t ringMask = kRingBytes / sizeof(uint32_t) - 1;
    instance.idle.cancel();
    if (!instance.powerUnconfirmed) return kIOReturnSuccess;
    const bool otherActive = ctx.vcn.instances[index ^ 1u].powerUnconfirmed;
    const auto restoreOnErr = [&](kern_return_t err) -> kern_return_t {
        if (!otherActive) sync_vcn_perf_hints(ctx, /*forceRestore=*/true);
        return err;
    };
    if (!recovering && instance.ringEnabled && instance.retired != instance.emitted) return kIOReturnTimeout;
    auto &dev = *ctx.dev;
    if (instance.ringEnabled) write_queue_mode(ctx, instance, kQueueHoldOff);
    kern_return_t result = kIOReturnSuccess;
    {
        // Hold DF C-state disallowed across VCN DPG/static PG teardown and PowerDownVcn
        // before handing release off to sync_vcn_perf_hints(false) below.
        ScopedDfCstateGuard stopDfGuard(&dev);
        if (instance.dpgEnabled) {
            if (!update(dev, instance, DpgPause, kPauseRequest | kPauseAck, 0) ||
                !wait(dev, instance, PowerStatus, kTilesOff, kTilesOff)) return restoreOnErr(kIOReturnTimeout);
            // A hung ring never drains; Linux stop_dpg_mode ignores this wait too.
            if (!recovering && instance.ringEnabled && !wait(dev, instance, RingRead, ringMask, instance.writePointer))
                return restoreOnErr(kIOReturnTimeout);
            if (!update(dev, instance, PowerStatus, kDpgMode, 0) ||
                read(dev, instance, Status) == UINT32_MAX) return restoreOnErr(kIOReturnIOError);
            instance.dpgEnabled = false;
        }
        if (instance.staticPowered) {
            if (!recovering && instance.ringEnabled && (!wait(dev, instance, RingRead, ringMask, instance.writePointer) ||
                !wait(dev, instance, Status, 7, kVcpuReady))) return restoreOnErr(kIOReturnTimeout);
            if (!wait(dev, instance, LmiStatus, kLmiClean, kLmiClean) ||
                !update(dev, instance, LmiControl2, kLmiStallUmc, kLmiStallUmc) ||
                !wait(dev, instance, LmiStatus, kUmcClean, kUmcClean)) return restoreOnErr(kIOReturnTimeout);
            if (!update(dev, instance, RingEnable, kRing1Enable, 0) ||
                !update(dev, instance, RingArb, kVcpuDisable, kVcpuDisable) ||
                !update(dev, instance, VcpuControl, kVcpuReset | kVcpuClockEnable, kVcpuReset) ||
                !update(dev, instance, SoftReset, kLmiReset, kLmiReset)) return restoreOnErr(kIOReturnIOError);
            write(dev, instance, Status, 0);
            if (!static_pg(dev, instance, false)) return restoreOnErr(kIOReturnTimeout);
            instance.staticPowered = false;
        }
        result = send_vcn_power_msg(dev, PPSMC::PowerDownVcn, index, "PowerDownVcn");
    }
    if (result != kIOReturnSuccess) return restoreOnErr(result);
    instance.powerUnconfirmed = false;
    instance.ringEnabled = false;
    __atomic_fetch_and(&ctx.vcn.activePowerMask, ~(1u << index), __ATOMIC_RELEASE);
    if (!recovering) detach_idle_vmids_for_powerdown(ctx);
    sync_workload_mask(ctx);
    sync_vcn_perf_hints(ctx, false);
    return kIOReturnSuccess;
}

void poll_user(BringupContext &ctx, uint64_t now);

void arm_next_timer(Device &video) {
    if (video.suspended || !video.timer) return;
    if (video.userJobs.active_count > 0u) {
        (void)video.timer->setTimeoutMS(2);
        return;
    }
    uint64_t deadline = 0;
    for (const auto &instance : video.instances) {
        const uint64_t due = instance.idle.deadline();
        if (due && (!deadline || due < deadline)) deadline = due;
    }
    for (const auto &j : video.jpeg) {
        const uint64_t idle = j.pg.idle_deadline, job = j.jobDeadline;
        if (idle && (!deadline || idle < deadline)) deadline = idle;
        if (job && (!deadline || job < deadline)) deadline = job;
    }
    if (deadline) (void)video.timer->wakeAtTime(deadline);
}

kern_return_t stop_jpeg_instance(BringupContext &ctx, uint32_t index, bool recovering = false);
void poll_jpeg(BringupContext &ctx, uint32_t index);
void reset_jpeg_if_hung(BringupContext &ctx, uint32_t index, uint64_t now);

void idle_timer(OSObject *, IOTimerEventSource *sender) {
    auto &ctx = *static_cast<BringupContext *>(sender->getRefcon());
    IOLockLock(ctx.vcn.lock);
    if (ctx.vcn.suspended) {
        IOLockUnlock(ctx.vcn.lock);
        return;
    }
    uint64_t now = 0;
    clock_get_uptime(&now);
    poll_user(ctx, now);
    for (uint32_t index = 0; index < 2; ++index) {
        const auto &instance = ctx.vcn.instances[index];
        if (!instance.idle.ready(now, instance.retired, instance.emitted)) continue;
        const auto result = stop_instance(ctx, index);
        AMDGPU_LOG("vcn", "instance %u idle power-down: %#x", index, result);
        if (result != kIOReturnSuccess) __atomic_store_n(&ctx.vcn.probeStatus, 0, __ATOMIC_RELEASE);
    }
    for (uint32_t index = 0; index < GARNET_JPEG5_MAX_INSTANCES; ++index) {
        auto &j = ctx.vcn.jpeg[index];
        poll_jpeg(ctx, index);
        reset_jpeg_if_hung(ctx, index, now);
        if (!garnet_jpeg_pg_idle_ready(&j.pg, now, j.retired, j.emitted)) continue;
        const auto result = stop_jpeg_instance(ctx, index);
        AMDGPU_LOG("vcn", "jpeg%u idle power-down: %#x", index, result);
        if (result != kIOReturnSuccess) {
            __atomic_fetch_and(&ctx.vcn.jpegProbeMask, ~(1u << index), __ATOMIC_ACQ_REL);
        }
    }
    arm_next_timer(ctx.vcn);
    IOLockUnlock(ctx.vcn.lock);
}

kern_return_t prepare_instance(BringupContext &ctx, uint32_t index, bool dpg) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    instance.base = dev.vcnDiscovery.instances[index].ip.bases[1];
    const uint64_t doorbellBytes = uint64_t{nbif_vcn_doorbell(index)} * 4 + 4;
    if (!dev.rmmio || !instance.base || (uint64_t{instance.base} + LmiStatus + 1) * 4 > dev.rmmioSize ||
        !dev.bar2 || doorbellBytes > dev.bar2Size || !ctx.gfx.gb_addr_config_raw) return kIOReturnUnsupported;
    if (!n1c_vram_alloc_excl(ctx, kVramBytes, kFwSharedBytes, &instance.backing)) return kIOReturnNoMemory;
    if (!make_vram_layout(instance.backing.gpu_va, instance.backing.size, instance.memory) ||
        !bar0_range_ok(dev, vram_offset(ctx, instance.backing.gpu_va), instance.backing.size)) {
        n1c_vram_free_excl(ctx, instance.backing);
        instance.backing = {};
        return kIOReturnNoSpace;
    }

    const auto header = make_fw_shared();
    bar0_memset_vram(dev, vram_offset(ctx, instance.backing.gpu_va), 0, kVramBytes);
    bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.shared), &header, sizeof(header));
    if (dpg) {
        uint32_t image[kDpgSramBytes / sizeof(uint32_t)] {};
        const size_t dwords = build_dpg_image(instance.base, instance.backing.gpu_va, instance.memory.shared,
                                              ctx.gfx.gb_addr_config_raw, image);
        if (!dwords) {
            n1c_vram_free_excl(ctx, instance.backing);
            instance.backing = {};
            return kIOReturnUnsupported;
        }
        instance.sramBytes = static_cast<uint32_t>(dwords * sizeof(uint32_t));
        bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.sram), image, sizeof(image));
    }
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

kern_return_t load_firmware(BringupContext &ctx, uint32_t index) {
    uint64_t address = 0;
    uint32_t bytes = 0;
    const uint32_t type = kFirmwareTypes[index];
    const auto staged = fw_loader_make(ctx.fw).get_payload(type, address, bytes);
    if (staged != kIOReturnSuccess) return staged;
    const auto loaded = psp_load_ip_fw(*ctx.dev, ctx.psp, address, bytes, type);
    if (loaded != kIOReturnSuccess) return loaded;
    const uint64_t tmr = ctx.psp.tmr_fw_addr_by_type[type];
    const uint64_t windowBytes = (uint64_t{bytes} + 8 + 4095) & ~4095ull;
    if (!tmr || tmr < ctx.gmc.vram_start || vram_offset(ctx, tmr) >= ctx.dev->vramSizeBytes ||
        windowBytes > UINT32_MAX || windowBytes > ctx.dev->vramSizeBytes - vram_offset(ctx, tmr))
        return kIOReturnIOError;
    ctx.vcn.instances[index].firmwareWindowBytes = static_cast<uint32_t>(windowBytes);
    return kIOReturnSuccess;
}

kern_return_t start_instance(BringupContext &ctx, uint32_t index, bool dpg) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    const bool otherActive = ctx.vcn.instances[index ^ 1u].powerUnconfirmed;
    auto result = nbif_v6_3_1_vcn_doorbell_range(dev, index, true);
    if (result != kIOReturnSuccess) return result;
    instance.routed = true;
    instance.powerUnconfirmed = true;
    __atomic_fetch_or(&ctx.vcn.activePowerMask, 1u << index, __ATOMIC_RELEASE);
    // Hold DF C-state disallowed across PowerUpVcn and hand off cleanly to Client::Vcn in
    // sync_vcn_perf_hints(false) without a 0 -> 1 -> 0 bounce.
    {
        ScopedDfCstateGuard startDfGuard(&dev);
        result = send_vcn_power_msg(dev, PPSMC::PowerUpVcn, index, "PowerUpVcn");
        if (result != kIOReturnSuccess) {
            if (!otherActive) sync_vcn_perf_hints(ctx, /*forceRestore=*/true);
            return result;
        }
        sync_vcn_perf_hints(ctx, false);
    }
    const auto failStart = [&](kern_return_t err) -> kern_return_t {
        if (!otherActive) sync_vcn_perf_hints(ctx, /*forceRestore=*/true);
        return err;
    };
    if (dpg) {
        if (!update(dev, instance, PowerStatus, kTilesOff | kDpgMode | kPowerGate,
                    kTilesOff | kDpgMode | kPowerGate)) return failStart(kIOReturnIOError);
        instance.dpgEnabled = true;
        result = psp_load_ip_fw(dev, ctx.psp, instance.memory.sram, instance.sramBytes, kSramTypes[index]);
        if (result != kIOReturnSuccess) return failStart(result);
    } else {
        instance.staticPowered = true;
        if (!static_pg(dev, instance, true)) return failStart(kIOReturnTimeout);
        if (!update(dev, instance, Status, kVcpuBusy, kVcpuBusy) ||
            !update(dev, instance, VcpuControl, kVcpuClockEnable, kVcpuClockEnable) ||
            !update(dev, instance, MasterInterrupt, kVcpuInterrupt, 0) ||
            !update(dev, instance, LmiControl2, kLmiStallUmc, 0) ||
            !update(dev, instance, SoftReset, kLmiReset, 0) ||
            !update(dev, instance, LmiControl, kLmiCoherency, kLmiCoherency)) return failStart(kIOReturnIOError);
        const auto windows = memory_windows(instance.backing.gpu_va, instance.memory.shared,
                                            ctx.gfx.gb_addr_config_raw, ctx.psp.tmr_fw_addr_by_type[kFirmwareTypes[index]],
                                            instance.firmwareWindowBytes);
        for (const auto &window : windows.writes) write(dev, instance, window.reg, window.value);
        if (!update(dev, instance, RingArb, kVcpuDisable, 0) ||
            !update(dev, instance, VcpuControl, kVcpuReset, 0)) return failStart(kIOReturnIOError);
        if (!wait(dev, instance, Status, kVcpuReady, kVcpuReady)) return failStart(kIOReturnTimeout);
        if (!update(dev, instance, MasterInterrupt, kVcpuInterrupt, kVcpuInterrupt) ||
            !update(dev, instance, Status, kVcpuBusy, 0)) return failStart(kIOReturnIOError);
    }

    const uint64_t ring = instance.memory.ring;
    write(dev, instance, RingBaseLo, static_cast<uint32_t>(ring));
    write(dev, instance, RingBaseHi, static_cast<uint32_t>(ring >> 32));
    write(dev, instance, RingSize, kRingBytes / 4);
    if (!update(dev, instance, RingEnable, kRing1Enable, 0)) return failStart(kIOReturnIOError);
    write_queue_mode(ctx, instance, kQueueReset | kQueueHoldOff);
    write(dev, instance, RingRead, 0);
    write(dev, instance, RingWrite, 0);
    if (read(dev, instance, RingRead) != 0 || read(dev, instance, RingWrite) != 0) return failStart(kIOReturnIOError);
    instance.writePointer = 0;
    instance.ringEnabled = true;
    if (!update(dev, instance, RingEnable, kRing1Enable, kRing1Enable)) return failStart(kIOReturnIOError);
    write_queue_mode(ctx, instance, 0);
    write(dev, instance, DoorbellControl, (nbif_vcn_doorbell(index) << 2) | kDoorbellEnable);
    if (read(dev, instance, Status) == UINT32_MAX) return failStart(kIOReturnIOError);
    sync_workload_mask(ctx);
    return kIOReturnSuccess;
}

bool vmid_reached(void *context, uint32_t domain, uint64_t seq) {
    const auto &video = static_cast<const BringupContext *>(context)->vcn;
    if (domain == rdna4vmid::kDomainJpeg) return video.jpeg[0].retired >= seq;
    return domain <= rdna4vmid::kDomainVcn1 && video.instances[domain].retired >= seq;
}

kern_return_t emit(BringupContext &ctx, uint32_t index, uint32_t vmid, const uint32_t (&packets)[kRingFetchDwords]) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    const auto ringDwords = kRingBytes / sizeof(uint32_t);
    uint32_t offset = 0;
    if (!reserve_fetch_block(read(dev, instance, RingRead), instance.writePointer, ringDwords, offset))
        return kIOReturnNotReady;
    bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.ring) + offset * sizeof(uint32_t),
                       packets, sizeof(packets));
    amdgpu_hdp_flush(dev);
    instance.writePointer = (instance.writePointer + kRingFetchDwords) & (ringDwords - 1);
    ++instance.emitted;
    if (vmid) ctx.vcn.vmids.noteSubmit(vmid, rdna4vmid::kDomainVcn0 + index, instance.emitted);
    WDOORBELL32(dev, uint64_t{nbif_vcn_doorbell(index)} * 4, instance.writePointer);
    return kIOReturnSuccess;
}

bool is_retired(BringupContext &ctx, Device::Instance &instance) {
    if (instance.retired == instance.emitted) return true;
    const auto fence = vram_offset(ctx, instance.memory.fence);
    instance.retired = retire_fence(instance.retired, instance.emitted, RBAR0_32(*ctx.dev, fence));
    return instance.retired == instance.emitted;
}

kern_return_t detach_vmid(BringupContext &ctx, uint32_t vmid);
kern_return_t detach_and_forget_vmid(BringupContext &ctx, uintptr_t owner, uint32_t vmid);
kern_return_t probe_fence(BringupContext &ctx, uint32_t index);

void poll_user(BringupContext &ctx, uint64_t now) {
    auto &video = ctx.vcn;
    if (video.userJobs.active_count == 0u) {
        __atomic_store_n(&video.userRetired, video.userJobs.user_retired, __ATOMIC_RELEASE);
        return;
    }

    bool anyProgress = false;
    uint64_t nowNs = 0ull;
    for (uint32_t instIdx = 0u; instIdx < GARNET_VCN_QUEUE_MAX_INSTANCES; ++instIdx) {
        if (video.userJobs.inst_inflight[instIdx] == 0u) continue;
        auto &instance = video.instances[instIdx];
        (void)is_retired(ctx, instance);
        const uint32_t retiredN = garnet_vcn_queue_retire_instance(
            &video.userJobs, instIdx, instance.retired,
            video.scratchBatch, GARNET_VCN_QUEUE_MAX_INFLIGHT);
        if (retiredN > 0u) {
            anyProgress = true;
            if (nowNs == 0ull) absolutetime_to_nanoseconds(now, &nowNs);
            for (uint32_t i = 0u; i < retiredN; ++i) {
                const auto &job = video.scratchBatch[i];
                if (job.flushed && job.owner && job.vmid) {
                    (void)video.vmids.flushComplete(job.owner, job.vmid, job.flushed_tlb_seq);
                }
                if (job.sess_id != 0u && job.submit_ns != 0ull) {
                    const uint64_t deltaNs = garnet_telem::vcn_elapsed_ns(job.submit_ns, nowNs);
                    if (deltaNs > 0ull) {
                        n1c_credit_session_gpu_time(job.sess_slot, job.sess_id, deltaNs);
                        trace_ring_emit(RDNA4N_TRACE_EV_VCN_RETIRE, instIdx, job.sess_id, job.owner_pid, job.user_seq, deltaNs, 0ull);
                    }
                }
            }
            if (video.userJobs.inst_inflight[instIdx] == 0u && !video.suspended && instance.ringEnabled) {
                uint64_t idleDeadline = 0;
                clock_interval_to_deadline(kIdleMs, kMillisecondScale, &idleDeadline);
                instance.idle.arm(idleDeadline);
            }
        }
    }

    for (uint32_t pass = 0u; pass < GARNET_VCN_QUEUE_MAX_INSTANCES; ++pass) {
        const uint32_t expSlot = garnet_vcn_queue_find_expired(&video.userJobs, now);
        if (expSlot == GARNET_VCN_SLOT_NONE) break;
        const GarnetVcnJobSlot offending = video.userJobs.slots[expSlot];
        const uint32_t instIdx = offending.instance_idx;
        auto &instance = video.instances[instIdx];
        if (nowNs == 0ull) absolutetime_to_nanoseconds(now, &nowNs);
        const uint64_t timeoutElapsedNs = (offending.submit_ns != 0ull && nowNs >= offending.submit_ns)
                                              ? (nowNs - offending.submit_ns)
                                              : kJobTimeoutNs;
        trace_ring_emit(RDNA4N_TRACE_EV_VCN_RETIRE, instIdx, offending.sess_id, offending.owner_pid,
                        offending.user_seq, timeoutElapsedNs, 0ull, trace_ring::kTraceFlagRetireTimeout);
        n1c_video_strike(offending.app_key);
        AMDGPU_LOG("vcn", "user timeout: idx %u seq %llu rptr %#x wptr %#x host %#x fence %#x expect %#x retired %llu emitted %llu",
                   instIdx, static_cast<unsigned long long>(offending.user_seq),
                   read(*ctx.dev, instance, RingRead), read(*ctx.dev, instance, RingWrite),
                   instance.writePointer, RBAR0_32(*ctx.dev, vram_offset(ctx, instance.memory.fence)),
                   static_cast<uint32_t>(instance.emitted), instance.retired, instance.emitted);
        const uint32_t instBit = 1u << instIdx;
        const uint32_t prevStatus = __atomic_fetch_and(&video.probeStatus, ~instBit, __ATOMIC_ACQ_REL);
        auto reset = stop_instance(ctx, instIdx, true);
        if (reset == kIOReturnSuccess) {
            instance.retired = instance.emitted;
            WBAR0_32(*ctx.dev, vram_offset(ctx, instance.memory.fence), static_cast<uint32_t>(instance.retired));
            amdgpu_hdp_flush(*ctx.dev);
            const uint32_t drainedN = garnet_vcn_queue_drain_instance_on_reset(
                &video.userJobs, instIdx, offending.owner,
                video.scratchBatch, GARNET_VCN_QUEUE_MAX_INFLIGHT);
            bool offendingDetached = false;
            for (uint32_t i = 0u; i < drainedN; ++i) {
                const auto &d = video.scratchBatch[i];
                if (d.fault_ptr) {
                    const uint64_t prev = __atomic_load_n(d.fault_ptr, __ATOMIC_ACQUIRE);
                    if (prev == 0ull || d.user_seq < prev) {
                        __atomic_store_n(d.fault_ptr, d.user_seq, __ATOMIC_RELEASE);
                    }
                }
                if (d.owner == offending.owner && d.vmid == offending.vmid && !offendingDetached) {
                    reset = detach_and_forget_vmid(ctx, d.owner, d.vmid);
                    offendingDetached = true;
                }
            }
            if (!offendingDetached && offending.owner && offending.vmid) {
                reset = detach_and_forget_vmid(ctx, offending.owner, offending.vmid);
            }
            if (reset == kIOReturnSuccess && !video.suspended && (prevStatus & instBit)) {
                reset = start_instance(ctx, instIdx, (prevStatus & kProbeDpg) != 0);
                if (reset == kIOReturnSuccess) reset = probe_fence(ctx, instIdx);
                if (reset == kIOReturnSuccess) {
                    __atomic_fetch_or(&video.probeStatus, instBit, __ATOMIC_RELEASE);
                    uint64_t idleDeadline = 0;
                    clock_interval_to_deadline(kIdleMs, kMillisecondScale, &idleDeadline);
                    instance.idle.arm(idleDeadline);
                }
            }
            anyProgress = true;
        } else {
            // Reset failed: still drain/fault every job on this dead instance and quarantine
            // its VMID so the 2 ms poll timer never spins forever re-entering stop_instance().
            instance.ringEnabled = false;
            instance.idle.cancel();
            const uint32_t drainedN = garnet_vcn_queue_drain_instance_on_reset(
                &video.userJobs, instIdx, offending.owner,
                video.scratchBatch, GARNET_VCN_QUEUE_MAX_INFLIGHT);
            for (uint32_t i = 0u; i < drainedN; ++i) {
                const auto &d = video.scratchBatch[i];
                if (d.fault_ptr) {
                    const uint64_t prev = __atomic_load_n(d.fault_ptr, __ATOMIC_ACQUIRE);
                    if (prev == 0ull || d.user_seq < prev) {
                        __atomic_store_n(d.fault_ptr, d.user_seq, __ATOMIC_RELEASE);
                    }
                }
                if (d.owner && d.vmid) {
                    (void)video.vmids.quarantine(d.owner, d.vmid);
                }
            }
            if (offending.owner && offending.vmid) {
                (void)video.vmids.quarantine(offending.owner, offending.vmid);
            }
            anyProgress = true;
        }
        AMDGPU_LOG("vcn", "instance %u timeout reset: %#x", instIdx, reset);
        n1c_irq_notify();
        if (reset != kIOReturnSuccess) break;
    }

    __atomic_store_n(&video.userRetired, video.userJobs.user_retired, __ATOMIC_RELEASE);
    if (video.userJobs.active_count == 0u && video.rebindAllAfterDrain) {
        detach_idle_vmids_for_powerdown(ctx);
    }
    if (anyProgress) {
        n1c_irq_notify();
    }
}

bool wait_fence(BringupContext &ctx, Device::Instance &instance, uint64_t deadlineNs) {
    const bool irqOn = n1c_irq_wait_enabled(&ctx);
    uint64_t start = 0;
    clock_get_uptime(&start);
    for (;;) {
        const uint64_t epoch = n1c_irq_epoch();
        if (is_retired(ctx, instance)) return true;
        if (ctx.dev && pcie_link_lost(*ctx.dev)) return false;
        uint64_t now = 0, elapsedNs = 0;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now - start, &elapsedNs);
        if (elapsedNs >= deadlineNs) return false;
        n1c_irq_relax(irqOn, elapsedNs, deadlineNs - elapsedNs, epoch);
    }
}

kern_return_t submit_probe(BringupContext &ctx, uint32_t index, const uint32_t (&packets)[kRingFetchDwords]) {
    auto &instance = ctx.vcn.instances[index];
    const auto result = emit(ctx, index, instance.probeVmid, packets);
    if (result != kIOReturnSuccess) return result;
    return wait_fence(ctx, instance, uint64_t{kWaitMs} * 1000000) ? kIOReturnSuccess : kIOReturnTimeout;
}

kern_return_t probe_fence(BringupContext &ctx, uint32_t index) {
    const auto &instance = ctx.vcn.instances[index];
    uint32_t probe[kRingFetchDwords];
    if (!build_fence_probe(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1), probe))
        return kIOReturnBadArgument;
    return submit_probe(ctx, index, probe);
}

kern_return_t probe_vm(BringupContext &ctx, const Device::Instance &instance, uint64_t &root) {
    using namespace rdna4native;
    const auto &dev = *ctx.dev;
    const uint64_t tableOffset = vram_offset(ctx, instance.memory.probePageTable);
    const uint64_t ibOffset = vram_offset(ctx, instance.memory.probeIb);
    root = ctx.gmc.vram_base_offset + tableOffset;
    const uint64_t data = ctx.gmc.vram_base_offset + ibOffset;
    constexpr uint64_t pageBytes = 4096;
    constexpr uint64_t pages = 1 + kProbeScratchBytes / pageBytes;
    if (!root || !data || (root & ~kPdeAddrMask) || (data & ~kPtePaMask) ||
        root > kPdeAddrMask - 3 * pageBytes || data > kPtePaMask - (pages - 1) * pageBytes ||
        !bar0_range_ok(dev, tableOffset, kProbePageTableBytes) ||
        !bar0_range_ok(dev, ibOffset, pages * pageBytes)) return kIOReturnNoSpace;

    static_assert(idx_ptb(kProbeIbVa) + pages <= 512);
    const uint32_t indices[] = {idx_pdb2(kProbeIbVa), idx_pdb1(kProbeIbVa), idx_pdb0(kProbeIbVa)};
    for (uint32_t level = 0; level < 3; ++level) {
        const uint64_t entry = pde_encode(root + (level + 1) * pageBytes);
        bar0_memcpy_to_vram(dev, tableOffset + level * pageBytes + indices[level] * sizeof(entry), &entry, sizeof(entry));
    }
    for (uint32_t page = 0; page < pages; ++page) {
        // Decode firmware writes back into the message page like encode does into its context.
        const uint64_t flags = page ? kPteValid | kPteRead | kPteWrite : kPteFlagsRwx & ~kPteWrite;
        const uint64_t entry = pte_encode(data + page * pageBytes, flags);
        const uint64_t offset = tableOffset + 3 * pageBytes + (idx_ptb(kProbeIbVa) + page) * sizeof(entry);
        bar0_memcpy_to_vram(dev, offset, &entry, sizeof(entry));
    }
    return kIOReturnSuccess;
}

kern_return_t detach_vmid(BringupContext &ctx, uint32_t vmid) {
    auto &dev = *ctx.dev;
    VcnVmRegs regs {};
    const auto mapped = mmhub_vmid_regs(ctx, vmid, regs);
    if (mapped != kIOReturnSuccess) return mapped;
    const uint32_t control = RREG32(dev, regs.contextControl);
    if (control == UINT32_MAX) return kIOReturnIOError;
    const uint32_t disabled = control & ~rdna4native::kCntlEnableMask;
    WREG32(dev, regs.contextControl, disabled);
    if (RREG32(dev, regs.contextControl) != disabled) return kIOReturnIOError;
    WREG32(dev, regs.baseLo, 0);
    WREG32(dev, regs.baseHi, 0);
    if (RREG32(dev, regs.baseLo) || RREG32(dev, regs.baseHi)) return kIOReturnIOError;
    return gmc_flush_gpu_tlb(dev, ctx.gmc, ctx.gmc.mmhub, vmid, 0);
}

kern_return_t detach_and_forget_vmid(BringupContext &ctx, uintptr_t owner, uint32_t vmid) {
    if (!vmid) return kIOReturnSuccess;
    const auto detached = detach_vmid(ctx, vmid);
    if (detached == kIOReturnSuccess) {
        if (owner) {
            uint32_t released = 0;
            (void)ctx.vcn.vmids.forget(owner, true, released);
        }
    } else if (owner) {
        (void)ctx.vcn.vmids.quarantine(owner, vmid);
    }
    return detached;
}

void detach_idle_vmids_for_powerdown(BringupContext &ctx) {
    auto &video = ctx.vcn;
    if (video.userJobs.active_count != 0u) {
        video.rebindAllAfterDrain = true;
        return;
    }
    auto &pool = video.vmids;
    bool anyQuarantined = false;
    for (uint32_t vmid = 8; vmid <= rdna4vmid::kLast; ++vmid) {
        if (pool.isQuarantined(vmid)) { anyQuarantined = true; continue; }
        const uintptr_t owner = pool.ownerOf(vmid);
        if (!owner) continue;
        if (!pool.idle(vmid)) {
            video.rebindAllAfterDrain = true;
            return;
        }
        if (detach_and_forget_vmid(ctx, owner, vmid) != kIOReturnSuccess) anyQuarantined = true;
    }
    if (!anyQuarantined) pool.unbindAll();
    video.rebindAllAfterDrain = false;
}

void sync_workload_mask(BringupContext &ctx) {
    if (!ctx.dev || !ctx.dev->smuOnline) return;
    auto &video = ctx.vcn;
    const bool switchOn = __atomic_load_n(&gWorkloadSwitch, __ATOMIC_ACQUIRE) != 0u;
    const bool anyPower = video.instances[0].powerUnconfirmed || video.instances[1].powerUnconfirmed;
    uint32_t wantMask = GARNET_SMU_WORKLOAD_DEFAULT;
    if (!garnet_vcn_workload_next(&video.workload, switchOn ? 1 : 0, anyPower ? 1 : 0,
                                  video.suspended ? 1 : 0, &wantMask))
        return;
    const auto r = smu_set_workload_mask(*ctx.dev, wantMask);
    garnet_vcn_workload_commit(&video.workload, wantMask, r == kIOReturnSuccess ? 1 : 0);
    if (r == kIOReturnSuccess) {
        ++video.workloadSetCount;
        AMDGPU_LOG("vcn", "SetWorkloadMask(%#x) ok (switch=%u active=%u)",
                   wantMask, switchOn ? 1u : 0u, anyPower ? 1u : 0u);
    } else {
        ++video.workloadErrCount;
        AMDGPU_LOG("vcn", "SetWorkloadMask(%#x) failed kr=%#x (fail-open)", wantMask, r);
    }
}

void sync_vcn_perf_hints(BringupContext &ctx, bool forceRestore) {
    if (!ctx.dev || !ctx.dev->smuOnline) return;
    auto &video = ctx.vcn;
    const bool anyPower = video.instances[0].powerUnconfirmed || video.instances[1].powerUnconfirmed;
    if (anyPower && !video.suspended && !forceRestore && video.perfHint.queried_dclk0_mhz == 0u) {
        uint32_t maxDclkMhz = 0u;
        if (smu_query_dpm_max_mhz(*ctx.dev, PPCLK::DCLK_0, &maxDclkMhz)) {
            video.perfHint.queried_dclk0_mhz = static_cast<uint16_t>(maxDclkMhz);
        } else {
            video.perfHint.queried_dclk0_mhz = static_cast<uint16_t>(GARNET_VCN_DCLK0_FALLBACK_MHZ);
        }
    }
    if (anyPower && !video.suspended && !forceRestore && video.perfHint.queried_vclk0_mhz == 0u) {
        uint32_t maxVclkMhz = 0u;
        if (smu_query_dpm_max_mhz(*ctx.dev, PPCLK::VCLK_0, &maxVclkMhz)) {
            video.perfHint.queried_vclk0_mhz = static_cast<uint16_t>(maxVclkMhz);
        } else {
            video.perfHint.queried_vclk0_mhz = static_cast<uint16_t>(GARNET_VCN_VCLK0_FALLBACK_MHZ);
        }
    }
    const auto act = garnet_vcn_perf_hint_plan(&video.perfHint, anyPower ? 1 : 0,
                                               video.suspended ? 1 : 0, forceRestore ? 1 : 0);
    if (!act.send_df_cstate && !act.send_dclk0_min && !act.send_vclk0_min) return;
    SmuSeq seq;
    if (!seq.held) {
        garnet_vcn_perf_hint_commit_v2(&video.perfHint, act, 0, 0, 0);
        return;
    }
    kern_return_t dfKr = kIOReturnSuccess;
    kern_return_t dclkKr = kIOReturnSuccess;
    kern_return_t vclkKr = kIOReturnSuccess;
    if (!act.df_cstate_allow) {
        if (act.send_df_cstate) dfKr = smu_df_cstate_set_client(ctx.dev, rdna4dfcstate::Client::Vcn, true);
        if (act.send_dclk0_min) dclkKr = smu_set_soft_freq_range(*ctx.dev, PPCLK::DCLK_0, act.dclk0_min_mhz, 0u);
        if (act.send_vclk0_min) vclkKr = smu_set_soft_freq_range(*ctx.dev, PPCLK::VCLK_0, act.vclk0_min_mhz, 0u);
    } else {
        if (act.send_vclk0_min) vclkKr = smu_set_soft_freq_range(*ctx.dev, PPCLK::VCLK_0, 0u, 0u);
        if (act.send_dclk0_min) dclkKr = smu_set_soft_freq_range(*ctx.dev, PPCLK::DCLK_0, 0u, 0u);
        if (act.send_df_cstate) dfKr = smu_df_cstate_set_client(ctx.dev, rdna4dfcstate::Client::Vcn, false);
    }
    garnet_vcn_perf_hint_commit_v2(&video.perfHint, act,
                                   dfKr == kIOReturnSuccess ? 1 : 0,
                                   dclkKr == kIOReturnSuccess ? 1 : 0,
                                   vclkKr == kIOReturnSuccess ? 1 : 0);
    AMDGPU_LOG("vcn", "perf hints: df_cstate_allow=%u (kr=%#x) dclk0_min=%u MHz (kr=%#x) vclk0_min=%u MHz (kr=%#x) active=%u force=%u",
               static_cast<unsigned>(act.df_cstate_allow), dfKr,
               static_cast<unsigned>(act.dclk0_min_mhz), dclkKr,
               static_cast<unsigned>(act.vclk0_min_mhz), vclkKr,
               anyPower ? 1u : 0u, forceRestore ? 1u : 0u);
}

bool detach_victim(void *context, uint32_t vmid) {
    return detach_vmid(*static_cast<BringupContext *>(context), vmid) == kIOReturnSuccess;
}

kern_return_t detach_all_vmids(BringupContext &ctx) {
    auto &pool = ctx.vcn.vmids;
    for (uint32_t vmid = 8; vmid <= rdna4vmid::kLast; ++vmid) {
        const uintptr_t owner = pool.ownerOf(vmid);
        if (!owner && !pool.isQuarantined(vmid)) continue;
        if (!pool.idle(vmid)) return kIOReturnBusy;
        const auto detached = detach_vmid(ctx, vmid);
        if (detached != kIOReturnSuccess) return detached;
        if (owner) {
            uint32_t released = 0;
            (void)pool.forget(owner, true, released);
        }
    }
    pool.unbindAll();
    return kIOReturnSuccess;
}

// detach_vmid clears ENABLE; a disabled context bypasses translation without faulting, so the host
// re-enables it before every submit instead of trusting the in-ring CNTL write.
uint32_t enable_vmid(const DeviceContext &dev, const VcnVmRegs &regs) {
    const uint32_t control = RREG32(dev, regs.contextControl);
    if (control == UINT32_MAX) return control;
    WREG32(dev, regs.contextControl, rdna4native::cntl_native(control));
    return RREG32(dev, regs.contextControl);
}

kern_return_t release_vmid(BringupContext &ctx, uintptr_t owner, uint32_t vmid) {
    if (!vmid) return kIOReturnSuccess;
    auto &pool = ctx.vcn.vmids;
    if (!pool.idle(vmid)) return kIOReturnBusy;
    const auto detached = detach_vmid(ctx, vmid);
    if (detached != kIOReturnSuccess) return detached;
    uint32_t released = 0;
    if (!pool.forget(owner, false, released)) return kIOReturnBusy;
    return kIOReturnSuccess;
}

kern_return_t release_probe_vmid(BringupContext &ctx, Device::Instance &instance) {
    const auto result = release_vmid(ctx, reinterpret_cast<uintptr_t>(&instance), instance.probeVmid);
    if (result == kIOReturnSuccess) instance.probeVmid = 0;
    return result;
}

kern_return_t run_session_probe(BringupContext &ctx, uint32_t index, bool encode) {
    auto &dev = *ctx.dev;
    auto &instance = ctx.vcn.instances[index];
    VcnVmRegs regs {};
    uint64_t root = 0;
    const auto prepared = probe_vm(ctx, instance, root);
    if (prepared != kIOReturnSuccess) return prepared;
    const auto owner = reinterpret_cast<uintptr_t>(&instance);
    rdna4vmid::Grant grant {};
    if (ctx.vcn.vmids.grab(owner, root, 1, grant) != rdna4vmid::Result::Ok) return kIOReturnNoResources;
    instance.probeVmid = grant.vmid;
    const auto mapped = mmhub_vmid_regs(ctx, grant.vmid, regs);
    if (mapped != kIOReturnSuccess) return mapped;
    const uint32_t initialControl = enable_vmid(dev, regs);
    if (initialControl == UINT32_MAX || !(initialControl & rdna4native::kCntlEnableMask)) return kIOReturnIOError;
    for (unsigned close = 0; close < 2; ++close) {
        uint32_t ib[kProbeIbDwords], message[kProbeMessageDwords];
        const size_t words = build_session_probe(encode, close != 0, kProbeScratchVa, ib, message);
        uint32_t prefix[40];
        const size_t prefixWords = build_vcn_vm_prefix(grant.vmid, root, initialControl, regs, prefix);
        if (!prefixWords) return kIOReturnUnsupported;
        uint32_t probe[kRingFetchDwords] {};
        for (size_t word = 0; word < prefixWords; ++word) probe[word] = prefix[word];
        RingPackets packets(probe + prefixWords, kRingFetchDwords - prefixWords);
        if (!validate_session_probe(encode, close != 0, kProbeScratchVa, kProbeScratchBytes, ib, words, message) ||
            !packets.indirectBuffer(grant.vmid, kProbeIbVa, static_cast<uint32_t>(words)) ||
            !packets.fence(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1)) ||
            !packets.end()) return kIOReturnBadArgument;

        if (!encode) {
            // Linux zeroes the whole 4 KiB message page; the encode probe left its session context here.
            bar0_memset_vram(dev, vram_offset(ctx, instance.memory.probeScratch), 0, 4096);
            bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.probeScratch), message, sizeof(message));
        }
        bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.probeIb), ib, sizeof(ib));
        const auto result = submit_probe(ctx, index, probe);
        if (result != kIOReturnSuccess) {
            gmc_log_vm_faults(dev, ctx.gmc);
            AMDGPU_LOG("vcn", "probe timeout: CNTL %#x base %#x:%#x rptr %#x wptr %#x status %#x",
                       RREG32(dev, regs.contextControl), RREG32(dev, regs.baseHi), RREG32(dev, regs.baseLo),
                       read(dev, instance, RingRead), instance.writePointer, read(dev, instance, Status));
            return result;
        }
    }
    return release_probe_vmid(ctx, instance);
}

kern_return_t prepare_jpeg_instance(BringupContext &ctx, uint32_t index) {
    auto &dev = *ctx.dev;
    auto &j = ctx.vcn.jpeg[index];
    j.base = dev.vcnDiscovery.instances[index].ip.bases[1];
    const uint64_t doorbellBytes = uint64_t{nbif_jpeg_doorbell(index)} * 4 + 4;
    if (!dev.rmmio || !j.base ||
        (uint64_t{j.base} + GARNET_JPEG5_MMIO_LAST + 1) * 4 > dev.rmmioSize ||
        !dev.bar2 || doorbellBytes > dev.bar2Size) {
        return kIOReturnUnsupported;
    }
    if (!n1c_vram_alloc_excl(ctx, GARNET_JPEG5_VRAM_BYTES, 4096u, &j.backing)) {
        return kIOReturnNoMemory;
    }
    if (!garnet_jpeg5_make_vram_layout(j.backing.gpu_va, j.backing.size, &j.memory) ||
        !bar0_range_ok(dev, vram_offset(ctx, j.backing.gpu_va), j.backing.size)) {
        n1c_vram_free_excl(ctx, j.backing);
        j.backing = {};
        return kIOReturnNoSpace;
    }
    bar0_memset_vram(dev, vram_offset(ctx, j.backing.gpu_va), 0, GARNET_JPEG5_VRAM_BYTES);
    garnet_jpeg_pg_init(&j.pg);
    amdgpu_hdp_flush(dev);
    return kIOReturnSuccess;
}

uint32_t jpeg_read(const DeviceContext &dev, const Device::JpegInstance &j, uint32_t reg) {
    return RREG32(dev, j.base + reg);
}

void jpeg_write(const DeviceContext &dev, const Device::JpegInstance &j, uint32_t reg, uint32_t value) {
    WREG32(dev, j.base + reg, value);
}

void jpeg_update(const DeviceContext &dev, const Device::JpegInstance &j, uint32_t reg, uint32_t mask, uint32_t value) {
    jpeg_write(dev, j, reg, (jpeg_read(dev, j, reg) & ~mask) | value);
}

// Switches the JPEG power island and waits until its status bit follows.
bool jpeg_power_island(const DeviceContext &dev, const Device::JpegInstance &j, bool on) {
    jpeg_write(dev, j, GARNET_JPEG5_MMIO_IPX_DLDO_CONFIG, on ? GARNET_JPEG5_DLDO_ONO1_ON : GARNET_JPEG5_DLDO_ONO1_OFF);
    const uint32_t want = on ? 0u : GARNET_JPEG5_DLDO_STATUS_ONO1;
    for (uint32_t elapsed = 0; elapsed <= kWaitMs; ++elapsed) {
        const uint32_t status = jpeg_read(dev, j, GARNET_JPEG5_MMIO_IPX_DLDO_STATUS);
        if (status == UINT32_MAX) return false;
        if ((status & GARNET_JPEG5_DLDO_STATUS_ONO1) == want) return true;
        if (elapsed != kWaitMs) IOSleep(1);
    }
    return false;
}

kern_return_t start_jpeg_instance(BringupContext &ctx, uint32_t index) {
    auto &dev = *ctx.dev;
    auto &j = ctx.vcn.jpeg[index];
    int needPowerUp = 0;
    if (!garnet_jpeg_pg_acquire(&j.pg, &needPowerUp)) return kIOReturnNotReady;

    if (!j.routed) {
        const kern_return_t routeKr = nbif_v6_3_1_vcn_doorbell_range(dev, index, true);
        if (routeKr != kIOReturnSuccess) {
            if (needPowerUp) garnet_jpeg_pg_commit_powerup(&j.pg, 0);
            return routeKr;
        }
        j.routed = true;
    }

    if (needPowerUp) {
        ScopedDfCstateGuard jpegDfGuard(&dev);
        const kern_return_t pwrKr = send_vcn_power_msg(dev, PPSMC::PowerUpJpeg, index, "PowerUpJpeg");
        garnet_jpeg_pg_commit_powerup(&j.pg, pwrKr == kIOReturnSuccess ? 1 : 0);
        if (pwrKr != kIOReturnSuccess) return pwrKr;
    }

    if (!j.ringEnabled) {
        if (!jpeg_power_island(dev, j, true)) {
            (void)stop_jpeg_instance(ctx, index, true);
            return kIOReturnTimeout;
        }
        jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_POWER_STATUS, GARNET_JPEG5_POWER_STATUS_ANTI_HANG, 0u);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JPEG_CGC_GATE, 0u);
        jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_CGC_CTRL,
                    GARNET_JPEG5_CGC_CTRL_DEC_MODE | GARNET_JPEG5_CGC_CTRL_ENC_MODE, 0u);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_GFX10_ADDR_CONFIG, ctx.gfx.gb_addr_config_raw);
        jpeg_update(dev, j, GARNET_JPEG5_MMIO_JMI_CNTL, GARNET_JPEG5_JMI_SOFT_RESET, 0u);
        jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_SYS_INT_EN, 0u, GARNET_JPEG5_SYS_INT_DJRBC0);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JPEG_DB_CTRL, garnet_jpeg5_doorbell_ctrl(nbif_jpeg_doorbell(index)));

        const uint64_t ringMc = j.memory.ring;
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_LMI_JRBC_RB_VMID, 0u);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_CNTL, GARNET_JPEG5_RB_NO_FETCH | GARNET_JPEG5_RB_RPTR_WR_EN);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_LMI_JRBC_RB_BAR_LO, static_cast<uint32_t>(ringMc));
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_LMI_JRBC_RB_BAR_HI, static_cast<uint32_t>(ringMc >> 32));
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_RPTR, 0u);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_WPTR, 0u);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_CNTL, GARNET_JPEG5_RB_RPTR_WR_EN);
        jpeg_write(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_SIZE, GARNET_JPEG5_RING_DWORDS);
        j.writePointer = 0u;
        j.ringEnabled = true;
        // Also catches a wrong register address: the ring size must read back.
        if (jpeg_read(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_SIZE) != GARNET_JPEG5_RING_DWORDS) {
            (void)stop_jpeg_instance(ctx, index, true);
            return kIOReturnIOError;
        }
    }
    return kIOReturnSuccess;
}

// Turn the power island off before PowerDownJpeg, as Linux does.
kern_return_t stop_jpeg_instance(BringupContext &ctx, uint32_t index, bool recovering) {
    auto &dev = *ctx.dev;
    auto &j = ctx.vcn.jpeg[index];
    if (!j.pg.powered) return kIOReturnSuccess;
    if (!recovering && j.ringEnabled && j.retired != j.emitted) return kIOReturnTimeout;

    ScopedDfCstateGuard jpegDfGuard(&dev);
    jpeg_update(dev, j, GARNET_JPEG5_MMIO_JMI_CNTL, 0u, GARNET_JPEG5_JMI_SOFT_RESET);
    jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_CGC_CTRL, 0u, GARNET_JPEG5_CGC_CTRL_DEC_MODE);
    jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_CGC_GATE, 0u, GARNET_JPEG5_CGC_GATE_BLOCKS);
    jpeg_update(dev, j, GARNET_JPEG5_MMIO_JPEG_POWER_STATUS, 0u, GARNET_JPEG5_POWER_STATUS_ANTI_HANG);
    j.ringEnabled = false;
    if (!jpeg_power_island(dev, j, false)) return kIOReturnTimeout;

    const kern_return_t pwrKr = send_vcn_power_msg(dev, PPSMC::PowerDownJpeg, index, "PowerDownJpeg");
    garnet_jpeg_pg_commit_powerdown(&j.pg, pwrKr == kIOReturnSuccess ? 1 : 0);
    return pwrKr;
}

void poll_jpeg(BringupContext &ctx, uint32_t index) {
    auto &j = ctx.vcn.jpeg[index];
    if (j.ringEnabled && j.retired != j.emitted && j.memory.fence != 0ull) {
        j.retired = retire_fence(j.retired, j.emitted, RBAR0_32(*ctx.dev, vram_offset(ctx, j.memory.fence)));
    }
    if (j.retired == j.emitted) j.jobDeadline = 0ull;
    __atomic_store_n(&ctx.vcn.jpegUserRetired, j.retired, __ATOMIC_RELEASE);
}

// Power-cycles an engine whose newest job is overdue and fails every job it had.
void reset_jpeg_if_hung(BringupContext &ctx, uint32_t index, uint64_t now) {
    auto &j = ctx.vcn.jpeg[index];
    if (j.jobDeadline == 0ull || now < j.jobDeadline) return;
    AMDGPU_LOG("vcn", "jpeg%u hung: retired=%llu emitted=%llu status=%#x", index, j.retired, j.emitted,
               jpeg_read(*ctx.dev, j, GARNET_JPEG5_MMIO_JRBC_STATUS));
    const kern_return_t kr = stop_jpeg_instance(ctx, index, true);
    j.failedFirst = j.retired + 1ull;
    j.failedLast = j.emitted;
    j.retired = j.emitted;
    j.jobDeadline = 0ull;
    __atomic_store_n(&ctx.vcn.jpegUserRetired, j.retired, __ATOMIC_RELEASE);
    if (kr != kIOReturnSuccess) __atomic_fetch_and(&ctx.vcn.jpegProbeMask, ~(1u << index), __ATOMIC_ACQ_REL);
}

// `ib` is null for a fence-only block, else a validated IB padded by pad_jpeg5_ib().
kern_return_t emit_jpeg(BringupContext &ctx, uint32_t index, uint32_t vmid, const uint32_t *ib, uint32_t ibDwords) {
    auto &dev = *ctx.dev;
    auto &j = ctx.vcn.jpeg[index];
    const uint32_t rptr = jpeg_read(dev, j, GARNET_JPEG5_MMIO_JRBC_RB_RPTR);
    if (rptr == UINT32_MAX) return kIOReturnIOError;
    uint32_t offset = 0u;
    if (j.emitted - j.retired >= GARNET_JPEG5_IB_SLOTS - 1u ||
        !garnet_jpeg5_ring_reserve(rptr, j.writePointer, GARNET_JPEG5_RING_DWORDS,
                                   GARNET_JPEG5_SUBMIT_BLOCK_DWORDS, &offset)) {
        return kIOReturnNotReady;
    }
    uint32_t block[GARNET_JPEG5_SUBMIT_BLOCK_DWORDS] {};
    const uint32_t seq = static_cast<uint32_t>(j.emitted + 1ull);
    if (ib) {
        const uint64_t ibMc = j.memory.ibs +
            uint64_t{offset / GARNET_JPEG5_SUBMIT_BLOCK_DWORDS} * GARNET_JPEG5_IB_SLOT_BYTES;
        if (!amdgpu::jpeg5::build_jpeg5_ring_submission(vmid, ibMc, ibDwords, j.memory.ring, j.memory.fence, seq, block)) {
            return kIOReturnBadArgument;
        }
        bar0_memcpy_to_vram(dev, vram_offset(ctx, ibMc), ib, ibDwords * sizeof(uint32_t));
    } else if (!amdgpu::jpeg5::build_jpeg5_fence_probe(j.memory.fence, seq, block)) {
        return kIOReturnBadArgument;
    }
    bar0_memcpy_to_vram(dev, vram_offset(ctx, j.memory.ring) + offset * sizeof(uint32_t), block, sizeof(block));
    amdgpu_hdp_flush(dev);
    j.writePointer = (j.writePointer + GARNET_JPEG5_SUBMIT_BLOCK_DWORDS) & (GARNET_JPEG5_RING_DWORDS - 1u);
    ++j.emitted;
    uint64_t now = 0, ticks = 0;
    clock_get_uptime(&now);
    nanoseconds_to_absolutetime(kJobTimeoutNs, &ticks);
    j.jobDeadline = now + ticks;
    __atomic_store_n(&ctx.vcn.jpegUserEmitted, j.emitted, __ATOMIC_RELEASE);
    if (vmid) ctx.vcn.vmids.noteSubmit(vmid, rdna4vmid::kDomainJpeg, j.emitted);
    WDOORBELL32(dev, uint64_t{nbif_jpeg_doorbell(index)} * 4, j.writePointer);
    return kIOReturnSuccess;
}

bool wait_jpeg_fence_locked(BringupContext &ctx, uint32_t index, uint64_t timeoutNs) {
    const auto &j = ctx.vcn.jpeg[index];
    uint64_t start = 0, now = 0, elapsed = 0;
    clock_get_uptime(&start);
    for (;;) {
        poll_jpeg(ctx, index);
        if (j.retired == j.emitted) return true;
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now - start, &elapsed);
        if (elapsed >= timeoutNs) return false;
        IOSleep(1);
    }
}

} // namespace

uint32_t submit_mask(const BringupContext &ctx) {
    return user_submit_mask(__atomic_load_n(&ctx.vcn.probeStatus, __ATOMIC_ACQUIRE) & 3u, kValidatedUserEngines);
}

uint32_t jpeg_submit_mask(const BringupContext &ctx) {
    if (!jpeg_enabled()) return 0u;
    const uint32_t probe = __atomic_load_n(&ctx.vcn.jpegProbeMask, __ATOMIC_ACQUIRE) & ((1u << GARNET_JPEG5_MAX_INSTANCES) - 1u);
    return garnet_jpeg_hw_admit(1, probe != 0u ? 1 : 0, ctx.vcn.suspended ? 1 : 0, 0) ? probe : 0u;
}

bool is_active(const BringupContext &ctx) {
    return (__atomic_load_n(&ctx.vcn.userEmitted, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&ctx.vcn.userRetired, __ATOMIC_ACQUIRE)) ||
           (__atomic_load_n(&ctx.vcn.jpegUserEmitted, __ATOMIC_ACQUIRE) !=
            __atomic_load_n(&ctx.vcn.jpegUserRetired, __ATOMIC_ACQUIRE)) ||
           (__atomic_load_n(&ctx.vcn.activePowerMask, __ATOMIC_ACQUIRE) != 0u);
}

kern_return_t submit_user(BringupContext &ctx, uintptr_t owner, uint64_t appKey, uint64_t root, uint64_t tlbSeq,
                          const UserIb &ib, BatchUsage usage, uint32_t &instanceMask, uint64_t &sequence, uint64_t &fault,
                          uint32_t sessSlot, uint32_t sessId,
                          const volatile uint32_t *hostIbWords, uint32_t ownerPid) {
    if (!garnet_vcn_validate_user_ib(ib.va, ib.dwords)) return kIOReturnBadArgument;
    if (hostIbWords != nullptr && !garnet_vcn_validate_rb_cmd_buf(hostIbWords, ib.dwords)) {
        return kIOReturnBadArgument;
    }
    auto &video = ctx.vcn;
    if (!submit_mask(ctx)) return kIOReturnNotReady;
    uint64_t enterUptime = 0ull, enterNs = 0ull;
    if (trace_ring_enabled()) {
        clock_get_uptime(&enterUptime);
        absolutetime_to_nanoseconds(enterUptime, &enterNs);
    }
    uint32_t submittedInst = 0u;
    IOLockLock(video.lock);
    const auto result = [&]() -> kern_return_t {
        const uint32_t status = __atomic_load_n(&video.probeStatus, __ATOMIC_ACQUIRE);
        if (video.suspended || !(status & 3) || ctx.psp.ringUnconfirmed) return kIOReturnNotReady;
        uint64_t now = 0;
        clock_get_uptime(&now);
        poll_user(ctx, now);
        if (__atomic_load_n(&fault, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        if (garnet_vcn_queue_is_owner_quarantined(&video.userJobs, owner)) return kIOReturnAborted;
        if (!garnet_vcn_queue_can_submit(&video.userJobs, owner)) return kIOReturnBusy;
        if (!submit_mask(ctx) || ctx.psp.ringUnconfirmed) return kIOReturnNotReady;
        if (video.userJobs.user_emitted >= RDNA4N_SEQ_RING_VCN - 1) return kIOReturnNoResources;

        const uint32_t eligible = instanceMask ? (status & instanceMask) : status;
        uint32_t supportedMask = 0u;
        for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INSTANCES; ++i) {
            if (!(eligible & (1u << i))) continue;
            const auto &fuses = ctx.dev->vcnDiscovery.instances[i];
            if (!supports_batch(usage, fuses.directionDisableMask, fuses.codecDisableMask)) continue;
            supportedMask |= (1u << i);
        }
        const uint32_t index = garnet_vcn_queue_pick_instance(&video.userJobs, supportedMask);
        if (index == GARNET_VCN_SLOT_NONE) return kIOReturnUnsupported;
        auto &instance = video.instances[index];
        if (!instance.ringEnabled) {
            const auto started = start_instance(ctx, index, (status & kProbeDpg) != 0);
            if (started != kIOReturnSuccess) {
                __atomic_fetch_and(&video.probeStatus, ~(1u << index), __ATOMIC_ACQ_REL);
                return started;
            }
        }
        const uint32_t prefixMode = __atomic_load_n(&gPrefixMode, __ATOMIC_ACQUIRE);
        const uint32_t invEngine = garnet_vcn_prefix_engine(prefixMode, index, kGartInvalidateEngine);
        rdna4vmid::Grant grant {};
        if (video.vmids.grab(owner, root, tlbSeq, grant) != rdna4vmid::Result::Ok) return kIOReturnBusy;
        VcnVmRegs regs {};
        auto rc = mmhub_vmid_regs(ctx, grant.vmid, regs, invEngine);
        if (rc != kIOReturnSuccess) return rc;
        // Fail-closed CNTL guard on every submit (including 0-dw steady state): a disabled context
        // bypasses translation silently without faulting, so readback and verify before emitting.
        uint32_t control = RREG32(*ctx.dev, regs.contextControl);
        if (control == UINT32_MAX) return kIOReturnIOError;
        const bool cntlOk = ((control & rdna4native::kCntlEnableMask) != 0u) &&
                            (control == rdna4native::cntl_native(control));
        const auto plan = garnet_vcn_make_prefix_plan(prefixMode, index, kGartInvalidateEngine,
                                                      grant.rebind ? 1 : 0, grant.flush ? 1 : 0,
                                                      cntlOk ? 1 : 0);
        if (plan.cntl_repaired) ++video.cntlRepairCount;
        if (plan.write_host_cntl) {
            WREG32(*ctx.dev, regs.contextControl, rdna4native::cntl_native(control));
            control = RREG32(*ctx.dev, regs.contextControl);
            if (control == UINT32_MAX || !(control & rdna4native::kCntlEnableMask)) return kIOReturnIOError;
        }
        if (plan.write_host_bounds) {
            constexpr uint64_t lastPfn = rdna4native::kMaxPfn - 1;
            WREG32(*ctx.dev, regs.startLo, 0);
            WREG32(*ctx.dev, regs.startHi, 0);
            WREG32(*ctx.dev, regs.endLo, static_cast<uint32_t>(lastPfn));
            WREG32(*ctx.dev, regs.endHi, static_cast<uint32_t>(lastPfn >> 32));
        }

        uint32_t block[kRingFetchDwords] {};
        uint32_t prefix[40] {};
        size_t prefixWords = 0;
        if (plan.prefix_kind == GARNET_VCN_PREFIX_KIND_FULL39) {
            prefixWords = build_vcn_vm_prefix(grant.vmid, root, control, regs, prefix);
            if (!prefixWords) return kIOReturnIOError;
        } else if (plan.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24) {
            prefixWords = build_vcn_vm_prefix_trimmed(grant.vmid, root, regs, prefix);
            if (!prefixWords) return kIOReturnIOError;
        }
        for (size_t word = 0; word < prefixWords; ++word) block[word] = prefix[word];
        RingPackets packets(block + prefixWords, kRingFetchDwords - prefixWords);
        if (!packets.indirectBuffer(grant.vmid, ib.va, ib.dwords) ||
            !packets.fence(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1)) ||
            !packets.end()) return kIOReturnBadArgument;
        rc = video.timer->setTimeoutMS(2);
        if (rc != kIOReturnSuccess) return rc;
        rc = emit(ctx, index, grant.vmid, block);
        if (rc == kIOReturnNotReady) return kIOReturnBusy;
        if (rc != kIOReturnSuccess) return rc;

        if (plan.prefix_kind == GARNET_VCN_PREFIX_KIND_FULL39) ++video.prefixFullCount;
        else if (plan.prefix_kind == GARNET_VCN_PREFIX_KIND_TRIM24) ++video.prefixTrimCount;
        else ++video.prefixZeroCount;

        if (usage.engines & ((1u << 2) | (1u << 3))) instanceMask = 1u << index;
        instance.idle.cancel();

        uint64_t submitNs = 0ull;
        absolutetime_to_nanoseconds(now, &submitNs);
        uint64_t deadline = 0ull;
        clock_interval_to_deadline(static_cast<uint32_t>(kJobTimeoutNs / 1000000), kMillisecondScale, &deadline);

        GarnetVcnJobSlot job {};
        job.occupied        = true;
        job.flushed         = grant.flush && (prefixWords != 0);
        job.instance_idx    = index;
        job.vmid            = grant.vmid;
        job.sess_slot       = sessSlot;
        job.sess_id         = sessId;
        job.owner_pid       = ownerPid;
        job.hw_seq          = instance.emitted;
        job.owner           = owner;
        job.app_key         = appKey;
        job.flushed_tlb_seq = job.flushed ? grant.flushSeq : 0ull;
        job.submit_ns       = submitNs;
        job.deadline_uptime = deadline;
        job.fault_ptr       = &fault;

        if (!garnet_vcn_queue_enqueue(&video.userJobs, &job, &sequence)) return kIOReturnBusy;
        __atomic_store_n(&video.userEmitted, video.userJobs.user_emitted, __ATOMIC_RELEASE);
        if (sessId != 0u) n1c_note_session_submit(sessSlot, sessId, now);
        submittedInst = index;
        return kIOReturnSuccess;
    }();
    IOLockUnlock(video.lock);
    if (result == kIOReturnSuccess && trace_ring_enabled()) {
        uint64_t doneUptime = 0ull, doneNs = 0ull;
        clock_get_uptime(&doneUptime);
        absolutetime_to_nanoseconds(doneUptime, &doneNs);
        const uint64_t acceptNs = (enterNs != 0ull && doneNs >= enterNs) ? (doneNs - enterNs) : 0ull;
        trace_ring_emit(RDNA4N_TRACE_EV_VCN_SUBMIT, submittedInst, sessId, ownerPid,
                        sequence, acceptNs, static_cast<uint64_t>(ib.dwords), 0u);
    }
    return result;
}

kern_return_t wait_user(BringupContext &ctx, uint64_t seq, const uint64_t &fault, uint64_t timeoutNs, uint64_t out[3],
                        bool (*aliveFn)(void *), void *aliveCtx) {
    auto &video = ctx.vcn;
    if (!video.lock) return kIOReturnNotReady;
    const bool irqOn = n1c_irq_wait_enabled(&ctx);
    uint64_t start = 0;
    clock_get_uptime(&start);
    for (;;) {
        if (aliveFn && !aliveFn(aliveCtx)) return kIOReturnNotReady;
        const uint64_t epoch = n1c_irq_epoch();
        uint64_t now = 0, elapsedNs = 0;
        clock_get_uptime(&now);
        IOLockLock(video.lock);
        if (!video.suspended) {
            const uint32_t prevActive = video.userJobs.active_count;
            poll_user(ctx, now);
            if (video.userJobs.active_count != prevActive) arm_next_timer(video);
        }
        const bool done = garnet_vcn_queue_seq_done(&video.userJobs, seq);
        const uint64_t retired = video.userRetired;
        const uint64_t emitted = video.userEmitted;
        const uint64_t jobDeadline = (!video.suspended && !done)
                                         ? garnet_vcn_queue_earliest_deadline(&video.userJobs)
                                         : 0ull;
        const uint64_t failed = __atomic_load_n(&fault, __ATOMIC_ACQUIRE);
        IOLockUnlock(video.lock);
        if (aliveFn && !aliveFn(aliveCtx)) return kIOReturnNotReady;
        if (seq > emitted) return kIOReturnBadArgument;
        out[1] = retired | RDNA4N_SEQ_RING_VCN;
        out[2] = emitted | RDNA4N_SEQ_RING_VCN;
        if (seq && failed && seq >= failed) return kIOReturnAborted;
        absolutetime_to_nanoseconds(now - start, &elapsedNs);
        if (done) {
            out[0] = 0;
            return kIOReturnSuccess;
        }
        uint64_t remainingNs = (elapsedNs < timeoutNs) ? (timeoutNs - elapsedNs) : 0ull;
        // Align full-timeout waits (e.g. close/own_wait) with jobDeadline so poll_user
        // gets to observe retirement or complete the clean deadline reset without skew.
        if (remainingNs == 0ull && timeoutNs >= kJobTimeoutNs && jobDeadline != 0ull && now < jobDeadline) {
            uint64_t toDeadlineNs = 0ull;
            absolutetime_to_nanoseconds(jobDeadline - now, &toDeadlineNs);
            if (elapsedNs < kJobTimeoutNs + kJobTimeoutNs) {
                remainingNs = toDeadlineNs < kJobTimeoutNs ? toDeadlineNs : kJobTimeoutNs;
                if (remainingNs == 0ull) remainingNs = 1000000ull;
            }
        }
        if (remainingNs == 0ull) {
            out[0] = 1;
            return kIOReturnSuccess;
        }
        n1c_irq_relax(irqOn, elapsedNs, remainingNs, epoch);
    }
}

kern_return_t release_user_vmid(BringupContext &ctx, uintptr_t owner) {
    auto &video = ctx.vcn;
    if (!video.lock) return kIOReturnSuccess;
    IOLockLock(video.lock);
    if (!video.suspended) {
        uint64_t now = 0;
        clock_get_uptime(&now);
        const uint32_t prevActive = video.userJobs.active_count;
        poll_user(ctx, now);
        if (video.userJobs.active_count != prevActive) arm_next_timer(video);
    }
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        if (video.userJobs.slots[i].occupied && video.userJobs.slots[i].owner == owner) {
            video.userJobs.slots[i].fault_ptr = nullptr;
        }
    }
    garnet_vcn_queue_clear_owner_quarantine(&video.userJobs, owner);
    const uint32_t vmid = video.vmids.vmidOf(owner);
    const auto result = vmid && video.suspended ? kIOReturnNotReady : release_vmid(ctx, owner, vmid);
    if (result != kIOReturnSuccess) (void)video.vmids.quarantine(owner, vmid);
    IOLockUnlock(video.lock);
    return result;
}

kern_return_t submit_jpeg(BringupContext &ctx, uintptr_t owner, uint64_t root, uint64_t tlbSeq,
                          const uint32_t *ib, uint32_t ibDwords, uint64_t &sequence) {
    if (!ib || ibDwords < GARNET_JPEG5_MIN_IB_DWORDS || ibDwords > GARNET_JPEG5_MAX_IB_DWORDS) {
        return kIOReturnBadArgument;
    }
    auto &video = ctx.vcn;
    const uint32_t mask = jpeg_submit_mask(ctx);
    if (mask == 0u || !video.lock || !ctx.dev) return kIOReturnNotReady;

    IOLockLock(video.lock);
    const auto result = [&]() -> kern_return_t {
        if (video.suspended) return kIOReturnNotReady;
        constexpr uint32_t index = 0u;
        auto &j = video.jpeg[index];
        uint64_t now = 0, idleTicks = 0;
        clock_get_uptime(&now);
        nanoseconds_to_absolutetime(static_cast<uint64_t>(kIdleMs) * 1000000ull, &idleTicks);
        poll_jpeg(ctx, index);
        reset_jpeg_if_hung(ctx, index, now);
        const kern_return_t startKr = start_jpeg_instance(ctx, index);
        if (startKr != kIOReturnSuccess) {
            __atomic_fetch_and(&video.jpegProbeMask, ~(1u << index), __ATOMIC_ACQ_REL);
            return startKr;
        }
        const auto finish = [&](kern_return_t kr) {
            garnet_jpeg_pg_release(&j.pg, now, idleTicks);
            arm_next_timer(video);
            return kr;
        };

        rdna4vmid::Grant grant {};
        if (video.vmids.grab(owner, root, tlbSeq, grant) != rdna4vmid::Result::Ok) return finish(kIOReturnBusy);

        VcnVmRegs regs {};
        kern_return_t rc = mmhub_vmid_regs(ctx, grant.vmid, regs, kGartInvalidateEngine);
        if (rc != kIOReturnSuccess) return finish(rc);
        uint32_t control = RREG32(*ctx.dev, regs.contextControl);
        if (control == UINT32_MAX) return finish(kIOReturnIOError);
        if ((control & rdna4native::kCntlEnableMask) == 0u ||
            control != rdna4native::cntl_native(control)) {
            WREG32(*ctx.dev, regs.contextControl, rdna4native::cntl_native(control));
            control = RREG32(*ctx.dev, regs.contextControl);
            if (control == UINT32_MAX || (control & rdna4native::kCntlEnableMask) == 0u) return finish(kIOReturnIOError);
        }
        if (grant.rebind) {
            constexpr uint64_t lastPfn = rdna4native::kMaxPfn - 1;
            WREG32(*ctx.dev, regs.baseLo, static_cast<uint32_t>(root));
            WREG32(*ctx.dev, regs.baseHi, static_cast<uint32_t>(root >> 32));
            WREG32(*ctx.dev, regs.startLo, 0);
            WREG32(*ctx.dev, regs.startHi, 0);
            WREG32(*ctx.dev, regs.endLo, static_cast<uint32_t>(lastPfn));
            WREG32(*ctx.dev, regs.endHi, static_cast<uint32_t>(lastPfn >> 32));
        }

        rc = emit_jpeg(ctx, index, grant.vmid, ib, ibDwords);
        if (rc != kIOReturnSuccess) return finish(rc == kIOReturnNotReady ? kIOReturnBusy : rc);
        sequence = j.emitted;
        return finish(kIOReturnSuccess);
    }();
    IOLockUnlock(video.lock);
    return result;
}

kern_return_t wait_jpeg(BringupContext &ctx, uint64_t seq, const uint64_t &fault,
                        uint64_t timeoutNs, uint64_t out[3],
                        bool (*aliveFn)(void *), void *aliveCtx) {
    auto &video = ctx.vcn;
    if (!video.lock || !ctx.dev) return kIOReturnNotReady;
    const bool irqOn = n1c_irq_wait_enabled(&ctx);
    uint64_t start = 0;
    clock_get_uptime(&start);
    for (;;) {
        if (aliveFn && !aliveFn(aliveCtx)) return kIOReturnNotReady;
        const uint64_t epoch = n1c_irq_epoch();
        uint64_t now = 0, elapsedNs = 0;
        clock_get_uptime(&now);

        IOLockLock(video.lock);
        poll_jpeg(ctx, 0u);
        reset_jpeg_if_hung(ctx, 0u, now);
        const uint64_t totalRetired = video.jpeg[0].retired;
        const bool dropped = seq != 0ull && seq >= video.jpeg[0].failedFirst && seq <= video.jpeg[0].failedLast;
        const uint64_t emitted = __atomic_load_n(&video.jpegUserEmitted, __ATOMIC_ACQUIRE);
        const uint64_t failed = __atomic_load_n(&fault, __ATOMIC_ACQUIRE);
        IOLockUnlock(video.lock);

        if (aliveFn && !aliveFn(aliveCtx)) return kIOReturnNotReady;
        if (seq > emitted) return kIOReturnBadArgument;
        out[1] = totalRetired | RDNA4N_SEQ_RING_JPEG;
        out[2] = emitted | RDNA4N_SEQ_RING_JPEG;
        if (dropped || (seq && failed && seq >= failed)) return kIOReturnAborted;
        if (totalRetired >= seq) {
            out[0] = 0ull;
            return kIOReturnSuccess;
        }
        absolutetime_to_nanoseconds(now - start, &elapsedNs);
        if (elapsedNs >= timeoutNs) {
            out[0] = 1ull;
            return kIOReturnSuccess;
        }
        n1c_irq_relax(irqOn, elapsedNs, timeoutNs - elapsedNs, epoch);
    }
}

kern_return_t boot_probe(BringupContext &ctx, bool dpg) {
    if (!ctx.fw.vcnVersion || !ctx.dev->smuOnline || !ctx.doorbellPathReady ||
        ctx.psp.ringUnconfirmed || !ctx.dev->vcnDiscovery.activeMask) return kIOReturnNotReady;
    auto &video = ctx.vcn;
    if (!gVideoLock) gVideoLock = IOLockAlloc();
    video.lock = gVideoLock;
    video.workLoop = IOWorkLoop::workLoop();
    if (!video.lock || !video.workLoop) {
        if (video.workLoop) {
            video.workLoop->release();
            video.workLoop = nullptr;
        }
        return kIOReturnNoResources;
    }
    video.timer = IOTimerEventSource::timerEventSource(video.workLoop, &idle_timer);
    if (!video.timer) {
        video.workLoop->release();
        video.workLoop = nullptr;
        return kIOReturnNoResources;
    }
    video.timer->setRefcon(&ctx);
    const auto added = video.workLoop->addEventSource(video.timer);
    if (added != kIOReturnSuccess) {
        video.timer->release();
        video.timer = nullptr;
        video.workLoop->release();
        video.workLoop = nullptr;
        return added;
    }
    video.timer->enable();

    IOLockLock(video.lock);
    ensure_vt_boot_latched();
    ensure_jpeg_boot_latched();
    garnet_vcn_queue_init(&video.userJobs);
    video.userEmitted = 0;
    video.userRetired = 0;
    video.jpegProbeMask = 0;
    video.jpegUserEmitted = 0;
    video.jpegUserRetired = 0;
    garnet_vcn_workload_init(&video.workload);
    garnet_vcn_perf_hint_init(&video.perfHint);
    video.vmids.init(&vmid_reached, &ctx, rdna4vmid::kMmhubReserved, &detach_victim);
    kern_return_t result = kIOReturnSuccess;
    for (uint32_t index = 0; index < 2; ++index) {
        if (!(ctx.dev->vcnDiscovery.activeMask & (1u << index))) continue;
        result = prepare_instance(ctx, index, dpg);
        if (result == kIOReturnSuccess) result = load_firmware(ctx, index);
        if (result == kIOReturnSuccess) result = start_instance(ctx, index, dpg);
        if (result == kIOReturnSuccess) {
            result = probe_fence(ctx, index);
            AMDGPU_LOG("vcn", "instance %u boot fence: %#x", index, result);
        }
        const auto disabled = ctx.dev->vcnDiscovery.instances[index].directionDisableMask;
        if (result == kIOReturnSuccess && !(disabled & kEncodeDisabled)) {
            result = run_session_probe(ctx, index, true);
            AMDGPU_LOG("vcn", "instance %u encode IB: %#x", index, result);
        }
        if (result == kIOReturnSuccess && !(disabled & kDecodeDisabled)) {
            result = run_session_probe(ctx, index, false);
            AMDGPU_LOG("vcn", "instance %u decode IB: %#x", index, result);
        }
        if (result != kIOReturnSuccess) {
            // A hung probe never retires its fence, so teardown's release_probe_vmid would stay Busy.
            auto &instance = video.instances[index];
            const auto reset = stop_instance(ctx, index, true);
            if (reset == kIOReturnSuccess) {
                instance.retired = instance.emitted;
                (void)release_probe_vmid(ctx, instance);
            }
            AMDGPU_LOG("vcn", "instance %u probe reset: %#x", index, reset);
            break;
        }
    }
    uint64_t deadline = 0;
    if (result == kIOReturnSuccess) {
        if (jpeg_enabled()) {
            uint32_t jMask = 0u;
            for (uint32_t index = 0u; index < GARNET_JPEG5_MAX_INSTANCES; ++index) {
                if (!(ctx.dev->vcnDiscovery.activeMask & (1u << index))) continue;
                kern_return_t jkr = prepare_jpeg_instance(ctx, index);
                if (jkr == kIOReturnSuccess) jkr = start_jpeg_instance(ctx, index);
                if (jkr == kIOReturnSuccess) {
                    jkr = emit_jpeg(ctx, index, 0u, nullptr, 0u);
                    if (jkr == kIOReturnSuccess && !wait_jpeg_fence_locked(ctx, index, 250ull * 1000000ull)) {
                        jkr = kIOReturnTimeout;
                        AMDGPU_LOG("vcn", "jpeg%u boot fence timeout: rptr=%#x status=%#x", index,
                                   jpeg_read(*ctx.dev, video.jpeg[index], GARNET_JPEG5_MMIO_JRBC_RB_RPTR),
                                   jpeg_read(*ctx.dev, video.jpeg[index], GARNET_JPEG5_MMIO_JRBC_STATUS));
                    }
                }
                if (jkr == kIOReturnSuccess) {
                    uint64_t now = 0, idleTicks = 0;
                    clock_get_uptime(&now);
                    nanoseconds_to_absolutetime(static_cast<uint64_t>(kIdleMs) * 1000000ull, &idleTicks);
                    garnet_jpeg_pg_release(&video.jpeg[index].pg, now, idleTicks);
                    jMask |= (1u << index);
                    AMDGPU_LOG("vcn", "jpeg%u boot JRBC fence probe ok", index);
                } else {
                    if (video.jpeg[index].base) (void)stop_jpeg_instance(ctx, index, true);
                    video.jpeg[index].retired = video.jpeg[index].emitted;
                    video.jpeg[index].jobDeadline = 0ull;
                    __atomic_store_n(&video.jpegUserRetired, video.jpeg[index].retired, __ATOMIC_RELEASE);
                    AMDGPU_LOG("vcn", "jpeg%u boot bringup skipped/failed: %#x", index, jkr);
                }
            }
            __atomic_store_n(&video.jpegProbeMask, jMask, __ATOMIC_RELEASE);
        }
        clock_interval_to_deadline(kIdleMs, kMillisecondScale, &deadline);
        for (auto &instance : video.instances)
            if (instance.ringEnabled) instance.idle.arm(deadline);
    }
    IOLockUnlock(video.lock);
    if (result == kIOReturnSuccess) result = video.timer->wakeAtTime(deadline);
    if (result == kIOReturnSuccess) {
        const uint32_t status = ctx.dev->vcnDiscovery.activeMask | (dpg ? kProbeDpg : 0);
        __atomic_store_n(&video.probeStatus, status, __ATOMIC_RELEASE);
    }
    return result;
}

kern_return_t quiesce(BringupContext &ctx, bool forceRecovering) {
    auto &video = ctx.vcn;
    if (!video.timer) return kIOReturnSuccess;
    IOLockLock(video.lock);
    video.suspended = true;
    const bool skipWaits = forceRecovering || n1c_hung() ||
                           (ctx.dev != nullptr && pcie_link_lost(*ctx.dev));
    if (!skipWaits && video.userJobs.active_count > 0u) {
        for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INSTANCES; ++i) {
            if (video.userJobs.inst_inflight[i] > 0u) {
                (void)wait_fence(ctx, video.instances[i], kJobTimeoutNs);
            }
        }
        uint64_t now = 0;
        clock_get_uptime(&now);
        poll_user(ctx, now);
    }
    kern_return_t result = kIOReturnSuccess;
    for (uint32_t index = 0; index < 2; ++index) {
        const auto stopped = stop_instance(ctx, index, /*recovering=*/skipWaits);
        if (stopped != kIOReturnSuccess) result = stopped;
    }
    for (uint32_t index = 0; index < GARNET_JPEG5_MAX_INSTANCES; ++index) {
        garnet_jpeg_pg_suspend(&video.jpeg[index].pg);
        if (!skipWaits && video.jpeg[index].retired != video.jpeg[index].emitted)
            (void)wait_jpeg_fence_locked(ctx, index, kJobTimeoutNs);
        const auto jStopped = stop_jpeg_instance(ctx, index, /*recovering=*/skipWaits);
        if (jStopped != kIOReturnSuccess) {
            __atomic_fetch_and(&video.jpegProbeMask, ~(1u << index), __ATOMIC_ACQ_REL);
        }
    }
    sync_workload_mask(ctx);
    sync_vcn_perf_hints(ctx, /*forceRestore=*/true);
    if (result == kIOReturnSuccess) result = detach_all_vmids(ctx);
    if (result != kIOReturnSuccess) __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
    IOLockUnlock(video.lock);
    video.timer->cancelTimeout();
    return result;
}

void resume(BringupContext &ctx, bool hwReset) {
    if (!ctx.vcn.lock) return;
    IOLockLock(ctx.vcn.lock);
    auto &video = ctx.vcn;
    if (hwReset && ctx.dev != nullptr) {
        auto &dev = *ctx.dev;
        const uint32_t curStatus = __atomic_load_n(&video.probeStatus, __ATOMIC_ACQUIRE);
        const bool dpg = (curStatus & kProbeDpg) != 0u;
        __atomic_store_n(&video.activePowerMask, 0u, __ATOMIC_RELEASE);
        for (uint32_t index = 0u; index < 2u; ++index) {
            auto &instance = video.instances[index];
            instance.routed           = false;
            instance.powerUnconfirmed = false;
            instance.ringEnabled      = false;
            instance.dpgEnabled       = false;
            instance.staticPowered    = false;
            instance.writePointer     = 0u;
            instance.idle.cancel();
            if ((curStatus & (1u << index)) == 0u) continue;

            bool instOk = (instance.backing.size >= kVramBytes) &&
                          bar0_range_ok(dev, vram_offset(ctx, instance.backing.gpu_va), instance.backing.size);
            if (instOk) {
                const auto header = make_fw_shared();
                bar0_memset_vram(dev, vram_offset(ctx, instance.backing.gpu_va), 0u, kVramBytes);
                bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.shared), &header, sizeof(header));
                WBAR0_32(dev, vram_offset(ctx, instance.memory.fence), static_cast<uint32_t>(instance.retired));
                if (dpg) {
                    uint32_t image[kDpgSramBytes / sizeof(uint32_t)] {};
                    const size_t dwords = build_dpg_image(instance.base, instance.backing.gpu_va,
                                                          instance.memory.shared, ctx.gfx.gb_addr_config_raw,
                                                          image);
                    if (dwords != 0u) {
                        instance.sramBytes = static_cast<uint32_t>(dwords * sizeof(uint32_t));
                        bar0_memcpy_to_vram(dev, vram_offset(ctx, instance.memory.sram), image, sizeof(image));
                    } else {
                        instOk = false;
                    }
                }
                amdgpu_hdp_flush(dev);
            }
            if (instOk) {
                const kern_return_t fkr = load_firmware(ctx, index);
                if (fkr != kIOReturnSuccess) {
                    AMDGPU_LOG("vcn", "s3 resume instance %u load_firmware failed (%#x) — disabling instance",
                               index, fkr);
                    instOk = false;
                }
            }
            if (!instOk) {
                __atomic_fetch_and(&video.probeStatus, ~(1u << index), __ATOMIC_ACQ_REL);
            }
        }
    }
    video.suspended = false;
    for (uint32_t index = 0u; index < GARNET_JPEG5_MAX_INSTANCES; ++index) {
        auto &j = video.jpeg[index];
        if (hwReset) {
            j.routed = false;
            j.ringEnabled = false;
            j.writePointer = 0u;
            if (j.backing.size) {
                if (j.retired != j.emitted) {
                    j.failedFirst = j.retired + 1ull;
                    j.failedLast = j.emitted;
                    j.retired = j.emitted;
                }
                j.jobDeadline = 0ull;
                WBAR0_32(*ctx.dev, vram_offset(ctx, j.memory.fence), static_cast<uint32_t>(j.retired));
                __atomic_store_n(&video.jpegUserRetired, j.retired, __ATOMIC_RELEASE);
            }
        }
        garnet_jpeg_pg_resume(&j.pg, hwReset ? 1 : 0);
    }
    const bool sw = __atomic_load_n(&gWorkloadSwitch, __ATOMIC_ACQUIRE) != 0u;
    garnet_vcn_workload_on_resume(&video.workload, sw ? 1 : 0);
    garnet_vcn_perf_hint_on_resume(&video.perfHint);
    sync_workload_mask(ctx);
    sync_vcn_perf_hints(ctx, false);
    arm_next_timer(video);
    IOLockUnlock(video.lock);
}

kern_return_t teardown(BringupContext &ctx) {
    auto &video = ctx.vcn;
    if (video.lock) IOLockLock(video.lock);
    __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
    video.suspended = true;
    if (video.lock) IOLockUnlock(video.lock);
    if (video.timer) {
        video.timer->disable();
        video.timer->cancelTimeout();
        video.workLoop->removeEventSource(video.timer);
        video.timer->release();
        video.timer = nullptr;
    }
    if (video.workLoop) { video.workLoop->release(); video.workLoop = nullptr; }
    if (video.lock) IOLockLock(video.lock);
    const auto result = [&]() -> kern_return_t {
        if (ctx.psp.ringUnconfirmed && (video.instances[0].backing.size || video.instances[1].backing.size))
            return kIOReturnTimeout;
        if (video.userJobs.active_count != 0u) return kIOReturnBusy;

        kern_return_t stoppedResult = kIOReturnSuccess;
        for (uint32_t index = 0; index < 2; ++index) {
            auto &instance = video.instances[index];
            auto stopped = release_probe_vmid(ctx, instance);
            if (stopped == kIOReturnSuccess) stopped = stop_instance(ctx, index);
            if (stopped == kIOReturnSuccess && instance.routed) {
                stopped = nbif_v6_3_1_vcn_doorbell_range(*ctx.dev, index, false);
                if (stopped == kIOReturnSuccess) instance.routed = false;
            }
            if (stopped == kIOReturnSuccess && instance.backing.size) {
                n1c_vram_free_excl(ctx, instance.backing);
                instance = {};
            }
            if (stopped != kIOReturnSuccess) stoppedResult = stopped;
        }
        for (uint32_t index = 0; index < GARNET_JPEG5_MAX_INSTANCES; ++index) {
            auto &j = video.jpeg[index];
            (void)stop_jpeg_instance(ctx, index, true);
            if (j.backing.size) {
                n1c_vram_free_excl(ctx, j.backing);
                j = {};
            }
        }
        __atomic_store_n(&video.jpegProbeMask, 0u, __ATOMIC_RELEASE);
        return stoppedResult == kIOReturnSuccess ? detach_all_vmids(ctx) : stoppedResult;
    }();
    sync_workload_mask(ctx);
    sync_vcn_perf_hints(ctx, /*forceRestore=*/true);
    if (video.lock) IOLockUnlock(video.lock);
    return result;
}

namespace {

struct MmhubDiagSnap {
    uint32_t req0 = 0, ack0 = 0;
    uint32_t req1 = 0, ack1 = 0;
    uint32_t req17 = 0, ack17 = 0;
    uint32_t faultStatusLo = 0, faultStatusHi = 0;
    uint32_t faultAddrLo = 0, faultAddrHi = 0;
    bool valid = false;
};

// Read-only MMHUB diagnostic snapshot; NEVER reads ENGn_SEM (reading SEM acquires the hardware semaphore).
void read_mmhub_diag_snapshot(const BringupContext &ctx, MmhubDiagSnap &snap) {
    snap = {};
    if (!ctx.dev || !ctx.dev->rmmio || !ctx.gmc.mmhub.inited || !ctx.dev->ip.isResolved(ctx.gmc.mmhub.ip)) return;
    const auto &dev = *ctx.dev;
    const auto &hub = ctx.gmc.mmhub;
    const uint64_t base = dev.ip.getBase(hub.ip, hub.base_idx);
    const uint64_t regLimit = dev.rmmioSize / 4;
    auto safeRead = [&dev, base, regLimit](uint64_t rel) -> uint32_t {
        const uint64_t abs = base + rel;
        return (abs < regLimit) ? RREG32(dev, static_cast<uint32_t>(abs)) : 0u;
    };
    snap.req0 = safeRead(hub.vm_invalidate_eng0_req);
    snap.ack0 = safeRead(hub.vm_invalidate_eng0_ack);
    snap.req1 = safeRead(uint64_t{hub.vm_invalidate_eng0_req} + hub.eng_distance);
    snap.ack1 = safeRead(uint64_t{hub.vm_invalidate_eng0_ack} + hub.eng_distance);
    snap.req17 = safeRead(uint64_t{hub.vm_invalidate_eng0_req} + 17ull * hub.eng_distance);
    snap.ack17 = safeRead(uint64_t{hub.vm_invalidate_eng0_ack} + 17ull * hub.eng_distance);
    snap.faultStatusLo = safeRead(GARNET_MMHUB_FAULT_STATUS_LO);
    snap.faultStatusHi = safeRead(GARNET_MMHUB_FAULT_STATUS_HI);
    snap.faultAddrLo = safeRead(GARNET_MMHUB_FAULT_ADDR_LO);
    snap.faultAddrHi = safeRead(GARNET_MMHUB_FAULT_ADDR_HI);
    snap.valid = true;
}

void fill_control_status(const BringupContext &ctx, uint64_t *outExtra, uint32_t outCount) {
    if (!outExtra || !outCount) return;
    ensure_vt_boot_latched();
    for (uint32_t i = 0; i < outCount; ++i) outExtra[i] = 0ull;
    const auto &video = ctx.vcn;
    const uint32_t prefixMode = __atomic_load_n(&gPrefixMode, __ATOMIC_ACQUIRE) & 3u;
    const uint32_t workloadSw = __atomic_load_n(&gWorkloadSwitch, __ATOMIC_ACQUIRE) ? 1u : 0u;
    const uint32_t vtEn = __atomic_load_n(&gVtEnabled, __ATOMIC_ACQUIRE) ? 1u : 0u;
    const uint32_t vtXpc = garnet_webkit::vt_xpc_mmap_enabled() ? 1u : 0u;
    const uint32_t smuActive = (video.workload.applied_mask == GARNET_SMU_WORKLOAD_VIDEO) ? 1u : 0u;
    const uint32_t denyCount = vcnctl::vt_deny_count(gVtDenySlots) & 0xFFu;
    const uint32_t probeSt = __atomic_load_n(&video.probeStatus, __ATOMIC_ACQUIRE);
    const uint64_t packed = uint64_t{prefixMode} |
                            (uint64_t{workloadSw} << 2) |
                            (uint64_t{vtEn} << 3) |
                            (uint64_t{vtXpc} << 4) |
                            (uint64_t{smuActive} << 5) |
                            (uint64_t{denyCount} << 8) |
                            (uint64_t{probeSt & 0xFFu} << 16) |
                            (uint64_t{(probeSt & kProbeDpg) ? 1u : 0u} << 24);
    const auto &st = video.vmids.stats();
    const uint64_t poolPacked = uint64_t{st.reuses & 0xFFFFu} |
                                (uint64_t{st.binds & 0xFFFFu} << 16) |
                                (uint64_t{st.flushes & 0xFFFFu} << 32) |
                                (uint64_t{st.unbinds & 0xFFFFu} << 48);
    if (outCount > 0) outExtra[0] = packed;
    if (outCount > 1) outExtra[1] = video.userEmitted;
    if (outCount > 2) outExtra[2] = video.userRetired;
    if (outCount > 3) outExtra[3] = video.prefixFullCount;
    if (outCount > 4) outExtra[4] = video.prefixTrimCount;
    if (outCount > 5) outExtra[5] = video.prefixZeroCount;
    if (outCount > 6) outExtra[6] = video.cntlRepairCount;
    if (outCount > 7) outExtra[7] = video.workloadSetCount;
    if (outCount > 8) outExtra[8] = video.workloadErrCount;
    if (outCount > 9) outExtra[9] = garnet_webkit::allow_count();
    if (outCount > 10) outExtra[10] = garnet_webkit::vt_xpc_allow_count();
    if (outCount > 11) outExtra[11] = __atomic_load_n(&gVtDenyHits, __ATOMIC_RELAXED);
    if (outCount > 12) outExtra[12] = poolPacked;
}

kern_return_t run_synthetic_probe(BringupContext &ctx, uint32_t mode, uint64_t *outExtra, uint32_t outCount) {
    auto &video = ctx.vcn;
    if (!video.lock || !ctx.dev) return kIOReturnNotReady;
    IOLockLock(video.lock);
    const auto rc = [&]() -> kern_return_t {
        const uint32_t status = __atomic_load_n(&video.probeStatus, __ATOMIC_ACQUIRE);
        const uint32_t activeMask = status & ctx.dev->vcnDiscovery.activeMask & 3u;
        if (video.suspended || activeMask == 0u || ctx.psp.ringUnconfirmed) return kIOReturnNotReady;
        const uint32_t instIdx = (activeMask & 1u) ? 0u : 1u;
        uint64_t now = 0;
        clock_get_uptime(&now);
        poll_user(ctx, now);
        if (video.userJobs.active_count != 0u) return kIOReturnBusy;

        auto &instance = video.instances[instIdx];
        if (!instance.ringEnabled) {
            const auto started = start_instance(ctx, instIdx, (status & kProbeDpg) != 0);
            if (started != kIOReturnSuccess) {
                __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
                return started;
            }
        }
        const uint32_t prefixMode = __atomic_load_n(&gPrefixMode, __ATOMIC_ACQUIRE);
        const uint32_t invEngine = garnet_vcn_prefix_engine(prefixMode, instIdx, kGartInvalidateEngine);
        uint64_t root = 0;
        VcnVmRegs regs {};
        uint32_t control = 0;
        bool hasProbeVmid = false;
        if (mode == GARNET_VCN_PROBE_PREFIX_FENCE) {
            auto r = probe_vm(ctx, instance, root);
            if (r != kIOReturnSuccess) return r;
            const auto owner = reinterpret_cast<uintptr_t>(&instance);
            rdna4vmid::Grant grant {};
            if (video.vmids.grab(owner, root, 1, grant) != rdna4vmid::Result::Ok) return kIOReturnBusy;
            instance.probeVmid = grant.vmid;
            hasProbeVmid = true;
            r = mmhub_vmid_regs(ctx, grant.vmid, regs, invEngine);
            if (r != kIOReturnSuccess) { (void)release_probe_vmid(ctx, instance); return r; }
            control = enable_vmid(*ctx.dev, regs);
            if (control == UINT32_MAX || !(control & rdna4native::kCntlEnableMask)) {
                (void)release_probe_vmid(ctx, instance);
                return kIOReturnIOError;
            }
            constexpr uint64_t lastPfn = rdna4native::kMaxPfn - 1;
            WREG32(*ctx.dev, regs.startLo, 0);
            WREG32(*ctx.dev, regs.startHi, 0);
            WREG32(*ctx.dev, regs.endLo, static_cast<uint32_t>(lastPfn));
            WREG32(*ctx.dev, regs.endHi, static_cast<uint32_t>(lastPfn >> 32));
        }

        uint32_t samples[GARNET_VCN_PROBE_ITERS] {};
        uint32_t completed = 0;
        kern_return_t loopRc = kIOReturnSuccess;
        for (uint32_t i = 0; i < GARNET_VCN_PROBE_ITERS; ++i) {
            if (i != 0u) IOSleep(GARNET_VCN_PROBE_PACE_MS);
            uint32_t block[kRingFetchDwords] {};
            if (mode == GARNET_VCN_PROBE_FENCE_ONLY) {
                if (!build_fence_probe(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1), block)) {
                    loopRc = kIOReturnBadArgument;
                    break;
                }
            } else {
                uint32_t prefix[40] {};
                const size_t prefixWords = (prefixMode == GARNET_VCN_PREFIX_LEGACY39_ENG17)
                    ? build_vcn_vm_prefix(instance.probeVmid, root, control, regs, prefix)
                    : build_vcn_vm_prefix_trimmed(instance.probeVmid, root, regs, prefix);
                if (!prefixWords) { loopRc = kIOReturnIOError; break; }
                for (size_t w = 0; w < prefixWords; ++w) block[w] = prefix[w];
                RingPackets packets(block + prefixWords, kRingFetchDwords - prefixWords);
                if (!packets.fence(instance.memory.fence, static_cast<uint32_t>(instance.emitted + 1)) ||
                    !packets.end()) {
                    loopRc = kIOReturnBadArgument;
                    break;
                }
            }
            uint64_t t0 = 0, t1 = 0, dtNs = 0;
            clock_get_uptime(&t0);
            loopRc = emit(ctx, instIdx, hasProbeVmid ? instance.probeVmid : 0u, block);
            if (loopRc != kIOReturnSuccess) break;
            if (!wait_fence(ctx, instance, 250ull * 1000000ull)) {
                loopRc = kIOReturnTimeout;
                break;
            }
            clock_get_uptime(&t1);
            absolutetime_to_nanoseconds(t1 - t0, &dtNs);
            const uint64_t dtUs = dtNs / 1000ull;
            samples[completed++] = dtUs > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(dtUs);
        }

        MmhubDiagSnap snap {};
        read_mmhub_diag_snapshot(ctx, snap);
        const auto summary = garnet_vcn_probe_summarize(samples, completed);

        if (loopRc != kIOReturnSuccess) {
            const auto stopped = stop_instance(ctx, instIdx, true);
            if (stopped == kIOReturnSuccess) {
                instance.retired = instance.emitted;
                WBAR0_32(*ctx.dev, vram_offset(ctx, instance.memory.fence), static_cast<uint32_t>(instance.retired));
                amdgpu_hdp_flush(*ctx.dev);
                if (hasProbeVmid) (void)release_probe_vmid(ctx, instance);
            }
            if (stopped != kIOReturnSuccess) __atomic_store_n(&video.probeStatus, 0, __ATOMIC_RELEASE);
        } else {
            if (hasProbeVmid) (void)release_probe_vmid(ctx, instance);
            if (!video.suspended && instance.ringEnabled) {
                uint64_t idleDeadline = 0;
                clock_interval_to_deadline(kIdleMs, kMillisecondScale, &idleDeadline);
                instance.idle.arm(idleDeadline);
                arm_next_timer(video);
            }
        }

        AMDGPU_LOG("vcn",
                   "probe mode=%u prefix=%u eng=%u: %u/%u ok (kr=%#x) p50=%u us p95=%u us max=%u us stalls>20ms=%u | "
                   "mmhub eng0=%#x/%#x eng1=%#x/%#x eng17=%#x/%#x fault=%#x:%#x addr=%#x:%#x",
                   mode, prefixMode, invEngine, completed, GARNET_VCN_PROBE_ITERS, loopRc,
                   summary.p50_us, summary.p95_us, summary.max_us, summary.stalls_over_20ms,
                   snap.req0, snap.ack0, snap.req1, snap.ack1, snap.req17, snap.ack17,
                   snap.faultStatusLo, snap.faultStatusHi, snap.faultAddrLo, snap.faultAddrHi);

        if (outExtra) {
            for (uint32_t i = 0; i < outCount; ++i) outExtra[i] = 0ull;
            if (outCount > 0) outExtra[0] = static_cast<uint32_t>(loopRc);
            if (outCount > 1) outExtra[1] = completed;
            if (outCount > 2) outExtra[2] = summary.p50_us;
            if (outCount > 3) outExtra[3] = summary.p95_us;
            if (outCount > 4) outExtra[4] = summary.max_us;
            if (outCount > 5) outExtra[5] = summary.stalls_over_20ms;
            if (outCount > 6) outExtra[6] = uint64_t{snap.req0} | (uint64_t{snap.ack0} << 32);
            if (outCount > 7) outExtra[7] = uint64_t{snap.req1} | (uint64_t{snap.ack1} << 32);
            if (outCount > 8) outExtra[8] = uint64_t{snap.req17} | (uint64_t{snap.ack17} << 32);
            if (outCount > 9) outExtra[9] = uint64_t{snap.faultStatusLo} | (uint64_t{snap.faultStatusHi} << 32);
            if (outCount > 10) outExtra[10] = uint64_t{snap.faultAddrLo} | (uint64_t{snap.faultAddrHi} << 32);
            if (outCount > 11) outExtra[11] = uint64_t{mode} | (uint64_t{prefixMode} << 8) | (uint64_t{invEngine} << 16);
        }
        return loopRc;
    }();
    IOLockUnlock(video.lock);
    return rc;
}

} // namespace

bool vt_enabled() {
    ensure_vt_boot_latched();
    return __atomic_load_n(&gVtEnabled, __ATOMIC_ACQUIRE) != 0u;
}

bool jpeg_enabled() {
    ensure_jpeg_boot_latched();
    return __atomic_load_n(&gJpegEnabled, __ATOMIC_ACQUIRE) != 0u;
}

bool vt_proc_denied(const char *procName, bool isWsSession) {
    const bool denied = vcnctl::vt_proc_is_denied(gVtDenySlots, procName, isWsSession);
    if (denied) __atomic_add_fetch(&gVtDenyHits, 1ull, __ATOMIC_RELAXED);
    return denied;
}

kern_return_t control_verb(BringupContext &ctx, uint64_t argScalar, uint64_t *outExtra, uint32_t outCount) {
    if (!garnet_vcnctl_arg_ok(argScalar)) return kIOReturnBadArgument;
    const uint32_t sub = garnet_vcnctl_subcmd(argScalar);
    const uint64_t val = garnet_vcnctl_val(argScalar);
    switch (sub) {
    case GARNET_VCNCTL_STATUS:
        fill_control_status(ctx, outExtra, outCount);
        AMDGPU_LOG("vcn", "vcnctl status: prefix=%u workload=%u vt=%u vtxpc=%u deny=%u full=%llu trim=%llu zero=%llu cntlRepair=%llu",
                   __atomic_load_n(&gPrefixMode, __ATOMIC_ACQUIRE),
                   __atomic_load_n(&gWorkloadSwitch, __ATOMIC_ACQUIRE),
                   __atomic_load_n(&gVtEnabled, __ATOMIC_ACQUIRE),
                   garnet_webkit::vt_xpc_mmap_enabled() ? 1u : 0u,
                   vcnctl::vt_deny_count(gVtDenySlots),
                   ctx.vcn.prefixFullCount, ctx.vcn.prefixTrimCount, ctx.vcn.prefixZeroCount, ctx.vcn.cntlRepairCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_PREFIX:
        __atomic_store_n(&gPrefixMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
        AMDGPU_LOG("vcn", "vcnctl: S_prefix -> %u", static_cast<uint32_t>(val));
        fill_control_status(ctx, outExtra, outCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_WORKLOAD:
        if (ctx.vcn.lock) IOLockLock(ctx.vcn.lock);
        __atomic_store_n(&gWorkloadSwitch, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
        sync_workload_mask(ctx);
        if (ctx.vcn.lock) IOLockUnlock(ctx.vcn.lock);
        AMDGPU_LOG("vcn", "vcnctl: S_workload -> %u", static_cast<uint32_t>(val));
        fill_control_status(ctx, outExtra, outCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_VT_ENABLE:
        __atomic_store_n(&gVtBootLatched, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gVtEnabled, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
        AMDGPU_LOG("vcn", "vcnctl: S_vt_enable -> %u", static_cast<uint32_t>(val));
        fill_control_status(ctx, outExtra, outCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_VT_XPC_MMAP:
        garnet_webkit::set_vt_xpc_mmap(val != 0ull);
        AMDGPU_LOG("vcn", "vcnctl: S_vt_xpc_mmap -> %u", static_cast<uint32_t>(val));
        fill_control_status(ctx, outExtra, outCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_VCN_PROBE:
        return run_synthetic_probe(ctx, static_cast<uint32_t>(val), outExtra, outCount);
    case GARNET_VCNCTL_APP_SEL_STATS:
        n1c_app_sel_stats(val != 0ull, outExtra, outCount);
        return kIOReturnSuccess;
    case GARNET_VCNCTL_VT_DENY_ADD:
    case GARNET_VCNCTL_VT_DENY_REM:
    case GARNET_VCNCTL_VT_DENY_CLEAR:
    case GARNET_VCNCTL_VT_DENY_LIST: {
        if (outExtra) for (uint32_t i = 0; i < outCount; ++i) outExtra[i] = 0ull;
        uint32_t code = vcnctl::kDenyOk;
        if (sub == GARNET_VCNCTL_VT_DENY_ADD) {
            code = vcnctl::vt_deny_add(gVtDenySlots, val);
            if (outExtra && outCount > 4) outExtra[4] = val;
            if (code == vcnctl::kDenyOk) AMDGPU_LOG("vcn", "vtdeny: ADDED key %#llx (count=%u)", val, vcnctl::vt_deny_count(gVtDenySlots));
        } else if (sub == GARNET_VCNCTL_VT_DENY_REM) {
            code = vcnctl::vt_deny_remove(gVtDenySlots, val);
            if (outExtra && outCount > 4) outExtra[4] = val;
            if (code == vcnctl::kDenyOk) AMDGPU_LOG("vcn", "vtdeny: REMOVED key %#llx (count=%u)", val, vcnctl::vt_deny_count(gVtDenySlots));
        } else if (sub == GARNET_VCNCTL_VT_DENY_CLEAR) {
            code = vcnctl::vt_deny_clear(gVtDenySlots);
            AMDGPU_LOG("vcn", "vtdeny: CLEARED");
        } else {
            for (uint32_t i = 0; i < GARNET_VT_DENY_PER_PAGE; ++i) {
                const uint32_t idx = static_cast<uint32_t>(val) * GARNET_VT_DENY_PER_PAGE + i;
                if (outExtra && outCount > 4u + i)
                    outExtra[4u + i] = idx < GARNET_VT_DENY_MAX ? __atomic_load_n(&gVtDenySlots[idx], __ATOMIC_ACQUIRE) : 0ull;
            }
        }
        if (outExtra) {
            if (outCount > 0) outExtra[0] = code;
            if (outCount > 1) outExtra[1] = vcnctl::vt_deny_count(gVtDenySlots);
            if (outCount > 2) outExtra[2] = sub;
            if (outCount > 3) outExtra[3] = GARNET_VT_DENY_MAX;
        }
        return code == vcnctl::kDenyFull ? kIOReturnNoSpace : kIOReturnSuccess;
    }
    default:
        return kIOReturnBadArgument;
    }
}

} // namespace amdgpu::vcn5
