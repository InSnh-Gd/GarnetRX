// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.

#include "dcn_internal.hpp"
#include "GarnetDisplayNub.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/garnet_display_vm.h"
#include "amd/native_disp.h"
#include "dcn41_fams2_runtime_pure.h"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "dcn41_regs.h"

#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>

namespace rdna4dcn {

DcnState gDcnInstances[garnet_inst::kMaxGarnetGpus];
DcnState &gDcn = gDcnInstances[0];

rdna4lr_ro gLrInstances[garnet_inst::kMaxGarnetGpus] {};
rdna4lr_ro &gLr = gLrInstances[0];

static inline uint32_t dcn_gpu_slot(const GarnetDriver *owner) {
    if (!owner) return 0u;
    const uint32_t idx = owner->gpuInstanceIndex();
    return idx < garnet_inst::kMaxGarnetGpus ? idx : 0u;
}

uint32_t lr_rreg(void *ctx, uint32_t absDword) {
    return amdgpu::RREG32(*static_cast<amdgpu::DeviceContext *>(ctx), absDword);
}

uint64_t now_ns() {
    uint64_t ticks = mach_absolute_time();
    uint64_t ns = 0ull;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
}

volatile uint32_t gMultiDisplayLatch = rdna4hdmiauto::kLatchUnset;

bool multiDisplayLatchedOn() {
    uint32_t state = __atomic_load_n(&gMultiDisplayLatch, __ATOMIC_ACQUIRE);
    if (state == rdna4hdmiauto::kLatchUnset) {
        uint32_t multiVal = 1u, legacyVal = 1u;
        const bool multiFound = PE_parse_boot_argn("garnet-multi-display", &multiVal, sizeof(multiVal));
        const bool legacyFound = PE_parse_boot_argn("garnet-dual-display", &legacyVal, sizeof(legacyVal));
        const uint32_t latched = rdna4hdmiauto::multi_display_latch_value(
            multiFound, multiVal, legacyFound, legacyVal);
        uint32_t expected = rdna4hdmiauto::kLatchUnset;
        if (__atomic_compare_exchange_n(&gMultiDisplayLatch, &expected, latched,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
            !rdna4hdmiauto::multi_display_latch_is_on(latched)) {
            RDNA4LOG("multi-display: boot-arg %s=0 disabled automatic secondary displays",
                     multiFound ? "garnet-multi-display" : "garnet-dual-display");
        }
        state = __atomic_load_n(&gMultiDisplayLatch, __ATOMIC_ACQUIRE);
    }
    return rdna4hdmiauto::multi_display_latch_is_on(state);
}

bool dualDisplayLatchedOn() {
    return multiDisplayLatchedOn();
}

volatile uint32_t gDmLatch = RDNA4DM_LATCH_UNSET;

bool dm_latched_on() {
    uint32_t state = __atomic_load_n(&gDmLatch, __ATOMIC_ACQUIRE);
    if (state == RDNA4DM_LATCH_UNSET) {
        uint32_t v = 0u;
        const bool present = PE_parse_boot_argn("garnet-dmubcmd", &v, sizeof(v));
        const bool dualOn = dualDisplayLatchedOn();
        const bool eff = rdna4hdmiauto::dmub_cmd_effective(present, v, dualOn);
        const uint32_t latched = eff ? RDNA4DM_LATCH_ON : RDNA4DM_LATCH_OFF;
        uint32_t expected = RDNA4DM_LATCH_UNSET;
        if (__atomic_compare_exchange_n(&gDmLatch, &expected, latched,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            RDNA4LOG("dmubcmd: boot-arg garnet-dmubcmd %s (dual=%u) -> %s",
                     present ? (v == 0u ? "=0" : (v == 1u ? "=1" : "!=1")) : "absent",
                     dualOn ? 1u : 0u,
                     eff ? "enabled" : "off");
        }
        state = __atomic_load_n(&gDmLatch, __ATOMIC_ACQUIRE);
    }
    return rdna4dm_latch_is_on(state);
}

uint32_t dcn_rreg(void *ctx, uint32_t regDword) {
    auto *st = static_cast<DcnState *>(ctx);
    dcn41_allow_note_read(&st->allow);
    const uint32_t val = amdgpu::RREG32(*st->dev, regDword);
    if (__builtin_expect(val == 0xFFFFFFFFu, 0)) {
        (void)amdgpu::pcie_check_mmio_val(*st->dev, regDword, val);
    }
    return val;
}

bool dcn_display_txn_ok(const char *reason) {
    if (rdna4displaytxn::held()) return true;
    static uint32_t rejectLogCount = 0u;
    if (__atomic_fetch_add(&rejectLogCount, 1u, __ATOMIC_RELAXED) < 8u) {
        RDNA4LOG("dcn: refused %s without active display transaction", reason);
    }
    return false;
}

void dcn_wreg(void *ctx, uint32_t regDword, uint32_t regVal) {
    auto *st = static_cast<DcnState *>(ctx);
    if (!dcn_display_txn_ok("register write")) return;
    if (!dcn41_allow_write(&st->allow, regDword, regVal, st->tag)) {
        const char *detail = nullptr;
        const int code = dcn41_allow_classify(regDword, st->allow.mmio_dwords, nullptr, &detail);
        RDNA4LOG("dcn: blocked write %#010x=%#010x tag=%s reason=%s (%s)",
                 regDword, regVal, st->tag, dcn41_allow_reason_name(code),
                 detail ? detail : "none");
        return;
    }
    amdgpu::WREG32(*st->dev, regDword, regVal);
}

void dcn_udelay(void *ctx, uint32_t microsecs) {
    (void)ctx;
    IODelay(microsecs);
}

int lit_otg() {
    if (!gDcn.armed) return -1;
    for (uint32_t pipe = 0u; pipe < DCN41_NUM_PIPES; ++pipe) {
        bool active = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        if (dcn41_otg_get_active_size(&gDcn.d, pipe, &active, &width, &height) == DCN41_OK && active) {
            return static_cast<int>(pipe);
        }
    }
    return -1;
}

bool dcn_has_lit_otg_or_hpd(GarnetDriver *drv,
                            bool *anyLitOtgOut,
                            uint32_t *hpdSenseMaskOut) {
    if (anyLitOtgOut) *anyLitOtgOut = false;
    if (hpdSenseMaskOut) *hpdSenseMaskOut = 0u;
    if (!drv) return false;
    auto *dev = drv->deviceContext();
    if (!dev || !dev->rmmio) return false;

    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;
    bool anyLitOtg = false;
    for (uint32_t otg = 0u; otg < DCN41_NUM_PIPES; ++otg) {
        const uint32_t ctrl = drv->mmioRead32(dmuSeg2 + rdna4aux::kOtgControl0 + otg * rdna4aux::kOtgStride);
        if (ctrl != 0xFFFFFFFFu && (ctrl & (1u | (1u << 16))) != 0u) {
            anyLitOtg = true;
            break;
        }
    }
    uint32_t hpdMask = 0u;
    for (uint32_t pin = 0u; pin < rdna4hpd::kMaxHpdPins; ++pin) {
        const uint32_t hpdVal = drv->mmioRead32(dmuSeg2 + rdna4hpd::hpd_status_reg(pin));
        if (hpdVal != 0xFFFFFFFFu && rdna4hpd::hpd_sense_connected(hpdVal)) {
            hpdMask |= (1u << pin);
        }
    }
    if (anyLitOtgOut) *anyLitOtgOut = anyLitOtg;
    if (hpdSenseMaskOut) *hpdSenseMaskOut = hpdMask;
    return rdna4fbprimary::dcn_discovery_has_display_candidate(anyLitOtg, hpdMask);
}

namespace {

IOService *retain_unique_primary_fb(IOPCIDevice *pci) {
    OSIterator *iter = pci->getChildIterator(gIOServicePlane);
    if (!iter) return nullptr;
    IOService *found = nullptr;
    while (OSObject *obj = iter->getNextObject()) {
        auto *svc = OSDynamicCast(IOService, obj);
        if (svc && svc->metaCast("AMDGarnetPrimaryFramebuffer") && svc->getProvider() == pci) {
            if (found) {
                found->release();
                found = nullptr;
                break;
            }
            found = svc;
            found->retain();
        }
    }
    iter->release();
    return found;
}

IOLock *gDalClockLock = nullptr;
rdna4dal::ClockSnapshot gDalClockCache {};
volatile uint32_t gDalClockValid = 0u;

IOLock *ensure_dal_clock_lock() {
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *created = IOLockAlloc();
        if (created &&
            !OSCompareAndSwapPtr(nullptr, created, reinterpret_cast<void *volatile *>(&gDalClockLock))) {
            IOLockFree(created);
        }
        lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    }
    return lk;
}

bool set_u32_prop(OSDictionary &dict, const char *key, uint32_t val) {
    // Store as 64-bit OSNumber so bit-31 flags (e.g. PMFW RawCount 0x80000002)
    // are not sign-extended by ioreg.
    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(val), 64);
    if (!num) return false;
    const bool ok = dict.setObject(key, num);
    num->release();
    return ok;
}

bool append_dal_clock_entry(OSDictionary &root,
                            const rdna4dal::SnapshotClock &meta,
                            const rdna4dal::ClockSnapshotRow &row) {
    OSDictionary *entry = OSDictionary::withCapacity(5);
    OSArray *freqs = OSArray::withCapacity(row.count);
    bool ok = (entry != nullptr) && (freqs != nullptr);
    for (uint32_t idx = 0u; ok && idx < row.count; ++idx) {
        OSNumber *khz = OSNumber::withNumber(row.kHz[idx], 32);
        ok = (khz != nullptr) && freqs->setObject(khz);
        if (khz) khz->release();
    }
    if (ok) {
        ok = entry->setObject("LevelsKHz", freqs) &&
             set_u32_prop(*entry, "RawCount", row.rawCount) &&
             set_u32_prop(*entry, "FineGrained", row.fineGrained);
        if (ok && meta.id != rdna4dal::kClkDppclk) {
            ok = set_u32_prop(*entry, "DcMaxKHz", row.dcMaxKHz) &&
                 set_u32_prop(*entry, "RawDcMax", row.rawDcMax);
        }
        if (ok) ok = root.setObject(meta.name, entry);
    }
    if (freqs) freqs->release();
    if (entry) entry->release();
    return ok;
}

} // namespace

uint32_t dpConnectorSnapshot(uint32_t connector, rdna4_dpcd_snapshot *out, uint64_t deadlineUs) {
    if (!out) return RDNA4_AUX_INVALID;
    *out = {};
    out->version = RDNA4_DPCD_VERSION;
    out->size = sizeof(*out);
    out->connector = connector;
    out->status = RDNA4_AUX_UNAVAILABLE;

    auto *pci = gDcn.owner ? OSDynamicCast(IOPCIDevice, gDcn.owner->getProvider()) : nullptr;
    if (!pci) return out->status;

    const uint64_t pciRegId = pci->getRegistryEntryID();
    rdna4_dpcd_request req { RDNA4_DPCD_VERSION, sizeof(req), connector, 0u, pciRegId, deadlineUs };
    const uint64_t startUs = now_ns() / 1000u;
    const uint32_t reqCheck = rdna4_dpcd_validate(&req, pciRegId, startUs);
    if (reqCheck != RDNA4_AUX_OK) return out->status = reqCheck;

    IOService *fbSvc = retain_unique_primary_fb(pci);
    if (!fbSvc) return out->status;

    if (const OSSymbol *fnSym = OSSymbol::withCString(RDNA4_DPCD_FUNCTION)) {
        const IOReturn rc = fbSvc->callPlatformFunction(fnSym, false, &req, out, nullptr, nullptr);
        fnSym->release();
        if (rc != kIOReturnSuccess) out->status = RDNA4_AUX_UNAVAILABLE;
    } else {
        out->status = RDNA4_AUX_UNAVAILABLE;
    }
    fbSvc->release();

    const bool badHeader = (out->version != RDNA4_DPCD_VERSION || out->size != sizeof(*out) ||
                            out->pciRegistryId != pciRegId || out->connector != connector ||
                            out->status > RDNA4_AUX_UNAVAILABLE || out->sampledUs >= deadlineUs);
    const bool badPayload = (out->status == RDNA4_AUX_OK &&
                             (!out->generation || out->aux >= 4u || out->hpd >= 4u ||
                              out->sampledUs < startUs || (now_ns() / 1000u) >= deadlineUs));
    if (badHeader || badPayload) {
        out->status = RDNA4_AUX_INVALID;
    }
    return out->status;
}

uint32_t dpBoundSnapshot(uint32_t dp, uint32_t dig, uint32_t otg,
                         rdna4_bound_snapshot *out, uint64_t deadlineUs) {
    if (!out) return RDNA4_AUX_INVALID;
    *out = {};
    out->version = 1u;
    out->size = sizeof(*out);
    out->binding = RDNA4_BIND_INVALID;
    out->link.status = RDNA4_AUX_UNAVAILABLE;

    auto *pci = gDcn.owner ? OSDynamicCast(IOPCIDevice, gDcn.owner->getProvider()) : nullptr;
    if (!pci) return out->link.status;

    const uint64_t startUs = now_ns() / 1000u;
    rdna4_bound_request req { 1u, sizeof(req), dp, dig, otg, 0u, pci->getRegistryEntryID(), deadlineUs };
    const uint32_t reqCheck = rdna4_bound_validate(&req, req.pciRegistryId, startUs);
    if (reqCheck != RDNA4_AUX_OK) return out->link.status = reqCheck;

    IOService *fbSvc = retain_unique_primary_fb(pci);
    if (!fbSvc) return out->link.status;

    if (const OSSymbol *fnSym = OSSymbol::withCString(RDNA4_DPCD_BOUND_FUNCTION)) {
        const IOReturn rc = fbSvc->callPlatformFunction(fnSym, false, &req, out, nullptr, nullptr);
        fnSym->release();
        if (rc != kIOReturnSuccess) out->link.status = RDNA4_AUX_UNAVAILABLE;
    }
    fbSvc->release();

    const auto &lnk = out->link;
    if (lnk.status == RDNA4_AUX_OK) {
        const bool routeMismatch =
            (out->version != 1u || out->size != sizeof(*out) || out->binding != RDNA4_BIND_OK ||
             out->dp != dp || out->dig != dig || out->otg != otg ||
             lnk.version != RDNA4_DPCD_VERSION || lnk.size != sizeof(lnk) ||
             lnk.pciRegistryId != req.pciRegistryId || !lnk.generation ||
             lnk.connector >= RDNA4_DPCD_PORTS || lnk.directDp != 1u ||
             (lnk.connectorObj & 0xfffff0ffu) != 0x3013u ||
             lnk.aux >= 4u || lnk.hpd >= 4u || rdna4_binding_encoder(lnk.encoderObj) != dig ||
             ((out->beControl >> 28) & 7u) != lnk.hpd || (out->beControl & 7u) != 0u ||
             ((out->beControl >> 8) & 0x7fu) != (1u << dp) ||
             (out->feControl & 7u) != otg || (out->feControl & 0x100000u) != 0u ||
             lnk.sampledUs < startUs || lnk.sampledUs >= deadlineUs ||
             (now_ns() / 1000u) >= deadlineUs ||
             (out->phyMux & 3u) != 0u || (out->portType & 1u) != 0u);
        if (routeMismatch) out->link.status = RDNA4_AUX_INVALID;
    }
    return out->link.status;
}

static rdna4dp::SinkLink dpObserveBound(void *, const rdna4dp::AuxRoute &route) {
    rdna4_bound_snapshot snap {};
    const uint32_t xport = dpBoundSnapshot(route.dp, route.dig, route.otg, &snap, now_ns() / 1000u + 50000u);
    const auto &raw = snap.link;
    rdna4dp::SinkLink decoded {};

    if (xport == RDNA4_AUX_OK) {
        decoded = rdna4dp::decodeDpcd(raw.config, sizeof(raw.config), raw.lanes, sizeof(raw.lanes));
    } else if (snap.binding == RDNA4_BIND_CHANGED) {
        decoded.status = rdna4dp::SinkStatus::changed;
    } else if (xport == RDNA4_AUX_BUSY) {
        decoded.status = rdna4dp::SinkStatus::busy;
    } else if (snap.binding != RDNA4_BIND_OK && snap.binding != RDNA4_BIND_TRANSPORT &&
               snap.binding != RDNA4_BIND_INVALID) {
        decoded.status = rdna4dp::SinkStatus::invalidRoute;
    } else {
        switch (xport) {
            case RDNA4_AUX_BUSY: decoded.status = rdna4dp::SinkStatus::busy; break;
            case RDNA4_AUX_DISCONNECTED: decoded.status = rdna4dp::SinkStatus::disconnected; break;
            case RDNA4_AUX_TIMEOUT: decoded.status = rdna4dp::SinkStatus::timeout; break;
            case RDNA4_AUX_SHORT: decoded.status = rdna4dp::SinkStatus::shortRead; break;
            case RDNA4_AUX_DEFER: decoded.status = rdna4dp::SinkStatus::deferred; break;
            case RDNA4_AUX_CHANGED: decoded.status = rdna4dp::SinkStatus::changed; break;
            case RDNA4_AUX_NACK: decoded.status = rdna4dp::SinkStatus::nack; break;
            default: decoded.status = rdna4dp::SinkStatus::unavailable; break;
        }
    }

    if (xport == RDNA4_AUX_OK && decoded.status == rdna4dp::SinkStatus::observed) {
        decoded.connector = raw.connector;
        decoded.aux = raw.aux;
        decoded.hpd = raw.hpd;
        decoded.encoderObj = raw.encoderObj;
    }

    RDNA4LOG("dcn-dpcd-bound: dp=%u be=%u otg=%u conn=%u enc=%#x aux=%u hpd=%u beCtl=%#x feSrc=%#x "
             "phyMux=%#x portType=%#x bind=%u xport=%u sink=%s kbps=%u lanes=%u code=%u cr=%u eq=%u",
             route.dp, route.dig, route.otg, raw.connector, raw.encoderObj, raw.aux, raw.hpd,
             snap.beControl, snap.feControl, snap.phyMux, snap.portType, snap.binding, xport,
             rdna4dp::sinkStatusName(decoded.status), decoded.configuredRateKbps,
             decoded.configuredLanes, decoded.configuredCoding, decoded.clockRecovery, decoded.channelEq);
    return decoded;
}

static const rdna4dp::AuxReader kDpBoundReader {
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, dpObserveBound
};

static bool dpGatherUnbound() {
    bool anyObserved = false;
    const uint64_t deadline = now_ns() / 1000u + 50000u;
    for (uint32_t port = 0u; port < RDNA4_DPCD_PORTS; ++port) {
        rdna4_dpcd_snapshot raw {};
        const uint32_t xport = dpConnectorSnapshot(port, &raw, deadline);
        const rdna4dp::SinkLink decoded = (xport == RDNA4_AUX_OK)
            ? rdna4dp::decodeDpcd(raw.config, sizeof(raw.config), raw.lanes, sizeof(raw.lanes))
            : rdna4dp::SinkLink {};
        RDNA4LOG("dcn-dpcd: conn=%u pci=%llu gen=%llu aux=%u hpd=%u obj=%#x/%#x xport=%u sink=%s "
                 "kbps=%u lanes=%u code=%u cr=%u eq=%u",
                 port, static_cast<unsigned long long>(raw.pciRegistryId),
                 static_cast<unsigned long long>(raw.generation), raw.aux, raw.hpd,
                 raw.connectorObj, raw.encoderObj, xport, rdna4dp::sinkStatusName(decoded.status),
                 decoded.configuredRateKbps, decoded.configuredLanes, decoded.configuredCoding,
                 decoded.clockRecovery, decoded.channelEq);
        anyObserved = anyObserved || (xport == RDNA4_AUX_OK);
        if (xport == RDNA4_AUX_UNAVAILABLE && !raw.pciRegistryId) break;
        if ((now_ns() / 1000u) >= deadline) break;
    }
    return anyObserved;
}

uint32_t dpSnapshot(uint32_t consoleOtg, rdna4dp::Snapshot *out, const rdna4dp::AuxReader *reader) {
    if (!out) return 0u;
    *out = rdna4dp::snapshotWithSink(&gLr, consoleOtg, reader ? reader : &kDpBoundReader);
    if (!reader && out->sink.status != rdna4dp::SinkStatus::observed) {
        (void)dpGatherUnbound();
    }
    return out->status == rdna4dp::Status::ready ? 1u : 0u;
}

uint32_t dpPreflight(uint32_t consoleOtg, const rdna4dp::Timing *target,
                     rdna4dp::Snapshot *source, rdna4dp::Bandwidth *bandwidth,
                     const rdna4dp::AuxReader *reader) {
    if (!source || !bandwidth) return 0u;
    const uint32_t ready = dpSnapshot(consoleOtg, source, reader);
    *bandwidth = rdna4dp::bandwidth(*source, target ? *target : rdna4dp::Timing {});
    return ready;
}

static void dp_log_preflight(uint32_t otg, const rdna4dp::Timing &target, const char *why) {
    rdna4dp::Snapshot snap {};
    rdna4dp::Bandwidth bw {};
    (void)dpPreflight(otg, &target, &snap, &bw);
    RDNA4LOG("dcn-dp %s: st=%s mask=%#x dp=%u otg=%u be=%u phy=%u hpd=%u lanes=%u trained=%u sst=%u "
             "bpc=%u fmt=%u dsc=%u fec=%u/%u kbps=%u code=%u",
             why, rdna4dp::statusName(snap.status), snap.activeMask, snap.dp, snap.otg, snap.dig,
             snap.phy, snap.hpd, snap.lanes, snap.trained, snap.sst, snap.bpc,
             static_cast<uint32_t>(snap.format), snap.dsc, snap.fecEnabled, snap.fecActive,
             snap.rateKbps, snap.coding);
    RDNA4LOG("dcn-dp %s: sink=%s kbps=%u lanes=%u code=%u noTrain=%u cr=%u eq=%u boundRate=%u "
             "conn=%u aux=%u hpd=%u enc=%#x",
             why, rdna4dp::sinkStatusName(snap.sink.status), snap.sink.configuredRateKbps,
             snap.sink.configuredLanes, snap.sink.configuredCoding, snap.sink.trainingDisabled,
             snap.sink.clockRecovery, snap.sink.channelEq, snap.rateFromSinkStatus,
             snap.sink.connector, snap.sink.aux, snap.sink.hpd, snap.sink.encoderObj);
    RDNA4LOG("dcn-dp %s: mode=%ux%u tot=%ux%u pclk=%llu reqBps=%llu capBps=%llu verdict=%s",
             why, target.width, target.height, target.hTotal, target.vTotal,
             static_cast<unsigned long long>(target.pixelHz),
             static_cast<unsigned long long>(bw.requiredBps),
             static_cast<unsigned long long>(bw.payloadBps),
             rdna4dp::decisionName(bw.decision));
}

uint32_t liveRaster(uint32_t *hAct, uint32_t *vAct, uint32_t *hTot, uint32_t *vTot,
                    uint32_t *hFront, uint32_t *hSync, uint32_t *vFront, uint32_t *vSync,
                    uint64_t *pixelClockHz) {
    return rdna4lr_live(&gLr, hAct, vAct, hTot, vTot, hFront, hSync, vFront, vSync, pixelClockHz);
}

void dcn_dal_clear_clock_snapshot() {
    __atomic_store_n(&gDalClockValid, 0u, __ATOMIC_RELEASE);
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    gDalClockCache = {};
    __atomic_store_n(&gDalClockValid, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(lk);
}

bool dcn_dal_clock_snapshot(rdna4dal::ClockSnapshot *out) {
    if (__atomic_load_n(&gDalClockValid, __ATOMIC_ACQUIRE) == 0u) return false;
    IOLock *lk = __atomic_load_n(&gDalClockLock, __ATOMIC_ACQUIRE);
    if (!lk) return false;
    IOLockLock(lk);
    const bool ready = __atomic_load_n(&gDalClockValid, __ATOMIC_ACQUIRE) != 0u;
    if (ready && out) *out = gDalClockCache;
    IOLockUnlock(lk);
    return ready;
}

bool dcn_dal_refresh_clock_snapshot(GarnetDriver *owner, rdna4dal::ClockSnapshot *out) {
    if (dcn_dal_clock_snapshot(out)) return true;
    if (!owner || gLr.state != RDNA4LR_READY || rdna4displaytxn::held_for(0u)) return false;
    publishDalClockSnapshot(owner);
    return dcn_dal_clock_snapshot(out);
}

void publishDalClockSnapshot(GarnetDriver *owner) {
    const auto *dev = owner->deviceContext();
    if (!dev || !dev->smuOnline) {
        RDNA4LOG("dmcub-fw: DAL clock snapshot skipped (SMU offline)");
        return;
    }
    const uint32_t timerWord = dcn41_abs_rd(&gLr.d, rdna4dal::kDchubTimerOffset, 2u);
    if (timerWord == DCN41_BAD_OFFSET) return;

    auto *snap = static_cast<rdna4dal::ClockSnapshot *>(IOMalloc(sizeof(rdna4dal::ClockSnapshot)));
    if (!snap) return;

    if (amdgpu::smu_dal_query_clock_snapshot(*dev, timerWord, *snap) == kIOReturnSuccess) {
        if (IOLock *lk = ensure_dal_clock_lock()) {
            IOLockLock(lk);
            gDalClockCache = *snap;
            __atomic_store_n(&gDalClockValid, 1u, __ATOMIC_RELEASE);
            IOLockUnlock(lk);
        }
        OSDictionary *props = OSDictionary::withCapacity(11);
        bool ok = (props != nullptr) &&
                  set_u32_prop(*props, "UmcChannels", snap->umcChannels) &&
                  set_u32_prop(*props, "Clk0PllReq", snap->references.pllRequest) &&
                  set_u32_prop(*props, "Clk0DpRefDfs", snap->references.dpRefDfs) &&
                  set_u32_prop(*props, "DchubGlobalTimerCntl", snap->references.dchubTimer);
        for (const auto &clk : rdna4dal::kSnapshotClocks) {
            if (!ok) break;
            ok = append_dal_clock_entry(*props, clk, snap->*clk.row);
        }
        if (ok && owner->setProperty("garnet-dal-clock-snapshot", props)) {
            RDNA4LOG("dmcub-fw: published DAL clock snapshot (%u UMC channels)", snap->umcChannels);
        }
        if (props) props->release();
    }
    IOFree(snap, sizeof(rdna4dal::ClockSnapshot));
}

void attach(GarnetDriver *owner) {
    (void)dm_latched_on();                                   // 0.0.625: latch garnet-dmubcmd at start
    (void)dualDisplayLatchedOn();
    (void)odmCombineLatchedOn();
    (void)dpMstLatchedOn();
    (void)hdmiFrlLatchedOn();
    if (!owner) return;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    rdna4lr_ro &lr = gLrInstances[gpuIdx];
    if (lr.state != RDNA4LR_NONE) return;
    amdgpu::DeviceContext *dev = owner->deviceContext();
    if (!dev || !dev->rmmio || dev->rmmioSize == 0) {
        RDNA4LOG("dcn: read-only raster unavailable on gpu=%u (BAR5 unmapped)", gpuIdx);
        return;
    }
    const IpDiscovery &disc = owner->ipDisc();
    IpDiscovery::IpEntry dmu {};
    if (!disc.isValid() || !disc.findIp(IpDiscovery::HwDmu, 0, dmu) || dmu.numBases < DCN41_NUM_SEGS) {
        RDNA4LOG("dcn: read-only raster unavailable on gpu=%u (missing DMU %u segments)", gpuIdx, DCN41_NUM_SEGS);
        return;
    }
    uint32_t seg[DCN41_NUM_SEGS];
    for (uint32_t idx = 0u; idx < DCN41_NUM_SEGS; ++idx) {
        seg[idx] = dmu.bases[idx];
    }
    const uint32_t built = rdna4lr_ro_build(&lr, dev, lr_rreg, seg, static_cast<uint32_t>(dev->rmmioSize / 4));
    RDNA4LOG("dcn: gpu=%u read-only raster %s (rc=%d segs=%08x %08x %08x %08x %08x)",
             gpuIdx, built ? "ready" : "failed", lr.init_rc,
             seg[0], seg[1], seg[2], seg[3], seg[4]);
}

static IOLock *gDcnBindLock { nullptr };
static volatile uint32_t gDcnIrqActive[garnet_inst::kMaxGarnetGpus] {};

static IOLock *ensure_dcn_bind_lock() {
    IOLock *lk = __atomic_load_n(&gDcnBindLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (fresh && !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gDcnBindLock))) {
            IOLockFree(fresh);
        }
        lk = __atomic_load_n(&gDcnBindLock, __ATOMIC_ACQUIRE);
    }
    return lk;
}

