#ifndef RDNA4_VMID_POOL_H
#define RDNA4_VMID_POOL_H

#include <stdint.h>

namespace rdna4vmid {

constexpr uint32_t kFirst = 1u;
constexpr uint32_t kLast = 15u;
constexpr uint32_t kSlots = 16u;
constexpr uint32_t kMaxDomains = 8u;
constexpr uint32_t kDomainVcn0 = 0u;
constexpr uint32_t kDomainVcn1 = 1u;
constexpr uint32_t kDomainJpeg = 2u; // MMHUB pool only; the GFXHUB pool uses this slot for GFX
constexpr uint32_t kDomainGfx = 2u;
constexpr uint32_t kDomainCompute = 3u;
// One domain per SDMA user slot: slots finish out of order with respect to each other.
constexpr uint32_t kDomainSdma0 = 4u;
constexpr uint32_t kSdmaDomains = 4u;
constexpr uint32_t kAllVmidsMask      = 0xffffu;
constexpr uint32_t kMesGfxhubVmidMask = 0x00feu; // VMIDs 1..7 owned by MES GFXHUB
constexpr uint32_t kMesMmhubVmidMask  = 0x00feu; // VMIDs 1..7 owned by MES MMHUB
constexpr uint32_t kDcnMmhubVmid      = 15u;     // Dedicated MMHUB VMID for DCN HUBP
constexpr uint32_t kDcnMmhubVmidMask  = 1u << kDcnMmhubVmid;
constexpr uint32_t kMmhubReserved     = 0x80ffu; // VMID 0 (kernel) + 1..7 (MES) + 15 (DCN HUBP) -> VCN uses 8..14
constexpr uint32_t kGfxhubReserved    = 0x01ffu; // VMID 0 (kernel) + 1..7 (MES) + 8 (WS) -> apps use 9..15

constexpr uint32_t usable_mask(uint32_t reservedMask) {
    return kAllVmidsMask & ~(reservedMask | 1u);
}

static_assert((usable_mask(kGfxhubReserved) & kMesGfxhubVmidMask) == 0u,
              "GFXHUB app VMID pool must be disjoint from MES GFXHUB VMIDs");
static_assert((usable_mask(kMmhubReserved) & kMesMmhubVmidMask) == 0u,
              "MMHUB VCN VMID pool must be disjoint from MES MMHUB VMIDs");
static_assert((usable_mask(kMmhubReserved) & kDcnMmhubVmidMask) == 0u,
              "MMHUB VCN VMID pool must be disjoint from dedicated DCN HUBP VMID 15");
static_assert(usable_mask(kMmhubReserved) == 0x7f00u,
              "MMHUB VCN VMID pool must cover exactly VMIDs 8..14");

using FenceReached = bool (*)(void *, uint32_t, uint64_t);
using DetachRoot = bool (*)(void *, uint32_t);
enum class Result { Ok, Busy, Exhausted };

struct Grant {
    uint32_t vmid = 0;
    uint64_t flushSeq = 0;
    bool rebind = false, flush = false, stolen = false;
    uintptr_t prevOwner = 0;
    uint32_t waitDomain = 0;
    uint64_t waitSeq = 0;
};

struct Stats {
    uint32_t reuses = 0, binds = 0, steals = 0, flushes = 0, busy = 0, unbinds = 0, quarantines = 0, reclaims = 0;
};

class Pool {
    struct Slot {
        uintptr_t owner = 0;
        uint64_t pd = 0, boundSeq = 0, flushSeq = 0, age = 0;
        uint64_t fenceSeq[kMaxDomains] {};
        uint32_t inFlight = 0;
        bool pinned = false, quarantined = false, flushPending = false;
        bool fencePending[kMaxDomains] {};
    } slots_[kSlots] {};
    FenceReached reached_ = nullptr;
    DetachRoot detachRoot_ = nullptr;
    void *context_ = nullptr;
    uint32_t reservedMask_ = 1u;
    uint64_t age_ = 0;
    uint32_t starveDomain_ = 0;
    uint64_t starveSeq_ = 0;
    bool starved_ = false;
    Stats stats_ {};

