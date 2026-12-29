// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan integration tests for Track 2 (v030 kernel wiring):
//   1. amdgpu_ip_dispatch_pure.h (boot-arg kill-switch, IPBaseTable -> IpVersionSet,
//      multi-GPU registry, table-driven ops dispatch, GFX 13.x fail-closed).
//   2. garnet_vram_slab_bridge_pure.h (boot-arg kill-switch, Small-BAR & Full-BAR
//      arena planning, VRAMAllocation packing/unpacking, ABA double-free guards,
//      >64 MiB range fallback, slab+range free-bytes parity, coalescing <4 GiB
//      LowVaMapTrackerT reserve/carve/release).
//   3. webkit_mmap_hook_pure.h + garnet_webkit_prologue_pure.h (boot-arg kill-switch,
//      Darwin 24/25 multi-prologue decode + AMFIAnchor auto-skip state machine +
//      BootKC deferred root-mount interplay).

#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_ip_dispatch_pure.h"
#include "amd/garnet_vram_slab_bridge_pure.h"
#include "amd/garnet_submit_pure.h"
#include "amd/rebar_bartest_pure.h"
#include "amd/rebar_pure.h"
#include "amd/sdma_user_ring_pure.h"
#include "amd/session_seqno_page_pure.h"
#include "amd/timeline_syncobj_pure.h"
#include "amd/vram_pressure_pure.h"
#include "dcn/dcn41_mall_pure.h"
#include "dcn/dcn_odm_mst_pure.h"
#include "garnet_vfs_guard_pure.h"
#include "webkit_mmap_hook_pure.h"
#include "../v030/garnet_webkit_prologue_pure.h"

#include <cstdio>
#include <cstring>
#include <memory>

static int gPassed = 0;
static int gFailed = 0;

static void check(const char *name, bool cond) {
    if (cond) {
        ++gPassed;
    } else {
        ++gFailed;
        std::printf("FAIL: %s\n", name);
    }
}