static void healed_hpd_quiesce_and_free();

void detach(GarnetDriver *owner) {
    if (!owner) return;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    IOLock *lk = ensure_dcn_bind_lock();
    if (lk) IOLockLock(lk);
    DcnState &st = gDcnInstances[gpuIdx];
    if (st.owner == owner) {
        __atomic_store_n(&st.armed, false, __ATOMIC_SEQ_CST);
        for (uint32_t waitMs = 0u; waitMs < 500u; ++waitMs) {
            if (__atomic_load_n(&gDcnIrqActive[gpuIdx], __ATOMIC_SEQ_CST) == 0u) break;
            IOSleep(1);
        }
        if (__atomic_load_n(&gDcnIrqActive[gpuIdx], __ATOMIC_SEQ_CST) == 0u) {
            bzero(&st, sizeof(st));
            st.initStatus = 0xFFFFFFFFu;
            st.tag = "?";
        }
    }
    gLrInstances[gpuIdx] = rdna4lr_ro{};
    (void)garnet_registry_attach_dcn(gpuIdx, nullptr);
    if (lk) IOLockUnlock(lk);
    if (gpuIdx == 0u) {
        healed_hpd_quiesce_and_free();
    }
}

static uint32_t arm_display_locked(GarnetDriver *owner);

uint32_t bind(GarnetDriver *owner) {
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    if (__atomic_load_n(&gDcnInstances[gpuIdx].armed, __ATOMIC_ACQUIRE)) return 0u;
    IOLock *bindLock = ensure_dcn_bind_lock();
    if (!bindLock) return 1u;
    IOLockLock(bindLock);
    const uint32_t rc = arm_display_locked(owner);
    IOLockUnlock(bindLock);
    return rc;
}

