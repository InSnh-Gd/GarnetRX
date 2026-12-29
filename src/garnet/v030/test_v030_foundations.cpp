// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// ASan+UBSan unit and randomized stress suite for Garnet v0.3.0 pure
// architectural foundations:
//   1. Multi-GPU GarnetEngineInstance, RDNA 4 SKU table (incl. R9700 32 GB),
//      and IP Discovery (major, minor, rev) ops dispatch + RDNA 5 extensibility.
//   2. Placement Heap VRAM Slab Pool (4 KiB..64 MiB O(1) buckets) and <4 GiB
//      Low-VA Allocator ([0x0010_0000 .. 0xF000_0000)).
//   3. Adaptive WebKitMmapHook multi-prologue matcher (Darwin 24/25) and
//      AMFIAnchor native-clearance auto-skip state machine.

#include "garnet_ip_dispatch_pure.h"
#include "garnet_vram_slab_pure.h"
#include "garnet_webkit_prologue_pure.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace garnet::v030;

namespace {

int gPassed = 0;
int gFailed = 0;

void check(const char *name, bool cond) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::printf("FAIL: %s\n", name);
    }
}

struct XorShift64 {
    uint64_t s;
    uint64_t next() {
        uint64_t x = s;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        s = x;
        return x;
    }
    uint64_t range(uint64_t n) { return n ? (next() % n) : 0ull; }
};

IpVersionSet make_navi44_ips(bool headless = false) {
    IpVersionSet v {};
    v.set(IpBlockKind::kGfx,  { 12u, 0u, 0u });
    v.set(IpBlockKind::kGmc,  { 12u, 0u, 0u });
    v.set(IpBlockKind::kMes,  { 12u, 1u, 0u });
    v.set(IpBlockKind::kSdma, { 7u,  0u, 0u });
    v.set(IpBlockKind::kVcn,  headless ? IpVersion {} : IpVersion { 5u, 0u, 0u });
    v.set(IpBlockKind::kDcn,  headless ? IpVersion {} : IpVersion { 4u, 0u, 1u });
    return v;
}

IpVersionSet make_navi48_ips(bool headless = false, IpVersion dcn = { 4u, 0u, 1u }) {
    IpVersionSet v {};
    v.set(IpBlockKind::kGfx,  { 12u, 0u, 1u });
    v.set(IpBlockKind::kGmc,  { 12u, 0u, 1u });
    v.set(IpBlockKind::kMes,  { 12u, 1u, 0u });
    v.set(IpBlockKind::kSdma, { 7u,  0u, 1u });
    v.set(IpBlockKind::kVcn,  headless ? IpVersion {} : IpVersion { 5u, 0u, 0u });
    v.set(IpBlockKind::kDcn,  headless ? IpVersion {} : dcn);
    return v;
}

VramGeometry make_vram(uint64_t totalGiB, bool rebarFull, uint16_t busBits,
                       uint8_t mallMiB, uint8_t dispChans, uint64_t barBase) {
    constexpr uint64_t kGiB = 1ull << 30;
    constexpr uint64_t k256MiB = 256ull << 20;
    VramGeometry g {};
    g.totalBytes          = totalGiB * kGiB;
    g.visibleBytes        = rebarFull ? g.totalBytes : k256MiB;
    g.highBytes           = g.totalBytes - g.visibleBytes;
    g.bar0Base            = barBase;
    g.bar0Size            = g.visibleBytes;
    g.busWidthBits        = busBits;
    g.mallSizeMiB         = mallMiB;
    g.displayMallChannels = dispChans;
    g.rebarFull           = rebarFull;
    return g;
}

// ============================================================================
// 1. Multi-GPU GarnetEngineInstance, RDNA 4 SKUs, and IP Discovery Dispatch
// ============================================================================

struct FakeRdna5Ctx {
    uint32_t gpuId { 0u };
    uint32_t calls { 0u };
};

int32_t fake_rdna5_op(void *ctx, uint32_t arg) {
    if (!ctx) return -1;
    auto *c = static_cast<FakeRdna5Ctx *>(ctx);
    c->calls += arg;
    return static_cast<int32_t>(c->gpuId);
}

void test_rdna4_sku_table_and_r9700() {
    // Navi 48 consumer 1002:7550
    const SkuInfo *xt = lookup_sku(kVendorAmd, 0x7550u, 0xC0u);
    check("7550 C0 RX 9070 XT found & unlocked", xt && xt->unlocked && xt->family == AsicFamily::kNavi48);
    check("7550 C0 exact geometry 64 CU / 64 MiB MALL / 16 disp chans",
          xt && xt->geometry.activeCus == 64u && xt->geometry.mallSizeMiB == 64u &&
          xt->geometry.displayMallChans == 16u && xt->expectedGfx == (IpVersion{12u, 0u, 1u}) &&
          xt->pspFwReservMinSos == 0x003a0e14u);

    const SkuInfo *n9070 = lookup_sku(kVendorAmd, 0x7550u, 0xC3u);
    check("7550 C3 RX 9070 56 CU", n9070 && n9070->geometry.activeCus == 56u &&
          std::strcmp(n9070->marketingName, "Radeon RX 9070") == 0);

    const SkuInfo *gre = lookup_sku(kVendorAmd, 0x7550u, 0xC2u);
    check("7550 C2 RX 9070 GRE 48 CU / 12 GiB / 192-bit / 8 disp chans",
          gre && gre->geometry.activeCus == 48u && gre->minVramGiB == 12u &&
          gre->maxVramGiB == 12u && gre->geometry.vramBusWidthBits == 192u &&
          gre->geometry.displayMallChans == 8u);
    check("VBIOS-carved VRAM accepted across Navi 48 SKUs, out-of-range rejected",
          sku_vram_plausible(xt, 16304ull << 20) &&
          !sku_vram_plausible(xt, 15871ull << 20) &&
          !sku_vram_plausible(xt, 16385ull << 20) &&
          sku_vram_plausible(n9070, 16304ull << 20) &&
          sku_vram_plausible(gre, 12224ull << 20) &&
          !sku_vram_plausible(gre, 11775ull << 20) &&
          !sku_vram_plausible(gre, 12289ull << 20) &&
          !sku_vram_plausible(gre, 16ull << 30));

    // Navi 48 workstation / AI PRO R9700 32 GB (1002:7551) — unlocked
    const SkuInfo *r9700 = lookup_sku(kVendorAmd, 0x7551u, 0xC0u);
    check("7551 C0 AI PRO R9700 unlocked", r9700 && r9700->unlocked && !r9700->isKicker);
    check("7551 C0 R9700 32 GB VRAM + workstation cap + Navi 48 facts",
          r9700 && r9700->family == AsicFamily::kNavi48 &&
          r9700->minVramGiB == 32u && r9700->maxVramGiB == 32u &&
          (r9700->baseCaps & GpuCap::kWorkstation32G) != 0ull &&
          r9700->geometry.activeCus == 64u &&
          r9700->geometry.mallSizeMiB == 64u &&
          r9700->expectedSdma == (IpVersion{7u, 0u, 1u}) &&
          r9700->expectedMp0 == (IpVersion{14u, 0u, 3u}));
    check("R9700 accepts 32 GiB and VBIOS-carved 32688 MiB, rejects 16 GiB / overflow",
          sku_vram_plausible(r9700, 32ull << 30) &&
          sku_vram_plausible(r9700, 32688ull << 20) &&
          !sku_vram_plausible(r9700, 32255ull << 20) &&
          !sku_vram_plausible(r9700, 32769ull << 20) &&
          !sku_vram_plausible(r9700, 16ull << 30));

    const SkuInfo *r9700s = lookup_sku(kVendorAmd, 0x7551u, 0xC1u);
    check("7551 C1 AI PRO R9700S unlocked 32 GB",
          r9700s && r9700s->unlocked && r9700s->maxVramGiB == 32u);

    const SkuInfo *r9600d = lookup_sku(kVendorAmd, 0x7551u, 0xC8u);
    check("7551 C8 AI PRO R9600D kicker flag set",
          r9600d && r9600d->unlocked && r9600d->isKicker &&
          (r9600d->baseCaps & GpuCap::kKickerFirmware) != 0ull);

    // Navi 44 (1002:7590) — 16G and 8G variants
    const SkuInfo *n9060xt = lookup_sku(kVendorAmd, 0x7590u, 0xC0u);
    check("7590 C0 RX 9060 XT Navi 44 32 CU / 32 MiB MALL / 8 disp chans",
          n9060xt && n9060xt->unlocked && n9060xt->family == AsicFamily::kNavi44 &&
          n9060xt->geometry.activeCus == 32u && n9060xt->geometry.mallSizeMiB == 32u &&
          n9060xt->geometry.displayMallChans == 8u &&
          n9060xt->expectedGfx == (IpVersion{12u, 0u, 0u}) &&
          n9060xt->expectedSdma == (IpVersion{7u, 0u, 0u}) &&
          n9060xt->expectedMp0 == (IpVersion{14u, 0u, 2u}) &&
          n9060xt->pspFwReservMinSos == 0x003b0e0du);
    check("RX 9060 XT accepts VBIOS-carved 8G/16G and nominal, rejects 4 GiB / 32 GiB",
          sku_vram_plausible(n9060xt, 8112ull << 20) &&
          sku_vram_plausible(n9060xt, 8ull << 30) &&
          sku_vram_plausible(n9060xt, 16304ull << 20) &&
          sku_vram_plausible(n9060xt, 16ull << 30) &&
          !sku_vram_plausible(n9060xt, 7679ull << 20) &&
          !sku_vram_plausible(n9060xt, 4ull << 30) &&
          !sku_vram_plausible(n9060xt, 32ull << 30));

    const SkuInfo *n9060 = lookup_sku(kVendorAmd, 0x7590u, 0xC7u);
    check("7590 C7 RX 9060 28 CU / 8 GiB accepts VBIOS-carved 8112 MiB",
          n9060 && n9060->geometry.activeCus == 28u && n9060->maxVramGiB == 8u &&
          sku_vram_plausible(n9060, 8112ull << 20) &&
          !sku_vram_plausible(n9060, 7679ull << 20) &&
          !sku_vram_plausible(n9060, 8193ull << 20));

    // Unknown revision fallback still resolves family, while unsupported PCI IDs fail closed
    const SkuInfo *futureRev = lookup_sku(kVendorAmd, 0x7551u, 0xEEu);
    check("7551 unseen stepping falls back to R9700 family entry",
          futureRev && futureRev->pciRev == kIpAny && futureRev->maxVramGiB == 32u);
    check("non-AMD vendor fails closed", lookup_sku(0x8086u, 0x7550u, 0xC0u) == nullptr);
    check("RDNA 3 PCI ID 744C fails closed", lookup_sku(kVendorAmd, 0x744Cu, 0xC8u) == nullptr);
    check("unlisted RDNA 5 PCI ID fails closed", lookup_sku(kVendorAmd, 0x7600u, 0xC0u) == nullptr);
}

