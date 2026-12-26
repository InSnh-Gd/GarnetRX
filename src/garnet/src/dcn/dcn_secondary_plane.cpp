// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_secondary_plane.cpp: Kernel secondary display scanout plane allocator,
// allowlist-enforced bringup/rollback driver, and BAR0 write helper.
#include "dcn_secondary_plane.h"
#include "dcn_internal.hpp"
#include "dcn41_dml21_soc.h"
#include "dcn41_hdmi_auto.h"
#include "dcn41_hdmi_auto_pure.h"
#include "garnet_display_lease.h"
#include "../amd/native_disp.h"

namespace rdna4dcn {
namespace {

struct SecPlaneDmlScratch {
	rdna4atom::Board        board;
	rdna4dal::ClockSnapshot clocks;
	rdna4dml::Input         input;
	rdna4dml::Result        result;
};

struct ScopedSecDmlScratch {
	SecPlaneDmlScratch *ptr { nullptr };
	~ScopedSecDmlScratch() {
		if (ptr) IOFree(ptr, sizeof(*ptr));
	}
};

rdna4dml::Link dp_rate_to_dml_link(uint8_t rateCode) {
	switch (rateCode) {
		case 0x06u: return rdna4dml::Link::DpRbr;
		case 0x0au: return rdna4dml::Link::DpHbr;
		case 0x14u: return rdna4dml::Link::DpHbr2;
		case 0x1eu: return rdna4dml::Link::DpHbr3;
		case 0x01u: return rdna4dml::Link::DpUhbr10;
		case 0x04u: return rdna4dml::Link::DpUhbr13_5;
		case 0x02u: return rdna4dml::Link::DpUhbr20;
		default:    return rdna4dml::Link::DpHbr2;
	}
}

struct PlaneSlot {
	SecondaryPlaneInfo     info {};
	GarnetDriver          *owner { nullptr };
	amdgpu::VRAMAllocation allocA {};
	amdgpu::VRAMAllocation allocB {};
	bool                   hasAllocA { false };
	bool                   hasAllocB { false };
};

IOLock *gSecPlaneLock = nullptr;
PlaneSlot gSecSlots[GARNET_DISP_INDEX_MAX] {};

void ensure_sec_lock() {
	if (gSecPlaneLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gSecPlaneLock)) IOLockFree(l);
}

bool sec_hw_ready() {
	return __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) && gDcn.dev != nullptr;
}

uint32_t sec_rd_seg(void *, uint32_t segIdx, uint32_t off) {
	if (!sec_hw_ready() || segIdx >= DCN41_NUM_SEGS || rdna4secplane::is_hazard_seg(segIdx, off)) {
		return 0xFFFFFFFFu;
	}
	const uint32_t absDw = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absDw == DCN41_BAD_OFFSET) return 0xFFFFFFFFu;
	return dcn_rreg(&gDcn, absDw);
}

bool sec_wr_seg(void *, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!sec_hw_ready() || segIdx >= DCN41_NUM_SEGS || rdna4secplane::is_hazard_seg(segIdx, off)) {
		return false;
	}
	if (!dcn_display_txn_ok("secondary plane register write")) return false;
	const uint32_t absDw = dcn41_abs_rd(&gDcn.d, off, segIdx);
	if (absDw == DCN41_BAD_OFFSET) return false;
	if (!dcn41_allow_write(&gDcn.allow, absDw, val, "secplane")) {
		RDNA4LOG("secplane: blocked write seg%u+%#x (abs %#010x) = %#010x",
		         segIdx, off, absDw, val);
		return false;
	}
	amdgpu::WREG32(*gDcn.dev, absDw, val);
	return true;
}

void sec_delay_us(void *, uint32_t us) {
	if (us >= 1000u) IOSleep(us / 1000u);
	const uint32_t rem = us % 1000u;
	if (rem > 0u) dcn_udelay(nullptr, rem);
}