static void test_ip_dispatch_bridge() {
    using namespace amdgpu::ip_dispatch;
    using namespace garnet::v030;

    // 1. Boot-arg kill-switch (default-ON unless garnet-ip-dispatch=0)
    check("ip_dispatch default ON when boot-arg absent", boot_enabled(false, 0u));
    check("ip_dispatch ON when garnet-ip-dispatch=1", boot_enabled(true, 1u));
    check("ip_dispatch OFF when garnet-ip-dispatch=0", !boot_enabled(true, 0u));

    // 2. Navi 48 (0x7550) IPBaseTable -> IpVersionSet & VramGeometry
    amdgpu::IPBaseTable n48Ip {};
    n48Ip.set(amdgpu::IPBlock::GC, 0x1000u);
    n48Ip.set(amdgpu::IPBlock::GMC, 0x2000u);
    n48Ip.set(amdgpu::IPBlock::SDMA0, 0x3000u);
    n48Ip.set(amdgpu::IPBlock::VCN, 0x4000u);
    n48Ip.set(amdgpu::IPBlock::DMU, 0x5000u);
    n48Ip.setVersion(amdgpu::IPBlock::GC,    amdgpu::IPVersion { 12u, 0u, 1u });
    n48Ip.setVersion(amdgpu::IPBlock::GMC,   amdgpu::IPVersion { 12u, 0u, 0u });
    n48Ip.setVersion(amdgpu::IPBlock::SDMA0, amdgpu::IPVersion { 7u,  0u, 1u });
    n48Ip.setVersion(amdgpu::IPBlock::VCN,   amdgpu::IPVersion { 5u,  0u, 0u });
    n48Ip.setVersion(amdgpu::IPBlock::DMU,   amdgpu::IPVersion { 4u,  0u, 1u });

    const IpVersionSet n48Vers = build_ip_version_set(n48Ip, /*hasActiveVcn=*/true, /*hasDcn=*/true);
    check("Navi 48 GC 12.0.1 mapped with RDNA4 integrated MES 12.1.0",
          n48Vers.get(IpBlockKind::kGfx)  == IpVersion { 12u, 0u, 1u } &&
          n48Vers.get(IpBlockKind::kGmc)  == IpVersion { 12u, 0u, 0u } &&
          n48Vers.get(IpBlockKind::kMes)  == IpVersion { 12u, 1u, 0u } &&
          n48Vers.get(IpBlockKind::kSdma) == IpVersion { 7u,  0u, 1u } &&
          n48Vers.get(IpBlockKind::kVcn)  == IpVersion { 5u,  0u, 0u } &&
          n48Vers.get(IpBlockKind::kDcn)  == IpVersion { 4u,  0u, 1u });

    const SkuInfo *n48Sku = lookup_sku(kVendorAmd, 0x7550u, 0xC0u);
    const SkuInfo *r9700Sku = lookup_sku(kVendorAmd, 0x7551u, 0xC0u);
    const SkuInfo *n44Sku = lookup_sku(kVendorAmd, 0x7590u, 0xC0u);
    check("RDNA 4 SKU table resolves Navi 48 (0x7550), AI PRO R9700 (0x7551), Navi 44 (0x7590)",
          n48Sku != nullptr && r9700Sku != nullptr && n44Sku != nullptr);

    const VramGeometry n48FullBar = build_vram_geometry(
        16ull << 30, 16ull << 30, 0x8000000000ull, 16ull << 30, n48Sku);
    check("Navi 48 Full-BAR geometry sets rebarFull=true",
          n48FullBar.rebarFull && n48FullBar.totalBytes == (16ull << 30) &&
          n48FullBar.visibleBytes == (16ull << 30) && n48FullBar.highBytes == 0ull);

    const VramGeometry n44SmallBar = build_vram_geometry(
        8ull << 30, 256ull << 20, 0x8000000000ull, 256ull << 20, n44Sku);
    check("Navi 44 Small-BAR geometry sets rebarFull=false and splits highBytes",
          !n44SmallBar.rebarFull && n44SmallBar.totalBytes == (8ull << 30) &&
          n44SmallBar.visibleBytes == (256ull << 20) &&
          n44SmallBar.highBytes == ((8ull << 30) - (256ull << 20)));

    // 3. Multi-GPU GarnetEngineRegistry + table-driven ops dispatch (Navi 48 + R9700 + Navi 44)
    auto reg = std::make_unique<GarnetEngineRegistry>();
    auto tbl = std::make_unique<IpDispatchTable>();

    static uint32_t gEarlyCalls = 0u;
    gEarlyCalls = 0u;
    auto dummyEarly = [](void *, uint32_t) -> int32_t { ++gEarlyCalls; return 0; };
    auto dummyOp    = [](void *, uint32_t) -> int32_t { return 0; };

    static const IpBlockOps kGfx12_0_0 { IpBackendId::kGfx12_0_0, "gfx_v12_0_0", dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kGfx12Csa | GpuCap::kComputePm4 };
    static const IpBlockOps kGfx12_0_1 { IpBackendId::kGfx12_0_1, "gfx_v12_0_1", dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kGfx12Csa | GpuCap::kComputePm4 };
    static const IpBlockOps kGmc12_0   { IpBackendId::kGmc12_0,   "gmc_v12_0",   dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kNone };
    static const IpBlockOps kMes12_1   { IpBackendId::kMes12_1,   "mes_v12_1",   dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kMesUmq };
    static const IpBlockOps kSdma7_0   { IpBackendId::kSdma7_0,   "sdma_v7_0",   dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kTimeline64 };
    static const IpBlockOps kVcn5_0    { IpBackendId::kVcn5_0,    "vcn_v5_0",    dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kVcn5 };
    static const IpBlockOps kDcn4_0_1  { IpBackendId::kDcn4_0_1,  "dcn_v4_0_1",  dummyEarly, dummyOp, dummyOp, dummyOp, dummyOp, GpuCap::kDcn4Mpo };

    check("register all 7 RDNA4 ops tables succeeds",
          tbl->registerExtension(IpBlockKind::kGfx,  { 12u, 0u, 0u     }, &kGfx12_0_0) == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kGfx,  { 12u, 0u, 1u     }, &kGfx12_0_1) == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kGmc,  { 12u, 0u, kIpAny }, &kGmc12_0)   == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kMes,  { 12u, 1u, kIpAny }, &kMes12_1)   == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kSdma, { 7u,  0u, kIpAny }, &kSdma7_0)   == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kVcn,  { 5u,  0u, kIpAny }, &kVcn5_0)    == DispatchStatus::kOk &&
          tbl->registerExtension(IpBlockKind::kDcn,  { 4u,  0u, 1u     }, &kDcn4_0_1)  == DispatchStatus::kOk);

    // Navi 48 (0x7550)
    InstanceRegisterParams p0 {};
    p0.pciRegistryId = 0x10000001ull;
    p0.bdf           = PciBdf { 0u, 3u, 0u, 0u };
    p0.pciVendorId   = kVendorAmd;
    p0.pciDeviceId   = 0x7550u;
    p0.pciRevId      = 0xC0u;
    p0.ipVersions    = n48Vers;
    p0.vram          = n48FullBar;
    InstanceHandle h0 {};
    check("Navi 48 0x7550 registers cleanly",
          reg->registerInstance(p0, *tbl, h0) == RegistryStatus::kOk && h0.isValid());

    // AI PRO R9700 (0x7551) with 32 GiB VRAM
    InstanceRegisterParams p1 = p0;
    p1.pciRegistryId = 0x10000002ull;
    p1.bdf           = PciBdf { 0u, 4u, 0u, 0u };
    p1.pciDeviceId   = 0x7551u;
    p1.vram          = build_vram_geometry(32ull << 30, 32ull << 30, 0xC000000000ull, 32ull << 30, r9700Sku);
    InstanceHandle h1 {};
    check("AI PRO R9700 0x7551 registers cleanly alongside Navi 48",
          reg->registerInstance(p1, *tbl, h1) == RegistryStatus::kOk && h1.isValid() &&
          reg->activeCount() == 2u);

    // Navi 44 (0x7590) with GC 12.0.0 + SDMA 7.0.0 + headless (no DCN/VCN)
    amdgpu::IPBaseTable n44Ip {};
    n44Ip.set(amdgpu::IPBlock::GC, 0x1000u);
    n44Ip.set(amdgpu::IPBlock::SDMA0, 0x3000u);
    n44Ip.setVersion(amdgpu::IPBlock::GC,    amdgpu::IPVersion { 12u, 0u, 0u });
    n44Ip.setVersion(amdgpu::IPBlock::SDMA0, amdgpu::IPVersion { 7u,  0u, 0u });
    const IpVersionSet n44Vers = build_ip_version_set(n44Ip, /*hasActiveVcn=*/false, /*hasDcn=*/false);
    check("Navi 44 headless has GC 12.0.0, MES 12.1.0, and empty DCN/VCN",
          n44Vers.get(IpBlockKind::kGfx) == IpVersion { 12u, 0u, 0u } &&
          n44Vers.get(IpBlockKind::kMes) == IpVersion { 12u, 1u, 0u } &&
          n44Vers.get(IpBlockKind::kDcn).isAbsent() &&
          n44Vers.get(IpBlockKind::kVcn).isAbsent());

    InstanceRegisterParams p2 {};
    p2.pciRegistryId = 0x10000003ull;
    p2.bdf           = PciBdf { 0u, 5u, 0u, 0u };
    p2.pciVendorId   = kVendorAmd;
    p2.pciDeviceId   = 0x7590u;
    p2.pciRevId      = 0xC0u;
    p2.ipVersions    = n44Vers;
    p2.vram          = n44SmallBar;
    InstanceHandle h2 {};
    check("Navi 44 0x7590 headless registers cleanly",
          reg->registerInstance(p2, *tbl, h2) == RegistryStatus::kOk && h2.isValid() &&
          reg->activeCount() == 3u);

    const GarnetEngineInstance *inst0 = reg->get(h0);
    check("Navi 48 resolved ops invoke earlyInit callbacks",
          inst0 != nullptr && inst0->ipOps.get(IpBlockKind::kGfx) != nullptr &&
          inst0->ipOps.get(IpBlockKind::kGfx)->earlyInit(nullptr, 0u) == 0 &&
          gEarlyCalls == 1u);

    // 4. Fail-closed GFX 13.x future silicon slot
    amdgpu::IPBaseTable gfx13Ip {};
    gfx13Ip.set(amdgpu::IPBlock::GC, 0x1000u);
    gfx13Ip.set(amdgpu::IPBlock::SDMA0, 0x3000u);
    gfx13Ip.setVersion(amdgpu::IPBlock::GC,    amdgpu::IPVersion { 13u, 0u, 0u });
    gfx13Ip.setVersion(amdgpu::IPBlock::SDMA0, amdgpu::IPVersion { 8u,  0u, 0u });
    const IpVersionSet gfx13Vers = build_ip_version_set(gfx13Ip, /*hasActiveVcn=*/false, /*hasDcn=*/false);
    check("GFX 13.x does NOT synthesize RDNA4 MES 12.1.0",
          gfx13Vers.get(IpBlockKind::kGfx) == IpVersion { 13u, 0u, 0u } &&
          gfx13Vers.get(IpBlockKind::kMes).isAbsent());
    ResolvedIpOps gfx13Ops {};
    IpBlockKind failedBlock = IpBlockKind::kCount;
    check("GFX 13.x fails closed with kReservedFutureIp",
          tbl->resolveAll(gfx13Vers, gfx13Ops, &failedBlock) == DispatchStatus::kReservedFutureIp &&
          failedBlock == IpBlockKind::kGfx &&
          std::strcmp(dispatch_status_name(DispatchStatus::kReservedFutureIp), "reserved-future-ip") == 0);

    // Teardown & stale handle rejection
    check("unregister Navi 44 succeeds and rejects double-unregister",
          reg->unregisterInstance(h2) == RegistryStatus::kOk &&
          reg->get(h2) == nullptr &&
          reg->unregisterInstance(h2) == RegistryStatus::kNotFound &&
          reg->activeCount() == 2u &&
          std::strcmp(registry_status_name(RegistryStatus::kOk), "active") == 0);

    // 5. Real VBIOS-carved VRAM registerInstance regression (RX 9070 GRE 12224 MiB)
    const SkuInfo *greSku = lookup_sku(kVendorAmd, 0x7550u, 0xC2u);
    InstanceRegisterParams pGre = p0;
    pGre.pciRegistryId = 0x10000004ull;
    pGre.bdf           = PciBdf { 0u, 6u, 0u, 0u };
    pGre.pciRevId      = 0xC2u;
    pGre.vram          = build_vram_geometry(12224ull << 20, 12224ull << 20, 0xA000000000ull, 16ull << 30, greSku);
    InstanceHandle hGre {};
    check("RX 9070 GRE (7550 C2) with VBIOS-carved 12224 MiB VRAM registers cleanly",
          greSku != nullptr &&
          reg->registerInstance(pGre, *tbl, hGre) == RegistryStatus::kOk &&
          hGre.isValid() &&
          reg->unregisterInstance(hGre) == RegistryStatus::kOk);
}