static uint32_t arm_display_locked(GarnetDriver *owner) {
    if (!owner) return 1u;
    const uint32_t gpuIdx = dcn_gpu_slot(owner);
    DcnState &st = gDcnInstances[gpuIdx];
    if (st.armed) return 0u;

    st.owner = owner;
    st.dev = owner->deviceContext();
    if (!st.dev || !st.dev->rmmio || st.dev->rmmioSize == 0) {
        RDNA4LOG("dcn: gpu=%u BAR5 unavailable; display control inactive", gpuIdx);
        return 2u;
    }

    const IpDiscovery &disc = owner->ipDisc();
    if (!disc.isValid()) {
        RDNA4LOG("dcn: gpu=%u IP discovery invalid; display control inactive", gpuIdx);
        return 3u;
    }
    IpDiscovery::IpEntry dmu {};
    if (!disc.findIp(IpDiscovery::HwDmu, 0, dmu) || dmu.numBases < DCN41_NUM_SEGS) {
        RDNA4LOG("dcn: gpu=%u DMU entry missing %u segments; display control inactive", gpuIdx, DCN41_NUM_SEGS);
        return 4u;
    }
    for (uint32_t idx = 0u; idx < DCN41_NUM_SEGS; ++idx) {
        st.seg[idx] = dmu.bases[idx];
    }

    const uint32_t mmioDwords = static_cast<uint32_t>(st.dev->rmmioSize / 4);
    const int allowRc = dcn41_allow_init(&st.allow, st.seg, mmioDwords);
    if (allowRc != DCN41_ALLOW_OK) {
        RDNA4LOG("dcn: gpu=%u allowlist init rejected (%s) segs=%08x %08x %08x %08x %08x dwords=%u",
                 gpuIdx, dcn41_allow_reason_name(allowRc), st.seg[0], st.seg[1], st.seg[2],
                 st.seg[3], st.seg[4], mmioDwords);
        st.initStatus = 5u;
        return 5u;
    }

    const int devRc = dcn41_dev_init(&st.d, &st, dcn_rreg, dcn_wreg, dcn_udelay,
                                     st.seg, mmioDwords, 0u);
    if (devRc != DCN41_OK) {
        RDNA4LOG("dcn: gpu=%u dcn41_dev_init failed (%d)", gpuIdx, devRc);
        st.initStatus = 6u;
        return 6u;
    }

    // Constrain scanout flip targets to the hardware-configured FB MC aperture.
    const uint32_t fbBaseReg = amdgpu::RREG32(*st.dev, st.seg[2] + 0x475u);
    const uint32_t fbTopReg = amdgpu::RREG32(*st.dev, st.seg[2] + 0x476u);
    if (fbTopReg > fbBaseReg) {
        (void)dcn41_dev_set_scanout_window(&st.d,
                                           static_cast<uint64_t>(fbBaseReg) << 24,
                                           (static_cast<uint64_t>(fbTopReg) + 1u) << 24);
    }

    __atomic_store_n(&st.armed, true, __ATOMIC_RELEASE);
    st.initStatus = 0u;
    (void)garnet_registry_attach_dcn(gpuIdx, &st);
    RDNA4LOG("dcn: gpu=%u display layer armed segs=%08x %08x %08x %08x %08x bar5=%u dw allow=%u/%u",
             gpuIdx, st.seg[0], st.seg[1], st.seg[2], st.seg[3], st.seg[4], mmioDwords,
             dcn41_allow_range_count(), dcn41_allow_total_dwords());

    if (gpuIdx == 0u && !st.goldenValid && amdgpu::native_s1b_state().gate == rdna4native::kGateOn) {
        const int activeOtg = lit_otg();
        if (activeOtg >= 0 &&
            dcn41_otg_read_timing(&st.d, static_cast<uint32_t>(activeOtg), &st.golden) == DCN41_OK) {
            st.goldenValid = true;
            RDNA4LOG("dcn: captured boot timing snapshot on OTG %d", activeOtg);
        }
    }
    return 0u;
}