rdna4secplane::PlaneHw make_hw() {
	rdna4secplane::PlaneHw hw {};
	hw.cookie = nullptr;
	hw.rdSeg = sec_rd_seg;
	hw.wrSeg = sec_wr_seg;
	hw.delayUs = sec_delay_us;
	return hw;
}

void zero_vram_bar0(GarnetDriver *owner, uint64_t vramOff, uint64_t bytes) {
	if (!owner || bytes == 0ULL) return;
	uint8_t zeros[1024] {};
	uint64_t done = 0ULL;
	while (done < bytes) {
		const uint64_t rem = bytes - done;
		const size_t chunk = (rem > sizeof(zeros)) ? sizeof(zeros) : static_cast<size_t>(rem);
		if (!owner->vramWrite(vramOff + done, zeros, chunk)) break;
		done += chunk;
	}
}

void read_primary_surface_span(uint32_t primaryPipe, uint64_t *mcOut, uint64_t *bytesOut) {
	*mcOut = 0ULL;
	*bytesOut = 0ULL;
	if (!sec_hw_ready() || primaryPipe >= rdna4secplane::kNumPipes) return;
	const uint32_t hb = primaryPipe * rdna4secplane::kSeg2HubpStride;
	const uint32_t lo = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0PriAddrLo + hb);
	const uint32_t hi = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0PriAddrHi + hb);
	const uint32_t vp = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2Hubp0PriVpDim + hb);
	const uint32_t pitch = sec_rd_seg(nullptr, 2u, rdna4secplane::kSeg2HubpReq0SurfPitch + hb);
	if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu || vp == 0xFFFFFFFFu || pitch == 0xFFFFFFFFu) return;
	const uint64_t mc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | lo;
	const uint32_t h = (vp >> 16) & 0xFFFFu;
	const uint32_t pitchPx = (pitch & 0xFFFFu) + 1u;
	if (mc != 0ULL && h != 0u && pitchPx != 0u) {
		*mcOut = mc;
		*bytesOut = static_cast<uint64_t>(pitchPx) * 4ULL * static_cast<uint64_t>(h);
	}
}

} // namespace

