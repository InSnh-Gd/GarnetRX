// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDriverIrq.cpp: MSI IOInterruptEventSource setup/teardown on a
// dedicated IOWorkLoop, IH ring draining, CP EOP -> n1c_irq_notify(),
// bounded per-boot UTCL2/VM fault logging, and DCE display IRQ forwarding.

#include "GarnetDriver.hpp"

#include <kern/clock.h>

#include "amd/amdgpu_ih.h"
#include "amd/amdgpu_log.h"
#include "amd/garnet_irq_wait_pure.h"
#include "amd/native_s1c.h"
#include "dcn/dcn.hpp"

namespace {
constexpr uint32_t kIrqSrc0LogLines = 128u;
constexpr uint64_t kIrqPublishIntervalNs = 1000000000ull;

uint64_t irq_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}
} // namespace

bool GarnetDriver::setupInterrupts() {
    if (!pciDevice) return false;

    int msiIndex = -1;
    for (int i = 0; i < 8; ++i) {
        int intrType = 0;
        if (pciDevice->getInterruptType(i, &intrType) != kIOReturnSuccess) break;
        if ((intrType & kIOInterruptTypePCIMessaged) != 0) {
            msiIndex = i;
            break;
        }
    }
    if (msiIndex < 0) {
        RDNA4LOG("irq: no MSI interrupt source found (polled fallback)");
        return false;
    }

    irqWorkLoop = IOWorkLoop::workLoop();
    if (!irqWorkLoop) return false;

    irqSource = IOInterruptEventSource::interruptEventSource(
        this, &GarnetDriver::handleInterruptTrampoline, pciDevice, msiIndex);
    if (!irqSource || irqWorkLoop->addEventSource(irqSource) != kIOReturnSuccess) {
        if (irqSource) { irqSource->release(); irqSource = nullptr; }
        irqWorkLoop->release();
        irqWorkLoop = nullptr;
        return false;
    }

    irqSource->enable();
    __atomic_store_n(&irqArmed, 1u, __ATOMIC_RELEASE);
    RDNA4LOG("irq: armed MSI index %d", msiIndex);
    return true;
}

void GarnetDriver::teardownInterrupts() {
    __atomic_store_n(&irqArmed, 0u, __ATOMIC_RELEASE);
    if (irqSource) {
        irqSource->disable();
        if (irqWorkLoop) irqWorkLoop->removeEventSource(irqSource);
        irqSource->release();
        irqSource = nullptr;
    }
    if (irqWorkLoop) {
        irqWorkLoop->release();
        irqWorkLoop = nullptr;
    }
}