uint32_t otg_reg(uint32_t baseOff, uint32_t pipeIdx) {
    return gDcn.seg[2] + baseOff + 0x80u * pipeIdx;
}

uint32_t hubp_reg(uint32_t baseOff, uint32_t planeIdx) {
    return gDcn.seg[2] + baseOff + 0xdcu * planeIdx;
}

bool ihEntryForGpu(uint32_t gpuIdx, uint32_t clientId, uint32_t srcId, uint32_t srcData0) {
    if (gpuIdx == 0u) {
        return ihEntry(clientId, srcId, srcData0);
    }
    if (clientId != DCN41_IH_CLIENT_DCE) return false;
    if (gpuIdx >= garnet_inst::kMaxGarnetGpus) return true;

    __atomic_fetch_add(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_SEQ_CST);
    DcnState &st = gDcnInstances[gpuIdx];
    if (!__atomic_load_n(&st.armed, __ATOMIC_SEQ_CST)) {
        ++st.dceEntries;
        ++st.dceUnclassified;
        __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
        return true;
    }

    bool fireVbl = false;
    uint32_t vblPipe = 0u;
    bool fireHpd = false;
    uint32_t hpdIdx = 0u;
    bool hpdShort = false;

    {
        rdna4_display_fast_txn lease(true);
        if (!lease.ok) {
            ++st.dceEntries;
            ++st.irqRefusals;
            __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
            return true;
        }
        const struct dcn41_irq evt = dcn41_ih_to_irq(clientId, srcId, srcData0);
        ++st.dceEntries;
        if (evt.kind == DCN41_IRQ_NONE) {
            ++st.dceUnclassified;
            __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);
            return true;
        }
        st.tag = "irqack";
        if (dcn41_irq_ack(&st.d, evt) != DCN41_OK) {
            ++st.ackFailures;
        }
        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK && evt.inst < DCN41_NUM_PIPES) {
            ++st.dceVupdate[evt.inst];
            fireVbl = true;
            vblPipe = evt.inst;
        } else if ((evt.kind == DCN41_IRQ_HPD || evt.kind == DCN41_IRQ_HPD_RX) && evt.inst < DCN41_NUM_HPD) {
            fireHpd = true;
            hpdIdx = evt.inst;
            hpdShort = (evt.kind == DCN41_IRQ_HPD_RX);
        }
    }

    __atomic_fetch_sub(&gDcnIrqActive[gpuIdx], 1u, __ATOMIC_RELEASE);

    // Forward FB notifications strictly outside display lease and active-IRQ counter.
    if (fireVbl) {
        garnet_primary_fb_notify_vbl_for_gpu(gpuIdx, vblPipe);
    }
    if (fireHpd) {
        garnet_primary_fb_notify_hpd_for_gpu(gpuIdx, hpdIdx, hpdShort, true);
    }
    return true;
}

bool ihEntry(uint32_t clientId, uint32_t srcId, uint32_t srcData0) {
    if (clientId != DCN41_IH_CLIENT_DCE) return false;
    if (!gDcn.armed) {
        ++gDcn.dceEntries;
        ++gDcn.dceUnclassified;
        return true;
    }

    bool firePrimaryVbl = false;
    uint32_t primaryVblPipe = 0u;
    bool fireSecondaryVbl = false;
    uint32_t secondaryVblPipe = 0u;
    bool firePrimaryHpd = false;
    uint32_t primaryHpdIdx = 0u;
    bool primaryHpdShort = false;
    bool primaryHpdHigh = false;

    {
        const struct dcn41_irq evt = dcn41_ih_to_irq(clientId, srcId, srcData0);
        rdna4_display_fast_txn lease(true);
        if (!lease.ok) {
            ++gDcn.dceEntries;
            ++gDcn.irqRefusals;
            if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK) {
                uint32_t armedMask = __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE);
                if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
                    armedMask |= rdna4vbl::otg_bit(gDcn.primaryVblOtg);
                }
                if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK) {
                    armedMask |= rdna4vbl::otg_bit(gDcn.srcInst);
                }
                const uint32_t bits = rdna4vbl::ack_recovery_bits_for_refusal(true, evt.inst, armedMask);
                if (bits != 0u) {
                    __atomic_or_fetch(&gDcn.irqAckRecoveryMask, bits, __ATOMIC_ACQ_REL);
                }
            } else if (evt.kind == DCN41_IRQ_HPD || evt.kind == DCN41_IRQ_HPD_RX) {
                __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, true, __ATOMIC_RELEASE);
            } else {
                uint32_t armedMask = __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE);
                if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
                    armedMask |= rdna4vbl::otg_bit(gDcn.primaryVblOtg);
                }
                if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK) {
                    armedMask |= rdna4vbl::otg_bit(gDcn.srcInst);
                }
                const uint32_t bits = rdna4vbl::ack_recovery_bits_for_refusal(false, 0u, armedMask);
                if (bits != 0u) {
                    __atomic_or_fetch(&gDcn.irqAckRecoveryMask, bits, __ATOMIC_ACQ_REL);
                }
                __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, true, __ATOMIC_RELEASE);
            }
            if (gDcn.irqRefusalLogs < 8u) {
                ++gDcn.irqRefusalLogs;
                RDNA4LOG("dcn-irq: skipped ack src=%u data=%08x (display lease busy)", srcId, srcData0);
            }
            return true;
        }

        const uint64_t tsNs = now_ns();
        ++gDcn.dceEntries;
        if (gDcn.firstEntryNs == 0ull) gDcn.firstEntryNs = tsNs;
        gDcn.lastEntryNs = tsNs;

        if (evt.kind == DCN41_IRQ_NONE) {
            ++gDcn.dceUnclassified;
            if (gDcn.logBudget > 0u) {
                --gDcn.logBudget;
                RDNA4LOG("dcn-irq: unclassified DCE src=%u data=%08x", srcId, srcData0);
            }
            return true;
        }

        if (evt.kind < DCN41_IRQ_KIND_COUNT) ++gDcn.dceByKind[evt.kind];
        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK && evt.inst < DCN41_NUM_PIPES) {
            ++gDcn.dceVupdate[evt.inst];
        }
        if (evt.kind == DCN41_IRQ_VSTARTUP && evt.inst < DCN41_NUM_PIPES) {
            ++gDcn.dceVstartup[evt.inst];
        }

        gDcn.tag = "irqack";
        const int ackRc = dcn41_irq_ack(&gDcn.d, evt);
        if (ackRc != DCN41_OK) {
            ++gDcn.ackFailures;
        } else if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK) {
            const uint32_t bit = rdna4vbl::otg_bit(evt.inst);
            if (bit != 0u) {
                __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~bit, __ATOMIC_ACQ_REL);
            }
        }

        if (gDcn.logBudget > 0u) {
            --gDcn.logBudget;
            RDNA4LOG("dcn-irq: kind=%u inst=%u src=%u data=%08x ack=%d seq=%llu ts=%llu",
                     evt.kind, evt.inst, srcId, srcData0, ackRc,
                     static_cast<unsigned long long>(gDcn.dceEntries),
                     static_cast<unsigned long long>(tsNs));
        }

        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK &&
            __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
            evt.inst == gDcn.primaryVblOtg) {
            if (rdna4vbl::record_irq(gDcn.primaryVblStorm, tsNs)) {
                struct dcn41_irq disableEvt { DCN41_IRQ_VUPDATE_NO_LOCK, gDcn.primaryVblOtg };
                __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
                if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & (1u << disableEvt.inst)) == 0u) {
                    gDcn.tag = "vblstorm";
                    (void)dcn41_irq_set(&gDcn.d, disableEvt, false);
                }
                RDNA4LOG("dcn-irq: primary VBL storm tripped (>%u/s on OTG %u); disabled hw IRQ",
                         rdna4vbl::kStormWindowMaxIrqs, disableEvt.inst);
            } else {
                firePrimaryVbl = true;
                primaryVblPipe = evt.inst;
            }
        }

        if (evt.kind == DCN41_IRQ_VUPDATE_NO_LOCK &&
            evt.inst < DCN41_NUM_PIPES &&
            (__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & (1u << evt.inst)) != 0u) {
            if (rdna4vbl::record_irq(gDcn.secondaryVblStorm[evt.inst], tsNs)) {
                struct dcn41_irq disableEvt { DCN41_IRQ_VUPDATE_NO_LOCK, evt.inst };
                __atomic_and_fetch(&gDcn.secondaryVblMask, ~(1u << evt.inst), __ATOMIC_ACQ_REL);
                const bool sharedPrimary =
                    __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
                    evt.inst == gDcn.primaryVblOtg;
                if (!sharedPrimary) {
                    gDcn.tag = "svblstorm";
                    (void)dcn41_irq_set(&gDcn.d, disableEvt, false);
                }
                RDNA4LOG("dcn-irq: secondary VBL storm tripped (>%u/s on OTG %u); disabled hw IRQ",
                         rdna4vbl::kStormWindowMaxIrqs, disableEvt.inst);
            } else {
                fireSecondaryVbl = true;
                secondaryVblPipe = evt.inst;
            }
        }

        if ((evt.kind == DCN41_IRQ_HPD || evt.kind == DCN41_IRQ_HPD_RX) &&
            __atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            evt.inst < DCN41_NUM_HPD &&
            (evt.inst == gDcn.primaryHpdPin ||
             ((__atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) & (1u << evt.inst)) != 0u))) {
            if (ackRc == DCN41_OK) {
                __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
            }
            if (rdna4hpd::record_hpd_irq(gDcn.primaryHpdStorm[evt.inst], tsNs)) {
                struct dcn41_irq offHpd { DCN41_IRQ_HPD, evt.inst };
                struct dcn41_irq offRx { DCN41_IRQ_HPD_RX, evt.inst };
                const uint32_t nextMask =
                    __atomic_and_fetch(&gDcn.primaryHpdMask, ~(1u << evt.inst), __ATOMIC_ACQ_REL);
                if (nextMask == 0u) {
                    __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
                }
                gDcn.tag = "hpdstorm";
                (void)dcn41_irq_set(&gDcn.d, offHpd, false);
                (void)dcn41_irq_set(&gDcn.d, offRx, false);
                RDNA4LOG("dcn-irq: primary HPD storm tripped (>%u/s on HPD %u); disabled hw IRQ",
                         rdna4hpd::kHpdStormMaxIrqs, offHpd.inst);
            } else {
                const uint32_t statusWord = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(evt.inst));
                firePrimaryHpd = true;
                primaryHpdIdx = evt.inst;
                primaryHpdShort = (evt.kind == DCN41_IRQ_HPD_RX);
                primaryHpdHigh = rdna4hpd::hpd_sense_delayed(statusWord);
            }
        }

        if (gDcn.srcEnabled && !gDcn.stormTripped &&
            !__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) == 0u &&
            (gDcn.dceEntries - gDcn.entriesAtEnable) > kDceStormCap) {
            struct dcn41_irq disableSrc { gDcn.srcKind, gDcn.srcInst };
            gDcn.tag = "stormoff";
            (void)dcn41_irq_set(&gDcn.d, disableSrc, false);
            gDcn.srcEnabled = false;
            gDcn.stormTripped = true;
            RDNA4LOG("dcn-irq: cumulative storm guard tripped (%llu > %llu) kind=%u inst=%u",
                     static_cast<unsigned long long>(gDcn.dceEntries - gDcn.entriesAtEnable),
                     static_cast<unsigned long long>(kDceStormCap),
                     disableSrc.kind, disableSrc.inst);
        }
    }

    if (firePrimaryVbl) garnet_primary_fb_notify_vbl(primaryVblPipe);
    if (fireSecondaryVbl) GarnetDisplayNub::notifyHardwareVbl(secondaryVblPipe);
    if (firePrimaryHpd) garnet_primary_fb_notify_hpd(primaryHpdIdx, primaryHpdShort, primaryHpdHigh);
    return true;
}