    bool usable(uint32_t vmid) const { return vmid >= kFirst && vmid <= kLast && !(reservedMask_ & (1u << vmid)); }
    void touch(Slot &slot) { slot.age = ++age_; }
    // Detach the owner but keep the submit pins and fences: the work may still be running.
    void quarantineSlot(Slot &slot) {
        slot.owner = 0;
        slot.pd = slot.boundSeq = slot.flushSeq = slot.age = 0;
        slot.flushPending = false;
        slot.pinned = true;
        slot.quarantined = true;
        ++stats_.quarantines;
    }
    bool fencesIdle(Slot &slot, uint32_t *waitDomain = nullptr, uint64_t *waitSeq = nullptr) {
        for (uint32_t domain = 0; domain < kMaxDomains; ++domain) {
            if (!slot.fencePending[domain]) continue;
            if (reached_ && reached_(context_, domain, slot.fenceSeq[domain])) {
                slot.fencePending[domain] = false;
                slot.fenceSeq[domain] = 0;
                continue;
            }
            if (waitDomain) *waitDomain = domain;
            if (waitSeq) *waitSeq = slot.fenceSeq[domain];
            return false;
        }
        return true;
    }
    Result grantNew(uintptr_t owner, uint64_t pd, uint64_t tlbSeq, bool pinGrant, Grant &out) {
        if (detachRoot_ && vmidOf(owner)) return Result::Exhausted;
        if (starved_) {
            if (!reached_ || !reached_(context_, starveDomain_, starveSeq_)) {
                out.waitDomain = starveDomain_;
                out.waitSeq = starveSeq_;
                ++stats_.busy;
                return Result::Busy;
            }
            starved_ = false;
        }
        uint32_t candidate = 0;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
            Slot &slot = slots_[vmid];
            if (usable(vmid) && !slot.owner && !slot.pinned && !slot.quarantined && slot.age < oldest) {
                candidate = vmid;
                oldest = slot.age;
            }
        }
        if (!candidate) {
            for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
                Slot &slot = slots_[vmid];
                if (!usable(vmid) || !slot.owner || slot.pinned || slot.quarantined) continue;
                if (idle(vmid) && slot.age < oldest) {
                    candidate = vmid;
                    oldest = slot.age;
                }
            }
        }
        if (!candidate) {
            uint32_t busyCandidate = 0;
            oldest = UINT64_MAX;
            for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
                Slot &slot = slots_[vmid];
                if (usable(vmid) && slot.owner && !slot.pinned && !slot.quarantined && slot.age < oldest) {
                    busyCandidate = vmid;
                    oldest = slot.age;
                }
            }
            if (!busyCandidate) return Result::Exhausted;
            Slot &slot = slots_[busyCandidate];
            uint32_t domain = 0;
            uint64_t seq = 0;
            const bool retired = fencesIdle(slot, &domain, &seq);
            if (!slot.inFlight && retired) {
                candidate = busyCandidate;
            } else {
                if (!retired) {
                    starved_ = true;
                    starveDomain_ = domain;
                    starveSeq_ = seq;
                    out.waitDomain = domain;
                    out.waitSeq = seq;
                }
                ++stats_.busy;
                return Result::Busy;
            }
        }

        Slot &slot = slots_[candidate];
        const uintptr_t oldOwner = slot.owner;
        if (oldOwner && detachRoot_ && !detachRoot_(context_, candidate)) {
            ++stats_.busy;
            return Result::Busy;
        }
        slot.owner = owner;
        slot.pd = pd;
        slot.boundSeq = 0;
        slot.flushSeq = tlbSeq;
        slot.flushPending = true;
        for (uint32_t domain = 0; domain < kMaxDomains; ++domain) {
            slot.fencePending[domain] = false;
            slot.fenceSeq[domain] = 0;
        }
        slot.inFlight = 0;
        slot.pinned = pinGrant;
        touch(slot);
        out.vmid = candidate;
        out.flushSeq = tlbSeq;
        out.rebind = true;
        out.flush = true;
        out.stolen = oldOwner != 0;
        out.prevOwner = oldOwner;
        ++stats_.binds;
        ++stats_.flushes;
        if (out.stolen) ++stats_.steals;
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
            Slot &other = slots_[vmid];
            if (vmid != candidate && other.owner == owner && !other.pinned && !other.quarantined && idle(vmid)) {
                other = Slot {};
                ++stats_.unbinds;
            }
        }
        return Result::Ok;
    }