rdna4secplane::Status bringupSecondaryPlane(GarnetDriver *owner,
                                            uint32_t displayIndex,
                                            uint32_t pipe,
                                            uint32_t otg,
                                            uint32_t primaryPipe,
                                            const rdna4edidmodes::DetailedTiming &timing,
                                            uint32_t plannedDetSegs,
                                            SecondaryPlaneInfo *outInfo,
                                            const SecondaryPlaneDmlInput *dmlOpt) {
	if (outInfo) *outInfo = SecondaryPlaneInfo {};
	const int32_t planeDepth = dmlOpt ? dmlOpt->planeDepth : 0;
	if (!owner || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX ||
	    !owner->hasVerifiedBar0() || owner->bar0Phys == 0ULL ||
	    (planeDepth != 0 && planeDepth != 1)) {
		return rdna4secplane::Status::InvalidArgs;
	}
	amdgpu::BringupContext *ctx = owner->bringupContext();
	if (!ctx || bind(owner) != 0u) {
		return rdna4secplane::Status::InvalidArgs;
	}

	rdna4hdmiauto::OtgTimingWords otgWords {};
	if (!rdna4hdmiauto::otg_timing_from_mode(timing, &otgWords)) {
		return rdna4secplane::Status::InvalidArgs;
	}

	const uint32_t pitchPx = rdna4secplane::aligned_pitch_px(timing.width);
	const uint32_t pitchBytes = pitchPx * 4u;
	const uint64_t rawFrameBytes = static_cast<uint64_t>(pitchBytes) * static_cast<uint64_t>(timing.height);
	const uint64_t rawAllocBytes = (rawFrameBytes + (rdna4secplane::kBufferAlignBytes - 1ULL)) &
	                               ~(rdna4secplane::kBufferAlignBytes - 1ULL);
	if (rawAllocBytes == 0ULL || rawAllocBytes > rdna4secplane::kMaxFrameBytes) {
		return rdna4secplane::Status::InvalidArgs;
	}
	const uint64_t desiredAperBytes = rdna4secplane::secondary_aperture_alloc_bytes(
	    rawFrameBytes, timing.height, owner->bar0Limit);

	// Tear down any previous plane occupying this display index first.
	(void)teardownSecondaryPlane(owner, displayIndex);

	amdgpu::VRAMAllocation allocA {};
	amdgpu::VRAMAllocation allocB {};
	uint64_t allocABytes = desiredAperBytes;
	if (!amdgpu::n1c_vram_alloc_excl(*ctx, allocABytes, rdna4secplane::kBufferAlignBytes, &allocA)) {
		const bool retryRaw = (allocABytes > rawAllocBytes);
		allocABytes = rawAllocBytes;
		if (!retryRaw ||
		    !amdgpu::n1c_vram_alloc_excl(*ctx, allocABytes, rdna4secplane::kBufferAlignBytes, &allocA)) {
			RDNA4LOG("secplane: index=%u VRAM allocA (%llu B) failed",
			         displayIndex, static_cast<unsigned long long>(allocABytes));
			return rdna4secplane::Status::BufferOutsideBar0;
		}
	}
	if (!amdgpu::n1c_vram_alloc_excl(*ctx, rawAllocBytes, rdna4secplane::kBufferAlignBytes, &allocB)) {
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		RDNA4LOG("secplane: index=%u VRAM allocB (%llu B) failed",
		         displayIndex, static_cast<unsigned long long>(rawAllocBytes));
		return rdna4secplane::Status::BufferOutsideBar0;
	}

	const uint64_t vramMc = ctx->gmc.vram_start;
	if (vramMc == 0ULL) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		return rdna4secplane::Status::InvalidArgs;
	}
	uint64_t priMc = 0ULL;
	uint64_t priBytes = 0ULL;
	read_primary_surface_span(primaryPipe, &priMc, &priBytes);

	// Also guard against boot console region if primary HUBP readback was unavailable.
	uint64_t conOff = 0ULL, conLen = 0ULL;
	if (priMc == 0ULL && owner->consoleGeometry(&conOff, &conLen, nullptr, nullptr, nullptr) &&
	    rdna4secplane::bar0_off_to_mc(vramMc, conOff, owner->bar0Limit, &priMc)) {
		priBytes = conLen;
	}

	rdna4atom::Board atomBoard {};
	const bool haveBoard = owner->validatedAtomBoard(&atomBoard);
	const uint32_t refClkKhz =
		(haveBoard && atomBoard.crystalKhz != 0u)
		    ? atomBoard.crystalKhz
		    : rdna4secplane::kDefaultRefClkKhz;

	rdna4secplane::BringupConfig cfg {};
	cfg.pipe = pipe;
	cfg.otg = otg;
	cfg.primaryPipe = primaryPipe;
	cfg.partnerPipe = dmlOpt ? dmlOpt->partnerPipe : rdna4secplane::kNoPrimaryPipe;
	cfg.width = timing.width;
	cfg.height = timing.height;
	cfg.pitchPx = pitchPx;
	cfg.hTotal = timing.width + timing.hBlank;
	cfg.vTotal = timing.height + timing.vBlank;
	cfg.hBlankStart = otgWords.hBlankStartEnd & 0xFFFFu;
	cfg.hBlankEnd = (otgWords.hBlankStartEnd >> 16) & 0xFFFFu;
	cfg.vBlankStart = otgWords.vBlankStartEnd & 0xFFFFu;
	cfg.vBlankEnd = (otgWords.vBlankStartEnd >> 16) & 0xFFFFu;
	cfg.pixelClockKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ULL) / 1000ULL);
	cfg.refClkKhz = refClkKhz;
	cfg.plannedDetSegs = (plannedDetSegs > 0u) ? plannedDetSegs : rdna4det::kDisp2DetSegs;
	cfg.plannedDetSegsPartner = dmlOpt ? dmlOpt->plannedDetSegsPartner : 0u;
	cfg.planeDepth = planeDepth;
	cfg.buffers.mcA = allocA.gpu_va;
	cfg.buffers.mcB = allocB.gpu_va;
	cfg.buffers.frameBytes = allocABytes;
	cfg.buffers.frameBytesB = rawAllocBytes;
	cfg.buffers.vramMcBase = vramMc;
	cfg.buffers.bar0LimitBytes = owner->bar0Limit;
	cfg.buffers.primaryMc = priMc;
	cfg.buffers.primaryBytes = priBytes;

	// Use caller-supplied DML 2.1 registers when available; otherwise heap-allocate
	// scratch (keeping XNU kernel stack well under 16 KiB) and solve dynamically.
	ScopedSecDmlScratch dmlScratch {};
	if (dmlOpt && dmlOpt->dmlHubp && dmlOpt->dmlHubp->valid) {
		cfg.dmlHubp = dmlOpt->dmlHubp;
		cfg.dmlTtu = dmlOpt->dmlTtu;
		cfg.dmlHubpPartner = dmlOpt->dmlHubpPartner;
		cfg.dmlTtuPartner = dmlOpt->dmlTtuPartner;
		cfg.dchubRefClkKhz = dmlOpt->dchubRefClkKhz;
	} else {
		if (dmlOpt && dmlOpt->dchubRefClkKhz != 0u) {
			cfg.dchubRefClkKhz = dmlOpt->dchubRefClkKhz;
		}
		dmlScratch.ptr = static_cast<SecPlaneDmlScratch *>(IOMalloc(sizeof(SecPlaneDmlScratch)));
		if (dmlScratch.ptr) {
			bzero(dmlScratch.ptr, sizeof(*dmlScratch.ptr));
			const amdgpu::AsicInfo *asic = amdgpu::asic_current();
			if (asic && asic->id != amdgpu::AsicId::Unknown &&
			    haveBoard &&
			    dcn_dal_refresh_clock_snapshot(owner, &dmlScratch.ptr->clocks)) {
				dmlScratch.ptr->board = atomBoard;
				if (rdna4dml::prepareSoc(asic->id, dmlScratch.ptr->board, dmlScratch.ptr->clocks,
				                         rdna4dml::PowerSource::AC, dmlScratch.ptr->input.soc)) {
					if (cfg.dchubRefClkKhz == 0u) {
						cfg.dchubRefClkKhz = dmlScratch.ptr->input.soc.references.dchubRefKHz;
					}
					dmlScratch.ptr->input.count = 1u;
					dmlScratch.ptr->input.enableFams2 = false;
					dmlScratch.ptr->input.enableSubVp = false;
					auto &st = dmlScratch.ptr->input.streams[0];
					st.hActive = timing.width;
					st.hTotal = timing.hTotal();
					st.hFront = timing.hSyncOffset;
					st.hSync = timing.hSyncWidth;
					st.vActive = timing.height;
					st.vTotal = timing.vTotal();
					st.vFront = timing.vSyncOffset;
					st.vSync = timing.vSyncWidth;
					st.pixelKHz = cfg.pixelClockKhz;
					st.pitchPixels = pitchPx;
					if (dmlOpt && dmlOpt->isDp) {
						st.link = dp_rate_to_dml_link(dmlOpt->dpLinkRate);
						st.bpc = dmlOpt->linkBpc ? dmlOpt->linkBpc : 8u;
						st.lanes = (dmlOpt->dpLanes == 1u || dmlOpt->dpLanes == 2u || dmlOpt->dpLanes == 4u)
						               ? dmlOpt->dpLanes
						               : 4u;
						st.dscSlices = dmlOpt->dscSlices;
						st.dscBppX16 = dmlOpt->dscBppX16;
					} else {
						st.link = (dmlOpt && dmlOpt->isHdmiFrl)
						              ? rdna4dml::Link::HdmiFrl
						              : rdna4dml::Link::HdmiTmds;
						st.bpc = (dmlOpt && dmlOpt->linkBpc) ? dmlOpt->linkBpc : 8u;
						st.lanes = 0u;
						st.dscSlices = dmlOpt ? dmlOpt->dscSlices : 0u;
						st.dscBppX16 = dmlOpt ? dmlOpt->dscBppX16 : 0u;
						st.outputYCbCr420 = (dmlOpt && !dmlOpt->isHdmiFrl && dmlOpt->outputYCbCr420);
					}
					st.cursorWidth = 64u;
					if (rdna4dml::solve(dmlScratch.ptr->input, dmlScratch.ptr->result) &&
					    dmlScratch.ptr->result.streams[0].mainHubpRegs[0].valid) {
						cfg.dmlHubp = &dmlScratch.ptr->result.streams[0].mainHubpRegs[0];
						cfg.dmlTtu = &dmlScratch.ptr->result.streams[0].lumaTtu[0];
						if (dmlScratch.ptr->result.streams[0].dppCount >= 2u &&
						    dmlScratch.ptr->result.streams[0].mainHubpRegs[1].valid) {
							cfg.dmlHubpPartner = &dmlScratch.ptr->result.streams[0].mainHubpRegs[1];
							cfg.dmlTtuPartner = &dmlScratch.ptr->result.streams[0].lumaTtu[1];
						}
					} else {
						RDNA4LOG("secplane: index=%u dynamic DML2.1 solve failed for %ux%u@%ukHz, using fallback",
						         displayIndex, timing.width, timing.height, cfg.pixelClockKhz);
					}
				}
			}
		}
	}

	const rdna4secplane::Status bufCheck = rdna4secplane::validate_secondary_buffers(cfg.buffers);
	if (bufCheck != rdna4secplane::Status::Ok) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		RDNA4LOG("secplane: index=%u buffer validation failed (%s) mcA=%#llx mcB=%#llx bar0Lim=%#llx",
		         displayIndex, rdna4secplane::status_name(bufCheck),
		         static_cast<unsigned long long>(allocA.gpu_va),
		         static_cast<unsigned long long>(allocB.gpu_va),
		         static_cast<unsigned long long>(owner->bar0Limit));
		return bufCheck;
	}

	uint64_t vramOffA = 0ULL;
	uint64_t vramOffB = 0ULL;
	if (!rdna4secplane::mc_to_bar0_off(vramMc, allocA.gpu_va, allocABytes, owner->bar0Limit, &vramOffA) ||
	    !rdna4secplane::mc_to_bar0_off(vramMc, allocB.gpu_va, rawAllocBytes, owner->bar0Limit, &vramOffB)) {
		amdgpu::n1c_vram_free_excl(*ctx, allocB);
		amdgpu::n1c_vram_free_excl(*ctx, allocA);
		return rdna4secplane::Status::BufferOutsideBar0;
	}
	zero_vram_bar0(owner, vramOffA, allocABytes);
	zero_vram_bar0(owner, vramOffB, rawFrameBytes);

	rdna4secplane::BringupResult hwRes {};
	{
		GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			amdgpu::n1c_vram_free_excl(*ctx, allocB);
			amdgpu::n1c_vram_free_excl(*ctx, allocA);
			RDNA4LOG("secplane: index=%u pipe=%u otg=%u bringup FAILED (LockTimeout)",
			         displayIndex, pipe, otg);
			return rdna4secplane::Status::LockTimeout;
		}
		hwRes = rdna4secplane::bringup_secondary_plane(make_hw(), cfg);
	}

	if (hwRes.status != rdna4secplane::Status::Ok) {
		if (hwRes.drainedOk) {
			amdgpu::n1c_vram_free_excl(*ctx, allocB);
			amdgpu::n1c_vram_free_excl(*ctx, allocA);
		} else {
			RDNA4LOG("secplane: index=%u rollback NO_OUTSTANDING_REQ timeout; retaining VRAM to avoid DMA UAF",
			         displayIndex);
		}
		RDNA4LOG("secplane: index=%u pipe=%u otg=%u bringup FAILED (%s, drained=%u, earliest=%#llx, det=%u)",
		         displayIndex, pipe, otg, rdna4secplane::status_name(hwRes.status),
		         hwRes.drainedOk ? 1u : 0u,
		         static_cast<unsigned long long>(hwRes.observedEarliestMc),
		         hwRes.observedDetCur);
		return hwRes.status;
	}

	SecondaryPlaneInfo info {};
	info.active = true;
	info.blanked = false;
	info.displayIndex = displayIndex;
	info.pipe = pipe;
	info.partnerPipe = cfg.partnerPipe;
	info.otg = otg;
	info.width = timing.width;
	info.height = timing.height;
	info.pitchBytes = pitchBytes;
	info.hTotal = cfg.hTotal;
	info.vTotal = cfg.vTotal;
	info.pixHz = timing.pixelClockHz;
	info.frameBytes = allocABytes;
	info.vramOffA = vramOffA;
	info.vramOffB = vramOffB;
	info.mcA = allocA.gpu_va;
	info.mcB = allocB.gpu_va;
	info.aperPhysA = owner->bar0Phys + vramOffA;
	info.plannedDetSegs = cfg.plannedDetSegs;
	info.plannedDetSegsPartner = cfg.plannedDetSegsPartner;
	info.planeDepth = planeDepth;

	ensure_sec_lock();
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	slot.info = info;
	slot.owner = owner;
	slot.allocA = allocA;
	slot.allocB = allocB;
	slot.hasAllocA = true;
	slot.hasAllocB = true;
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);

	if (outInfo) *outInfo = info;
	RDNA4LOG("secplane: index=%u pipe=%u partner=%d otg=%u %ux%u pitch=%u mcA=%#llx mcB=%#llx det=%u/%u dml=%u depth=%d READY",
	         displayIndex, pipe,
	         (cfg.partnerPipe < rdna4secplane::kNumPipes) ? static_cast<int>(cfg.partnerPipe) : -1,
	         otg, info.width, info.height, info.pitchBytes,
	         static_cast<unsigned long long>(info.mcA),
	         static_cast<unsigned long long>(info.mcB),
	         hwRes.observedDetCur, cfg.plannedDetSegsPartner,
	         (cfg.dmlHubp && cfg.dmlHubp->valid) ? 1u : 0u,
	         planeDepth);
	return rdna4secplane::Status::Ok;
}