static void test_vram_slab_bridge() {
    using namespace amdgpu::vram_slab;
    using namespace garnet::v030;

    // 1. Boot-arg kill-switch (default-ON unless garnet-vram-slab=0)
    check("vram_slab default ON when boot-arg absent", boot_enabled(false, 0u));
    check("vram_slab ON when garnet-vram-slab=1", boot_enabled(true, 1u));
    check("vram_slab OFF when garnet-vram-slab=0", !boot_enabled(true, 0u));

    // 2. Arena planning across Small-BAR, Full-BAR, and tiny pool fallback
    const SlabArenaPlan sbVis = plan_slab_arena(232ull << 20, /*isSmallBarVis=*/true);
    check("Small-BAR 232 MiB vis carves 4 MiB chunks <= 12.5% BAR0",
          sbVis.valid && sbVis.chunkBytes == (4ull << 20) &&
          sbVis.chunkCount >= 2u && sbVis.chunkCount <= 4u &&
          sbVis.arenaBytes <= (32ull << 20));

    const SlabArenaPlan fbVis = plan_slab_arena(15ull << 30, /*isSmallBarVis=*/false);
    check("Full-BAR 15 GiB vis carves 16 x 64 MiB = 1 GiB arena",
          fbVis.valid && fbVis.chunkBytes == kSlabMaxBytes &&
          fbVis.chunkCount == kKernelSlabMaxChunks &&
          fbVis.arenaBytes == (1ull << 30));

    const SlabArenaPlan tiny = plan_slab_arena(16ull << 20, /*isSmallBarVis=*/true);
    check("Tiny 16 MiB pool declines slab carving safely", !tiny.valid);

    // 3. Live pool + VRAMBumpAllocator integration: Small-BAR vis + Full-BAR hi
    constexpr uint64_t kVisBaseMc = 0x8000000000ull + (24ull << 20);
    constexpr uint64_t kVisPoolSz = 512ull << 20;
    uint8_t dummyCpuBuf[64] {};

    amdgpu::VRAMBumpAllocator rangeAlloc {};
    rangeAlloc.init(kVisBaseMc, kVisPoolSz, dummyCpuBuf);
    const uint64_t initialRangeFree = rangeAlloc.bytes_free();

    const SlabArenaPlan plan = plan_slab_arena(rangeAlloc.size(), /*isSmallBarVis=*/false);
    check("512 MiB pool plans 2 x 64 MiB chunks",
          plan.valid && plan.chunkBytes == kSlabMaxBytes && plan.chunkCount == 2u);

    amdgpu::VRAMAllocation arena {};
    check("carve 64 MiB-aligned slab arena from VRAMBumpAllocator",
          rangeAlloc.alloc(plan.arenaBytes, plan.chunkBytes, &arena) &&
          (arena.gpu_va & (plan.chunkBytes - 1ull)) == 0ull);

    auto pool = std::make_unique<KernelSlabPool>();
    check("KernelSlabPool initializes over carved arena",
          pool->init(arena.gpu_va, arena.size, plan.chunkBytes) == AllocStatus::kOk);

    // Total free parity: rangeFree + slabFree == initialRangeFree!
    const uint64_t slabFree0 = compute_slab_free_bytes(pool->arenaBytes(), pool->allocatedBytesLive());
    check("rangeFree + slabFree equals initial pool free (zero double-counting)",
          rangeAlloc.bytes_free() + slabFree0 == initialRangeFree);

    // Allocate 12 KiB from slab -> 16 KiB bucket, pack into VRAMAllocation, unpack, free
    SlabAllocation sa {};
    check("slab alloc 12 KiB succeeds in O(1)",
          pool->alloc(12ull << 10, 4096ull, sa) == AllocStatus::kOk);
    amdgpu::VRAMAllocation va {};
    pack_slab_into_vram(sa, arena.gpu_va, static_cast<uint8_t *>(arena.cpu_ptr),
                        /*hi=*/false, 4096ull, va);
    check("pack_slab_into_vram preserves gpu_va, cpu_ptr, size=16 KiB, slab_valid=1",
          va.gpu_va == sa.gpuVa &&
          va.cpu_ptr == static_cast<uint8_t *>(arena.cpu_ptr) + (sa.gpuVa - arena.gpu_va) &&
          va.size == (16ull << 10) &&
          va.slab_requested == (12u << 10) &&
          va.slab_valid == 1u && va.slab_hi == 0u);

    const uint64_t slabFreeAfterAlloc =
        compute_slab_free_bytes(pool->arenaBytes(), pool->allocatedBytesLive());
    check("slab free decreases by exact 16 KiB bucket",
          slabFreeAfterAlloc == slabFree0 - (16ull << 10));

    // >64 MiB allocation returns kTooLarge and falls back to VRAMBumpAllocator
    SlabAllocation bigSa {};
    amdgpu::VRAMAllocation bigVa {};
    check(">64 MiB returns kTooLarge from slab and succeeds from VRAMBumpAllocator",
          pool->alloc(96ull << 20, 2ull << 20, bigSa) == AllocStatus::kTooLarge &&
          rangeAlloc.alloc(96ull << 20, 2ull << 20, &bigVa) &&
          bigVa.slab_valid == 0u && bigVa.size == (96ull << 20));
    rangeAlloc.free(bigVa);

    // Unpack and free slab allocation; second free must be rejected by ABA double-free guard
    SlabAllocation unpacked {};
    check("unpack_vram_to_slab round-trips exact SlabAllocation",
          unpack_vram_to_slab(va, unpacked) &&
          unpacked.gpuVa == sa.gpuVa &&
          unpacked.chunkIdx == sa.chunkIdx &&
          unpacked.slotIdx == sa.slotIdx &&
          unpacked.chunkGeneration == sa.chunkGeneration &&
          unpacked.slotGeneration == sa.slotGeneration);
    check("first slab free succeeds, second rejects as kDoubleFree",
          pool->free(unpacked) == AllocStatus::kOk &&
          pool->free(unpacked) == AllocStatus::kDoubleFree &&
          pool->doubleFreeRejects() == 1ull);

    // High-VRAM packing must keep cpu_ptr == nullptr and slab_hi == 1
    SlabAllocation hiSa {};
    check("alloc for hi-pool packing test succeeds",
          pool->alloc(64ull << 10, 64ull << 10, hiSa) == AllocStatus::kOk);
    amdgpu::VRAMAllocation hiVa {};
    pack_slab_into_vram(hiSa, arena.gpu_va, nullptr, /*hi=*/true, 64ull << 10, hiVa);
    check("hi-pool VRAMAllocation has null cpu_ptr and slab_hi=1",
          hiVa.cpu_ptr == nullptr && hiVa.slab_hi == 1u && hiVa.slab_valid == 1u);
    SlabAllocation hiUnpacked {};
    check("hi-pool unpack + free restores full free bytes",
          unpack_vram_to_slab(hiVa, hiUnpacked) &&
          pool->free(hiUnpacked) == AllocStatus::kOk &&
          compute_slab_free_bytes(pool->arenaBytes(), pool->allocatedBytesLive()) == slabFree0);

    // 4. Coalescing <4 GiB LowVaMapTrackerT (reserveFixed + partial carve + releaseRange)
    auto lowVa = std::make_unique<KernelLowVaTracker>();
    check("LowVaMapTrackerT initializes cleanly",
          lowVa->init() == AllocStatus::kOk && lowVa->isInitialized());

    LowVaAllocation rFixed {};
    check("reserveFixed 64 KiB at 0x0020_0000 succeeds",
          lowVa->reserveFixed(0x00200000ull, 64ull << 10, rFixed) == AllocStatus::kOk &&
          rFixed.va == 0x00200000ull && rFixed.size == (64ull << 10));

    // Carve middle 16 KiB [0x0020_4000 .. 0x0020_8000): should leave 16 KiB prefix + 32 KiB suffix!
    const uint32_t carved = lowVa->releaseRange(0x00204000ull, 16ull << 10);
    const LowVaTelemetry tCarved = lowVa->telemetry();
    check("partial-carve releaseRange splits reservation into prefix (16 KiB) + suffix (32 KiB)",
          carved == 1u && tCarved.usedBytes == (48ull << 10) && tCarved.liveAllocations == 2u);

    // Re-reserve the carved middle 16 KiB cleanly
    LowVaAllocation rMid {};
    check("re-reserving carved hole [0x0020_4000..0x0020_8000) succeeds",
          lowVa->reserveFixed(0x00204000ull, 16ull << 10, rMid) == AllocStatus::kOk);

    // Release entire 64 KiB span -> coalesces completely back to 1 free extent
    const uint32_t clearedAll = lowVa->releaseRange(0x00200000ull, 64ull << 10);
    const LowVaTelemetry tEmpty = lowVa->telemetry();
    check("releasing whole range coalesces back to 0 used bytes and 1 free extent",
          clearedAll == 3u && tEmpty.usedBytes == 0ull && tEmpty.freeExtentCount == 1u);

    // Dynamic alloc stays strictly < 4 GiB and rejects ABA double-free
    LowVaAllocation dyn {};
    check("dynamic low-VA alloc stays < 4 GiB",
          lowVa->alloc(2ull << 20, 2ull << 20, dyn) == AllocStatus::kOk &&
          dyn.va >= kLowVaWindowBase && (dyn.va + dyn.size) <= kLowVaWindowLimit &&
          (dyn.va & ((2ull << 20) - 1ull)) == 0ull);
    check("freeHandle succeeds once and rejects second free as kDoubleFree",
          lowVa->freeHandle(dyn) == AllocStatus::kOk &&
          lowVa->freeHandle(dyn) == AllocStatus::kDoubleFree);
}