// ---- the verbs ------------------------------------------------------------------------

static void ensure_dcn_bound() {
    if (gDcn.initStatus == 0xFFFFFFFFu && gDcn.owner) {
        (void)bind(gDcn.owner);
    }
}

uint32_t state(uint64_t selectorArg, uint64_t *replyWords, unsigned replyCap) {
    ensure_dcn_bound();

    const int activeOtg = lit_otg();
    uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
    uint64_t pclkHz = 0ull;
    (void)rdna4lr_live(&gLr, &ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &pclkHz);
    if (activeOtg < 0 || !rdna4lr_dp_clock(&gLr, static_cast<uint32_t>(activeOtg), &pclkHz)) {
        pclkHz = 0ull;
    }
    dp_log_preflight(activeOtg >= 0 ? static_cast<uint32_t>(activeOtg) : rdna4dp::unknown,
                     { ha, va, ht, vt, pclkHz }, "query-current-raster");

    uint32_t frameNum = 0u;
    uint32_t syncStatus = 0u;
    uint32_t rasterPos = 0u;
    if (activeOtg >= 0) {
        const uint32_t pipe = static_cast<uint32_t>(activeOtg);
        (void)dcn41_otg_get_frame_count(&gDcn.d, pipe, &frameNum);
        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, pipe, &irqSt) == DCN41_OK) syncStatus = irqSt.raw;
        struct dcn41_otg_position pos {};
        if (dcn41_otg_get_position(&gDcn.d, pipe, &pos) == DCN41_OK) {
            rasterPos = (pos.vertical_count << 16) | (pos.horizontal_count & 0xFFFFu);
        }
    }

    RDNA4LOG("dcn-state: armed=%d init=%u otg=%d frame=%u gss=%#010x pos=%#010x",
             gDcn.armed ? 1 : 0, gDcn.initStatus, activeOtg, frameNum, syncStatus, rasterPos);
    RDNA4LOG("dcn-state: allow ranges=%u writes=%llu(ok=%llu rej=%llu) reads=%llu "
             "reasons=%llu/%llu/%llu/%llu/%llu lastRej=%#010x(%s)",
             dcn41_allow_range_count(),
             static_cast<unsigned long long>(gDcn.allow.writes_seen),
             static_cast<unsigned long long>(gDcn.allow.allowed),
             static_cast<unsigned long long>(gDcn.allow.refused),
             static_cast<unsigned long long>(gDcn.allow.reads_seen),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_UNARMED]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_WINDOW]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_INDIRECT]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_BLOCK]),
             static_cast<unsigned long long>(gDcn.allow.by_reason[DCN41_ALLOW_RANGE]),
             gDcn.allow.last_refused_abs,
             dcn41_allow_reason_name(static_cast<int>(gDcn.allow.last_refused_reason)));

    for (uint32_t idx = 0u; idx < gDcn.allow.n_allow_samples; ++idx) {
        RDNA4LOG("dcn-state: allow[%u] seq=%u %#010x=%#010x tag=%s",
                 idx, gDcn.allow.allow[idx].seq, gDcn.allow.allow[idx].abs_dword,
                 gDcn.allow.allow[idx].value, gDcn.allow.allow[idx].tag);
    }
    for (uint32_t idx = 0u; idx < gDcn.allow.n_refuse_samples; ++idx) {
        RDNA4LOG("dcn-state: refuse[%u] seq=%u %#010x=%#010x tag=%s reason=%s",
                 idx, gDcn.allow.refuse[idx].seq, gDcn.allow.refuse[idx].abs_dword,
                 gDcn.allow.refuse[idx].value, gDcn.allow.refuse[idx].tag,
                 dcn41_allow_reason_name(static_cast<int>(gDcn.allow.refuse[idx].reason)));
    }

    const uint64_t spanNs = (gDcn.lastEntryNs > gDcn.firstEntryNs)
        ? (gDcn.lastEntryNs - gDcn.firstEntryNs)
        : 0ull;
    RDNA4LOG("dcn-state: ih=%llu unclass=%llu rej=%llu ackErr=%llu span=%lluns "
             "vstart=%llu vupd=%llu pflip=%llu hpd=%llu hpdrx=%llu vline0=%llu outbox=%llu",
             static_cast<unsigned long long>(gDcn.dceEntries),
             static_cast<unsigned long long>(gDcn.dceUnclassified),
             static_cast<unsigned long long>(gDcn.irqRefusals),
             static_cast<unsigned long long>(gDcn.ackFailures),
             static_cast<unsigned long long>(spanNs),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VSTARTUP]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_PFLIP]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_HPD]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_HPD_RX]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_VLINE0]),
             static_cast<unsigned long long>(gDcn.dceByKind[DCN41_IRQ_DMCUB_OUTBOX]));
    RDNA4LOG("dcn-state: vupd=[%llu,%llu,%llu,%llu] vstart=[%llu,%llu,%llu,%llu] "
             "src=%u(k=%u,i=%u) storm=%u priVbl=%u(otg=%u,storm=%u) secVbl=%#x ackRec=%#x",
             static_cast<unsigned long long>(gDcn.dceVupdate[0]),
             static_cast<unsigned long long>(gDcn.dceVupdate[1]),
             static_cast<unsigned long long>(gDcn.dceVupdate[2]),
             static_cast<unsigned long long>(gDcn.dceVupdate[3]),
             static_cast<unsigned long long>(gDcn.dceVstartup[0]),
             static_cast<unsigned long long>(gDcn.dceVstartup[1]),
             static_cast<unsigned long long>(gDcn.dceVstartup[2]),
             static_cast<unsigned long long>(gDcn.dceVstartup[3]),
             gDcn.srcEnabled ? 1u : 0u, gDcn.srcKind, gDcn.srcInst,
             gDcn.stormTripped ? 1u : 0u, gDcn.primaryVblEnabled ? 1u : 0u,
             gDcn.primaryVblOtg, gDcn.primaryVblStorm.tripped ? 1u : 0u,
             __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gDcn.irqAckRecoveryMask, __ATOMIC_ACQUIRE));

    rdna4det::HubpUnderflowSnapshot hubpUf {};
    if (gDcn.armed && gDcn.dev && gDcn.dev->rmmio) {
        rdna4det::Hw detHw {};
        detHw.cookie = &gDcn;
        detHw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
            auto *st = static_cast<DcnState *>(c);
            const uint32_t absDw = st->seg[2] + off;
            if (!st->dev || !st->dev->rmmio || absDw >= (st->dev->rmmioSize / 4u)) {
                return 0xFFFFFFFFu;
            }
            return dcn_rreg(st, absDw);
        };
        rdna4fams2rt::DcnVmFaultSnapshot dcnVmFlt {};
        if (selectorArg == 2ull) {
            rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
            if (lease.ok) {
                detHw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
                    auto *st = static_cast<DcnState *>(c);
                    const uint32_t absDw = st->seg[2] + off;
                    if (!st->dev || !st->dev->rmmio || absDw >= (st->dev->rmmioSize / 4u)) {
                        return false;
                    }
                    const uint64_t refBefore = st->allow.refused;
                    st->tag = "hubpuf";
                    dcn_wreg(st, absDw, val);
                    return st->allow.refused == refBefore;
                };
                hubpUf = rdna4det::read_active_hubp_underflows(detHw, /*clear=*/true);
                (void)rdna4fams2rt::read_dcn_vm_fault_status(detHw, &dcnVmFlt, /*clear=*/true);
            } else {
                hubpUf = rdna4det::read_active_hubp_underflows(detHw, /*clear=*/false);
                (void)rdna4fams2rt::read_dcn_vm_fault_status(detHw, &dcnVmFlt, /*clear=*/false);
            }
        } else {
            hubpUf = rdna4det::read_active_hubp_underflows(detHw, /*clear=*/false);
            (void)rdna4fams2rt::read_dcn_vm_fault_status(detHw, &dcnVmFlt, /*clear=*/false);
        }
        RDNA4LOG("dcn-state: hubp-underflow active=%#x uf=%#x clr=%#x flags=[%u,%u,%u,%u]",
                 static_cast<unsigned>(hubpUf.activeMask),
                 static_cast<unsigned>(hubpUf.underflowMask),
                 static_cast<unsigned>(hubpUf.clearedMask),
                 static_cast<unsigned>(hubpUf.flags[0]),
                 static_cast<unsigned>(hubpUf.flags[1]),
                 static_cast<unsigned>(hubpUf.flags[2]),
                 static_cast<unsigned>(hubpUf.flags[3]));

        const uint32_t mmhubPf = amdgpu::display_vm_read_mmhub_fault_status();
        RDNA4LOG("dcn-state: vm-fault mmhub=%#x dcn=%#x(st=%#x vmid=%u tr=%u lvl=%u pipe=%u) addr=%#llx",
                 mmhubPf, dcnVmFlt.status,
                 dcnVmFlt.status & 0xFFFFu,
                 (dcnVmFlt.status >> 16) & 0xFu,
                 (dcnVmFlt.status >> 20) & 0xFu,
                 (dcnVmFlt.status >> 24) & 0x3u,
                 (dcnVmFlt.status >> 26) & 0xFu,
                 static_cast<unsigned long long>(dcnVmFlt.addr));
    }

    if (selectorArg == 1ull) {
        struct dcn41_allow_state probe {};
        const uint32_t dwords = static_cast<uint32_t>(gDcn.dev ? gDcn.dev->rmmioSize / 4 : 0);
        const int initRc = dcn41_allow_init(&probe, gDcn.seg, dwords);
        const uint32_t legalAddr = gDcn.seg[2] + 0x1b88u;
        const uint32_t smuAddr = 0x00016282u;
        const uint32_t indAddr = 0x0000000eu;
        const uint32_t strayAddr = 0x0000a000u;
        const bool okLegal = dcn41_allow_write(&probe, legalAddr, 0u, "selftest");
        const bool okSmu = dcn41_allow_write(&probe, smuAddr, 0u, "selftest");
        const bool okInd = dcn41_allow_write(&probe, indAddr, 0u, "selftest");
        const bool okStray = dcn41_allow_write(&probe, strayAddr, 0u, "selftest");
        RDNA4LOG("dcn-selftest: rc=%s legal=%u smu=%u ind=%u stray=%u allow=%llu ref=%llu(%llu/%llu/%llu)",
                 dcn41_allow_reason_name(initRc), okLegal ? 1u : 0u, okSmu ? 1u : 0u,
                 okInd ? 1u : 0u, okStray ? 1u : 0u,
                 static_cast<unsigned long long>(probe.allowed),
                 static_cast<unsigned long long>(probe.refused),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_INDIRECT]),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_BLOCK]),
                 static_cast<unsigned long long>(probe.by_reason[DCN41_ALLOW_RANGE]));
        if (replyWords && replyCap > 12u) {
            replyWords[12] = (okLegal ? 1ull : 0ull) | (okSmu ? 2ull : 0ull) |
                             (okInd ? 4ull : 0ull) | (okStray ? 8ull : 0ull);
        }
    }

    if (replyWords) {
        const uint64_t fields[12] = {
            gDcn.armed ? 1ull : 0ull,
            gDcn.initStatus,
            static_cast<uint64_t>(static_cast<int64_t>(activeOtg)),
            frameNum,
            syncStatus,
            gDcn.dceEntries,
            gDcn.dceByKind[DCN41_IRQ_VSTARTUP],
            gDcn.dceByKind[DCN41_IRQ_VUPDATE_NO_LOCK],
            spanNs,
            gDcn.allow.allowed,
            gDcn.allow.refused,
            (static_cast<uint64_t>(gDcn.srcEnabled) << 8) |
                (static_cast<uint64_t>(gDcn.srcKind) << 4) |
                static_cast<uint64_t>(gDcn.srcInst),
        };
        for (unsigned idx = 0u; idx < 12u && idx < replyCap; ++idx) {
            replyWords[idx] = fields[idx];
        }
        if (replyCap > 13u) {
            replyWords[13] = rdna4det::pack_hubp_underflow_word(hubpUf);
        }
    }
    return gDcn.armed ? 0u : (gDcn.initStatus == 0xFFFFFFFFu ? 1u : gDcn.initStatus);
}