bool teardownSecondaryPlane(GarnetDriver *owner, uint32_t displayIndex) {
	if (displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX) return false;
	ensure_sec_lock();
	PlaneSlot snap {};
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	if (!slot.info.active && !slot.hasAllocA && !slot.hasAllocB) {
		if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
		return true;
	}
	snap = slot;
	slot = PlaneSlot {};
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);

	GarnetDriver *drv = owner ? owner : snap.owner;
	bool drained = true;
	if (snap.info.active && sec_hw_ready()) {
		GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
		if (txn.ok) {
			const rdna4secplane::RollbackResult rb = rdna4secplane::rollback_secondary_plane(
				make_hw(), snap.info.pipe, snap.info.otg, snap.info.width, snap.info.height,
				snap.info.partnerPipe);
			drained = rb.drainedOk;
		} else {
			RDNA4LOG("secplane: index=%u pipe=%u otg=%u teardown FAILED (LockTimeout)",
			         displayIndex, snap.info.pipe, snap.info.otg);
			drained = false;
		}
	}
	rdna4disp_on_secondary_teardown(displayIndex, drained);

	amdgpu::BringupContext *ctx = drv ? drv->bringupContext() : nullptr;
	if (ctx && drained) {
		if (snap.hasAllocB) amdgpu::n1c_vram_free_excl(*ctx, snap.allocB);
		if (snap.hasAllocA) amdgpu::n1c_vram_free_excl(*ctx, snap.allocA);
	} else if (!drained && (snap.hasAllocA || snap.hasAllocB)) {
		RDNA4LOG("secplane: index=%u teardown drain incomplete; retaining VRAM safely", displayIndex);
	}
	return drained;
}