static void test_webkit_prologue_bridge() {
    using namespace garnet_webkit;
    using namespace garnet::v030;

    // 1. Kill-switch garnet-webkit-prologues=0
    check("webkit-prologues default ON when absent", prologues_boot_enabled(false, 0u));
    check("webkit-prologues ON when =1", prologues_boot_enabled(true, 1u));
    check("webkit-prologues OFF when =0", !prologues_boot_enabled(true, 0u));
    check("status_name covers kAutoSkippedAmfiNative & kUnsupportedDarwin",
          std::strcmp(status_name(HookStatus::kAutoSkippedAmfiNative), "auto-skipped-amfi-native") == 0 &&
          std::strcmp(status_name(HookStatus::kUnsupportedDarwin), "unsupported-darwin") == 0);

    // 2. Darwin 25 extended frame with GS stack canary (macOS 26)
    const uint8_t d25Canary[] = {
        0x55,                                           // push rbp
        0x48, 0x89, 0xE5,                               // mov rbp, rsp
        0x41, 0x57,                                     // push r15
        0x41, 0x56,                                     // push r14
        0x65, 0x48, 0x8B, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00, // mov rax, gs:[0x28] (17 B total)
        0x48, 0x83, 0xEC, 0x20,                         // sub $0x20, rsp
    };
    AdaptiveWebKitHookMachine m {};
    BootHookConfig cfg {};
    check("Darwin 25.4.0 configures to kUnprobed",
          m.configure(DarwinVersion { 25u, 4u, 0u }, cfg) == AdaptiveHookState::kUnprobed);

    // Honest AMFIAnchor active without native Seatbelt clearance -> kInstallPatch
    AmfiClearanceProbe partialProbe {};
    partialProbe.probeCompleted        = true;
    partialProbe.amfiAnchorActive      = true;
    partialProbe.bundleSignaturesValid = true;
    partialProbe.seatbeltAllowsWebKit  = false;
    partialProbe.seatbeltAllowsVtXpc   = false;
    check("AMFIAnchor without Seatbelt clearance requests kInstallPatch",
          m.applyAmfiProbe(partialProbe) == HookPatchAction::kInstallPatch &&
          m.state() == AdaptiveHookState::kPendingPatch);

    // Commit Darwin 25 GS-canary prologue with SMP rendezvous -> kArmedActive
    check("commitProloguePatch decodes Darwin 25 GS stack canary (17 B)",
          m.commitProloguePatch(d25Canary, sizeof(d25Canary), true) &&
          m.state() == AdaptiveHookState::kArmedActive &&
          m.prologue().len == 17u &&
          m.prologue().hasStackCanary &&
          m.prologue().profile == PrologueProfile::kDarwin25ExtendedFrame);

    // Encode detour & trampoline from decoded multi-prologue
    uint8_t tramp[garnet::v030::kTrampolineCapBytes] {};
    size_t trampLen = 0u;
    uint8_t detour[garnet::v030::kMaxPrologueBytes] {};
    check("encode_trampoline + encode_detour succeed for canonical kernel addresses",
          garnet::v030::encode_trampoline(tramp, sizeof(tramp), m.prologue(),
                                          0xFFFFFF8012340011ull, trampLen) &&
          trampLen == 17u + 14u &&
          garnet::v030::encode_detour(detour, sizeof(detour), m.prologue().len,
                                      0xFFFFFF7F90001000ull));

    // Post-boot native Seatbelt clearance triggers kRemovePatch -> kAutoSkippedAmfiNative
    AmfiClearanceProbe fullProbe = partialProbe;
    fullProbe.seatbeltAllowsWebKit = true;
    fullProbe.seatbeltAllowsVtXpc  = true;
    check("post-boot native clearance emits kRemovePatch and enters kAutoSkippedAmfiNative",
          m.applyAmfiProbe(fullProbe) == HookPatchAction::kRemovePatch &&
          m.state() == AdaptiveHookState::kAutoSkippedAmfiNative);

    // 3. Boot-time auto-skip when native clearance already present
    AdaptiveWebKitHookMachine m2 {};
    check("Darwin 24.6.0 configures cleanly",
          m2.configure(DarwinVersion { 24u, 6u, 0u }, cfg) == AdaptiveHookState::kUnprobed);
    check("boot-time full native clearance auto-skips with kNone (no text patch)",
          m2.applyAmfiProbe(fullProbe) == HookPatchAction::kNone &&
          m2.state() == AdaptiveHookState::kAutoSkippedAmfiNative);

    // 4. Unsupported Darwin major & RIP-relative prologue fail closed
    AdaptiveWebKitHookMachine m3 {};
    check("Darwin 26.0.0 fails closed as kUnsupportedDarwin",
          m3.configure(DarwinVersion { 26u, 0u, 0u }, cfg) == AdaptiveHookState::kUnsupportedDarwin);

    AdaptiveWebKitHookMachine m4 {};
    (void)m4.configure(DarwinVersion { 25u, 0u, 0u }, cfg);
    (void)m4.applyAmfiProbe(partialProbe);
    const uint8_t badRipRel[] = {
        0x55, 0x48, 0x89, 0xE5,
        0x48, 0x8B, 0x05, 0x10, 0x20, 0x00, 0x00, // mov rax, [rip+0x2010] (FAIL CLOSED!)
        0x48, 0x83, 0xEC, 0x20,
    };
    check("RIP-relative instruction in prologue fails closed as kPrologueRejected",
          !m4.commitProloguePatch(badRipRel, sizeof(badRipRel), true) &&
          m4.state() == AdaptiveHookState::kPrologueRejected);
}