bool primaryVblIrqSet(GarnetDriver *owner, uint32_t otg, bool enable) {
    if (otg >= DCN41_NUM_PIPES) return false;
    if (enable) {
        if (!owner || !owner->interruptsArmed()) return false;
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
        (void)rdna4vbl::prepare_storm_for_enable(gDcn.primaryVblStorm, true);
        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && gDcn.primaryVblOtg == otg) {
            return true;
        }
    } else {
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
        if (!__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) return true;
    }

    auto vupdateSharedByPeer = [](uint32_t pipe) -> bool {
        if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & (1u << pipe)) != 0u) return true;
        if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK && gDcn.srcInst == pipe) {
            return true;
        }
        return false;
    };

    for (uint32_t retry = 0u; retry < rdna4vbl::kVblLeaseMaxRetries; ++retry) {
        rdna4_display_fast_txn lease(false);
        if (!lease.ok) {
            const uint32_t waitUs = rdna4vbl::vbl_irq_lease_retry_wait_us(retry);
            if (waitUs >= 1000u) IOSleep(waitUs / 1000u);
            else if (waitUs > 0u) IODelay(waitUs);
            continue;
        }

        if (enable) {
            if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && gDcn.primaryVblOtg != otg) {
                const uint8_t oldPipe = gDcn.primaryVblOtg;
                __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
                if (!vupdateSharedByPeer(oldPipe)) {
                    gDcn.tag = "pvbloff";
                    (void)dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, oldPipe }, false);
                }
            }
            rdna4vbl::reset_storm(gDcn.primaryVblStorm);
            if (!vupdateSharedByPeer(otg)) {
                gDcn.tag = "pvblon";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(otg) }, true);
                if (rc != DCN41_OK) return false;
            }
            __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~rdna4vbl::otg_bit(otg), __ATOMIC_ACQ_REL);
            gDcn.primaryVblOtg = static_cast<uint8_t>(otg);
            __atomic_store_n(&gDcn.primaryVblEnabled, true, __ATOMIC_RELEASE);
            return true;
        }

        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
            const uint8_t curPipe = gDcn.primaryVblOtg;
            __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
            __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~rdna4vbl::otg_bit(curPipe), __ATOMIC_ACQ_REL);
            if (!vupdateSharedByPeer(curPipe)) {
                gDcn.tag = "pvbloff";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, curPipe }, false);
                return rc == DCN41_OK;
            }
        }
        return true;
    }

    RDNA4LOG("dcn-vbl: primaryVblIrqSet(otg=%u, en=%u) lease timeout", otg, enable ? 1u : 0u);
    return false;
}

bool secondaryVblIrqSet(GarnetDriver *owner, uint32_t otg, bool enable) {
    if (otg >= DCN41_NUM_PIPES) return false;
    const uint32_t bit = 1u << otg;
    if (enable) {
        if (!owner || !owner->interruptsArmed()) return false;
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
        (void)rdna4vbl::prepare_storm_for_enable(gDcn.secondaryVblStorm[otg], true);
        if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & bit) != 0u) {
            return true;
        }
    } else {
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
        if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & bit) == 0u) return true;
    }

    auto vupdateSharedByPeer = [](uint32_t pipe) -> bool {
        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE) && pipe == gDcn.primaryVblOtg) {
            return true;
        }
        if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK && gDcn.srcInst == pipe) {
            return true;
        }
        return false;
    };

    for (uint32_t retry = 0u; retry < rdna4vbl::kVblLeaseMaxRetries; ++retry) {
        rdna4_display_fast_txn lease(false);
        if (!lease.ok) {
            const uint32_t waitUs = rdna4vbl::vbl_irq_lease_retry_wait_us(retry);
            if (waitUs >= 1000u) IOSleep(waitUs / 1000u);
            else if (waitUs > 0u) IODelay(waitUs);
            continue;
        }

        if (enable) {
            rdna4vbl::reset_storm(gDcn.secondaryVblStorm[otg]);
            if (!vupdateSharedByPeer(otg)) {
                gDcn.tag = "svblon";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(otg) }, true);
                if (rc != DCN41_OK) return false;
            }
            __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~rdna4vbl::otg_bit(otg), __ATOMIC_ACQ_REL);
            __atomic_or_fetch(&gDcn.secondaryVblMask, bit, __ATOMIC_ACQ_REL);
            return true;
        }

        if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & bit) != 0u) {
            __atomic_and_fetch(&gDcn.secondaryVblMask, ~bit, __ATOMIC_ACQ_REL);
            __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~rdna4vbl::otg_bit(otg), __ATOMIC_ACQ_REL);
            if (!vupdateSharedByPeer(otg)) {
                gDcn.tag = "svbloff";
                const int rc = dcn41_irq_set(
                    &gDcn.d, dcn41_irq { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(otg) }, false);
                return rc == DCN41_OK;
            }
        }
        return true;
    }

    RDNA4LOG("dcn-vbl: secondaryVblIrqSet(otg=%u, en=%u) lease timeout", otg, enable ? 1u : 0u);
    return false;
}