void teardownAllSecondaryPlanes(GarnetDriver *owner) {
	for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
		(void)teardownSecondaryPlane(owner, idx);
	}
}

bool setSecondaryPlanePower(GarnetDriver *owner, uint32_t displayIndex, bool on) {
	if (displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX || !sec_hw_ready()) return false;
	ensure_sec_lock();
	SecondaryPlaneInfo info {};
	bool prevBlanked = false;
	if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
	info = gSecSlots[displayIndex - 1u].info;
	prevBlanked = info.blanked;
	if (!on && info.active) {
		gSecSlots[displayIndex - 1u].info.blanked = true;
	}
	if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
	if (!info.active) return false;

	bool flipsRetired = false;
	if (!on) {
		rdna4disp_on_secondary_dpms_off(displayIndex);
		flipsRetired = true;
	} else {
		// Re-pin UCLK and wake RunPM strictly outside display leases BEFORE clearing HUBP_BLANK_EN.
		if (!autoSecondaryBeforePlaneUnblank(owner, displayIndex)) {
			return false;
		}
	}

	bool ok = false;
	{
		GarnetExclusiveDisplayTxn txn(rdna4peer::kLeaseLocalDisplay);
		if (txn.ok) {
			ok = rdna4secplane::set_secondary_plane_blank(make_hw(), info.pipe, !on, info.partnerPipe);
		} else {
			RDNA4LOG("secplane: index=%u pipe=%u power(%u) FAILED (LockTimeout)",
			         displayIndex, info.pipe, on ? 1u : 0u);
		}
	}
	if (ok || !on) {
		if (gSecPlaneLock) IOLockLock(gSecPlaneLock);
		if (gSecSlots[displayIndex - 1u].info.active &&
		    gSecSlots[displayIndex - 1u].info.pipe == info.pipe) {
			gSecSlots[displayIndex - 1u].info.blanked = ok ? !on : prevBlanked;
		}
		if (gSecPlaneLock) IOLockUnlock(gSecPlaneLock);
	}
	// Notify secondary scanout-lit state & trigger async UCLK/RunPM recompute strictly outside
	// display lease and plane lock.
	autoSecondaryOnPlanePowerDone(owner, displayIndex, on, flipsRetired, ok);
	return ok;
}