static void test_hardening_gtt_iobsd_and_timeline_ro() {
    // 1. Unified RAM/2 global wired cap (16/32/64/128/256 GiB) + 256 MiB host-import reserve.
    using namespace rdna4native::s1c;
    check("16 GiB wired cap scales to 8 GiB", gtt_limits(16ull << 30, false).cap == (8ull << 30));
    check("32 GiB wired cap scales to 16 GiB", gtt_limits(32ull << 30, false).cap == (16ull << 30));
    check("64 GiB wired cap scales to 32 GiB", gtt_limits(64ull << 30, false).cap == (32ull << 30));
    check("128 GiB wired cap scales to 64 GiB", gtt_limits(128ull << 30, false).cap == kGttCapMax);
    check("256 GiB wired cap clamps to 64 GiB", gtt_limits(256ull << 30, false).cap == kGttCapMax);
    check("bulk GTT preserves 256 MiB host-import reserve",
          gtt_bo_global_cap(32ull << 30) == (32ull << 30) - kGttHostImportReserve);

    // 2. BootKC IOBSD deferred-VFS state machine.
    garnet_vfs::DeferredVfsState vfs {};
    check("IOBSD deferred VFS arms, defers before root mount, triggers once, tears down cleanly",
          vfs.mark_notifier_armed() &&
          vfs.on_iobsd_published() &&
          vfs.enter_dispatch() &&
          vfs.try_claim_once(false) == garnet_vfs::DeferredVfsAction::kDeferUntilRootMounted &&
          vfs.try_claim_once(true) == garnet_vfs::DeferredVfsAction::kRunOnce &&
          vfs.try_claim_once(true) == garnet_vfs::DeferredVfsAction::kAlreadyTriggered &&
          (vfs.leave_dispatch(), !vfs.has_in_flight()) &&
          vfs.begin_teardown() && !vfs.begin_teardown());

    // 3. Read-only shared timeline counter page ABI + routing + ABA generation.
    static_assert(sizeof(rdna4n_timeline_ro_page_t) == 4096u, "timeline RO page must be 4096 B");
    check("RDNA4N_MEM_TIMELINE_RO_PAGE routes to MAP_TIMELINE_RO while BAR2 stays REFUSE_BAR2",
          garnet_mem_map_classify(RDNA4N_MEM_TIMELINE_RO_PAGE, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_MAP_TIMELINE_RO &&
          garnet_mem_map_classify(RDNA4N_MEM_BAR2_DOORBELL_DENY, RDNA4N_MAX_BOS) == GARNET_MEM_ACTION_REFUSE_BAR2);
    rdna4n_timeline_ro_page_t page {};
    garnet_timeline_ro_page_init(&page);
    uint64_t val = 0ull;
    uint32_t g1 = 0u, g2 = 0u;
    check("timeline RO page bind/update/unbind/rebind ABA works",
          garnet_timeline_ro_slot_bind(&page, 0u, 1u, 1u, 7ull) &&
          garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &g1) && val == 7ull && g1 == 1u &&
          (garnet_timeline_ro_slot_update_monotonic(&page, 0u, 3ull), true) &&
          garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, nullptr) && val == 7ull &&
          (garnet_timeline_ro_slot_update_monotonic(&page, 0u, 19ull), true) &&
          garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, nullptr) && val == 19ull &&
          (garnet_timeline_ro_slot_unbind(&page, 0u), !garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, nullptr)) &&
          garnet_timeline_ro_slot_bind(&page, 0u, 1u, 2u, 0ull) &&
          garnet_timeline_ro_slot_read(&page, 0u, 1u, &val, &g2) && val == 0ull && g2 == 2u);
}