bool recoverVupdateAckUnderTxn(uint32_t pipeIdx, bool verifyPending) {
    const uint32_t bit = rdna4vbl::otg_bit(pipeIdx);
    if (bit == 0u) return false;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
    if (!rdna4displaytxn::held()) return false;

    bool shouldAck = rdna4vbl::ack_recovery_pending(
        __atomic_load_n(&gDcn.irqAckRecoveryMask, __ATOMIC_ACQUIRE), pipeIdx);
    if (verifyPending || shouldAck) {
        struct dcn41_otg_irq_status irqSt {};
        if (dcn41_otg_irq_status(&gDcn.d, pipeIdx, &irqSt) != DCN41_OK) {
            return false;
        }
        if (!shouldAck && irqSt.vupdate_no_lock_int_en && irqSt.vupdate_no_lock_int_status) {
            shouldAck = true;
        }
    }
    if (!shouldAck) return false;

    struct dcn41_irq evt { DCN41_IRQ_VUPDATE_NO_LOCK, static_cast<uint8_t>(pipeIdx) };
    gDcn.tag = "irqrecov";
    if (dcn41_irq_ack(&gDcn.d, evt) == DCN41_OK) {
        __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~bit, __ATOMIC_ACQ_REL);
        if (verifyPending) {
            RDNA4LOG("dcn-irq: cleared latched VUPDATE_NO_LOCK on OTG %u", pipeIdx);
        }
        return true;
    }
    return false;
}

bool vupdateHealNeeded() {
    return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) &&
           (__atomic_load_n(&gDcn.irqAckRecoveryMask, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE));
}

uint32_t healLatchedVupdateBeforeRelease(HealedHpdBatch *hpdOut) {
    if (hpdOut) {
        hpdOut->count = 0u;
        hpdOut->vblOtgMask = 0u;
    }
    if (!vupdateHealNeeded() || !rdna4displaytxn::held()) return 0u;

    uint32_t recovered = 0u;
    const uint32_t pendMask = __atomic_load_n(&gDcn.irqAckRecoveryMask, __ATOMIC_ACQUIRE);
    if (pendMask != 0u) {
        uint32_t armedMask = __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE)) {
            armedMask |= rdna4vbl::otg_bit(gDcn.primaryVblOtg);
        }
        if (gDcn.srcEnabled && gDcn.srcKind == DCN41_IRQ_VUPDATE_NO_LOCK) {
            armedMask |= rdna4vbl::otg_bit(gDcn.srcInst);
        }
        uint32_t workMask = 0u, orphanMask = 0u;
        rdna4vbl::ack_recovery_split_armed(pendMask, armedMask, &workMask, &orphanMask);
        if (orphanMask != 0u) {
            __atomic_and_fetch(&gDcn.irqAckRecoveryMask, ~orphanMask, __ATOMIC_ACQ_REL);
        }
        for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
            const uint32_t bit = rdna4vbl::otg_bit(p);
            if ((workMask & bit) == 0u) continue;
            if (recoverVupdateAckUnderTxn(p, false)) {
                ++recovered;
                if (hpdOut) hpdOut->vblOtgMask |= bit;
            }
        }
    }

    if (__atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE)) {
            uint32_t armedMask = __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE);
            if (gDcn.primaryHpdPin < DCN41_NUM_HPD) {
                armedMask |= (1u << gDcn.primaryHpdPin);
            }
            gDcn.tag = "hpdheal";
            for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
                if ((armedMask & (1u << p)) == 0u) continue;
                const uint32_t st = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(p));
                if (st != 0xffffffffu && (st & rdna4hpd::kHpdAnyIrqStatusMask) != 0u) {
                    const uint8_t pin = static_cast<uint8_t>(p);
                    if (hpdOut && hpdOut->count < 4u) {
                        HealedHpdEvent &ev = hpdOut->events[hpdOut->count++];
                        ev.pin = pin;
                        ev.isShortPulse = ((st & rdna4hpd::kHpdRxIntStatusMask) != 0u) &&
                                          ((st & rdna4hpd::kHpdIntStatusMask) == 0u);
                        ev.senseHigh = rdna4hpd::hpd_sense_delayed(st);
                    }
                    (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin });
                    (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin });
                    ++recovered;
                }
            }
        }
        __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
    }
    return recovered;
}

namespace {

IOLock           *gHealedHpdLock       { nullptr };
thread_call_t     gHealedHpdCall       { nullptr };
uint32_t          gHealedHpdMask       { 0u };
uint32_t          gHealedVblMask       { 0u };
bool              gHealedHpdScheduled  { false };
volatile uint32_t gHealedHpdStopping   { 0u };
int               gHealedHpdDrainEvent { 0 };

IOLock *ensure_healed_hpd_lock() {
    IOLock *lk = __atomic_load_n(&gHealedHpdLock, __ATOMIC_ACQUIRE);
    if (lk) return lk;
    IOLock *created = IOLockAlloc();
    if (!created) return nullptr;
    if (!OSCompareAndSwapPtr(nullptr, created, &gHealedHpdLock)) {
        IOLockFree(created);
    }
    return __atomic_load_n(&gHealedHpdLock, __ATOMIC_ACQUIRE);
}

// Asynchronous dispatch so healed HPD and VBL events never call framebuffer/timer
// callbacks while a caller of displayGateEnd(), dispProgramFlip(), or
// primaryHpdRecoverAckAll() holds fFbLock, gNubLock, or an IOFramebuffer gate.
void healed_hpd_dispatch_cb(thread_call_param_t, thread_call_param_t) {
    IOLock *lk = __atomic_load_n(&gHealedHpdLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    for (;;) {
        IOLockLock(lk);
        if (__atomic_load_n(&gHealedHpdStopping, __ATOMIC_SEQ_CST) != 0u ||
            (gHealedHpdMask == 0u && gHealedVblMask == 0u)) {
            gHealedHpdScheduled = false;
            IOLockWakeup(lk, &gHealedHpdDrainEvent, false);
            IOLockUnlock(lk);
            return;
        }
        const uint32_t hpdMask = gHealedHpdMask;
        const uint32_t vblMask = gHealedVblMask;
        gHealedHpdMask = 0u;
        gHealedVblMask = 0u;
        IOLockUnlock(lk);

        if (vblMask != 0u) {
            const bool priEn = __atomic_load_n(&gDcn.primaryVblEnabled, __ATOMIC_ACQUIRE);
            const uint32_t priOtg = gDcn.primaryVblOtg;
            const uint32_t secMask = __atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE);
            for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
                const uint32_t bit = rdna4vbl::otg_bit(p);
                if ((vblMask & bit) == 0u) continue;
                rdna4disp_notify_vbl(p);
                if (priEn && p == priOtg) {
                    garnet_primary_fb_notify_vbl(p);
                }
                if ((secMask & bit) != 0u) {
                    GarnetDisplayNub::notifyHardwareVbl(p);
                }
            }
        }

        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            bool isShort = false;
            bool senseHigh = false;
            bool sawLow = false;
            if (!rdna4hpd::decode_healed_hpd_slot(hpdMask, p, &isShort, &senseHigh, &sawLow)) {
                continue;
            }
            if (sawLow && senseHigh) {
                garnet_primary_fb_notify_hpd(p, false, false);
            }
            garnet_primary_fb_notify_hpd(p, isShort, senseHigh);
        }
    }
}

} // namespace

static void healed_hpd_quiesce_and_free() {
    __atomic_store_n(&gHealedHpdStopping, 1u, __ATOMIC_SEQ_CST);
    IOLock *lk = __atomic_load_n(&gHealedHpdLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    gHealedHpdMask = 0u;
    gHealedVblMask = 0u;
    while (gHealedHpdScheduled) {
        if (gHealedHpdCall && thread_call_cancel(gHealedHpdCall)) {
            gHealedHpdScheduled = false;
            break;
        }
        (void)IOLockSleep(lk, &gHealedHpdDrainEvent, THREAD_UNINT);
    }
    thread_call_t call = gHealedHpdCall;
    gHealedHpdCall = nullptr;
    IOLockUnlock(lk);
    if (call) {
        (void)thread_call_free(call);
    }
}

void dispatchHealedVblMask(uint32_t otgMask) {
    const uint32_t validMask = otgMask & rdna4vbl::kAllOtgMask;
    if (validMask == 0u || __atomic_load_n(&gHealedHpdStopping, __ATOMIC_ACQUIRE) != 0u) return;
    for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
        if ((validMask & rdna4vbl::otg_bit(p)) != 0u) {
            rdna4disp_notify_vbl(p);
        }
    }
    IOLock *lk = ensure_healed_hpd_lock();
    if (!lk) return;
    IOLockLock(lk);
    if (__atomic_load_n(&gHealedHpdStopping, __ATOMIC_SEQ_CST) != 0u) {
        IOLockUnlock(lk);
        return;
    }
    if (!gHealedHpdCall) {
        gHealedHpdCall = thread_call_allocate(&healed_hpd_dispatch_cb, nullptr);
    }
    if (!gHealedHpdCall) {
        IOLockUnlock(lk);
        return;
    }
    gHealedVblMask |= validMask;
    if (!gHealedHpdScheduled) {
        gHealedHpdScheduled = true;
        (void)thread_call_enter(gHealedHpdCall);
    }
    IOLockUnlock(lk);
}

void dispatchHealedHpdEvents(const HealedHpdBatch &batch) {
    const uint32_t validVbl = batch.vblOtgMask & rdna4vbl::kAllOtgMask;
    if ((batch.count == 0u && validVbl == 0u) ||
        __atomic_load_n(&gHealedHpdStopping, __ATOMIC_ACQUIRE) != 0u) {
        return;
    }
    for (uint32_t p = 0u; validVbl != 0u && p < DCN41_NUM_PIPES; ++p) {
        if ((validVbl & rdna4vbl::otg_bit(p)) != 0u) {
            rdna4disp_notify_vbl(p);
        }
    }
    IOLock *lk = ensure_healed_hpd_lock();
    if (!lk) return;

    IOLockLock(lk);
    if (__atomic_load_n(&gHealedHpdStopping, __ATOMIC_SEQ_CST) != 0u) {
        IOLockUnlock(lk);
        return;
    }
    if (!gHealedHpdCall) {
        gHealedHpdCall = thread_call_allocate(&healed_hpd_dispatch_cb, nullptr);
    }
    if (!gHealedHpdCall) {
        IOLockUnlock(lk);
        return;
    }
    uint32_t merged = gHealedHpdMask;
    for (uint32_t i = 0u; i < batch.count && i < DCN41_NUM_HPD; ++i) {
        const HealedHpdEvent &ev = batch.events[i];
        merged = rdna4hpd::coalesce_healed_hpd_word(merged, ev.pin, ev.isShortPulse, ev.senseHigh);
    }
    gHealedHpdMask = merged;
    gHealedVblMask |= validVbl;
    if ((gHealedHpdMask != 0u || gHealedVblMask != 0u) && !gHealedHpdScheduled) {
        gHealedHpdScheduled = true;
        (void)thread_call_enter(gHealedHpdCall);
    }
    IOLockUnlock(lk);
}