public:
    void init(FenceReached cb, void *context, uint32_t reservedMask = 0u, DetachRoot detachRoot = nullptr) {
        for (uint32_t i = 0; i < kSlots; ++i) slots_[i] = Slot {};
        reached_ = cb;
        detachRoot_ = detachRoot;
        context_ = context;
        reservedMask_ = reservedMask | 1u;
        age_ = 0;
        starveDomain_ = 0;
        starveSeq_ = 0;
        starved_ = false;
        stats_ = Stats {};
    }

    bool idle(uint32_t vmid) {
        if (vmid >= kSlots) return true;
        Slot &slot = slots_[vmid];
        if (slot.quarantined) return true;
        if (slot.inFlight) return false;
        return fencesIdle(slot);
    }

    // False while work submitted on a quarantined VMID may still run; it must not change owner then.
    bool quarantineDrained(uint32_t vmid) {
        if (vmid >= kSlots) return false;
        Slot &slot = slots_[vmid];
        return !slot.quarantined || (!slot.inFlight && fencesIdle(slot));
    }

    Result grab(uintptr_t owner, uint64_t pd, uint64_t tlbSeq, Grant &out) {
        out = Grant {};
        if (!owner) return Result::Exhausted;
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
            Slot &slot = slots_[vmid];
            if (!usable(vmid) || slot.owner != owner || slot.pd != pd || slot.quarantined) continue;
            out.vmid = vmid;
            // If a prior grant never completed its initial bind/flush (boundSeq == 0),
            // force a full rebind + TLB flush so hardware CONTEXTn is never left stale.
            if (slot.boundSeq == 0u) {
                out.rebind = true;
                slot.flushPending = true;
                if (tlbSeq > slot.flushSeq) slot.flushSeq = tlbSeq;
            } else if (tlbSeq > slot.boundSeq && (!slot.flushPending || tlbSeq > slot.flushSeq)) {
                slot.flushSeq = tlbSeq;
                slot.flushPending = true;
                ++stats_.flushes;
            }
            out.flushSeq = slot.flushSeq;
            out.flush = slot.flushPending;
            touch(slot);
            ++stats_.reuses;
            return Result::Ok;
        }
        return grantNew(owner, pd, tlbSeq, false, out);
    }

    Result pin(uintptr_t owner, uint64_t pd, uint64_t tlbSeq, Grant &out) {
        out = Grant {};
        if (!owner) return Result::Exhausted;
        return grantNew(owner, pd, tlbSeq, true, out);
    }

    bool flushComplete(uintptr_t owner, uint32_t vmid, uint64_t coveredSeq) {
        if (!owner || vmid < kFirst || vmid > kLast) return false;
        Slot &slot = slots_[vmid];
        if (slot.owner != owner || slot.quarantined || !slot.flushPending || coveredSeq != slot.flushSeq) return false;
        slot.boundSeq = coveredSeq;
        slot.flushPending = false;
        return true;
    }

    void noteFlushed(uintptr_t owner, uint32_t vmid, uint64_t coveredSeq) {
        if (!owner || vmid < kFirst || vmid > kLast) return;
        Slot &slot = slots_[vmid];
        if (slot.owner != owner || slot.quarantined) return;
        if (coveredSeq > slot.boundSeq) slot.boundSeq = coveredSeq;
        if (slot.flushPending && coveredSeq >= slot.flushSeq) slot.flushPending = false;
    }

    uint32_t vmidOf(uintptr_t owner) const {
        if (!owner) return 0;
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid)
            if (usable(vmid) && slots_[vmid].owner == owner && !slots_[vmid].quarantined) return vmid;
        return 0;
    }

    void resetFences() {
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) {
            for (uint32_t domain = 0; domain < kMaxDomains; ++domain) {
                slots_[vmid].fencePending[domain] = false;
                slots_[vmid].fenceSeq[domain] = 0;
            }
        }
        starved_ = false;
        starveDomain_ = 0;
        starveSeq_ = 0;
    }

    bool quarantine(uintptr_t owner, uint32_t vmid) {
        if (!owner || vmid < kFirst || vmid > kLast) return false;
        Slot &slot = slots_[vmid];
        if (slot.owner != owner || slot.quarantined) return false;
        quarantineSlot(slot);
        return true;
    }

    bool quarantineVmid(uint32_t vmid) {
        if (!usable(vmid)) return false;
        Slot &slot = slots_[vmid];
        if (slot.quarantined) return false;
        quarantineSlot(slot);
        return true;
    }

    bool reclaimQuarantined(uint32_t vmid) {
        if (!usable(vmid)) return false;
        Slot &slot = slots_[vmid];
        if (!slot.quarantined) return false;
        slot = Slot {};
        ++stats_.reclaims;
        return true;
    }

    void noteSubmit(uint32_t vmid, uint32_t domain, uint64_t seq) {
        if (vmid < kFirst || vmid > kLast || domain >= kMaxDomains) return;
        Slot &slot = slots_[vmid];
        if (!slot.fencePending[domain] || seq > slot.fenceSeq[domain]) slot.fenceSeq[domain] = seq;
        slot.fencePending[domain] = true;
        touch(slot);
    }

    void beginSubmit(uint32_t vmid) {
        if (vmid >= kFirst && vmid <= kLast && !slots_[vmid].quarantined) ++slots_[vmid].inFlight;
    }
    void endSubmit(uint32_t vmid) {
        if (vmid >= kFirst && vmid <= kLast && slots_[vmid].inFlight) --slots_[vmid].inFlight;
    }

    bool forget(uintptr_t owner, bool force, uint32_t &vmid) {
        vmid = 0;
        if (!owner) return true;
        for (uint32_t i = kFirst; i <= kLast; ++i)
            if (slots_[i].owner == owner && !force && !idle(i)) return false;
        for (uint32_t i = kFirst; i <= kLast; ++i) {
            if (slots_[i].owner != owner) continue;
            if (!vmid) vmid = i;
            slots_[i] = Slot {};
            ++stats_.unbinds;
        }
        return true;
    }

    void unbindAll() {
        for (uint32_t vmid = kFirst; vmid <= kLast; ++vmid) slots_[vmid] = Slot {};
        starved_ = false;
        starveDomain_ = 0;
        starveSeq_ = 0;
    }
    uintptr_t ownerOf(uint32_t vmid) const { return vmid < kSlots ? slots_[vmid].owner : 0; }
    uint32_t usableMask() const { return usable_mask(reservedMask_); }
    bool pinned(uint32_t vmid) const { return vmid < kSlots && slots_[vmid].pinned; }
    bool isQuarantined(uint32_t vmid) const { return vmid >= kFirst && vmid <= kLast && slots_[vmid].quarantined; }
    const Stats &stats() const { return stats_; }
};

}

#endif