bool querySecondaryPlane(uint32_t displayIndex, SecondaryPlaneInfo *outInfo) {
	if (!outInfo || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX) return false;
	*outInfo = SecondaryPlaneInfo {};
	if (!gSecPlaneLock) return false;
	IOLockLock(gSecPlaneLock);
	const SecondaryPlaneInfo info = gSecSlots[displayIndex - 1u].info;
	IOLockUnlock(gSecPlaneLock);
	if (!info.active) return false;
	*outInfo = info;
	return true;
}

bool writeSecondaryPlaneRegion(uint32_t displayIndex, uint64_t offset, const void *src, size_t len) {
	if (!src || len == 0u || displayIndex < 1u || displayIndex > GARNET_DISP_INDEX_MAX || !gSecPlaneLock) {
		return false;
	}
	IOLockLock(gSecPlaneLock);
	const PlaneSlot &slot = gSecSlots[displayIndex - 1u];
	const bool active = slot.info.active;
	GarnetDriver *drv = slot.owner;
	const uint64_t vramOffA = slot.info.vramOffA;
	const uint64_t frameBytes = slot.info.frameBytes;
	IOLockUnlock(gSecPlaneLock);
	if (!active || !drv || offset > frameBytes || len > frameBytes - offset) return false;
	return drv->vramWrite(vramOffA + offset, src, len);
}

} // namespace rdna4dcn