void GarnetDriver::publishInterruptCounters() {
    const uint64_t total    = __atomic_load_n(&irqTotal, __ATOMIC_RELAXED);
    const uint64_t cpEop    = __atomic_load_n(&irqCpEop, __ATOMIC_RELAXED);
    const uint64_t vmFaults = __atomic_load_n(&irqVmFaults, __ATOMIC_RELAXED);
    const uint64_t cpErrors = __atomic_load_n(&irqCpErrors, __ATOMIC_RELAXED);
    const uint64_t dce      = __atomic_load_n(&irqDce, __ATOMIC_RELAXED);
    const uint64_t vcn      = __atomic_load_n(&irqVcn, __ATOMIC_RELAXED);
    const uint64_t sdma     = __atomic_load_n(&irqSdma, __ATOMIC_RELAXED);
    const uint64_t other    = __atomic_load_n(&irqOther, __ATOMIC_RELAXED);
    uint32_t lastFaultClient = 0u;
    uint32_t lastFaultVmid   = 0u;
    uint32_t lastFaultRing   = 0u;
    uint64_t lastFaultData0  = 0ull;
    uint64_t lastFaultData1  = 0ull;
    uint64_t lastFaultCount  = 0ull;
    bool faultSnapConsistent = false;
    for (uint32_t attempt = 0u; attempt < 8u; ++attempt) {
        const uint64_t seq1 = __atomic_load_n(&irqLastFaultSeq, __ATOMIC_ACQUIRE);
        if ((seq1 & 1ull) != 0ull) {
            continue;
        }
        lastFaultClient = __atomic_load_n(&irqLastFaultClient, __ATOMIC_RELAXED);
        lastFaultVmid   = __atomic_load_n(&irqLastFaultVmid, __ATOMIC_RELAXED);
        lastFaultRing   = __atomic_load_n(&irqLastFaultRing, __ATOMIC_RELAXED);
        lastFaultData0  = __atomic_load_n(&irqLastFaultData0, __ATOMIC_RELAXED);
        lastFaultData1  = __atomic_load_n(&irqLastFaultData1, __ATOMIC_RELAXED);
        lastFaultCount  = __atomic_load_n(&irqLastFaultCount, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint64_t seq2 = __atomic_load_n(&irqLastFaultSeq, __ATOMIC_RELAXED);
        if (seq1 == seq2) {
            faultSnapConsistent = true;
            break;
        }
    }
    setProperty("Garnet,IRQArmed", __atomic_load_n(&irqArmed, __ATOMIC_ACQUIRE) != 0u);
    setProperty("Garnet,IRQCount", total, 64);
    setProperty("Garnet,IRQEntries", total, 64);
    setProperty("Garnet,IRQTotal", total, 64);
    setProperty("Garnet,IRQEop", cpEop, 64);
    setProperty("Garnet,IRQCpEop", cpEop, 64);
    setProperty("Garnet,IRQFaults", vmFaults, 64);
    setProperty("Garnet,IRQCPErrors", cpErrors, 64);
    setProperty("Garnet,IRQCpErrors", cpErrors, 64);
    setProperty("Garnet,IRQDce", dce, 64);
    setProperty("Garnet,IRQVcn", vcn, 64);
    setProperty("Garnet,IRQSdma", sdma, 64);
    setProperty("Garnet,IRQOther", other, 64);
    if (faultSnapConsistent) {
        setProperty("Garnet,LastVmFaultClient", lastFaultClient, 32);
        setProperty("Garnet,LastVmFaultVmid", lastFaultVmid, 32);
        setProperty("Garnet,LastVmFaultRing", lastFaultRing, 32);
        setProperty("Garnet,LastVmFaultData0", lastFaultData0, 64);
        setProperty("Garnet,LastVmFaultData1", lastFaultData1, 64);
        setProperty("Garnet,LastVmFaultCount", lastFaultCount, 64);
    }
}

void GarnetDriver::handleInterruptTrampoline(OSObject *target, IOInterruptEventSource *src, int count) {
    GarnetDriver *self = OSDynamicCast(GarnetDriver, target);
    if (self) self->handleInterrupt(src, count);
}

void GarnetDriver::handleInterrupt(IOInterruptEventSource *, int) {
    if (__atomic_load_n(&irqArmed, __ATOMIC_ACQUIRE) == 0u || !bringup.ih.enabled || !devCtx.rmmio) {
        return;
    }

    struct IrqBatch {
        GarnetDriver *self;
        bool          drained;
        bool          wakeWaiters;
        bool          faultOrCpErr;
    } batch { this, false, false, false };

    (void)amdgpu::ih_drain(
        devCtx, bringup.ih,
        [](const amdgpu::IHEntry &entry, void *user) {
            auto *b = static_cast<IrqBatch *>(user);
            GarnetDriver *self = b->self;
            b->drained = true;
            __atomic_fetch_add(&self->irqTotal, 1ull, __ATOMIC_RELAXED);

            const uint8_t clientId = static_cast<uint8_t>(entry.client_id & 0xFFu);
            const uint8_t srcId    = static_cast<uint8_t>(entry.src_id & 0xFFu);

            // 1. Display interrupts (DCE -> VBL / HPD callbacks routed per GPU instance).
            const uint32_t irqGpuIdx = (self->gpuIndex < garnet_inst::kMaxGarnetGpus) ? self->gpuIndex : 0u;
            if (rdna4dcn::ihEntryForGpu(irqGpuIdx, clientId, srcId, entry.src_data[0])) {
                __atomic_fetch_add(&self->irqDce, 1ull, __ATOMIC_RELAXED);
                return;
            }

            // 2. CP EOP (src 181), UTCL2/VM faults (src 0), CP errors (183..185), VCN (src 119).
            if (srcId == 181u) {
                __atomic_fetch_add(&self->irqCpEop, 1ull, __ATOMIC_RELAXED);
                b->wakeWaiters = true;
            } else if (srcId == 0u) {
                __atomic_fetch_add(&self->irqVmFaults, 1ull, __ATOMIC_RELAXED);
                const uint64_t seq = __atomic_fetch_add(&self->irqLastFaultSeq, 1ull, __ATOMIC_ACQ_REL);
                __atomic_store_n(&self->irqLastFaultClient, static_cast<uint32_t>(clientId), __ATOMIC_RELAXED);
                __atomic_store_n(&self->irqLastFaultVmid, static_cast<uint32_t>(entry.vmid), __ATOMIC_RELAXED);
                __atomic_store_n(&self->irqLastFaultRing, static_cast<uint32_t>(entry.ring_id), __ATOMIC_RELAXED);
                __atomic_store_n(&self->irqLastFaultData0, static_cast<uint64_t>(entry.src_data[0]), __ATOMIC_RELAXED);
                __atomic_store_n(&self->irqLastFaultData1, static_cast<uint64_t>(entry.src_data[1]), __ATOMIC_RELAXED);
                __atomic_fetch_add(&self->irqLastFaultCount, 1ull, __ATOMIC_RELAXED);
                __atomic_store_n(&self->irqLastFaultSeq, seq + 2ull, __ATOMIC_RELEASE);
                b->wakeWaiters = true;
                b->faultOrCpErr = true;
                if (__atomic_load_n(&self->irqFaultLogs, __ATOMIC_RELAXED) < kIrqSrc0LogLines) {
                    __atomic_fetch_add(&self->irqFaultLogs, 1u, __ATOMIC_RELAXED);
                    RDNA4LOG("irq: VM fault client=0x%02x vmid=%u ring=%u data0=0x%08x data1=0x%08x",
                             clientId, entry.vmid, entry.ring_id, entry.src_data[0], entry.src_data[1]);
                }
                amdgpu::n1c_handle_utcl2_fault(entry);
            } else if (srcId >= 183u && srcId <= 185u) {
                __atomic_fetch_add(&self->irqCpErrors, 1ull, __ATOMIC_RELAXED);
                b->wakeWaiters = true;
                b->faultOrCpErr = true;
                if (__atomic_load_n(&self->irqFaultLogs, __ATOMIC_RELAXED) < kIrqSrc0LogLines) {
                    __atomic_fetch_add(&self->irqFaultLogs, 1u, __ATOMIC_RELAXED);
                    RDNA4LOG("irq: CP error src=%u client=0x%02x vmid=%u data0=0x%08x",
                             srcId, clientId, entry.vmid, entry.src_data[0]);
                }
            } else if (rdna4native::irqwait::should_wake_on_vcn_iv(clientId, srcId)) {
                __atomic_fetch_add(&self->irqVcn, 1ull, __ATOMIC_RELAXED);
                b->wakeWaiters = true;
            } else if (rdna4native::irqwait::should_wake_on_sdma_iv(clientId, srcId)) {
                __atomic_fetch_add(&self->irqSdma, 1ull, __ATOMIC_RELAXED);
                b->wakeWaiters = true;
            } else {
                __atomic_fetch_add(&self->irqOther, 1ull, __ATOMIC_RELAXED);
            }
        },
        &batch);

    if (batch.wakeWaiters) {
        amdgpu::n1c_irq_notify();
    }

    if (batch.drained) {
        const uint64_t nowNs = irq_now_ns();
        const uint64_t lastNs = __atomic_load_n(&irqPublishLastNs, __ATOMIC_RELAXED);
        if (batch.faultOrCpErr || lastNs == 0ull || (nowNs >= lastNs && nowNs - lastNs >= kIrqPublishIntervalNs)) {
            __atomic_store_n(&irqPublishLastNs, nowNs, __ATOMIC_RELAXED);
            publishInterruptCounters();
        }
    }
}
