// dcn_multihead.cpp: Kernel glue for DCN 4.01 dynamic 4-head SST pipe allocation,
// 2:1 ODM combine register programming (garnet-odm=1), and DP MST planning (garnet-mst=1).
#include "dcn_multihead.h"
#include "dcn_internal.hpp"
#include "GarnetDriver.hpp"
#include "garnet_display_lease.h"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_smu.h"

namespace rdna4dcn {
namespace {

volatile uint32_t gOdmLatch = rdna4multi::kLatchUnset;
volatile uint32_t gOdmExplicitOff = 0u;
volatile uint32_t gMstLatch = rdna4multi::kLatchUnset;

struct MultiHeadHwCookie {
	const char *tag;
};

uint32_t mh_rd_seg(void *, uint32_t segIdx, uint32_t off) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev || segIdx >= DCN41_NUM_SEGS) {
		return 0xFFFFFFFFu;
	}
	if (segIdx == 2u && off == rdna4multi::kSeg2OdmMemPwrCtrl2Hazard) {
		return 0xFFFFFFFFu;
	}
	const uint32_t absAddr = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absAddr == DCN41_BAD_OFFSET) return 0xFFFFFFFFu;
	return dcn_rreg(&gDcn, absAddr);
}

bool mh_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
	const auto *c = static_cast<const MultiHeadHwCookie *>(cookie);
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev || segIdx >= DCN41_NUM_SEGS) {
		return false;
	}
	if (segIdx == 2u && off == rdna4multi::kSeg2OdmMemPwrCtrl2Hazard) {
		return false;
	}
	if (!dcn_display_txn_ok("multihead register write")) return false;
	// dcn41_abs() is restricted to seg2; resolve seg1/2/3 via dcn41_abs_rd() then enforce dcn41_allow_write().
	const uint32_t absAddr = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absAddr == DCN41_BAD_OFFSET) return false;
	const char *tag = (c && c->tag) ? c->tag : "multihead";
	if (!dcn41_allow_write(&gDcn.allow, absAddr, val, tag)) {
		RDNA4LOG("multihead: REFUSED write seg%u+%#x (abs %#010x) = %#010x", segIdx, off, absAddr, val);
		return false;
	}
	amdgpu::WREG32(*gDcn.dev, absAddr, val);
	return true;
}

uint32_t mh_rd_seg2(void *cookie, uint32_t seg2Off) {
	return mh_rd_seg(cookie, 2u, seg2Off);
}

bool mh_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
	return mh_wr_seg(cookie, 2u, seg2Off, val);
}

void mh_delay_us(void *, uint32_t us) {
	if (us >= 1000u) IOSleep(us / 1000u);
	const uint32_t rem = us % 1000u;
	if (rem > 0u) dcn_udelay(nullptr, rem);
}

} // namespace