static void test_navi48_multisku_boundaries() {
    using namespace amdgpu;
    using namespace amdgpu::ip_dispatch;
    using namespace garnet::v030;

    constexpr uint64_t kMiB = 1ull << 20;
    constexpr uint64_t kGiB = 1ull << 30;
    constexpr uint64_t kHiReserve = 768ull * kMiB; // kVramHiTotalReserve

    struct SkuCase {
        const char *label;
        AsicId      asicId;
        uint16_t    deviceId;
        uint8_t     revId;
        uint32_t    expectedCus;
        uint64_t    vramMiB;
        uint64_t    bar0GiB;
        uint32_t    umcChans;
        uint32_t    physMallMiB;
        uint32_t    dispMallMiB;
        uint32_t    dispMallChans;
        uint32_t    gcPacked;
        uint32_t    sdmaEngines;
        uint32_t    sdmaSlots;
        uint32_t    expectedBarTestPts; // 4 GiB boundaries + top
        bool        kicker;
    };

    const SkuCase cases[] = {
        // Navi 48 (2x SDMA, GC 12.0.1)
        { "RX 9070 XT 16G",      AsicId::Navi48, 0x7550u, 0xC0u, 64u, 16304ull, 16ull, 32u, 64u, 64u, 16u, 0x0c0001u, 2u, 4u, 4u, false },
        { "RX 9070 16G",         AsicId::Navi48, 0x7550u, 0xC3u, 56u, 16304ull, 16ull, 32u, 64u, 64u, 16u, 0x0c0001u, 2u, 4u, 4u, false },
        { "RX 9070 GRE 12G",     AsicId::Navi48, 0x7550u, 0xC2u, 48u, 12224ull, 16ull, 24u, 48u, 32u,  8u, 0x0c0001u, 2u, 4u, 3u, false },
        { "AI PRO R9700 32G",    AsicId::Navi48, 0x7551u, 0xC0u, 64u, 32688ull, 32ull, 32u, 64u, 64u, 16u, 0x0c0001u, 2u, 4u, 8u, false },
        { "AI PRO R9700S 32G",   AsicId::Navi48, 0x7551u, 0xC1u, 64u, 32688ull, 32ull, 32u, 64u, 64u, 16u, 0x0c0001u, 2u, 4u, 8u, false },
        { "AI PRO R9600D 32G",   AsicId::Navi48, 0x7551u, 0xC8u, 64u, 32688ull, 32ull, 32u, 64u, 64u, 16u, 0x0c0001u, 2u, 4u, 8u, true  },
        // Navi 44 (1x SDMA, GC 12.0.0)
        { "RX 9060 XT 8G",       AsicId::Navi44, 0x7590u, 0xC0u, 32u,  8112ull,  8ull, 16u, 32u, 32u,  8u, 0x0c0000u, 1u, 2u, 2u, false },
        { "RX 9060 XT 16G",      AsicId::Navi44, 0x7590u, 0xC0u, 32u, 16304ull, 16ull, 16u, 32u, 32u,  8u, 0x0c0000u, 1u, 2u, 4u, false },
    };

    const uint32_t zeroBm[4][2] {};
    auto tbl = std::make_unique<IpDispatchTable>();
    tbl->resetExtensions();
    auto reg = std::make_unique<GarnetEngineRegistry>();
    reg->reset();

    for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const SkuCase &c = cases[i];
        const AsicInfo *asic = asic_from_pci(kVendorAmd, c.deviceId);
        check(c.label, asic != nullptr && asic->id == c.asicId);
        check("asic_is_kicker matches SKU", asic_is_kicker(c.deviceId, c.revId) == c.kicker);
        const ActiveCuGeometry cu = asic_active_cus(c.deviceId, c.revId, 0u, zeroBm);
        check("active CUs match SKU", cu.count == c.expectedCus);

        // MALL & UMC channel boundaries (including 192-bit / 48 MiB RX 9070 GRE)
        const uint32_t fbCh = rdna4multi::fallback_umc_channels(c.asicId, c.deviceId, c.revId);
        const rdna4multi::MallProfile mp = rdna4multi::query_mall_profile(c.asicId, fbCh);
        check("fallback UMC channels & MALL profile exact",
              fbCh == c.umcChans && mp.valid &&
              mp.physicalMallMiB == c.physMallMiB &&
              mp.displayMallBudgetMiB == c.dispMallMiB &&
              mp.displayMallChannels == c.dispMallChans);

        // SDMA multi-engine slot gating (2x SDMA / 4 slots on Navi 48 vs 1x / 2 slots on Navi 44)
        const uint32_t engCnt = garnet_sdma_engine_count_for_sku(c.gcPacked, c.sdmaEngines == 2u);
        const uint32_t slots  = garnet_sdma_max_user_slots(c.gcPacked, engCnt);
        check("SDMA engine count and user slot count match SKU",
              engCnt == c.sdmaEngines && slots == c.sdmaSlots);

        // Full-BAR ReBAR planning, dual-pool sizing, boundary points, and BAR test targets
        const uint64_t vramBytes = c.vramMiB * kMiB;
        const uint64_t bar0Bytes = c.bar0GiB * kGiB;
        rdna4rebar::PlanIn pin {};
        pin.ioLen = bar0Bytes;
        pin.ioAddr = 0xA000000000ull;
        pin.cfgAddr = 0xA000000000ull;
        pin.rebarPresent = true;
        pin.rebarBytes = bar0Bytes;
        pin.vramBytes = vramBytes;
        pin.hiReserve = kHiReserve;
        pin.mapCap = rdna4rebar::map_cap_for(true);
        pin.requireFullBar = true;
        bool fellBack = false;
        const rdna4rebar::PlanOut pout = rdna4rebar::plan_bar0_with_fallback(pin, &fellBack);
        check("Full-BAR plan succeeds without fallback",
              pout.ok && !fellBack && pout.mapLen == bar0Bytes &&
              pout.vramLimit > 0ull && pout.vramLimit < vramBytes && pout.vramLimit <= bar0Bytes);

        const uint64_t vramBase = 64ull * kMiB;
        const rdna4rebar::Pools pools = rdna4rebar::pool_sizes(
            vramBase, rdna4rebar::kVisAllocOffset, pout.vramLimit, vramBytes, kHiReserve);
        check("Dual pools valid with non-empty visible & 64 MiB hi slack",
              pools.visSize > (6ull * kGiB) && pools.hi && pools.hiSize == (64ull * kMiB));

        uint64_t btTargets[rdna4rebar::kMaxBarTestTargets] {};
        uint32_t btCount = 0u;
        const uint32_t btSt = rdna4rebar::bartest_plan_targets(
            true, 0ull, pools.visBase, pout.vramLimit, bar0Bytes, vramBytes,
            rdna4rebar::kNoConsole, 0ull, btTargets, &btCount);
        check("Full-BAR boundary targets match SKU capacity",
              btSt == rdna4rebar::kBtOk && btCount == c.expectedBarTestPts);

        // Slab arena + VRAMBumpAllocator + pressure watermark overflow safety
        const auto slabPlan = amdgpu::vram_slab::plan_slab_arena(pools.visSize, false);
        check("Slab arena carves 16x64 MiB chunks cleanly on Full-BAR SKU",
              slabPlan.valid && slabPlan.chunkBytes == kSlabMaxBytes &&
              slabPlan.chunkCount == amdgpu::vram_slab::kKernelSlabMaxChunks &&
              slabPlan.arenaBytes == (1ull * kGiB));

        VRAMBumpAllocator bump {};
        bump.init(0x8000000000ull + pools.visBase, pools.visSize, nullptr);
        VRAMAllocation bigAlloc {};
        check("VRAMBumpAllocator handles full SKU pool without 32-bit truncation",
              bump.is_inited() && bump.bytes_free() == pools.visSize &&
              bump.alloc(slabPlan.arenaBytes, slabPlan.chunkBytes, &bigAlloc) &&
              bigAlloc.size == slabPlan.arenaBytes);
        bump.free(bigAlloc);
        check("VRAMBumpAllocator restores exact pool bytes on free",
              bump.bytes_free() == pools.visSize);

        const auto pEval = garnet_vram_pressure_eval(
            RDNA4N_VRAM_PRESSURE_NORMAL, pools.visSize, pools.visSize / 2ull,
            pools.hiSize, pools.hiSize, 0ull, false);
        check("VRAM pressure eval clean at 50% utilization",
              pEval.level == RDNA4N_VRAM_PRESSURE_NORMAL &&
              pEval.total_bytes == pools.visSize + pools.hiSize);

        // v0.3.0 SKU registry acceptance for carved VRAM
        const SkuInfo *sku = lookup_sku(kVendorAmd, c.deviceId, c.revId);
        InstanceRegisterParams rp {};
        rp.pciRegistryId = 0x20000000ull + i + 1ull;
        rp.bdf = PciBdf { 0u, static_cast<uint8_t>(10u + i), 0u, 0u };
        rp.pciVendorId = kVendorAmd;
        rp.pciDeviceId = c.deviceId;
        rp.pciRevId = c.revId;
        IPBaseTable ipTbl {};
        const uint8_t rev = (c.asicId == AsicId::Navi48) ? 1u : 0u;
        ipTbl.setVersion(IPBlock::GC,    IPVersion { 12u, 0u, rev });
        ipTbl.setVersion(IPBlock::GMC,   IPVersion { 12u, 0u, rev });
        ipTbl.setVersion(IPBlock::SDMA0, IPVersion { 7u,  0u, rev });
        ipTbl.setVersion(IPBlock::VCN,   IPVersion { 5u,  0u, 0u });
        ipTbl.setVersion(IPBlock::DMU,   IPVersion { 4u,  0u, 1u });
        ipTbl.base[static_cast<size_t>(IPBlock::GC)][0]    = 0x100u;
        ipTbl.base[static_cast<size_t>(IPBlock::GMC)][0]   = 0x200u;
        ipTbl.base[static_cast<size_t>(IPBlock::SDMA0)][0] = 0x300u;
        ipTbl.base[static_cast<size_t>(IPBlock::VCN)][0]   = 0x400u;
        ipTbl.base[static_cast<size_t>(IPBlock::DMU)][0]   = 0x500u;
        rp.ipVersions = build_ip_version_set(ipTbl, true, true);
        rp.vram = build_vram_geometry(vramBytes, vramBytes, 0xA000000000ull, bar0Bytes, sku);
        InstanceHandle h {};
        check("Multi-SKU carved VRAM registers in GarnetEngineRegistry",
              sku != nullptr && reg->registerInstance(rp, *tbl, h) == RegistryStatus::kOk && h.isValid());
    }
    check("All 8 SKU instances co-reside in GarnetEngineRegistry", reg->activeCount() == 8u);
}

int main() {
    test_ip_dispatch_bridge();
    test_vram_slab_bridge();
    test_webkit_prologue_bridge();
    test_hardening_gtt_iobsd_and_timeline_ro();
    test_navi48_multisku_boundaries();
    std::printf("v030_kern_wire_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed ? 1 : 0;
}