void test_ip_discovery_dispatch_and_rdna5_extensibility() {
    IpDispatchTable table {};
    const IpBlockOps *ops = nullptr;

    // Built-in RDNA 4 IP blocks
    check("GFX 12.0.0 resolves to kGfx12_0_0",
          table.resolveBlock(IpBlockKind::kGfx, {12u, 0u, 0u}, &ops) == DispatchStatus::kOk &&
          ops && ops->backendId == IpBackendId::kGfx12_0_0);
    check("GFX 12.0.1 resolves to kGfx12_0_1",
          table.resolveBlock(IpBlockKind::kGfx, {12u, 0u, 1u}, &ops) == DispatchStatus::kOk &&
          ops && ops->backendId == IpBackendId::kGfx12_0_1);
    check("GMC 12.0.0 and 12.0.1 resolve via 12.0.x",
          table.resolveBlock(IpBlockKind::kGmc, {12u, 0u, 0u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kGmc12_0 &&
          table.resolveBlock(IpBlockKind::kGmc, {12u, 0u, 1u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kGmc12_0);
    check("MES 12.1.0 and 12.1.3 resolve via 12.1.x",
          table.resolveBlock(IpBlockKind::kMes, {12u, 1u, 0u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kMes12_1 &&
          table.resolveBlock(IpBlockKind::kMes, {12u, 1u, 3u}, &ops) == DispatchStatus::kOk);
    check("SDMA 7.0.0 and 7.0.1 resolve via 7.0.x",
          table.resolveBlock(IpBlockKind::kSdma, {7u, 0u, 0u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kSdma7_0 &&
          table.resolveBlock(IpBlockKind::kSdma, {7u, 0u, 1u}, &ops) == DispatchStatus::kOk);
    check("VCN 5.0.0 resolves via 5.0.x",
          table.resolveBlock(IpBlockKind::kVcn, {5u, 0u, 0u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kVcn5_0);
    check("DCN 4.0.1 resolves to kDcn4_0_1",
          table.resolveBlock(IpBlockKind::kDcn, {4u, 0u, 1u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kDcn4_0_1);
    check("DCN 4.1.0 and 4.1.2 resolve to kDcn4_1",
          table.resolveBlock(IpBlockKind::kDcn, {4u, 1u, 0u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kDcn4_1 &&
          table.resolveBlock(IpBlockKind::kDcn, {4u, 1u, 2u}, &ops) == DispatchStatus::kOk &&
          ops->backendId == IpBackendId::kDcn4_1);

    // Fail-closed unsupported IP versions
    check("GFX 11.0.0 (RDNA 3) fails closed",
          table.resolveBlock(IpBlockKind::kGfx, {11u, 0u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion && !ops);
    check("GFX 12.0.2 (unverified rev) fails closed",
          table.resolveBlock(IpBlockKind::kGfx, {12u, 0u, 2u}, &ops) == DispatchStatus::kUnsupportedIpVersion && !ops);
    check("GMC 12.1.0 fails closed",
          table.resolveBlock(IpBlockKind::kGmc, {12u, 1u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);
    check("MES 12.0.0 fails closed",
          table.resolveBlock(IpBlockKind::kMes, {12u, 0u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);
    check("SDMA 6.0.0 fails closed",
          table.resolveBlock(IpBlockKind::kSdma, {6u, 0u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);
    check("VCN 4.0.0 fails closed",
          table.resolveBlock(IpBlockKind::kVcn, {4u, 0u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);
    check("DCN 4.0.0 fails closed (only 4.0.1 and 4.1.x allowed)",
          table.resolveBlock(IpBlockKind::kDcn, {4u, 0u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);
    check("DCN 3.2.0 fails closed",
          table.resolveBlock(IpBlockKind::kDcn, {3u, 2u, 0u}, &ops) == DispatchStatus::kUnsupportedIpVersion);

    // RDNA 5 (GFX 13.x): fails closed by default as kReservedFutureIp
    check("RDNA 5 GFX 13.0.0 fails closed when no extension registered",
          table.resolveBlock(IpBlockKind::kGfx, {13u, 0u, 0u}, &ops) == DispatchStatus::kReservedFutureIp && !ops);
    check("RDNA 5 GFX 13.1.0 fails closed when no extension registered",
          table.resolveBlock(IpBlockKind::kGfx, {13u, 1u, 0u}, &ops) == DispatchStatus::kReservedFutureIp && !ops);

    // resolveAll fails closed on missing mandatory IP or unsupported optional IP
    ResolvedIpOps resolved {};
    IpBlockKind failedBlk = IpBlockKind::kCount;
    IpVersionSet badReq = make_navi44_ips();
    badReq.set(IpBlockKind::kMes, {});
    check("missing mandatory MES fails closed",
          table.resolveAll(badReq, resolved, &failedBlk) == DispatchStatus::kMissingRequiredIp &&
          failedBlk == IpBlockKind::kMes);

    IpVersionSet badOpt = make_navi48_ips(false, {3u, 2u, 0u});
    check("unsupported present DCN 3.2.0 fails closed",
          table.resolveAll(badOpt, resolved, &failedBlk) == DispatchStatus::kUnsupportedIpVersion &&
          failedBlk == IpBlockKind::kDcn);

    IpVersionSet headless = make_navi48_ips(true);
    check("headless compute card (absent VCN/DCN) resolves cleanly",
          table.resolveAll(headless, resolved, &failedBlk) == DispatchStatus::kOk &&
          resolved.get(IpBlockKind::kDcn) == nullptr &&
          resolved.get(IpBlockKind::kVcn) == nullptr &&
          (resolved.aggregatedCaps & (GpuCap::kDcn4Mpo | GpuCap::kVcn5)) == 0ull);

    // Extensible RDNA 5 GFX 13.x slot registration & validation
    static const IpBlockOps kRdna5Gfx13Ops {
        IpBackendId::kGfx13_Ext, "gfx_v13_0_ext",
        &fake_rdna5_op, &fake_rdna5_op, &fake_rdna5_op, &fake_rdna5_op, &fake_rdna5_op,
        GpuCap::kRdna5Extensible | GpuCap::kTimeline64,
    };
    IpBlockOps badOps = kRdna5Gfx13Ops;
    badOps.resume = nullptr;
    check("extension rejects incomplete ops table",
          table.registerExtension(IpBlockKind::kGfx, {13u, 0u, kIpAny}, &badOps) == DispatchStatus::kInvalidRule);
    check("extension rejects major==0 or wildcard major",
          table.registerExtension(IpBlockKind::kGfx, {0u, 0u, 0u}, &kRdna5Gfx13Ops) == DispatchStatus::kInvalidRule &&
          table.registerExtension(IpBlockKind::kGfx, {kIpAny, 0u, 0u}, &kRdna5Gfx13Ops) == DispatchStatus::kInvalidRule);

    check("registering RDNA 5 GFX 13.0.x succeeds",
          table.registerExtension(IpBlockKind::kGfx, {13u, 0u, kIpAny}, &kRdna5Gfx13Ops) == DispatchStatus::kOk);
    check("duplicate extension rejected",
          table.registerExtension(IpBlockKind::kGfx, {13u, 0u, kIpAny}, &kRdna5Gfx13Ops) == DispatchStatus::kDuplicateRule);
    check("GFX 13.0.0 now resolves via extensible slot",
          table.resolveBlock(IpBlockKind::kGfx, {13u, 0u, 0u}, &ops) == DispatchStatus::kOk &&
          ops == &kRdna5Gfx13Ops);
    check("unregistered GFX 13.1.0 still fails closed",
          table.resolveBlock(IpBlockKind::kGfx, {13u, 1u, 0u}, &ops) == DispatchStatus::kReservedFutureIp);

    FakeRdna5Ctx r5ctx { 42u, 0u };
    check("GFX 13.0.0 callback receives per-instance context",
          table.resolveBlock(IpBlockKind::kGfx, {13u, 0u, 1u}, &ops) == DispatchStatus::kOk &&
          ops->hwInit(&r5ctx, 7u) == 42 && r5ctx.calls == 7u);
}

void test_multigpu_registry_isolation_and_churn() {
    IpDispatchTable dispatch {};
    GarnetEngineRegistry regA {};
    GarnetEngineRegistry regB {}; // independent instance proves no hidden global state

    struct Spec {
        uint64_t regId;
        PciBdf   bdf;
        uint16_t devId;
        uint8_t  rev;
        uint64_t vramGiB;
        bool     rebar;
        bool     headless;
        bool     isNavi48;
    };
    const Spec specs[kMaxGpuInstances] = {
        { 0x10001ull, {0u, 1u, 0u, 0u}, 0x7590u, 0xC0u, 8u,  false, false, false }, // RX 9060 XT 8G
        { 0x10002ull, {0u, 2u, 0u, 0u}, 0x7590u, 0xC0u, 16u, true,  false, false }, // RX 9060 XT 16G
        { 0x10003ull, {0u, 3u, 0u, 0u}, 0x7550u, 0xC0u, 16u, true,  false, true  }, // RX 9070 XT
        { 0x10004ull, {0u, 4u, 0u, 0u}, 0x7550u, 0xC3u, 16u, true,  false, true  }, // RX 9070
        { 0x10005ull, {0u, 5u, 0u, 0u}, 0x7550u, 0xC2u, 12u, false, false, true  }, // RX 9070 GRE
        { 0x10006ull, {0u, 6u, 0u, 0u}, 0x7551u, 0xC0u, 32u, true,  false, true  }, // AI PRO R9700 32G
        { 0x10007ull, {0u, 7u, 0u, 0u}, 0x7551u, 0xC1u, 32u, true,  true,  true  }, // AI PRO R9700S headless
        { 0x10008ull, {0u, 8u, 0u, 0u}, 0x7551u, 0xC8u, 32u, false, false, true  }, // AI PRO R9600D kicker
    };

    FakeRdna5Ctx drvCtx[kMaxGpuInstances] {};
    InstanceHandle handles[kMaxGpuInstances] {};

    for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
        drvCtx[i].gpuId = 100u + i;
        InstanceRegisterParams p {};
        p.pciRegistryId = specs[i].regId;
        p.bdf           = specs[i].bdf;
        p.pciVendorId   = kVendorAmd;
        p.pciDeviceId   = specs[i].devId;
        p.pciRevId      = specs[i].rev;
        p.ipVersions    = specs[i].isNavi48
                              ? make_navi48_ips(specs[i].headless, i == 5u ? IpVersion{4u, 1u, 0u} : IpVersion{4u, 0u, 1u})
                              : make_navi44_ips(specs[i].headless);
        p.vram          = make_vram(specs[i].vramGiB, specs[i].rebar,
                                    specs[i].isNavi48 ? 256u : 128u,
                                    specs[i].isNavi48 ? 64u : 32u,
                                    specs[i].isNavi48 ? 16u : 8u,
                                    0x1000000000ull + static_cast<uint64_t>(i) * (64ull << 30));
        p.driverCtx     = &drvCtx[i];
        check("register 8 heterogeneous GPUs",
              regA.registerInstance(p, dispatch, handles[i]) == RegistryStatus::kOk && handles[i].isValid());
    }
    check("8 active GPUs in regA, 0 in isolated regB",
          regA.activeCount() == kMaxGpuInstances && regB.activeCount() == 0u);

    // Verify per-GPU isolation: R9700 32G at slot 5 vs RX 9060 XT 8G at slot 0 vs headless R9700S at slot 6
    const GarnetEngineInstance *g0 = regA.get(handles[0]);
    const GarnetEngineInstance *g5 = regA.get(handles[5]);
    const GarnetEngineInstance *g6 = regA.get(handles[6]);
    const GarnetEngineInstance *g7 = regA.get(handles[7]);
    check("slot 0 is Navi 44 GFX 12.0.0 8G non-ReBAR",
          g0 && g0->ipOps.get(IpBlockKind::kGfx)->backendId == IpBackendId::kGfx12_0_0 &&
          g0->vram.totalBytes == (8ull << 30) && (g0->capabilities & GpuCap::kRebarFull) == 0ull);
    check("slot 5 is R9700 32G GFX 12.0.1 + DCN 4.1.0 + ReBAR + Workstation32G",
          g5 && g5->ipOps.get(IpBlockKind::kGfx)->backendId == IpBackendId::kGfx12_0_1 &&
          g5->ipOps.get(IpBlockKind::kDcn)->backendId == IpBackendId::kDcn4_1 &&
          g5->vram.totalBytes == (32ull << 30) &&
          (g5->capabilities & (GpuCap::kWorkstation32G | GpuCap::kRebarFull)) ==
              (GpuCap::kWorkstation32G | GpuCap::kRebarFull));
    check("slot 6 headless R9700S omits DCN/VCN caps without affecting slot 5",
          g6 && g6->ipOps.get(IpBlockKind::kDcn) == nullptr &&
          (g6->capabilities & (GpuCap::kDcn4Mpo | GpuCap::kVcn5)) == 0ull &&
          (g5->capabilities & GpuCap::kDcn4Mpo) != 0ull);
    check("slot 7 R9600D kicker flag preserved independently",
          g7 && g7->isKicker && !g5->isKicker);

    // 9th GPU fails closed as kTableFull
    InstanceRegisterParams extra {};
    extra.pciRegistryId = 0x10099ull;
    extra.bdf           = {0u, 9u, 0u, 0u};
    extra.pciVendorId   = kVendorAmd;
    extra.pciDeviceId   = 0x7590u;
    extra.pciRevId      = 0xC0u;
    extra.ipVersions    = make_navi44_ips();
    extra.vram          = make_vram(16u, true, 128u, 32u, 8u, 0x9000000000ull);
    InstanceHandle hExtra {};
    check("9th GPU rejected with kTableFull",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kTableFull && !hExtra.isValid());

    // Unregister slot 3 -> verify duplicate & error boundaries -> reuse slot 3 -> stale handle rejected
    const InstanceHandle staleH3 = handles[3];
    check("unregister slot 3 succeeds", regA.unregisterInstance(staleH3) == RegistryStatus::kOk);
    check("double-unregister slot 3 returns kNotFound",
          regA.unregisterInstance(staleH3) == RegistryStatus::kNotFound);
    check("lookup with stale handle returns nullptr", regA.get(staleH3) == nullptr);

    // Duplicate pciRegistryId and duplicate BDF fail closed
    extra.pciRegistryId = specs[5].regId;
    check("duplicate pciRegistryId rejected",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kDuplicatePciRegId);
    extra.pciRegistryId = 0x10099ull;
    extra.bdf = specs[5].bdf;
    check("duplicate BDF rejected",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kDuplicateBdf);

    // Invalid VRAM geometry (bar0 wrap / rebar mismatch) fails closed
    extra.bdf = {0u, 9u, 0u, 0u};
    extra.vram.bar0Base = ~0ull - 4095ull;
    extra.vram.bar0Size = 16ull << 30;
    check("BAR0 address overflow rejected",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kInvalidVramGeometry);
    extra.vram = make_vram(16u, false, 128u, 32u, 8u, 0x9000000000ull);
    extra.vram.rebarFull = true; // visibleBytes (256 MiB) != totalBytes (16 GiB)
    check("inconsistent rebarFull flag rejected",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kInvalidVramGeometry);

    // RDNA 5 unknown-IP GPU registration fails closed with kReservedFutureIp
    extra.vram = make_vram(16u, true, 128u, 32u, 8u, 0x9000000000ull);
    extra.ipVersions.set(IpBlockKind::kGfx, {13u, 0u, 0u});
    DispatchStatus dStatus = DispatchStatus::kOk;
    IpBlockKind failedBlk = IpBlockKind::kCount;
    check("unregistered RDNA 5 GFX 13.0.0 fails instance registration closed",
          regA.registerInstance(extra, dispatch, hExtra, &dStatus, &failedBlk) == RegistryStatus::kIpDispatchFailed &&
          dStatus == DispatchStatus::kReservedFutureIp && failedBlk == IpBlockKind::kGfx);

    // Re-register valid GPU into freed slot 3 -> generation advances -> staleH3 fails with kStaleGeneration
    extra.ipVersions = make_navi44_ips();
    check("re-registering reuses slot 3 with higher generation",
          regA.registerInstance(extra, dispatch, hExtra) == RegistryStatus::kOk &&
          hExtra.index == staleH3.index && hExtra.generation > staleH3.generation);
    check("stale handle on reused slot rejected with kStaleGeneration",
          regA.unregisterInstance(staleH3) == RegistryStatus::kStaleGeneration &&
          regA.get(staleH3) == nullptr && regA.get(hExtra) != nullptr);

    // Primary index picks lowest active display-capable GPU even if slot 0 is headless
    regB.reset();
    InstanceHandle b0 {}, b1 {};
    InstanceRegisterParams pHeadless = extra;
    pHeadless.pciRegistryId = 0x20001ull;
    pHeadless.bdf = {0u, 10u, 0u, 0u};
    pHeadless.ipVersions = make_navi44_ips(true);
    InstanceRegisterParams pDisp = extra;
    pDisp.pciRegistryId = 0x20002ull;
    pDisp.bdf = {0u, 11u, 0u, 0u};
    pDisp.ipVersions = make_navi44_ips(false);
    check("primaryIndex prefers display-capable slot over headless slot 0",
          regB.registerInstance(pHeadless, dispatch, b0) == RegistryStatus::kOk &&
          regB.registerInstance(pDisp, dispatch, b1) == RegistryStatus::kOk &&
          regB.primaryIndex() == b1.index);

    // Randomized 500-op churn on regB
    regB.reset();
    XorShift64 rng { 0xD15EA5E123456789ull };
    std::vector<InstanceHandle> live;
    uint64_t nextRegId = 0x50000ull;
    bool churnOk = true;
    for (int iter = 0; iter < 500; ++iter) {
        const bool doAdd = live.empty() || (live.size() < kMaxGpuInstances && (rng.next() & 1u));
        if (doAdd) {
            InstanceRegisterParams rp {};
            rp.pciRegistryId = nextRegId++;
            rp.bdf           = { static_cast<uint16_t>(rp.pciRegistryId >> 8),
                                 static_cast<uint8_t>(rp.pciRegistryId & 0xFFu), 0u, 0u };
            rp.pciVendorId   = kVendorAmd;
            const bool isR97 = (rng.next() & 1u) != 0u;
            rp.pciDeviceId   = isR97 ? 0x7551u : 0x7590u;
            rp.pciRevId      = 0xC0u;
            rp.ipVersions    = isR97 ? make_navi48_ips() : make_navi44_ips();
            rp.vram          = make_vram(isR97 ? 32u : 16u, true, isR97 ? 256u : 128u,
                                         isR97 ? 64u : 32u, isR97 ? 16u : 8u, 0x2000000000ull);
            InstanceHandle h {};
            if (regB.registerInstance(rp, dispatch, h) != RegistryStatus::kOk ||
                regB.findByPciRegId(rp.pciRegistryId).generation != h.generation) {
                churnOk = false;
                break;
            }
            live.push_back(h);
        } else {
            const size_t k = static_cast<size_t>(rng.range(live.size()));
            const InstanceHandle h = live[k];
            live.erase(live.begin() + static_cast<std::ptrdiff_t>(k));
            if (regB.unregisterInstance(h) != RegistryStatus::kOk || regB.get(h) != nullptr) {
                churnOk = false;
                break;
            }
        }
        if (regB.activeCount() != live.size()) {
            churnOk = false;
            break;
        }
    }
    check("500-iteration multi-GPU registry churn invariants hold", churnOk);
}

// ============================================================================
// 2. Placement Heap VRAM Slab Pool & <4 GiB Low-VA Allocator
// ============================================================================

struct LiveInterval {
    uint64_t base;
    uint64_t end;
};

bool has_any_overlap(std::vector<LiveInterval> ivs) {
    std::sort(ivs.begin(), ivs.end(), [](const LiveInterval &a, const LiveInterval &b) {
        return a.base < b.base;
    });
    for (size_t i = 1u; i < ivs.size(); ++i) {
        if (ivs[i].base < ivs[i - 1u].end) return true;
    }
    return false;
}

void test_vram_slab_pool_unit_and_stress() {
    static VramSlabPoolT<16u> pool {};
    const uint64_t kArenaBase = 0x100000000ull; // 4 GiB (64 MiB aligned)
    const uint64_t kArenaSize = 16ull * kSlabMaxBytes; // 1 GiB

    // Init validation fail-closed checks
    check("uninitialized alloc returns kNotInitialized", [&]() {
        SlabAllocation a {};
        return pool.alloc(4096u, 0u, a) == AllocStatus::kNotInitialized;
    }());
    check("init rejects non-pow2 chunk size",
          pool.init(kArenaBase, kArenaSize, 3ull << 20) == AllocStatus::kInvalidArg);
    check("init rejects chunk > 64 MiB",
          pool.init(kArenaBase, 256ull << 20, 128ull << 20) == AllocStatus::kInvalidArg);
    check("init rejects unaligned arena base",
          pool.init(kArenaBase + 4096u, kArenaSize, kSlabMaxBytes) == AllocStatus::kInvalidArg);
    check("init rejects arenaBase + arenaSize overflow",
          pool.init(~0ull - (64ull << 20) + 1ull, 128ull << 20, kSlabMaxBytes) == AllocStatus::kInvalidArg);
    check("init rejects > MaxChunks arena",
          pool.init(kArenaBase, 17ull * kSlabMaxBytes, kSlabMaxBytes) == AllocStatus::kInvalidArg);

    check("init 16 x 64 MiB slab pool succeeds",
          pool.init(kArenaBase, kArenaSize, kSlabMaxBytes) == AllocStatus::kOk);

    // Placement heap routing threshold helper
    check("placement threshold routes <=16 MiB, excludes 0 and >16 MiB",
          should_route_placement_to_slab(4096u) &&
          should_route_placement_to_slab(16ull << 20) &&
          !should_route_placement_to_slab(0u) &&
          !should_route_placement_to_slab((16ull << 20) + 4096u));

    // Exercise ALL 15 power-of-two buckets from 4 KiB (2^12) through 64 MiB (2^26)
    SlabAllocation allBuckets[kNumSlabBuckets] {};
    bool all15Ok = true;
    for (uint32_t b = 0u; b < kNumSlabBuckets; ++b) {
        const uint64_t sz = 1ull << (kSlabMinShift + b);
        if (pool.alloc(sz, 0u, allBuckets[b]) != AllocStatus::kOk ||
            allBuckets[b].allocatedBytes != sz ||
            allBuckets[b].bucketIdx != b ||
            (allBuckets[b].gpuVa & (sz - 1ull)) != 0ull) {
            all15Ok = false;
        }
    }
    check("all 15 buckets (4 KiB..64 MiB) allocate with exact natural alignment", all15Ok);

    // 16th chunk is free; 17th distinct chunk triggers OOM
    SlabAllocation b64_second {};
    SlabAllocation b64_oom {};
    check("16th chunk succeeds for second 64 MiB allocation",
          pool.alloc(64ull << 20, 0u, b64_second) == AllocStatus::kOk);
    check("17th chunk fails with kOutOfMemory",
          pool.alloc(64ull << 20, 0u, b64_oom) == AllocStatus::kOutOfMemory && !b64_oom.valid);
    check("telemetry records OOM reject and peak 16 active chunks",
          pool.telemetry().oomRejects == 1ull && pool.telemetry().peakActiveChunks == 16u);

    // Free all 15 + 1 allocations; verify chunk recycling and exact zero live counters
    check("free second 64 MiB succeeds", pool.free(b64_second) == AllocStatus::kOk);
    for (uint32_t b = 0u; b < kNumSlabBuckets; ++b) {
        check("free bucket allocation succeeds", pool.free(allBuckets[b]) == AllocStatus::kOk);
    }
    const SlabTelemetry afterEmpty = pool.telemetry();
    SlabTelemetry afterEmptyInto {};
    pool.telemetryInto(afterEmptyInto);
    check("telemetryInto matches telemetry() and alloc_status_name covers statuses",
          afterEmptyInto.arenaBytes == afterEmpty.arenaBytes &&
          afterEmptyInto.liveAllocations == afterEmpty.liveAllocations &&
          std::strcmp(alloc_status_name(AllocStatus::kOk), "ok") == 0 &&
          std::strcmp(alloc_status_name(AllocStatus::kDoubleFree), "double-free") == 0);
    check("all chunks recycled back to 0 active and 0 live bytes",
          afterEmpty.activeChunks == 0u && afterEmpty.liveAllocations == 0u &&
          afterEmpty.requestedBytesLive == 0ull && afterEmpty.allocatedBytesLive == 0ull &&
          afterEmpty.committedChunkBytes == 0ull);

    // Double-free detection: recycled chunk, ABA cross-bucket reuse, active-chunk slot
    check("double-free on recycled chunk detected as kDoubleFree",
          pool.free(allBuckets[0]) == AllocStatus::kDoubleFree);

    SlabAllocation a1 {}, a2 {}, aAlign {};
    check("alloc 12 KiB rounds up to 16 KiB bucket with internal frag telemetry",
          pool.alloc(12ull << 10, 0u, a1) == AllocStatus::kOk &&
          a1.allocatedBytes == (16ull << 10) &&
          pool.telemetry().internalFragBytes == (4ull << 10) &&
          pool.telemetry().internalFragBps == 2500u);
    check("alloc 4 KiB with 2 MiB alignment promotes to 2 MiB-aligned VA",
          pool.alloc(4096u, 2ull << 20, aAlign) == AllocStatus::kOk &&
          aAlign.allocatedBytes == (2ull << 20) &&
          (aAlign.gpuVa & ((2ull << 20) - 1ull)) == 0ull);
    check("second alloc in same 16 KiB chunk succeeds",
          pool.alloc(10000u, 0u, a2) == AllocStatus::kOk && a2.chunkIdx == a1.chunkIdx);
    check("free a1 succeeds, immediate second free a1 returns kDoubleFree",
          pool.free(a1) == AllocStatus::kOk && pool.free(a1) == AllocStatus::kDoubleFree);

    // Corrupted / fabricated handles fail closed as kInvalidHandle
    SlabAllocation badVa = a2;
    badVa.gpuVa += 4096u;
    check("corrupted gpuVa rejected as kInvalidHandle", pool.free(badVa) == AllocStatus::kInvalidHandle);
    SlabAllocation badBucket = a2;
    badBucket.bucketIdx = static_cast<uint8_t>(a2.bucketIdx + 1u);
    badBucket.allocatedBytes = 1ull << (kSlabMinShift + badBucket.bucketIdx);
    badBucket.gpuVa = kArenaBase + (static_cast<uint64_t>(badBucket.chunkIdx) << 26) +
                      (static_cast<uint64_t>(badBucket.slotIdx) << (kSlabMinShift + badBucket.bucketIdx));
    check("wrong bucket on active chunk rejected as kInvalidHandle",
          pool.free(badBucket) == AllocStatus::kInvalidHandle);

    // Invalid alloc arguments fail closed
    SlabAllocation dummy {};
    check("size==0 rejected", pool.alloc(0u, 0u, dummy) == AllocStatus::kInvalidArg);
    check("non-pow2 alignment rejected", pool.alloc(4096u, 12288u, dummy) == AllocStatus::kInvalidArg);
    check("oversize >64 MiB and UINT64_MAX rejected as kTooLarge",
          pool.alloc((64ull << 20) + 1ull, 0u, dummy) == AllocStatus::kTooLarge &&
          pool.alloc(~0ull, 0u, dummy) == AllocStatus::kTooLarge);

    check("cleanup remaining live slab allocs",
          pool.free(a2) == AllocStatus::kOk && pool.free(aAlign) == AllocStatus::kOk);

    // ABA cross-bucket chunk reuse double-free test
    SlabAllocation smallA {}, largeB {};
    check("alloc small in chunk 0 then free empties chunk 0",
          pool.alloc(4096u, 0u, smallA) == AllocStatus::kOk &&
          pool.free(smallA) == AllocStatus::kOk);
    check("chunk 0 recycled to 64 MiB bucket with incremented generation",
          pool.alloc(64ull << 20, 0u, largeB) == AllocStatus::kOk &&
          largeB.chunkIdx == smallA.chunkIdx && largeB.chunkGeneration > smallA.chunkGeneration);
    check("stale smallA handle rejected as kDoubleFree without corrupting largeB",
          pool.free(smallA) == AllocStatus::kDoubleFree &&
          pool.free(largeB) == AllocStatus::kOk);

    // ABA intra-chunk slot reuse double-free test (slot 0 reused while chunk stays active)
    SlabAllocation sKeep {}, sOld {}, sNew {};
    check("alloc two slots in same 4 KiB chunk, free first, re-alloc reuses same slot with higher slotGeneration",
          pool.alloc(4096u, 0u, sOld) == AllocStatus::kOk &&
          pool.alloc(4096u, 0u, sKeep) == AllocStatus::kOk &&
          sKeep.chunkIdx == sOld.chunkIdx &&
          pool.free(sOld) == AllocStatus::kOk &&
          pool.alloc(2048u, 0u, sNew) == AllocStatus::kOk &&
          sNew.chunkIdx == sOld.chunkIdx && sNew.slotIdx == sOld.slotIdx &&
          sNew.chunkGeneration == sOld.chunkGeneration &&
          sNew.slotGeneration > sOld.slotGeneration);
    check("delayed double-free of sOld returns kDoubleFree without corrupting live sNew",
          pool.free(sOld) == AllocStatus::kDoubleFree &&
          pool.free(sNew) == AllocStatus::kOk &&
          pool.free(sKeep) == AllocStatus::kOk);

    // Randomized 10,000-op stress test using 8 x 4 MiB chunks for frequent full/recycle churn
    static VramSlabPoolT<8u, 22u> stressPool {};
    check("init 8 x 4 MiB stress slab pool",
          stressPool.init(0x200000000ull, 8ull * (4ull << 20), 4ull << 20) == AllocStatus::kOk);

    XorShift64 rng { 0x51AB00C0FFEE1234ull };
    std::vector<SlabAllocation> live;
    std::vector<SlabAllocation> retired;
    bool stressOk = true;
    uint64_t expectedReq = 0ull;
    uint64_t expectedAlloc = 0ull;

    for (int step = 0; step < 10000; ++step) {
        const uint64_t action = rng.range(100u);
        if (action < 52u) {
            // Allocate random size across 4 KiB..4 MiB with random pow2 alignment
            const uint32_t shift = 12u + static_cast<uint32_t>(rng.range(11u)); // 4K..4M
            const uint64_t maxSz = 1ull << shift;
            const uint64_t sz = (maxSz > 4096u) ? (1ull + rng.range(maxSz)) : (1ull + rng.range(4096u));
            const uint64_t align = (rng.range(4u) == 0u) ? (1ull << (12u + rng.range(8u))) : 0ull;
            SlabAllocation a {};
            const AllocStatus st = stressPool.alloc(sz, align, a);
            if (st == AllocStatus::kOk) {
                const uint64_t effAlign = align < 4096u ? 4096u : align;
                if ((a.gpuVa & (effAlign - 1ull)) != 0ull ||
                    (a.gpuVa & (a.allocatedBytes - 1ull)) != 0ull ||
                    a.gpuVa < 0x200000000ull ||
                    a.gpuVa + a.allocatedBytes > 0x200000000ull + 8ull * (4ull << 20)) {
                    stressOk = false;
                    break;
                }
                live.push_back(a);
                expectedReq += a.requestedBytes;
                expectedAlloc += a.allocatedBytes;
            } else if (st != AllocStatus::kOutOfMemory) {
                stressOk = false;
                break;
            }
        } else if (action < 92u && !live.empty()) {
            const size_t idx = static_cast<size_t>(rng.range(live.size()));
            const SlabAllocation a = live[idx];
            live[idx] = live.back();
            live.pop_back();
            if (stressPool.free(a) != AllocStatus::kOk) {
                stressOk = false;
                break;
            }
            expectedReq -= a.requestedBytes;
            expectedAlloc -= a.allocatedBytes;
            if (retired.size() < 64u) retired.push_back(a);
            else retired[static_cast<size_t>(rng.range(retired.size()))] = a;
        } else if (!retired.empty()) {
            // Probe double-free on a previously freed handle
            const SlabAllocation &old = retired[static_cast<size_t>(rng.range(retired.size()))];
            if (stressPool.free(old) != AllocStatus::kDoubleFree) {
                stressOk = false;
                break;
            }
        }

        if ((step % 500) == 0) {
            std::vector<LiveInterval> ivs;
            ivs.reserve(live.size());
            for (const auto &a : live) ivs.push_back({ a.gpuVa, a.gpuVa + a.allocatedBytes });
            if (has_any_overlap(ivs)) {
                stressOk = false;
                break;
            }
            const SlabTelemetry tel = stressPool.telemetry();
            if (tel.liveAllocations != live.size() ||
                tel.requestedBytesLive != expectedReq ||
                tel.allocatedBytesLive != expectedAlloc) {
                stressOk = false;
                break;
            }
        }
    }

    for (const auto &a : live) {
        if (stressPool.free(a) != AllocStatus::kOk) stressOk = false;
    }
    const SlabTelemetry finalTel = stressPool.telemetry();
    check("10,000-op slab stress test: zero overlaps, exact accounting, full reclamation",
          stressOk && finalTel.liveAllocations == 0u && finalTel.activeChunks == 0u &&
          finalTel.requestedBytesLive == 0ull && finalTel.allocatedBytesLive == 0ull &&
          finalTel.doubleFreeRejects > 0ull);
}

void test_low_va_allocator_unit_and_stress() {
    // Low-VA vs High-64 VA separation helpers
    check("low-VA window bounds strictly [0x0010_0000 .. 0xF000_0000)",
          is_low_va_window_range(kLowVaWindowBase, 4096u) &&
          is_low_va_window_range(kLowVaWindowBase, kLowVaWindowLimit - kLowVaWindowBase) &&
          !is_low_va_window_range(0x000FF000ull, 4096u) &&
          !is_low_va_window_range(kLowVaWindowLimit - 4096u, 8192u) &&
          !is_low_va_window_range(kLowVaWindowLimit, 4096u) &&
          !is_low_va_window_range(kLowVaWindowBase, 0u));
    check("high-64 VA stays strictly >= 4 GiB and inside 48-bit canonical GPU VA",
          is_high64_va_range(0x100000000ull, 64ull << 20) &&
          !is_high64_va_range(0xFFFFF000ull, 8192u) &&
          !is_high64_va_range(kGpuVaCanonicalEnd - 4096u, 8192u) &&
          !is_high64_va_range(~0ull - 4095ull, 8192u));

    static LowVaAllocatorT<512u> lowVa {};
    check("low-VA init rejects below 0x0010_0000 or above 0xF000_0000",
          lowVa.init(0x00010000ull, kLowVaWindowLimit) == AllocStatus::kInvalidArg &&
          lowVa.init(kLowVaWindowBase, 0x100000000ull) == AllocStatus::kInvalidArg &&
          lowVa.init(kLowVaWindowBase + 1u, kLowVaWindowLimit) == AllocStatus::kInvalidArg &&
          lowVa.init(kLowVaWindowLimit, kLowVaWindowBase) == AllocStatus::kInvalidArg);

    check("low-VA default window [0x0010_0000 .. 0xF000_0000) initializes cleanly",
          lowVa.init() == AllocStatus::kOk &&
          lowVa.telemetry().windowBytes == (kLowVaWindowLimit - kLowVaWindowBase) &&
          lowVa.telemetry().freeExtentCount == 1u &&
          lowVa.telemetry().fragmentationBps == 0u);

    // Alignment enforcement + strict <4 GiB bounds
    LowVaAllocation a {}, b {}, c {}, fixed {};
    check("alloc 1 B rounds to 4 KiB page inside low-VA window",
          lowVa.alloc(1u, 0u, a) == AllocStatus::kOk &&
          a.size == 4096u && is_low_va_window_range(a.va, a.size));
    check("alloc 64 KiB with 2 MiB alignment honors 2 MiB boundary",
          lowVa.alloc(64ull << 10, 2ull << 20, b) == AllocStatus::kOk &&
          (b.va & ((2ull << 20) - 1ull)) == 0ull && is_low_va_window_range(b.va, b.size));
    check("alloc 16 MiB with 16 MiB alignment honors 16 MiB boundary",
          lowVa.alloc(16ull << 20, 16ull << 20, c) == AllocStatus::kOk &&
          (c.va & ((16ull << 20) - 1ull)) == 0ull && is_low_va_window_range(c.va, c.size));
    check("non-pow2 align and UINT64_MAX size fail closed",
          lowVa.alloc(4096u, 6000u, fixed) == AllocStatus::kInvalidArg &&
          lowVa.alloc(~0ull, 0u, fixed) == AllocStatus::kTooLarge &&
          lowVa.alloc(0u, 0u, fixed) == AllocStatus::kInvalidArg);

    // Fixed address reservation for <4 GiB host import (newBufferWithBytesNoCopy)
    LowVaAllocation rejected {};
    check("reserveFixed pins exact <4 GiB address and rejects overlap",
          lowVa.reserveFixed(0x40000000ull, 1ull << 20, fixed) == AllocStatus::kOk &&
          fixed.va == 0x40000000ull &&
          lowVa.reserveFixed(0x40080000ull, 4096u, rejected) == AllocStatus::kOverlap);
    check("reserveFixed rejects >= 0xF000_0000 or unaligned address",
          lowVa.reserveFixed(0xF0000000ull, 4096u, rejected) == AllocStatus::kInvalidArg &&
          lowVa.reserveFixed(0x50000001ull, 4096u, rejected) == AllocStatus::kInvalidArg);

    // Free all and verify full coalescing back to 1 extent + 0 fragmentation
    check("free a, b, c, fixed succeeds and coalesces to 1 full extent",
          lowVa.free(a) == AllocStatus::kOk &&
          lowVa.free(b) == AllocStatus::kOk &&
          lowVa.free(c) == AllocStatus::kOk &&
          lowVa.free(fixed) == AllocStatus::kOk &&
          lowVa.telemetry().freeExtentCount == 1u &&
          lowVa.telemetry().largestFreeExtent == (kLowVaWindowLimit - kLowVaWindowBase) &&
          lowVa.telemetry().fragmentationBps == 0u);

    // Exact 3-way coalescing proof: [x][y][z], free x and z -> fragmented -> free y -> 1 extent
    LowVaAllocation x {}, y {}, z {};
    check("contiguous x, y, z allocs and 3-way coalesce on middle free",
          lowVa.alloc(1ull << 20, 4096u, x) == AllocStatus::kOk &&
          lowVa.alloc(1ull << 20, 4096u, y) == AllocStatus::kOk &&
          lowVa.alloc(1ull << 20, 4096u, z) == AllocStatus::kOk &&
          lowVa.free(x) == AllocStatus::kOk &&
          lowVa.free(z) == AllocStatus::kOk &&
          lowVa.telemetry().freeExtentCount == 2u &&
          lowVa.telemetry().fragmentationBps > 0u &&
          lowVa.free(y) == AllocStatus::kOk &&
          lowVa.telemetry().freeExtentCount == 1u &&
          lowVa.telemetry().fragmentationBps == 0u);

    // Double-free & invalid-handle checks
    check("double-free on low-VA allocation returns kDoubleFree",
          lowVa.free(y) == AllocStatus::kDoubleFree);
    LowVaAllocation bogus = y;
    bogus.generation = 99999u;
    check("future generation handle rejected as kInvalidHandle",
          lowVa.free(bogus) == AllocStatus::kInvalidHandle);

    // Window exhaustion (OOM) check on a tight 64 MiB low-VA sub-window
    static LowVaAllocatorT<64u> tight {};
    check("init 64 MiB sub-window",
          tight.init(0x10000000ull, 0x14000000ull) == AllocStatus::kOk);
    LowVaAllocation chunks[4] {};
    LowVaAllocation oomA {};
    check("4 x 16 MiB fills 64 MiB window completely, 5th returns kOutOfMemory",
          tight.alloc(16ull << 20, 0u, chunks[0]) == AllocStatus::kOk &&
          tight.alloc(16ull << 20, 0u, chunks[1]) == AllocStatus::kOk &&
          tight.alloc(16ull << 20, 0u, chunks[2]) == AllocStatus::kOk &&
          tight.alloc(16ull << 20, 0u, chunks[3]) == AllocStatus::kOk &&
          tight.telemetry().freeBytes == 0ull &&
          tight.alloc(4096u, 0u, oomA) == AllocStatus::kOutOfMemory &&
          tight.telemetry().oomRejects == 1ull);

    // Randomized 10,000-op stress test on lowVa
    check("re-init lowVa for 10,000-op stress", lowVa.init() == AllocStatus::kOk);
    XorShift64 rng { 0xDA157000BEEF5678ull };
    std::vector<LowVaAllocation> live;
    std::vector<LowVaAllocation> retired;
    uint64_t expectedUsed = 0ull;
    bool stressOk = true;

    for (int step = 0; step < 10000; ++step) {
        const uint64_t act = rng.range(100u);
        if (act < 52u) {
            const uint64_t sz = (1ull + rng.range(2048u)) * 4096ull; // 4 KiB..8 MiB
            const uint64_t align = 1ull << (12u + rng.range(10u));   // 4 KiB..2 MiB
            LowVaAllocation la {};
            const AllocStatus st = lowVa.alloc(sz, align, la);
            if (st == AllocStatus::kOk) {
                if (!is_low_va_window_range(la.va, la.size) ||
                    (la.va & (align - 1ull)) != 0ull) {
                    stressOk = false;
                    break;
                }
                live.push_back(la);
                expectedUsed += la.size;
            } else if (st != AllocStatus::kOutOfMemory) {
                stressOk = false;
                break;
            }
        } else if (act < 92u && !live.empty()) {
            const size_t idx = static_cast<size_t>(rng.range(live.size()));
            const LowVaAllocation la = live[idx];
            live[idx] = live.back();
            live.pop_back();
            if (lowVa.free(la) != AllocStatus::kOk) {
                stressOk = false;
                break;
            }
            expectedUsed -= la.size;
            if (retired.size() < 64u) retired.push_back(la);
            else retired[static_cast<size_t>(rng.range(retired.size()))] = la;
        } else if (!retired.empty()) {
            const LowVaAllocation &old = retired[static_cast<size_t>(rng.range(retired.size()))];
            if (lowVa.free(old) != AllocStatus::kDoubleFree) {
                stressOk = false;
                break;
            }
        }

        if ((step % 500) == 0) {
            std::vector<LiveInterval> ivs;
            ivs.reserve(live.size());
            for (const auto &la : live) ivs.push_back({ la.va, la.va + la.size });
            if (has_any_overlap(ivs)) {
                stressOk = false;
                break;
            }
            const LowVaTelemetry tel = lowVa.telemetry();
            if (tel.usedBytes != expectedUsed ||
                tel.usedBytes + tel.freeBytes != tel.windowBytes ||
                tel.liveAllocations != live.size()) {
                stressOk = false;
                break;
            }
        }
    }

    for (const auto &la : live) {
        if (lowVa.free(la) != AllocStatus::kOk) stressOk = false;
    }
    const LowVaTelemetry finalTel = lowVa.telemetry();
    check("10,000-op low-VA stress: zero overlaps, strict <4 GiB, full coalesce to 1 extent",
          stressOk && finalTel.liveAllocations == 0u && finalTel.usedBytes == 0ull &&
          finalTel.freeExtentCount == 1u &&
          finalTel.largestFreeExtent == (kLowVaWindowLimit - kLowVaWindowBase) &&
          finalTel.fragmentationBps == 0u && finalTel.doubleFreeRejects > 0ull);
}

// ============================================================================
// 3. Adaptive WebKitMmapHook Multi-Prologue & AMFIAnchor Auto-Skip State Machine
// ============================================================================

MmapExemptRequest make_valid_mmap_req(const char *proc, const char *path) {
    MmapExemptRequest r {};
    r.origRet               = 1;
    r.hasMaxProt            = true;
    r.prot                  = 0x5; // READ | EXEC
    r.procName              = proc;
    r.isRegularFile         = true;
    r.mountNoExec           = false;
    r.path                  = path;
    r.attrsValid            = true;
    r.fileUid               = 0u;
    r.fileMode              = 0755u;
    r.amfiSignatureVerified = true;
    return r;
}

void test_darwin24_25_multi_prologue_decoder() {
    constexpr DarwinVersion kDarwin24 { 24u, 4u, 0u };
    constexpr DarwinVersion kDarwin25 { 25u, 1u, 0u };
    constexpr DarwinVersion kDarwin23 { 23u, 6u, 0u };
    constexpr DarwinVersion kDarwin26 { 26u, 0u, 0u };

    check("Darwin 24.x and 25.x supported; 23.x and 26.x rejected",
          is_supported_darwin_version(kDarwin24) &&
          is_supported_darwin_version(kDarwin25) &&
          !is_supported_darwin_version(kDarwin23) &&
          !is_supported_darwin_version(kDarwin26));

    // 1. Darwin 24 standard SysV frame-pointer prologue (17 B) + following insn untouched
    const uint8_t darwin24Std[] = {
        0x55,                               // push rbp (1)
        0x48, 0x89, 0xE5,                   // mov rbp, rsp (4)
        0x41, 0x57,                         // push r15 (6)
        0x41, 0x56,                         // push r14 (8)
        0x41, 0x55,                         // push r13 (10)
        0x41, 0x54,                         // push r12 (12)
        0x53,                               // push rbx (13)
        0x48, 0x83, 0xEC, 0x28,             // sub $0x28, rsp (17)
        0xE8, 0x11, 0x22, 0x33, 0x44,       // call rel32 AFTER boundary — must not fail decode
    };
    DecodedMultiPrologue p {};
    check("Darwin 24 standard prologue decodes exact 17 B",
          decode_multi_prologue(darwin24Std, sizeof(darwin24Std), kDarwin24, p) &&
          p.len == 17u && p.profile == PrologueProfile::kDarwin24FramePointer &&
          std::memcmp(p.bytes, darwin24Std, 17u) == 0);

    // Detour & trampoline encoding + canonical kernel address guard
    uint8_t detour[kMaxPrologueBytes] {};
    uint8_t tramp[kTrampolineCapBytes] {};
    size_t trampLen = 0u;
    const uint64_t hookAddr   = 0xFFFFFF8012345670ull;
    const uint64_t resumeAddr = 0xFFFFFF8000650440ull + p.len;
    check("encode_detour writes FF 25 jmp + trailing NOPs",
          encode_detour(detour, sizeof(detour), p.len, hookAddr) &&
          detour[0] == 0xFFu && detour[1] == 0x25u &&
          detail::read_le64(detour + 6u) == hookAddr &&
          detour[14] == 0x90u && detour[15] == 0x90u && detour[16] == 0x90u);
    check("encode_trampoline preserves stolen prologue + resume jmp",
          encode_trampoline(tramp, sizeof(tramp), p, resumeAddr, trampLen) &&
          trampLen == 31u && std::memcmp(tramp, darwin24Std, 17u) == 0 &&
          detail::read_le64(tramp + 17u + 6u) == resumeAddr);
    check("non-canonical hook/resume addresses rejected fail-closed",
          !encode_detour(detour, sizeof(detour), p.len, 0x00007FFF00001000ull) &&
          !encode_trampoline(tramp, sizeof(tramp), p, 0x00007FFF00001000ull, trampLen));

    // 2. Darwin 25 extended frame with [rsp] save + stack local zeroing + sub imm32
    const uint8_t darwin25Ext[] = {
        0x55,                                           // push rbp (1)
        0x48, 0x8B, 0xEC,                               // mov rbp, rsp alt (4)
        0x48, 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00,       // sub $0x100, rsp (11)
        0x48, 0x89, 0x04, 0x24,                         // mov [rsp], rax (15)
        0xC7, 0x45, 0xFC, 0x00, 0x00, 0x00, 0x00,       // mov dword [rbp-4], 0 (not reached)
    };
    check("Darwin 25 extended frame decodes exact 15 B with [rsp] SIB",
          decode_multi_prologue(darwin25Ext, sizeof(darwin25Ext), kDarwin25, p) &&
          p.len == 15u && p.profile == PrologueProfile::kDarwin25ExtendedFrame);

    // 3. Darwin 25 GS stack-canary load inside prologue
    const uint8_t darwin25Canary[] = {
        0x55,                                           // push rbp (1)
        0x48, 0x89, 0xE5,                               // mov rbp, rsp (4)
        0x41, 0x57,                                     // push r15 (6)
        0x48, 0x83, 0xEC, 0x20,                         // sub $0x20, rsp (10)
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, // mov rax, gs:[0x28] (19)
    };
    check("Darwin 25 GS stack canary prologue decodes exact 19 B",
          decode_multi_prologue(darwin25Canary, sizeof(darwin25Canary), kDarwin25, p) &&
          p.len == 19u && p.hasStackCanary && p.profile == PrologueProfile::kDarwin25ExtendedFrame);

    // 4. CET endbr64 prefixed prologue
    const uint8_t cetPrologue[] = {
        0xF3, 0x0F, 0x1E, 0xFA,                         // endbr64 (4)
        0x55,                                           // push rbp (5)
        0x48, 0x89, 0xE5,                               // mov rbp, rsp (8)
        0x41, 0x57,                                     // push r15 (10)
        0x48, 0x83, 0xEC, 0x18,                         // sub $0x18, rsp (14 exact)
    };
    check("CET endbr64 prologue decodes exact 14 B",
          decode_multi_prologue(cetPrologue, sizeof(cetPrologue), kDarwin25, p) &&
          p.len == 14u && p.hasEndbr64 && p.profile == PrologueProfile::kCetEndbr64Frame);

    // 5. Padded patchable-entry prologue (5-byte NOP + frame + pushes + imm)
    const uint8_t paddedPrologue[] = {
        0x0F, 0x1F, 0x44, 0x00, 0x00,                   // 5-byte NOP (5)
        0x55,                                           // push rbp (6)
        0x48, 0x89, 0xE5,                               // mov rbp, rsp (9)
        0xB8, 0x01, 0x00, 0x00, 0x00,                   // mov eax, 1 (14 exact)
    };
    check("padded entry prologue decodes exact 14 B",
          decode_multi_prologue(paddedPrologue, sizeof(paddedPrologue), kDarwin24, p) &&
          p.len == 14u && p.hasLeadingPad && p.profile == PrologueProfile::kPaddedEntryFrame);

    // Fail-closed rejections
    check("unsupported Darwin 23 rejects valid prologue bytes",
          !decode_multi_prologue(darwin24Std, sizeof(darwin24Std), kDarwin23, p));

    const uint8_t badRipMov[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57,
        0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00, // RIP-relative load
        0x53, 0x90
    };
    check("RIP-relative mov rejected fail-closed",
          !decode_multi_prologue(badRipMov, sizeof(badRipMov), kDarwin25, p));

    const uint8_t badRipLea[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57,
        0x48, 0x8D, 0x05, 0x10, 0x00, 0x00, 0x00, // RIP-relative lea
        0x53, 0x90
    };
    check("RIP-relative lea rejected fail-closed",
          !decode_multi_prologue(badRipLea, sizeof(badRipLea), kDarwin25, p));

    const uint8_t badAbsSib[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57,
        0x48, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, // non-GS disp32-only SIB
        0x90
    };
    check("non-GS absolute disp32 SIB rejected fail-closed",
          !decode_multi_prologue(badAbsSib, sizeof(badAbsSib), kDarwin25, p));

    const uint8_t badCall[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
        0xE8, 0x00, 0x00, 0x00, 0x00, 0x53, 0x90
    };
    check("CALL inside detour window rejected fail-closed",
          !decode_multi_prologue(badCall, sizeof(badCall), kDarwin24, p));

    const uint8_t badJcc[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x74, 0x08, 0x53, 0x90, 0x90, 0x90, 0x90, 0x90
    };
    check("Jcc inside detour window rejected fail-closed",
          !decode_multi_prologue(badJcc, sizeof(badJcc), kDarwin25, p));

    const uint8_t badInt3[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0xCC, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
    };
    check("INT3 trap inside detour window rejected fail-closed",
          !decode_multi_prologue(badInt3, sizeof(badInt3), kDarwin25, p));

    const uint8_t badNoFrame[] = {
        0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x90
    };
    check("non-frame-pointer entry rejected",
          !decode_multi_prologue(badNoFrame, sizeof(badNoFrame), kDarwin24, p));

    check("truncated 13-byte buffer rejected",
          !decode_multi_prologue(darwin24Std, 13u, kDarwin24, p));

    // Randomized 2,000-case fuzzing against decoder bounds & invariants
    XorShift64 rng { 0xDEC0DE2425009999ull };
    bool fuzzOk = true;
    for (int i = 0; i < 2000; ++i) {
        uint8_t buf[kMaxPrologueBytes] {};
        const size_t len = static_cast<size_t>(rng.range(kMaxPrologueBytes + 1u));
        for (size_t j = 0u; j < len; ++j) buf[j] = static_cast<uint8_t>(rng.next() & 0xFFu);
        if ((i & 3) == 0 && len >= 4u) {
            // Bias 25% of inputs with valid frame-pointer prefix to exercise deep body decoding
            buf[0] = 0x55u; buf[1] = 0x48u; buf[2] = 0x89u; buf[3] = 0xE5u;
        }
        DecodedMultiPrologue fp {};
        const DarwinVersion dv = (i & 1) ? kDarwin25 : kDarwin24;
        if (decode_multi_prologue(buf, len, dv, fp)) {
            if (fp.len < kMinDetourBytes || fp.len > kMaxPrologueBytes || fp.len > len ||
                fp.profile == PrologueProfile::kNone ||
                std::memcmp(fp.bytes, buf, fp.len) != 0) {
                fuzzOk = false;
                break;
            }
        }
    }
    check("2,000-case prologue decoder fuzzing preserves bounds and fail-closed safety", fuzzOk);
}

void test_amfi_autoskip_state_machine() {
    constexpr DarwinVersion kDarwin24 { 24u, 5u, 0u };
    constexpr DarwinVersion kDarwin25 { 25u, 2u, 0u };
    const uint8_t validPrologue[] = {
        0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
        0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xEC, 0x28
    };
    const char *kMetalBin        = "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal";
    const char *kVtBin           = "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib";
    const char *kStandaloneRadv  = "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib";
    const char *kRadvBin         = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib";
    const char *kM2vrtBin        = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_m2vrt.dylib";
    const char *kFxBin           = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnetfx.dylib";
    const char *kVaBin           = "/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver";
    const char *kRetiredXlateBin = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib";

    check("pure v0.3.0 allowlist permits standalone RADV and active bundle binaries only",
          is_allowlisted_garnet_bundle_binary(kMetalBin) &&
          is_allowlisted_garnet_bundle_binary(kVtBin) &&
          is_allowlisted_garnet_bundle_binary(kStandaloneRadv) &&
          is_allowlisted_garnet_bundle_binary(kRadvBin) &&
          is_allowlisted_garnet_bundle_binary(kM2vrtBin) &&
          is_allowlisted_garnet_bundle_binary(kFxBin) &&
          is_allowlisted_garnet_bundle_binary(kVaBin) &&
          !is_allowlisted_garnet_bundle_binary(kRetiredXlateBin) &&
          !is_allowlisted_garnet_bundle_binary(nullptr) &&
          !is_allowlisted_garnet_bundle_binary(""));

    // 1. Boot-arg kill switch disables hook unconditionally
    AdaptiveWebKitHookMachine m {};
    BootHookConfig killCfg {};
    killCfg.webkitBootArgPresent = true;
    killCfg.webkitBootArgVal = 0u;
    check("garnet-webkitgpu=0 enters kDisabledByBootArg",
          m.configure(kDarwin25, killCfg) == AdaptiveHookState::kDisabledByBootArg);
    AmfiClearanceProbe deniedProbe { true, true, true, false, false };
    check("disabled hook ignores probe and never patches",
          m.applyAmfiProbe(deniedProbe) == HookPatchAction::kNone &&
          !m.commitProloguePatch(validPrologue, sizeof(validPrologue), true) &&
          m.state() == AdaptiveHookState::kDisabledByBootArg);

    // 2. Unsupported Darwin fails closed
    check("Darwin 23.x enters kUnsupportedDarwin",
          m.configure({23u, 6u, 0u}, BootHookConfig {}) == AdaptiveHookState::kUnsupportedDarwin &&
          m.applyAmfiProbe(deniedProbe) == HookPatchAction::kNone);

    // 3. Full AMFIAnchor + Seatbelt native clearance => AUTO-SKIP (zero kernel text patch!)
    check("configure Darwin 25 default",
          m.configure(kDarwin25, BootHookConfig {}) == AdaptiveHookState::kUnprobed);
    AmfiClearanceProbe fullClear { true, true, true, true, true };
    check("full native clearance auto-skips hook cleanly",
          m.applyAmfiProbe(fullClear) == HookPatchAction::kNone &&
          m.state() == AdaptiveHookState::kAutoSkippedAmfiNative &&
          !m.isPatchActive() &&
          m.telemetry().autoSkipTransitions == 1ull &&
          m.telemetry().amfiNativeWebKit && m.telemetry().amfiNativeVtXpc);
    check("auto-skipped machine never exempts mmap",
          !m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin)));

    // 4. garnet-gva=0 + WebKit natively cleared => AUTO-SKIP even if VT XPC is not cleared
    BootHookConfig noGvaCfg {};
    noGvaCfg.gvaBootArgPresent = true;
    noGvaCfg.gvaBootArgVal = 0u;
    m.configure(kDarwin24, noGvaCfg);
    AmfiClearanceProbe webKitOnlyClear { true, true, true, true, false };
    check("garnet-gva=0 + WebKit native clearance auto-skips hook",
          m.applyAmfiProbe(webKitOnlyClear) == HookPatchAction::kNone &&
          m.state() == AdaptiveHookState::kAutoSkippedAmfiNative);

    // 5. Partial clearance: WebKit cleared, AppleGVA VT XPC still denied => STAYS ARMED for VT XPC ONLY
    m.configure(kDarwin25, BootHookConfig {});
    check("partial clearance (VT XPC denied) requests patch",
          m.applyAmfiProbe(webKitOnlyClear) == HookPatchAction::kInstallPatch &&
          m.state() == AdaptiveHookState::kPendingPatch);
    check("commitProloguePatch arms narrowed VT XPC scope",
          m.commitProloguePatch(validPrologue, sizeof(validPrologue), true) &&
          m.state() == AdaptiveHookState::kArmedActive &&
          !m.telemetry().armedWebKit && m.telemetry().armedVtXpc);
    check("narrowed VT XPC scope allows VTDecoderXPCService & VTEncoderXPCService, refuses WebKit",
          m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCService", kVaBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("VTEncoderXPCService", kMetalBin)) &&
          !m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin)));

    // 6. Partial clearance: VT XPC cleared, Safari WebGPU denied => STAYS ARMED for WebKit ONLY
    m.configure(kDarwin24, BootHookConfig {});
    AmfiClearanceProbe vtOnlyClear { true, true, true, false, true };
    check("partial clearance (WebKit denied) arms narrowed WebKit scope",
          m.applyAmfiProbe(vtOnlyClear) == HookPatchAction::kInstallPatch &&
          m.commitProloguePatch(validPrologue, sizeof(validPrologue), true) &&
          m.telemetry().armedWebKit && !m.telemetry().armedVtXpc);
    check("narrowed WebKit scope allows Safari WebGPU, refuses VTDecoderXPCService",
          m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin)) &&
          !m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCService", kVaBin)));

    // 7. Incomplete probe or missing AMFIAnchor never auto-skips; arms both Safari WebGPU + AppleGVA
    m.configure(kDarwin25, BootHookConfig {});
    AmfiClearanceProbe incompleteProbe { false, true, true, true, true };
    check("incomplete probe fails closed to arming hook (no unsafe auto-skip)",
          m.applyAmfiProbe(incompleteProbe) == HookPatchAction::kInstallPatch &&
          m.commitProloguePatch(validPrologue, sizeof(validPrologue), true) &&
          m.telemetry().armedWebKit && m.telemetry().armedVtXpc);

    // Verify strict runtime security gates while fully armed
    check("armed allows Safari WebGPU and AppleGVA VT XPC on verified root bundle including libgarnet_m2vrt.dylib",
          m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kM2vrtBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.WebContent", kMetalBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.WebContent", kM2vrtBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCServ", kVaBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCService", kM2vrtBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("VTEncoderXPCSer", kVaBin)) &&
          m.shouldExemptMmap(make_valid_mmap_req("replayd", kVaBin)));

    const uint64_t deniesBeforeRetired = m.telemetry().deniedCount;
    check("retired libgarnetxlate.dylib is rejected fail-closed for WebKit and VT XPC on pure v0.3.0",
          !m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU", kRetiredXlateBin)) &&
          !m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCService", kRetiredXlateBin)) &&
          m.telemetry().deniedCount == deniesBeforeRetired + 2ull);

    auto unverifiedSig = make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin);
    unverifiedSig.amfiSignatureVerified = false;
    check("missing AMFIAnchor signature verification refused", !m.shouldExemptMmap(unverifiedSig));

    auto badUid = make_valid_mmap_req("VTDecoderXPCService", kVaBin);
    badUid.fileUid = 501u;
    check("non-root file owner refused", !m.shouldExemptMmap(badUid));

    auto writable = make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin);
    writable.fileMode = 0775u;
    check("group-writable bundle binary refused", !m.shouldExemptMmap(writable));

    auto noExec = make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin);
    noExec.mountNoExec = true;
    check("MNT_NOEXEC mount refused", !m.shouldExemptMmap(noExec));

    auto alreadyAllowed = make_valid_mmap_req("com.apple.WebKit.GPU", kMetalBin);
    alreadyAllowed.origRet = 0;
    check("origRet==0 fast path never overrides", !m.shouldExemptMmap(alreadyAllowed));

    check("spoofed proc and non-allowlisted bundle binary refused",
          !m.shouldExemptMmap(make_valid_mmap_req("com.apple.Safari", kMetalBin)) &&
          !m.shouldExemptMmap(make_valid_mmap_req("VTDecoderXPCServiceEvil", kVaBin)) &&
          !m.shouldExemptMmap(make_valid_mmap_req("com.apple.WebKit.GPU",
                                                  "/Library/GPUBundles/GarnetMetal.bundle/../Evil.dylib")));

    // 8. Live transition: armed -> re-probe confirms native clearance => kRemovePatch + auto-skip
    check("re-probe with full clearance emits kRemovePatch and auto-skips",
          m.applyAmfiProbe(fullClear) == HookPatchAction::kRemovePatch &&
          m.state() == AdaptiveHookState::kAutoSkippedAmfiNative &&
          !m.isPatchActive());

    // 9. Revocation transition: auto-skipped -> re-probe sees denial => kInstallPatch -> re-arm
    check("revocation re-probe emits kInstallPatch and re-arms cleanly",
          m.applyAmfiProbe(deniedProbe) == HookPatchAction::kInstallPatch &&
          m.commitProloguePatch(validPrologue, sizeof(validPrologue), true) &&
          m.state() == AdaptiveHookState::kArmedActive);

    // 10. Missing mp_rendezvous_no_intrs fails closed to kPrologueRejected
    AdaptiveWebKitHookMachine noSmp {};
    noSmp.configure(kDarwin25, BootHookConfig {});
    check("missing mp_rendezvous_no_intrs fails closed",
          noSmp.applyAmfiProbe(deniedProbe) == HookPatchAction::kInstallPatch &&
          !noSmp.commitProloguePatch(validPrologue, sizeof(validPrologue), false) &&
          noSmp.state() == AdaptiveHookState::kPrologueRejected &&
          !noSmp.isPatchActive());

    // 11. Clean disarm preserves telemetry counters
    const uint64_t prevWebKitAllows = m.telemetry().webkitAllowCount;
    const uint64_t prevVtAllows = m.telemetry().vtXpcAllowCount;
    check("disarm transitions to kDisarmed and preserves telemetry counters",
          m.disarm() && m.state() == AdaptiveHookState::kDisarmed &&
          !m.isPatchActive() &&
          m.telemetry().webkitAllowCount == prevWebKitAllows &&
          m.telemetry().vtXpcAllowCount == prevVtAllows &&
          prevWebKitAllows >= 2ull && prevVtAllows >= 3ull);
}

} // namespace

int main() {
    test_rdna4_sku_table_and_r9700();
    test_ip_discovery_dispatch_and_rdna5_extensibility();
    test_multigpu_registry_isolation_and_churn();
    test_vram_slab_pool_unit_and_stress();
    test_low_va_allocator_unit_and_stress();
    test_darwin24_25_multi_prologue_decoder();
    test_amfi_autoskip_state_machine();

    std::printf("test_v030_foundations: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed ? 1 : 0;
}