bool odmCombineLatchedOn() {
	uint32_t l = __atomic_load_n(&gOdmLatch, __ATOMIC_ACQUIRE);
	if (l == rdna4multi::kLatchUnset) {
		uint32_t v = 0u;
		const bool present = PE_parse_boot_argn("garnet-odm", &v, sizeof(v));
		if (present && v == 0u) {
			__atomic_store_n(&gOdmExplicitOff, 1u, __ATOMIC_RELEASE);
		}
		uint32_t unset = rdna4multi::kLatchUnset;
		__atomic_compare_exchange_n(&gOdmLatch, &unset,
		                            rdna4multi::odm_latch_value(present, v),
		                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		l = __atomic_load_n(&gOdmLatch, __ATOMIC_ACQUIRE);
		if (rdna4multi::odm_latch_is_on(l)) {
			RDNA4LOG("multihead: boot-arg garnet-odm=1: 2:1 ODM combine is ENABLED for this boot");
		}
	}
	return rdna4multi::odm_latch_is_on(l);
}

bool odmCombineAllowed(bool modeRequired) {
	if (odmCombineLatchedOn()) return true;
	return modeRequired && (__atomic_load_n(&gOdmExplicitOff, __ATOMIC_ACQUIRE) == 0u);
}

bool dpMstLatchedOn() {
	uint32_t l = __atomic_load_n(&gMstLatch, __ATOMIC_ACQUIRE);
	if (l == rdna4multi::kLatchUnset) {
		uint32_t v = 1u;
		const bool present = PE_parse_boot_argn("garnet-mst", &v, sizeof(v));
		const uint32_t val = rdna4multi::mst_latch_value(present, v);
		uint32_t unset = rdna4multi::kLatchUnset;
		if (__atomic_compare_exchange_n(&gMstLatch, &unset, val,
		                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
		    !rdna4multi::mst_latch_is_on(val)) {
			RDNA4LOG("multihead: boot-arg garnet-mst=0: DP MST topology/VCPI allocation is DISABLED for this boot");
		}
		l = __atomic_load_n(&gMstLatch, __ATOMIC_ACQUIRE);
	}
	return rdna4multi::mst_latch_is_on(l);
}

namespace {

rdna4multi::MallProfile mall_profile_from_snapshot(GarnetDriver *owner,
                                                   const rdna4dal::ClockSnapshot *snap) {
	const amdgpu::AsicInfo *asic = amdgpu::asic_current();
	if (!asic) return rdna4multi::MallProfile {};

	uint32_t channels = 0u;
	if (snap && snap->umcChannels >= 2u) {
		channels = snap->umcChannels;
	} else if (owner && owner->deviceContext()) {
		const auto *dev = owner->deviceContext();
		channels = rdna4multi::fallback_umc_channels(asic->id, dev->pciDeviceId, dev->pciRevId);
	}
	if (channels < 2u) return rdna4multi::MallProfile {};
	return rdna4multi::query_mall_profile(asic->id, channels);
}

} // namespace

rdna4multi::MultiHeadPlan planMultiHeadTopology(GarnetDriver *owner,
                                                const rdna4multi::DisplayRequest requests[rdna4multi::kMaxDisplays],
                                                uint32_t requestCount,
                                                uint32_t maxDispClkKhz,
                                                uint32_t maxDppClkKhz,
                                                uint32_t compbufSegs) {
	rdna4dal::ClockSnapshot snap {};
	const bool haveSnap = dcn_dal_refresh_clock_snapshot(owner, &snap);
	const uint32_t dispCount = (haveSnap && snap.dispclk.count <= rdna4dal::kDpmMaxLevels) ? snap.dispclk.count : 0u;
	const uint32_t dppCount  = (haveSnap && snap.dppclk.count  <= rdna4dal::kDpmMaxLevels) ? snap.dppclk.count  : 0u;

	rdna4multi::AllocatorConfig cfg {};
	cfg.maxDispClkKhz = rdna4multi::resolve_max_clock_khz(maxDispClkKhz, snap.dispclk.kHz, dispCount, 0u);
	cfg.maxDppClkKhz  = rdna4multi::resolve_max_clock_khz(maxDppClkKhz,  snap.dppclk.kHz,  dppCount,
	                                                      rdna4multi::kSingleDppDefaultMaxClkKhz);
	cfg.allowOdmCombine = odmCombineAllowed(/*modeRequired=*/true);
	cfg.allowMst = dpMstLatchedOn();
	cfg.compbufSegs = compbufSegs;
	cfg.mall = mall_profile_from_snapshot(owner, haveSnap ? &snap : nullptr);
	return rdna4multi::allocate_pipes(requests, requestCount, cfg);
}

bool applyOdmCombine(GarnetDriver *owner, const rdna4multi::OdmCombineRegs &regs, bool modeRequired) {
	if (!owner || !regs.valid) return false;
	if (regs.enableCombine && !odmCombineAllowed(modeRequired)) {
		RDNA4LOG("multihead: refused 2:1 ODM combine on OTG%u (disabled by boot-arg)", regs.otg);
		return false;
	}
	if (bind(owner) != 0u) return false;

	const bool alreadyInTxn = rdna4displaytxn::held_for(0u);
	MultiHeadHwCookie cookie { regs.enableCombine ? "odm-combine-on" : "odm-combine-off" };
	rdna4multi::OdmHw hw {};
	hw.cookie = &cookie;
	hw.rdSeg = mh_rd_seg;
	hw.wrSeg = mh_wr_seg;
	hw.delayUs = mh_delay_us;

	bool ok = false;
	if (alreadyInTxn) {
		ok = rdna4multi::program_odm_combine(hw, regs);
	} else {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) return false;
		ok = rdna4multi::program_odm_combine(hw, regs);
	}
	RDNA4LOG("multihead: ODM %s OTG%u pipe %u+%u -> %s",
	         regs.enableCombine ? "2:1 combine" : "1:1 bypass",
	         regs.otg, regs.primaryPipe, regs.partnerPipe, ok ? "OK" : "FAILED (rolled back)");
	return ok;
}

rdna4det::Status applyMultiHeadCrbPlan(GarnetDriver *owner, const rdna4multi::MultiHeadPlan &plan,
                                       uint32_t deferredCurMask) {
	if (!owner || plan.status != rdna4multi::AllocStatus::Ok || plan.crbPlan.status != rdna4det::kOk) {
		return rdna4det::kSkippedBudget;
	}
	if (bind(owner) != 0u) return rdna4det::kIoError;
	const auto *dev = owner->deviceContext();
	if (!dev) return rdna4det::kIoError;

	amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
	amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
	GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
	if (!txn.ok) return rdna4det::kIoError;

	MultiHeadHwCookie cookie { "multihead-crb" };
	rdna4det::Hw hw {};
	hw.cookie = &cookie;
	hw.rdSeg2 = mh_rd_seg2;
	hw.wrSeg2 = mh_wr_seg2;
	hw.delayUs = mh_delay_us;
	rdna4det::DetDiag diag {};
	const rdna4det::Status st = rdna4det::program_multi_pipe_det(
		hw, plan.crbPlan, rdna4det::kDetPollBudgetUs, &diag, deferredCurMask);
	if (amdgpu::garnet_unplug_diag_enabled() && dev->rmmio) {
		RDNA4LOG("unplug-diag: mh-crb comp=%u det=(%u,%u,%u,%u) defer=%#x st=%u 0de3=%#010x",
		         plan.crbPlan.compbufSegs,
		         plan.crbPlan.detSegs[0], plan.crbPlan.detSegs[1],
		         plan.crbPlan.detSegs[2], plan.crbPlan.detSegs[3],
		         deferredCurMask, static_cast<unsigned>(st),
		         amdgpu::RREG32(*dev, 0x0de3u));
	}
	if (st != rdna4det::kOk) {
		RDNA4LOG("multihead: CRB/DET failed status=%u block=%u phase=%s target=%u raw=%#x->%#x otg=%#x compbuf=%#x",
		         static_cast<unsigned>(st), diag.failedBlock, diag.growPhase ? "grow" : "shrink",
		         diag.targetSegs, diag.rawBefore, diag.rawAfter, diag.otgCtrl, diag.compbufAfter);
	}
	return st;
}

} // namespace rdna4dcn