void primaryVblRecoverAckIfNeeded(uint32_t otg) {
    if (otg >= DCN41_NUM_PIPES) return;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    bool healed = false;
    {
        rdna4_display_fast_txn lease(false);
        if (!lease.ok) return;
        healed = recoverVupdateAckUnderTxn(otg, true);
    }
    if (healed) {
        dispatchHealedVblMask(rdna4vbl::otg_bit(otg));
    }
}

bool primaryHpdIrqSet(GarnetDriver *owner, uint32_t hpd, bool enable) {
    if (hpd >= DCN41_NUM_HPD) return false;
    uint32_t allDestMask = 0u;
    for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
        allDestMask |= rdna4hpd::hpd_interrupt_dest_mask(p);
    }

    if (enable) {
        if (!owner || !owner->interruptsArmed()) return false;
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && bind(owner) != 0u) return false;
        if (__atomic_load_n(&gDcn.primaryHpdStorm[hpd].tripped, __ATOMIC_ACQUIRE)) return false;
        uint32_t eligibleMask = 0u;
        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            if (!__atomic_load_n(&gDcn.primaryHpdStorm[p].tripped, __ATOMIC_ACQUIRE)) {
                eligibleMask |= (1u << p);
            }
        }
        if (__atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            (__atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) == eligibleMask)) {
            const uint32_t routeVal = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::kSeg2HpdInterruptDest);
            if (routeVal != 0xffffffffu && (routeVal & allDestMask) == 0u) {
                gDcn.primaryHpdPin = static_cast<uint8_t>(hpd);
                return true;
            }
        }
    } else {
        if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
        if (!__atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE) == 0u) {
            return true;
        }
    }

    for (uint32_t retry = 0u; retry < 25u; ++retry) {
        rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
        if (!lease.ok) {
            IODelay(100u);
            continue;
        }

        if (enable) {
            // Route all 4 HPD pins (0..3) to host IH instead of firmware DMCUB
            // so hotplug on ports 1..3 (after headless boot or dual-display) delivers IH IRQs.
            const uint32_t destReg = gDcn.seg[2] + rdna4hpd::kSeg2HpdInterruptDest;
            const uint32_t beforeDest = dcn_rreg(&gDcn, destReg);
            uint32_t afterDest = beforeDest;
            if (beforeDest != 0xffffffffu && (beforeDest & allDestMask) != 0u) {
                gDcn.tag = "phpdrt";
                dcn_wreg(&gDcn, destReg, beforeDest & ~allDestMask);
                afterDest = dcn_rreg(&gDcn, destReg);
            }
            const bool routedHost = (afterDest != 0xffffffffu) && ((afterDest & allDestMask) == 0u);
            RDNA4LOG("dcn-hpd: HPD[0..3] dest %#010x->%#010x host=%u primary=%u",
                     beforeDest, afterDest, routedHost ? 1u : 0u, hpd);

            uint32_t armedMask = 0u;
            for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
                if (__atomic_load_n(&gDcn.primaryHpdStorm[p].tripped, __ATOMIC_ACQUIRE)) {
                    continue;
                }
                rdna4hpd::reset_hpd_storm(gDcn.primaryHpdStorm[p]);
                const uint8_t pin = static_cast<uint8_t>(p);
                gDcn.tag = "phpdon";
                if (dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, true) != DCN41_OK) {
                    continue;
                }
                gDcn.tag = "phpdrx";
                if (dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin }, true) != DCN41_OK) {
                    gDcn.tag = "phpdoff";
                    (void)dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, false);
                    continue;
                }
                armedMask |= (1u << p);
            }
            if (armedMask == 0u) {
                return false;
            }
            __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
            __atomic_store_n(&gHealedHpdStopping, 0u, __ATOMIC_RELEASE);
            gDcn.primaryHpdPin = static_cast<uint8_t>(hpd);
            __atomic_store_n(&gDcn.primaryHpdMask, armedMask, __ATOMIC_RELEASE);
            __atomic_store_n(&gDcn.primaryHpdEnabled, true, __ATOMIC_RELEASE);
            return true;
        }

        const uint8_t pin = static_cast<uint8_t>(hpd);
        const uint32_t nextMask =
            __atomic_and_fetch(&gDcn.primaryHpdMask, ~(1u << pin), __ATOMIC_ACQ_REL);
        if (nextMask == 0u) {
            __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
        }
        gDcn.tag = "phpdoff";
        const int rc1 = dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin }, false);
        const int rc2 = dcn41_irq_set(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin }, false);
        return (rc1 == DCN41_OK) && (rc2 == DCN41_OK);
    }

    RDNA4LOG("dcn-hpd: primaryHpdIrqSet(hpd=%u, en=%u) lease timeout", hpd, enable ? 1u : 0u);
    return false;
}

void primaryHpdRecoverAck(uint32_t hpd) {
    if (hpd != 0xFFFFFFFFu && hpd >= DCN41_NUM_HPD) return;
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;

    uint32_t preMask = __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE);
    if (hpd < DCN41_NUM_HPD) {
        preMask |= (1u << hpd);
    }
    if (gDcn.primaryHpdPin < DCN41_NUM_HPD &&
        __atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE)) {
        preMask |= (1u << gDcn.primaryHpdPin);
    }
    bool needLease = __atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE);
    if (!needLease) {
        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            if ((preMask & (1u << p)) == 0u) continue;
            const uint32_t st = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(p));
            if (st != 0xffffffffu && (st & rdna4hpd::kHpdAnyIrqStatusMask) != 0u) {
                needLease = true;
                break;
            }
        }
    }
    if (!needLease) return;

    HealedHpdBatch batch {};
    {
        rdna4_display_txn lease(rdna4peer::kLeaseLocalDisplay);
        if (!lease.ok) return;

        uint32_t scanMask = __atomic_load_n(&gDcn.primaryHpdMask, __ATOMIC_ACQUIRE);
        if (hpd < DCN41_NUM_HPD) {
            scanMask |= (1u << hpd);
        }
        if (gDcn.primaryHpdPin < DCN41_NUM_HPD &&
            __atomic_load_n(&gDcn.primaryHpdEnabled, __ATOMIC_ACQUIRE)) {
            scanMask |= (1u << gDcn.primaryHpdPin);
        }

        const bool recoveryFlagged = __atomic_load_n(&gDcn.hpdAckRecoveryNeeded, __ATOMIC_ACQUIRE);
        gDcn.tag = "hpdrecov";
        for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
            if ((scanMask & (1u << p)) == 0u) continue;
            const uint32_t st = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(p));
            const bool latched = (st != 0xffffffffu && (st & rdna4hpd::kHpdAnyIrqStatusMask) != 0u);
            if (!latched && !(recoveryFlagged && p == hpd)) continue;
            const uint8_t pin = static_cast<uint8_t>(p);
            if (latched && batch.count < 4u) {
                HealedHpdEvent &ev = batch.events[batch.count++];
                ev.pin = pin;
                ev.isShortPulse = ((st & rdna4hpd::kHpdRxIntStatusMask) != 0u) &&
                                  ((st & rdna4hpd::kHpdIntStatusMask) == 0u);
                ev.senseHigh = rdna4hpd::hpd_sense_delayed(st);
            }
            (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD, pin });
            (void)dcn41_irq_ack(&gDcn.d, dcn41_irq { DCN41_IRQ_HPD_RX, pin });
        }
        __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
    }

    if (batch.count > 0u) {
        dispatchHealedHpdEvents(batch);
    }
}

void primaryHpdRecoverAckAll() {
    primaryHpdRecoverAck(0xFFFFFFFFu);
}

void primaryHpdShutdown() {
    healed_hpd_quiesce_and_free();
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    for (uint32_t p = 0u; p < DCN41_NUM_HPD; ++p) {
        (void)primaryHpdIrqSet(nullptr, p, false);
    }
    __atomic_store_n(&gDcn.primaryHpdMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
}

void s3ResetHwIrqCache(GarnetDriver *owner) {
    // D3cold / BACO resets all DCN VBL/HPD IRQ enable & routing registers to 0.
    // Clear software enable caches so post-S3 primaryVblIrqSet / primaryHpdIrqSet
    // / secondaryVblIrqSet reprogram hardware unconditionally instead of early-returning.
    __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.secondaryVblMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.primaryHpdEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.primaryHpdMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.irqAckRecoveryMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.hpdAckRecoveryNeeded, false, __ATOMIC_RELEASE);
    rdna4vbl::reset_storm(gDcn.primaryVblStorm);
    for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
        rdna4vbl::reset_storm(gDcn.secondaryVblStorm[p]);
    }
    for (uint32_t h = 0u; h < DCN41_NUM_HPD; ++h) {
        rdna4hpd::reset_hpd_storm(gDcn.primaryHpdStorm[h]);
    }
    if (owner && __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
        const auto *dev = owner->deviceContext();
        if (dev && dev->vramMcBase != 0ull && owner->bar0Limit != 0ull) {
            (void)dcn41_dev_set_scanout_window(&gDcn.d, dev->vramMcBase, owner->bar0Limit);
        }
    }
}

void primaryVblShutdown() {
    if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return;
    primaryHpdShutdown();
    for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
        if ((__atomic_load_n(&gDcn.secondaryVblMask, __ATOMIC_ACQUIRE) & (1u << p)) != 0u) {
            (void)secondaryVblIrqSet(nullptr, p, false);
        }
    }
    __atomic_store_n(&gDcn.secondaryVblMask, 0u, __ATOMIC_RELEASE);
    (void)primaryVblIrqSet(nullptr, gDcn.primaryVblOtg, false);
    __atomic_store_n(&gDcn.primaryVblEnabled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.irqAckRecoveryMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDcn.armed, false, __ATOMIC_RELEASE);
}

} // namespace rdna4dcn
