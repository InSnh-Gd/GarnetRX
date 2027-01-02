// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host ASan+UBSan regression tests for IOAccelResource2 / GarnetVidMemory VRAM
// backing: GarnetOffsetProber (Tier 1/2/3 fail-closed), boot-arg & shortcut
// gating, linear layout alignment, Full-BAR vs Small-BAR placement, SDMA
// pageon/pageoff skip & fallback, lock-order verification, refcounted
// GarnetSharedVramBo lifecycle, and GRNT ABI 2.2 wire contracts.

#include <initializer_list>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#define GARNET_NATIVE_WIRE_SPEC_ONLY
#include "GarnetMetalOps.h"
#include "GarnetNativeABI.h"
#include "GarnetNativeClient.hpp"
#include "amd/garnet_ioaccel_offsets_pure.h"
#include "amd/garnet_ioaccel_res_pure.h"
#include "amd/native_disp_pure.h"
#include "amd/native_open_policy_pure.h"

namespace {

using namespace garnet_ioaccel;

// Synthetic kernel address arena for GarnetOffsetProber tests.
struct MockArena {
    static constexpr uint64_t kBase = 0xFFFFFF8010000000ull;
    static constexpr size_t   kSize = 0x10000u;
    uint8_t mem[kSize] {};

    uint64_t sysmemPtr  { 0ull };
    uint64_t sysmem2Ptr { 0ull };
    uint64_t vidmemPtr  { 0ull };
    uint64_t mdPtr      { 0ull };
    uint64_t vidmem2Ptr  { 0ull };
    uint64_t surfPtr     { 0ull };
    uint64_t surf2Ptr    { 0ull };
    uint64_t resPtr      { 0ull };
    uint64_t res2Ptr     { 0ull };
    uint64_t resWrapPtr  { 0ull };
    uint64_t resWrap2Ptr { 0ull };
    uint64_t accelPtr    { 0ull };

    uint64_t addr(uint32_t off) const { return kBase + off; }

    void wr64(uint32_t off, uint64_t v) {
        assert(off + 8u <= kSize);
        std::memcpy(mem + off, &v, 8u);
    }
    void wr32(uint32_t off, uint32_t v) {
        assert(off + 4u <= kSize);
        std::memcpy(mem + off, &v, 4u);
    }

    bool rd64(uint64_t a, uint64_t *out) const {
        if (a < kBase || (a - kBase) + 8u > kSize) return false;
        std::memcpy(out, mem + (a - kBase), 8u);
        return true;
    }
    bool rd32(uint64_t a, uint32_t *out) const {
        if (a < kBase || (a - kBase) + 4u > kSize) return false;
        std::memcpy(out, mem + (a - kBase), 4u);
        return true;
    }
    bool is_kptr(uint64_t p) const {
        return p >= kBase && p < kBase + kSize;
    }
    bool is_sysmem(uint64_t p) const    { return p != 0ull && (p == sysmemPtr || p == sysmem2Ptr); }
    bool is_vidmem(uint64_t p) const    { return p != 0ull && (p == vidmemPtr || p == vidmem2Ptr); }
    bool is_md(uint64_t p) const        { return p != 0ull && p == mdPtr; }
    bool is_iosurface(uint64_t p) const { return p != 0ull && (p == surfPtr || p == surf2Ptr); }
    bool is_resource2(uint64_t p) const {
        return p != 0ull && (p == resPtr || p == res2Ptr || p == resWrapPtr || p == resWrap2Ptr);
    }
    bool is_accel(uint64_t p) const     { return p != 0ull && p == accelPtr; }
};

void build_standard_layout(MockArena &a,
                           uint32_t offResSm, uint32_t offResVm,
                           uint32_t offSmMd, uint32_t offResDc,
                           uint32_t offDcSurf, uint32_t offVmRes,
                           uint32_t offSurfW, uint32_t offSurfH,
                           uint32_t offSurfBpr, uint32_t offSurfId) {
    std::memset(a.mem, 0, sizeof(a.mem));
    const uint32_t resOff   = 0x0100u;
    const uint32_t smOff    = 0x1000u;
    const uint32_t vmOff    = 0x2000u;
    const uint32_t mdOff    = 0x3000u;
    const uint32_t dcOff    = 0x4000u;
    const uint32_t surf1Off = 0x5000u;
    const uint32_t surf2Off = 0x6000u;
    const uint32_t accelOff = 0x7000u;

    a.resPtr    = a.addr(resOff);
    a.sysmemPtr = a.addr(smOff);
    a.vidmemPtr = a.addr(vmOff);
    a.mdPtr     = a.addr(mdOff);
    a.surfPtr   = a.addr(surf1Off);
    a.surf2Ptr  = a.addr(surf2Off);
    a.accelPtr  = a.addr(accelOff);

    // Populate decoy accelerator back-pointer + real pointers.
    a.wr64(resOff + 0x10u, a.accelPtr);
    a.wr64(resOff + offResSm, a.sysmemPtr);
    a.wr64(resOff + offResVm, a.vidmemPtr);
    a.wr64(resOff + offResDc, a.addr(dcOff));
    a.wr64(smOff + offSmMd, a.mdPtr);
    a.wr64(dcOff + offDcSurf, a.surfPtr);
    a.wr64(vmOff + offVmRes, a.resPtr);

    // Surface 1: 1920x1080, bpr=7680, id=42 (plus a decoy 1920 at +0x18).
    a.wr32(surf1Off + 0x18u, 1920u);
    a.wr32(surf1Off + offSurfW, 1920u);
    a.wr32(surf1Off + offSurfH, 1080u);
    a.wr32(surf1Off + offSurfBpr, 7680u);
    a.wr32(surf1Off + offSurfId, 42u);

    // Surface 2: distinct geometry 2560x1440, bpr=10240, id=99 (decoy +0x18 differs).
    a.wr32(surf2Off + 0x18u, 1920u);
    a.wr32(surf2Off + offSurfW, 2560u);
    a.wr32(surf2Off + offSurfH, 1440u);
    a.wr32(surf2Off + offSurfBpr, 10240u);
    a.wr32(surf2Off + offSurfId, 99u);
}

void test_offset_prober_happy_and_shifted() {
    auto arena = std::make_unique<MockArena>();
    auto prober = std::make_unique<GarnetOffsetProber>();

    // macOS 26.x reference offsets.
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);

    assert(prober->get_state() == ProbeState::kUnprobed);
    assert(prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, true, true));
    // Missing off_vm_res keeps prober in kProbing (fail-closed until all 5 core pointers verified).
    assert(prober->get_state() == ProbeState::kProbing);
    assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x80u));
    // All 5 core IOAcceleratorFamily2 pointer offsets verified -> latches kValid (no deadlock with handle_import).
    assert(prober->is_valid() && !prober->off.has_surf_geom);
    assert(prober->off.off_res_sysmem == 0x38u);
    assert(prober->off.off_res_vidmem == 0x50u);
    assert(prober->off.off_sm_md == 0x30u);
    assert(prober->off.off_res_dc == 0x188u);
    assert(prober->off.off_dc_surf == 0x18u);
    assert(prober->off.off_vm_res == 0x28u);

    // Surface 1 leaves has_surf_geom false (needs 2nd distinct surface to eliminate decoy +0x18).
    assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x100u, 1920u, 1080u, 7680u));
    assert(prober->is_valid() && !prober->off.has_surf_geom);
    // Duplicate geometry must NOT latch or fail.
    assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x100u, 1920u, 1080u, 7680u));
    assert(prober->is_valid() && !prober->off.has_surf_geom);
    // Surface 2 has distinct geometry -> intersects to unique offsets and latches has_surf_geom.
    assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x100u, 2560u, 1440u, 10240u));
    assert(prober->is_valid() && prober->off.has_surf_geom);
    assert(prober->off.off_surf_w == 0x78u);
    assert(prober->off.off_surf_h == 0x7Cu);
    assert(prober->off.off_surf_bpr == 0x80u);

    // Two-surface distinct-ID verification.
    assert(prober->probe_iosurface_id(*arena, arena->surfPtr, 0x100u, 42u));
    assert(!prober->off.has_surf_id);
    assert(prober->probe_iosurface_id(*arena, arena->surfPtr, 0x100u, 42u));
    assert(!prober->off.has_surf_id);
    assert(prober->probe_iosurface_id(*arena, arena->surf2Ptr, 0x100u, 99u));
    assert(prober->off.has_surf_id && prober->off.off_surf_id == 0x44u);

    // Simulated future macOS point update with all offsets shifted by +0x18/+0x20.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x58u, 0x70u, 0x48u, 0x1B0u, 0x28u, 0x40u,
                          0x90u, 0x94u, 0x98u, 0x5Cu);
    assert(prober->probe_resource(*arena, arena->resPtr, 0x240u, 0xA0u, 0x90u, true, true));
    assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x90u));
    assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x120u, 1920u, 1080u, 7680u));
    assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x120u, 2560u, 1440u, 10240u));
    assert(prober->is_valid());
    assert(prober->off.off_res_sysmem == 0x58u);
    assert(prober->off.off_res_vidmem == 0x70u);
    assert(prober->off.off_sm_md == 0x48u);
    assert(prober->off.off_res_dc == 0x1B0u);
    assert(prober->off.off_dc_surf == 0x28u);
    assert(prober->off.off_vm_res == 0x40u);
    assert(prober->off.off_surf_w == 0x90u && prober->off.off_surf_h == 0x94u &&
           prober->off.off_surf_bpr == 0x98u);

    // Tier 1 virtual getters bypass IOSurface field scanning cleanly.
    *prober = GarnetOffsetProber{};
    assert(prober->probe_resource(*arena, arena->resPtr, 0x240u, 0xA0u, 0x90u, true, true));
    assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x90u));
    prober->mark_surf_getters_available();
    assert(prober->is_valid() && prober->off.surf_via_getters);
}

void test_offset_prober_fail_closed() {
    auto arena = std::make_unique<MockArena>();
    auto prober = std::make_unique<GarnetOffsetProber>();

    // 1. Ambiguous (2 matches) off_res_sysmem -> fail closed permanently.
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr64(0x0100u + 0x40u, arena->sysmemPtr);
    assert(!prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, true, true));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kResSysMem && prober->fail_matches == 2u);
    // Latch is sticky: mark_surf_getters_available cannot revive a failed prober.
    prober->mark_surf_getters_available();
    assert(prober->is_failed());

    // 2. Missing (0 matches) off_sm_md -> fail closed when expectSysMem=true, stays probing otherwise.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr64(0x1000u + 0x30u, 0ull);
    assert(prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, false, false, false));
    assert(prober->state == ProbeState::kProbing && !prober->off.has_sm_md);
    assert(!prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, true, true, true));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kSmMd && prober->fail_matches == 0u);

    // 2b. Non-sysmem/memoryless resource preceding first IOSurface resource must NOT latch kFailed.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr64(0x0100u + 0x38u, 0ull); // No sysmem on first resource.
    arena->wr64(0x0100u + 0x50u, 0ull); // No vidmem on first resource.
    arena->wr64(0x0100u + 0x188u, 0ull); // No deviceCache on first resource.
    assert(prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, false, false));
    assert(!prober->is_failed() && !prober->off.has_res_sysmem);
    // Subsequent IOSurface resource completes probing cleanly.
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    assert(prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, false, false));
    assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x80u));
    prober->mark_surf_getters_available();
    assert(prober->is_valid() && prober->off.off_res_sysmem == 0x38u &&
           prober->off.off_sm_md == 0x30u && prober->off.off_res_dc == 0x188u);

    // 3. Ambiguous (2 matches) off_dc_surf inside deviceCache -> fail closed.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr64(0x4000u + 0x20u, arena->surf2Ptr);
    assert(!prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u, true, true));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kDcSurf && prober->fail_matches == 2u);

    // 4. Ambiguous (2 matches) off_vm_res inside IOAccelVidMemory -> fail closed.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr64(0x2000u + 0x38u, arena->resPtr);
    assert(!prober->probe_vidmem(*arena, arena->vidmemPtr, 0x80u));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kVmRes && prober->fail_matches == 2u);

    // 5. Ambiguous IOSurface width surviving 2-surface intersection -> fail closed.
    *prober = GarnetOffsetProber{};
    build_standard_layout(*arena, 0x38u, 0x50u, 0x30u, 0x188u, 0x18u, 0x28u,
                          0x78u, 0x7Cu, 0x80u, 0x44u);
    arena->wr32(0x6000u + 0x18u, 2560u); // Both +0x18 and +0x78 track width on both surfaces!
    assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x100u, 1920u, 1080u, 7680u));
    assert(!prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x100u, 2560u, 1440u, 10240u));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kSurfGeom && prober->fail_matches == 2u);

    // 6. Insane class size -> fail closed.
    *prober = GarnetOffsetProber{};
    assert(!prober->probe_resource(*arena, arena->resPtr, 0x10u, 0x80u, 0x80u, true, true));
    assert(prober->is_failed() && prober->fail_field == ProbeField::kClassSize);

    // 7. Pure x86-64 getMetaClass() stub decoder (Apple leaq + BootKC movq + CET endbr64 +
    //    1-hop E9 tail-call + 8-byte page-boundary frameless + garbage rejection).
    {
        uint64_t target = 0ull;
        uint64_t tailJmp = 0ull;
        bool indirect = false;
        // Apple XNU/SysKC getMetaClass stub bytes (push rbp; mov rbp,rsp; leaq disp(%rip),%rax; pop rbp; ret)
        const uint8_t appleLea[16] = {
            0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x05, 0x93, 0x03, 0x06, 0x00, 0x5D, 0xC3, 0x90, 0x55, 0x48
        };
        assert(decode_x86_get_metaclass_stub(0xFFFFFF8014B8606Aull, appleLea, sizeof(appleLea),
                                             &target, &indirect, &tailJmp));
        assert(!indirect && tailJmp == 0ull && target == (0xFFFFFF8014B8606Aull + 11ull + 0x60393ull));

        // Exact BootKC late_cls_get_metaclass<0> bytes (push rbp; mov rbp,rsp; movq 0x8f60(%rip),%rax; pop rbp; ret)
        const uint8_t bootkcMov[16] = {
            0x55, 0x48, 0x89, 0xE5, 0x48, 0x8B, 0x05, 0x60, 0x8F, 0x00, 0x00, 0x5D, 0xC3, 0x90, 0x90, 0x90
        };
        assert(decode_x86_get_metaclass_stub(0xFFFFFF7F9000778Dull, bootkcMov, sizeof(bootkcMov),
                                             &target, &indirect));
        assert(indirect && target == (0xFFFFFF7F9000778Dull + 11ull + 0x8F60ull));

        // CET endbr64 + framed stub (17 bytes total).
        const uint8_t cetFramed[20] = {
            0xF3, 0x0F, 0x1E, 0xFA,
            0x55, 0x48, 0x89, 0xE5, 0x48, 0x8D, 0x05, 0x20, 0x10, 0x00, 0x00, 0x5D, 0xC3,
            0x90, 0x90, 0x90
        };
        assert(decode_x86_get_metaclass_stub(0xFFFFFF8000200000ull, cetFramed, sizeof(cetFramed),
                                             &target, &indirect));
        assert(!indirect && target == (0xFFFFFF8000200000ull + 4ull + 11ull + 0x1020ull));

        // 8-byte frameless negative disp32 right at an unmapped page boundary (codeLen == 8).
        const uint8_t framelessNeg[8] = {
            0x48, 0x8D, 0x05, 0x00, 0xFF, 0xFF, 0xFF, 0xC3
        };
        assert(decode_x86_get_metaclass_stub(0xFFFFFF8000101FF8ull, framelessNeg, sizeof(framelessNeg),
                                             &target, &indirect));
        assert(!indirect && target == (0xFFFFFF8000101FF8ull + 7ull - 0x100ull));

        // 1-hop E9 rel32 tail-call thunk (both bare and endbr64-prefixed).
        const uint8_t tailStub[8] = { 0xE9, 0x40, 0x01, 0x00, 0x00, 0x90, 0x90, 0x90 };
        assert(!decode_x86_get_metaclass_stub(0xFFFFFF8000300000ull, tailStub, sizeof(tailStub),
                                              &target, &indirect, &tailJmp));
        assert(tailJmp == (0xFFFFFF8000300000ull + 5ull + 0x140ull));

        const uint8_t cetTailStub[12] = { 0xF3, 0x0F, 0x1E, 0xFA, 0xE9, 0xF0, 0xFF, 0xFF, 0xFF, 0, 0, 0 };
        assert(!decode_x86_get_metaclass_stub(0xFFFFFF8000300100ull, cetTailStub, sizeof(cetTailStub),
                                              &target, &indirect, &tailJmp));
        assert(tailJmp == (0xFFFFFF8000300100ull + 4ull + 5ull - 0x10ull));

        // Zeroed heap / random data / short buffer must be rejected cleanly.
        const uint8_t zeros[16] {};
        assert(!decode_x86_get_metaclass_stub(0xFFFFFF8000101000ull, zeros, sizeof(zeros), &target, &indirect));
        assert(!decode_x86_get_metaclass_stub(0xFFFFFF8000101000ull, framelessNeg, 4u, &target, &indirect));
        const uint8_t badOp[16] = {
            0x55, 0x48, 0x89, 0xE5, 0x48, 0x89, 0x05, 0x10, 0x00, 0x00, 0x00, 0x5D, 0xC3, 0, 0, 0
        };
        assert(!decode_x86_get_metaclass_stub(0xFFFFFF8000101000ull, badOp, sizeof(badOp), &target, &indirect));
    }

    // 8. Confirmed IOSurface resource (expectSysMem=true, expectDc=true) fails closed on 0 matches.
    {
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        arena->resPtr = arena->addr(0x0100u);
        assert(!prober->probe_resource(*arena, arena->resPtr, 0x200u, 0x80u, 0x80u,
                                       /*expectVidMem=*/false, /*expectDc=*/true, /*expectSysMem=*/true));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kResSysMem &&
               prober->fail_matches == 0u);
    }

    // 9. Dynamic IOAccelMemory::getLength vtable slot finder (unique, missing, ambiguous, NULL-stop).
    {
        std::memset(arena->mem, 0, sizeof(arena->mem));
        const uint32_t vtOff = 0x8000u;
        const uint64_t vtBase = arena->addr(vtOff);
        for (uint32_t s = 0u; s < 50u; ++s) {
            arena->wr64(vtOff + s * 8u, 0xFFFFFF8014B70000ull + s * 0x20ull);
        }
        arena->wr64(vtOff + 36u * 8u, 0xFFFFFF8014BBA95Aull);
        arena->wr64(vtOff + 50u * 8u, 0ull); // NULL vtable terminator.
        arena->wr64(vtOff + 51u * 8u, 0xFFFFFF8014BBB16Aull); // Beyond NULL must be ignored.
        const uint64_t cands[2] = { 0xFFFFFF8014BBA95Aull, 0xFFFFFF8014BBB16Aull };
        uint32_t slot = 0u;
        uint64_t fn = 0ull;
        assert(find_unique_vtable_slot(*arena, vtBase, 128u, cands, 2u, &slot, &fn) == 1u);
        assert(slot == 36u && fn == 0xFFFFFF8014BBA95Aull);
        // Shifted slot (e.g. slot 38 on a future macOS) is discovered automatically.
        arena->wr64(vtOff + 36u * 8u, 0xFFFFFF8014B79999ull);
        arena->wr64(vtOff + 38u * 8u, 0xFFFFFF8014BBB16Aull);
        assert(find_unique_vtable_slot(*arena, vtBase, 128u, cands, 2u, &slot, &fn) == 1u);
        assert(slot == 38u && fn == 0xFFFFFF8014BBB16Aull);
        // Ambiguous (2 matches) fails cleanly with count == 2.
        arena->wr64(vtOff + 40u * 8u, 0xFFFFFF8014BBA95Aull);
        assert(find_unique_vtable_slot(*arena, vtBase, 128u, cands, 2u, &slot, &fn) == 2u);
    }

    // 10. Generic dual-slot (_sys_mem, _resident_mem/_prepared_mem) probing, VRAM cross-validation,
    //     paged-off transition, and 0x82 wrapper -> 0xC0 storage resource probing.
    {
        // 10a. SysMem-only resource with identical IOAccelSysMemory* in adjacent (_sys_mem, _resident_mem)
        //      at +0x80 and +0x88 (0 VidMemory present) -> accepted cleanly, then cross-validated when
        //      IOAccelVidMemory* arrives at +0x88!
        *prober = GarnetOffsetProber{};
        arena->sysmem2Ptr = 0ull;
        arena->resWrapPtr = 0ull;
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        // Replace +0x88 (vidmem) with duplicate sysmemPtr (SysMem-only state before VRAM alloc).
        arena->wr64(0x0100u + 0x88u, arena->sysmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u,
                                      /*expectVidMem=*/false, /*expectDc=*/true, /*expectSysMem=*/true));
        assert(!prober->is_failed() && prober->off.has_res_sysmem && prober->off.has_res_sysmem_alt);
        assert(prober->off.off_res_sysmem == 0x80u && prober->off.off_res_sysmem_alt == 0x88u);
        assert(prober->off.has_sm_md && prober->off.off_sm_md == 0xD0u);
        assert(prober->off.has_res_dc && prober->off.off_res_dc == 0xE0u && prober->off.off_dc_surf == 0x10u);
        assert(!prober->is_valid()); // Still needs off_res_vidmem + off_vm_res.

        // Now VidMemory attaches at +0x88 -> cross-validates off_res_vidmem=0x88 while keeping off_res_sysmem=0x80.
        arena->wr64(0x0100u + 0x88u, arena->vidmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, false));
        assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x110u));
        assert(prober->is_valid() && prober->off.off_res_sysmem == 0x80u &&
               prober->off.off_res_vidmem == 0x88u && prober->off.off_vm_res == 0x38u);

        // Paged-off transition: _sys_mem (+0x80) zeroed, _resident_mem (+0x88) holds IOAccelSysMemory*.
        arena->wr64(0x0100u + 0x80u, 0ull);
        arena->wr64(0x0100u + 0x88u, arena->sysmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, false));
        assert(prober->is_valid());

        // 10b. Identical sysmemPtr at non-adjacent (_prepared_mem=+0x70, _sys_mem=+0x80) when vidmem==0.
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        arena->wr64(0x0100u + 0x88u, 0ull);
        arena->wr64(0x0100u + 0x70u, arena->sysmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        assert(!prober->is_failed() && prober->off.has_res_sysmem && prober->off.has_res_sysmem_alt);

        // 10c. Genuine ambiguity: 2 DISTINCT IOAccelSysMemory* pointers (adjacent or non-adjacent) -> fail closed!
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        arena->sysmem2Ptr = arena->addr(0x1800u);
        arena->wr64(0x0100u + 0x88u, arena->sysmem2Ptr); // Distinct even when adjacent -> must fail closed!
        assert(!prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kResSysMem && prober->fail_matches == 2u);
        arena->sysmem2Ptr = 0ull;

        // 10d. Prepared SysMem-only resource mirroring IDENTICAL IOAccelSysMemory* across
        //      3 slots (_prepared_mem=+0x70, _sys_mem=+0x80, _resident_mem=+0x88) when vmMatches==0
        //      -> accepted cleanly, then cross-validated when prepared VidMemory (+0x70 == +0x88) arrives!
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        arena->wr64(0x0100u + 0x88u, arena->sysmemPtr);
        arena->wr64(0x0100u + 0x70u, arena->sysmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        assert(!prober->is_failed() && prober->off.has_res_sysmem && prober->off.off_res_sysmem == 0x80u);
        assert(prober->off.has_res_sysmem_alt && prober->off.off_res_sysmem_alt == 0x88u);
        assert(prober->off.has_res_sysmem_alt2 && prober->off.off_res_sysmem_alt2 == 0x70u);

        // Now prepared/mapped VidMemory arrives with IDENTICAL IOAccelVidMemory* in +0x70 and +0x88
        // (matching live IOAccelResource2::map/prepare mirroring _resident_mem into _prepared_mem)!
        arena->wr64(0x0100u + 0x70u, arena->vidmemPtr);
        arena->wr64(0x0100u + 0x88u, arena->vidmemPtr);
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, false));
        assert(prober->probe_vidmem(*arena, arena->vidmemPtr, 0x110u));
        assert(prober->is_valid() && prober->off.off_res_sysmem == 0x80u &&
               prober->off.off_res_vidmem == 0x88u && prober->off.has_res_vidmem_alt &&
               prober->off.off_res_vidmem_alt == 0x70u && prober->off.off_vm_res == 0x38u &&
               prober->off.has_res_accel && prober->off.off_res_accel == 0x10u);

        // 10e. Genuine ambiguity: 2 DISTINCT IOAccelVidMemory* pointers -> fail closed!
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        arena->vidmem2Ptr = arena->addr(0x2800u);
        arena->wr64(0x0100u + 0x70u, arena->vidmem2Ptr);
        assert(!prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, false));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kResVidMem && prober->fail_matches == 2u);
        arena->vidmem2Ptr = 0ull;

        // 10f. Genuine ambiguity: 4 identical IOAccelSysMemory* slots (>3) -> fail closed!
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        arena->wr64(0x0100u + 0x60u, arena->sysmemPtr);
        arena->wr64(0x0100u + 0x70u, arena->sysmemPtr);
        arena->wr64(0x0100u + 0x88u, arena->sysmemPtr);
        assert(!prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kResSysMem && prober->fail_matches == 4u);

        // 10g. 0x82 client wrapper -> 0xC0 storage probing with realistic IOAccelResourceList
        //      (+0x48/+0x50 doubly-linked list) and wrapper TAILQ (+0xE8) links:
        //      - A (0xC0) with A+0xE8=B1 and list neighbors -> non-wrapper (stor==0).
        //      - B1 (0x82) with B1+0x48=A2 (list neighbor where A2+0x50==B1), B1+0xE8=B2 (sibling 0x82),
        //        and B1+0xE0=A (0xC0 storage) -> uniquely discovers off_res_storage=0xE0, stor==A!
        //      - Genuine ambiguity: B1 pointing to 2 distinct non-list 0xC0 storage objects -> fail closed!
        *prober = GarnetOffsetProber{};
        build_standard_layout(*arena, 0x80u, 0x88u, 0xD0u, 0xE0u, 0x10u, 0x38u,
                              0x58u, 0x60u, 0x68u, 0x44u);
        // Probe A first so off_res_dc/sysmem/vidmem are known (just like slot 62 #1).
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        const uint32_t res2Off  = 0x0300u;
        const uint32_t wrapOff  = 0x0500u;
        const uint32_t wrap2Off = 0x0700u;
        arena->res2Ptr     = arena->addr(res2Off);
        arena->resWrapPtr  = arena->addr(wrapOff);
        arena->resWrap2Ptr = arena->addr(wrap2Off);
        // A2 is another 0xC0 storage resource (owns direct dc backing) sitting next to B1 in list!
        arena->wr64(res2Off + 0xE0u, arena->addr(0x4000u));
        arena->wr64(res2Off + 0x50u, arena->resWrapPtr); // A2->prev == B1 (doubly-linked list!)
        // A (0xC0) has TAILQ head pointing to B1 at +0xE8 and list neighbor A2 at +0x48.
        arena->wr64(0x0100u + 0xE8u, arena->resWrapPtr);
        arena->wr64(0x0100u + 0x48u, arena->res2Ptr);
        // B1 (0x82) has: +0x48=A2 (list neighbor), +0xE0=A (storage), +0xE8=B2 (sibling 0x82 wrapper).
        arena->wr64(wrapOff + 0x48u, arena->res2Ptr);
        arena->wr64(wrapOff + 0xE0u, arena->resPtr);
        arena->wr64(wrapOff + 0xE8u, arena->resWrap2Ptr);
        uint64_t stor = 0ull;
        // Non-wrapper A (0xC0) returns stor==0 despite A+0xE8=B1 and A+0x48=A2.
        assert(prober->probe_storage_wrapper(*arena, arena->resPtr, 0x180u, &stor) && stor == 0ull);
        assert(!prober->off.has_res_storage);
        // Wrapper B1 (0x82) rejects B1+0x48 (list) and B1+0xE8 (B2 has no backing), latches +0xE0 -> A!
        assert(prober->probe_storage_wrapper(*arena, arena->resWrapPtr, 0x180u, &stor));
        assert(prober->off.has_res_storage && prober->off.off_res_storage == 0xE0u && stor == arena->resPtr);
        // Genuine ambiguity: B1 points to 2 distinct non-list 0xC0 storage objects (A at +0xE0, A2 at +0xE8).
        *prober = GarnetOffsetProber{};
        assert(prober->probe_resource(*arena, arena->resPtr, 0x180u, 0x198u, 0x110u, false, true, true));
        arena->wr64(res2Off + 0x50u, 0ull); // Break list back-link so A2 is not a list neighbor.
        arena->wr64(wrapOff + 0x48u, 0ull);
        arena->wr64(wrapOff + 0xE8u, arena->res2Ptr); // Distinct 0xC0 storage target at +0xE8!
        assert(!prober->probe_storage_wrapper(*arena, arena->resWrapPtr, 0x180u, &stor));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kResStorage && prober->fail_matches == 2u);
        arena->res2Ptr     = 0ull;
        arena->resWrapPtr  = 0ull;
        arena->resWrap2Ptr = 0ull;
    }

    // 11. IOSurface dual-copy geometry (top-level contiguous +0x58/+0x60/+0x68 AND inline
    //     fPlanes[0] +0xA8/+0xB0/+0xC8), square-surface deferral, mirrored ID, and >2 fail-closed.
    {
        // 11a. Realistic IOSurface (0x3E0 bytes) with top-level (+0x58,+0x60,+0x68) and
        //      inline plane-0 (+0xA8,+0xB0,+0xC8) holding identical (w, h, bpr) across surfaces.
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        const uint32_t s1 = 0x5000u;
        const uint32_t s2 = 0x6000u;
        arena->surfPtr  = arena->addr(s1);
        arena->surf2Ptr = arena->addr(s2);
        // Surface 1: 128x64 bpr=512 id=17
        arena->wr32(s1 + 0x10u, 17u);
        arena->wr64(s1 + 0x58u, 128u); arena->wr64(s1 + 0x60u, 64u); arena->wr64(s1 + 0x68u, 512u);
        arena->wr64(s1 + 0xA8u, 128u); arena->wr64(s1 + 0xB0u, 64u); arena->wr64(s1 + 0xC8u, 512u);
        // Surface 2: 512x256 bpr=2048 id=18
        arena->wr32(s2 + 0x10u, 18u);
        arena->wr64(s2 + 0x58u, 512u); arena->wr64(s2 + 0x60u, 256u); arena->wr64(s2 + 0x68u, 2048u);
        arena->wr64(s2 + 0xA8u, 512u); arena->wr64(s2 + 0xB0u, 256u); arena->wr64(s2 + 0xC8u, 2048u);

        assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x3E0u, 128u, 64u, 512u));
        assert(!prober->off.has_surf_geom);
        assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 512u, 256u, 2048u));
        assert(!prober->is_failed() && prober->off.has_surf_geom);
        assert(prober->off.off_surf_w == 0x58u && prober->off.off_surf_h == 0x60u &&
               prober->off.off_surf_bpr == 0x68u);
        assert(prober->probe_iosurface_id(*arena, arena->surfPtr, 0x3E0u, 17u));
        assert(prober->probe_iosurface_id(*arena, arena->surf2Ptr, 0x3E0u, 18u));
        assert(!prober->is_failed() && prober->off.has_surf_id && prober->off.off_surf_id == 0x10u);

        // 11b. Two consecutive square surfaces (256x256 then 512x512) defer instead of failing
        //      on 4-way w/h aliasing; subsequent non-square 384x192 latches cleanly!
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        arena->wr64(s1 + 0x58u, 256u); arena->wr64(s1 + 0x60u, 256u); arena->wr64(s1 + 0x68u, 1024u);
        arena->wr64(s1 + 0xA8u, 256u); arena->wr64(s1 + 0xB0u, 256u); arena->wr64(s1 + 0xC8u, 1024u);
        arena->wr64(s2 + 0x58u, 512u); arena->wr64(s2 + 0x60u, 512u); arena->wr64(s2 + 0x68u, 2048u);
        arena->wr64(s2 + 0xA8u, 512u); arena->wr64(s2 + 0xB0u, 512u); arena->wr64(s2 + 0xC8u, 2048u);
        assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x3E0u, 256u, 256u, 1024u));
        assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 512u, 512u, 2048u));
        assert(!prober->is_failed() && !prober->off.has_surf_geom);
        // Non-square surface resolves cleanly!
        arena->wr64(s2 + 0x58u, 384u); arena->wr64(s2 + 0x60u, 192u); arena->wr64(s2 + 0x68u, 1536u);
        arena->wr64(s2 + 0xA8u, 384u); arena->wr64(s2 + 0xB0u, 192u); arena->wr64(s2 + 0xC8u, 1536u);
        assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 384u, 192u, 1536u));
        assert(!prober->is_failed() && prober->off.has_surf_geom &&
               prober->off.off_surf_w == 0x58u && prober->off.off_surf_h == 0x60u &&
               prober->off.off_surf_bpr == 0x68u);

        // 11c. 3 copies of (w, h, bpr) -> fail closed!
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        arena->wr64(s1 + 0x58u, 128u); arena->wr64(s1 + 0x60u, 64u); arena->wr64(s1 + 0x68u, 512u);
        arena->wr64(s1 + 0xA8u, 128u); arena->wr64(s1 + 0xB0u, 64u); arena->wr64(s1 + 0xC8u, 512u);
        arena->wr64(s1 + 0x108u, 128u); arena->wr64(s1 + 0x110u, 64u); arena->wr64(s1 + 0x118u, 512u);
        arena->wr64(s2 + 0x58u, 512u); arena->wr64(s2 + 0x60u, 256u); arena->wr64(s2 + 0x68u, 2048u);
        arena->wr64(s2 + 0xA8u, 512u); arena->wr64(s2 + 0xB0u, 256u); arena->wr64(s2 + 0xC8u, 2048u);
        arena->wr64(s2 + 0x108u, 512u); arena->wr64(s2 + 0x110u, 256u); arena->wr64(s2 + 0x118u, 2048u);
        assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x3E0u, 128u, 64u, 512u));
        assert(!prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 512u, 256u, 2048u));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kSurfGeom && prober->fail_matches == 3u);

        // 11d. Mirrored IOSurfaceID (2 identical slots -> lowest offset); 3 slots -> fail closed!
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        arena->wr32(s1 + 0x10u, 17u); arena->wr32(s1 + 0x44u, 17u);
        arena->wr32(s2 + 0x10u, 18u); arena->wr32(s2 + 0x44u, 18u);
        assert(prober->probe_iosurface_id(*arena, arena->surfPtr, 0x3E0u, 17u));
        assert(prober->probe_iosurface_id(*arena, arena->surf2Ptr, 0x3E0u, 18u));
        assert(!prober->is_failed() && prober->off.has_surf_id && prober->off.off_surf_id == 0x10u);

        *prober = GarnetOffsetProber{};
        arena->wr32(s1 + 0x80u, 17u); arena->wr32(s2 + 0x80u, 18u);
        assert(prober->probe_iosurface_id(*arena, arena->surfPtr, 0x3E0u, 17u));
        assert(!prober->probe_iosurface_id(*arena, arena->surf2Ptr, 0x3E0u, 18u));
        assert(prober->is_failed() && prober->fail_field == ProbeField::kSurfId && prober->fail_matches == 3u);
    }

    // 12. Tier 1 IOSurface leaf getter decoder, latch_surf_offsets_from_getters, and
    //     non-poisoning failOnZero=false fallback against untrusted userspace dimensions.
    {
        uint32_t off = 0u, wb = 0u;
        // Exact macOS BootKC IOSurface::getSurfaceID() (push rbp; mov rbp,rsp; movl 0x10(%rdi),%eax; pop rbp; ret)
        const uint8_t getIdBytes[16] = { 0x55, 0x48, 0x89, 0xE5, 0x8B, 0x47, 0x10, 0x5D, 0xC3, 0x90 };
        assert(decode_x86_this_field_getter(getIdBytes, sizeof(getIdBytes), &off, &wb));
        assert(off == 0x10u && wb == 4u);
        // Exact macOS BootKC IOSurface::getWidth() (push rbp; mov rbp,rsp; movq 0x58(%rdi),%rax; pop rbp; ret)
        const uint8_t getWBytes[16] = { 0x55, 0x48, 0x89, 0xE5, 0x48, 0x8B, 0x47, 0x58, 0x5D, 0xC3 };
        assert(decode_x86_this_field_getter(getWBytes, sizeof(getWBytes), &off, &wb));
        assert(off == 0x58u && wb == 8u);
        // CET endbr64 + disp32 + frameless movq 0x120(%rdi),%rax; ret
        const uint8_t cetDisp32[16] = { 0xF3, 0x0F, 0x1E, 0xFA, 0x48, 0x8B, 0x87, 0x20, 0x01, 0x00, 0x00, 0xC3 };
        assert(decode_x86_this_field_getter(cetDisp32, sizeof(cetDisp32), &off, &wb));
        assert(off == 0x120u && wb == 8u);
        // Non-leaf / garbage rejected cleanly.
        const uint8_t badStub[16] = { 0x55, 0x48, 0x89, 0xE5, 0xE8, 0x00, 0x00, 0x00, 0x00, 0x5D, 0xC3 };
        assert(!decode_x86_this_field_getter(badStub, sizeof(badStub), &off, &wb));

        // Tier 1 latch sets surf_via_getters + has_surf_geom + has_surf_id with exact offsets.
        *prober = GarnetOffsetProber{};
        assert(prober->latch_surf_offsets_from_getters(0x3E0u, 0x58u, 0x60u, 0x68u, 0x10u));
        assert(prober->off.surf_via_getters && prober->off.has_surf_geom && prober->off.has_surf_id);
        assert(prober->off.off_surf_w == 0x58u && prober->off.off_surf_h == 0x60u &&
               prober->off.off_surf_bpr == 0x68u && prober->off.off_surf_id == 0x10u);

        // Non-poisoning failOnZero=false: untrusted cropped/mismatched userspace dims on
        // Surface #1 OR Surface #2 MUST return false WITHOUT poisoning global prober to kFailed!
        *prober = GarnetOffsetProber{};
        std::memset(arena->mem, 0, sizeof(arena->mem));
        const uint32_t s1 = 0x5000u;
        const uint32_t s2 = 0x6000u;
        arena->surfPtr  = arena->addr(s1);
        arena->surf2Ptr = arena->addr(s2);
        arena->wr32(s1 + 0x10u, 17u);
        arena->wr64(s1 + 0x58u, 512u); arena->wr64(s1 + 0x60u, 256u); arena->wr64(s1 + 0x68u, 2048u);
        arena->wr32(s2 + 0x10u, 18u);
        arena->wr64(s2 + 0x58u, 1024u); arena->wr64(s2 + 0x60u, 768u); arena->wr64(s2 + 0x68u, 4096u);

        // Cropped sub-rect (300x200 with bpr=2048) on Surface #1 returns false, NOT kFailed!
        assert(!prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x3E0u, 300u, 200u, 2048u, /*failOnZero=*/false));
        assert(!prober->is_failed() && !prober->off.has_surf_geom);
        // Valid Surface #1 records obsCount=1.
        assert(prober->probe_iosurface_geom(*arena, arena->surfPtr, 0x3E0u, 512u, 256u, 2048u, /*failOnZero=*/false));
        // Bogus/cropped Surface #2 returns false, does NOT poison prober OR clobber obsCount=1!
        assert(!prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 333u, 222u, 4096u, /*failOnZero=*/false));
        assert(!prober->is_failed() && !prober->off.has_surf_geom);
        // Bogus ID with failOnZero=false returns false, NOT kFailed!
        assert(!prober->probe_iosurface_id(*arena, arena->surfPtr, 0x3E0u, 9999u, /*failOnZero=*/false));
        assert(!prober->is_failed());
        // Valid Surface #2 still intersects cleanly with preserved Surface #1!
        assert(prober->probe_iosurface_geom(*arena, arena->surf2Ptr, 0x3E0u, 1024u, 768u, 4096u, /*failOnZero=*/false));
        assert(!prober->is_failed() && prober->off.has_surf_geom &&
               prober->off.off_surf_w == 0x58u && prober->off.off_surf_h == 0x60u &&
               prober->off.off_surf_bpr == 0x68u);
    }
}

void test_gating_layout_and_placement() {
    // kNeedFacts MUST include GARNET_FACT_MEMORYMAP so IOAccelResource2::map() succeeds.
    static_assert((rdna4disp::kNeedFacts & GARNET_FACT_MEMORYMAP) != 0u, "MEMORYMAP required in kNeedFacts");
    static_assert(rdna4disp::kNeedFacts == 0xFu, "kNeedFacts must be 0xF");

    // Default-ON with garnet-ioaccel-res=0 kill-switch.
    assert(ioaccel_res_boot_enabled(false, 0u));
    assert(ioaccel_res_boot_enabled(true, 1u));
    assert(!ioaccel_res_boot_enabled(true, 0u));

    // Passive probing & GET_INFO RDNA4N_CAP_IOACCEL_RES advertisement run in
    // kUnprobed/kProbing/kValid (so early WindowServer caches the cap before the first
    // IOSurface arrives), and stop in kFailed/hung/boot-off.
    assert(ioaccel_res_can_probe(true, false, ProbeState::kUnprobed));
    assert(ioaccel_res_can_probe(true, false, ProbeState::kProbing));
    assert(ioaccel_res_can_probe(true, false, ProbeState::kValid));
    assert(!ioaccel_res_can_probe(true, false, ProbeState::kFailed));
    assert(!ioaccel_res_can_probe(false, false, ProbeState::kValid));
    assert(!ioaccel_res_can_probe(true, true, ProbeState::kValid));

    assert(ioaccel_res_cap_advertised(true, false, ProbeState::kUnprobed));
    assert(ioaccel_res_cap_advertised(true, false, ProbeState::kProbing));
    assert(ioaccel_res_cap_advertised(true, false, ProbeState::kValid));
    assert(!ioaccel_res_cap_advertised(true, false, ProbeState::kFailed));
    assert(!ioaccel_res_cap_advertised(false, false, ProbeState::kValid));
    assert(!ioaccel_res_cap_advertised(true, true, ProbeState::kValid));

    // Fail-closed takeover: active ONLY in ProbeState::kValid (never kUnprobed/kProbing).
    assert(!ioaccel_res_active(true, false, ProbeState::kUnprobed));
    assert(!ioaccel_res_active(true, false, ProbeState::kProbing));
    assert(ioaccel_res_active(true, false, ProbeState::kValid));
    assert(!ioaccel_res_active(false, false, ProbeState::kValid));
    assert(!ioaccel_res_active(true, true, ProbeState::kValid));
    assert(!ioaccel_res_active(true, false, ProbeState::kFailed));

    // Legacy res62_flow shortcut is gated off whenever IOAccelResource2 takeover is active.
    assert(!res62_should_shortcut(true, true));
    assert(res62_should_shortcut(true, false));
    assert(!res62_should_shortcut(false, false));

    // Linear layout: 256B-aligned pitch & 4 KiB page-aligned size.
    const LinearLayout l1 = compute_linear_layout(1920u, 1080u, 1920u * 4u, 4u, 0ull);
    assert(l1.ok && l1.vramPitch == 7680u && (l1.vramPitch % 256u) == 0u);
    assert((l1.allocSize % 4096ull) == 0ull && l1.allocSize == align_up_page(7680ull * 1080ull));

    const LinearLayout l2 = compute_linear_layout(100u, 100u, 400u, 4u, 0ull);
    assert(l2.ok && l2.vramPitch == 512u && l2.allocSize == align_up_page(512ull * 100ull));

    // Invalid dims rejected.
    assert(!compute_linear_layout(0u, 100u, 400u, 4u, 0ull).ok);
    assert(!compute_linear_layout(kMaxSurfaceDim + 1u, 100u, 400u, 4u, 0ull).ok);

    // Full-BAR vs Small-BAR placement.
    const uint64_t bo16m = 16ull << 20;
    // Full-BAR with plenty of visible headroom -> kVisible.
    assert(choose_vram_pool(true, false, 512ull << 20, 4096ull << 20, bo16m) == VramPoolChoice::kVisible);
    // Full-BAR when visible pool is within headroom -> spills to kHigh.
    assert(choose_vram_pool(true, false, 64ull << 20, 4096ull << 20, bo16m) == VramPoolChoice::kHigh);
    // Small-BAR non-scanout -> strictly kHigh (never steals BAR0 visible pool!).
    assert(choose_vram_pool(false, false, 200ull << 20, 4096ull << 20, bo16m) == VramPoolChoice::kHigh);
    assert(choose_vram_pool(false, false, 200ull << 20, 0ull, bo16m) == VramPoolChoice::kNone);
    // Scanout -> strictly kVisible.
    assert(choose_vram_pool(false, true, 64ull << 20, 4096ull << 20, bo16m) == VramPoolChoice::kVisible);
    assert(choose_vram_pool(false, true, 8ull << 20, 4096ull << 20, bo16m) == VramPoolChoice::kNone);

    // Console high-32 / non-overlap checks.
    const uint64_t vramBase = 0x8000000000ull;
    assert(visible_console_hi_ok(vramBase + 0x04000000ull, bo16m, vramBase, 0x04000000ull, 0x80u));
    // Overlapping console fails.
    assert(!visible_console_hi_ok(vramBase + 0x03000000ull, bo16m, vramBase, 0x04000000ull, 0x80u));
    // Misaligned (<256B) fails.
    assert(!visible_console_hi_ok(vramBase + 0x04000080ull, bo16m, vramBase, 0x04000000ull, 0x80u));
    // Wrong upper 32 bits fails for scanout console-hi check.
    assert(!visible_console_hi_ok(vramBase + 0x100000000ull, bo16m, vramBase, 0x04000000ull, 0x80u));

    // Non-scanout Full-BAR visible VRAM range checks (16 GiB & 32 GiB): must accept >4 GiB
    // and 4 GiB-straddling BOs (prevents 0xe00002be freeToPrepareMapping OOM once VRAM >4 GiB).
    const uint64_t bo5k = align_up_page(5120ull * 2634ull * 4ull); // 53,944,320 B
    const uint64_t bo4k = align_up_page(3840ull * 2160ull * 4ull); // 33,177,600 B
    const uint64_t consoleReserve = 88ull << 20;                   // 64 MiB vramBase + 24 MiB kVisAllocOffset
    const uint64_t fullBar16g = 15472ull << 20;                    // ~15.11 GiB vramLimit
    const uint64_t fullBar32g = 31856ull << 20;                    // ~31.11 GiB vramLimit
    // Above 4 GiB boundary (e.g. 7 GiB and 14 GiB offset on 16 GiB, 28 GiB on 32 GiB).
    assert(visible_vram_range_ok(vramBase + (7ull << 30), bo5k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(visible_vram_range_ok(vramBase + (14ull << 30), bo4k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(visible_vram_range_ok(vramBase + (28ull << 30), bo5k, vramBase, fullBar32g, vramBase, consoleReserve));
    // Straddling the 4 GiB boundary (0x80_FF00_0000 .. 0x81_0237_2000).
    assert(visible_vram_range_ok(vramBase + (4ull << 30) - bo16m, bo5k, vramBase, fullBar16g, vramBase, consoleReserve));
    // Fail-closed boundaries: console overlap, misalignment, OOB past visibleVramSize, below vramStart, overflow.
    assert(!visible_vram_range_ok(vramBase + (64ull << 20), bo4k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(!visible_vram_range_ok(vramBase + (7ull << 30) + 128ull, bo5k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(!visible_vram_range_ok(vramBase + fullBar16g - bo4k + 4096ull, bo4k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(!visible_vram_range_ok(vramBase - 4096ull, bo4k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(!visible_vram_range_ok(0xFFFFFFFFFFFF0000ull, bo4k, vramBase, fullBar16g, vramBase, consoleReserve));
    assert(!visible_vram_range_ok(vramBase + (7ull << 30), 0ull, vramBase, fullBar16g, vramBase, consoleReserve));

    // Fragmentation fallback across pools (non-scanout only; Small-BAR never steals visible pool).
    assert(fallback_vram_pool(VramPoolChoice::kVisible, true, false, 512ull << 20, 4096ull << 20, bo5k) == VramPoolChoice::kHigh);
    assert(fallback_vram_pool(VramPoolChoice::kHigh, true, false, 512ull << 20, 4096ull << 20, bo5k) == VramPoolChoice::kVisible);
    assert(fallback_vram_pool(VramPoolChoice::kHigh, false, false, 200ull << 20, 4096ull << 20, bo5k) == VramPoolChoice::kNone);
    assert(fallback_vram_pool(VramPoolChoice::kVisible, true, true, 512ull << 20, 4096ull << 20, bo5k) == VramPoolChoice::kNone);

    // Physical segment computation also handles >4 GiB Full-BAR offsets cleanly.
    {
        uint64_t hiPhys = 0ull, hiLen = 0ull;
        assert(compute_physical_segment(true, 0ull, bo5k, vramBase, 0x800000000ull,
                                        16ull << 30, vramBase + (7ull << 30), &hiPhys, &hiLen));
        assert(hiPhys == 0x800000000ull + (7ull << 30) && hiLen == bo5k);
    }

    // getPhysicalSegment (slot 43) rejects !boVis cleanly with phys=0, len=0.
    uint64_t phys = 0xDEADull, len = 0xBEEFull;
    assert(!compute_physical_segment(false, 0ull, bo16m, vramBase, 0xC00000000ull,
                                     256ull << 20, vramBase + 0x10000000ull, &phys, &len));
    assert(phys == 0ull && len == 0ull);
    assert(compute_physical_segment(true, 0x1000ull, bo16m, vramBase, 0xC00000000ull,
                                    256ull << 20, vramBase + 0x04000000ull, &phys, &len));
    assert(phys == 0xC04001000ull && len == bo16m - 0x1000ull);

    // bar0_fallback_span derives CPU pointer from DeviceContext::bar0 (never vramBase offset)
    // and fails closed on null VA, zero vramStart/bound/size, underflow, OOB, or pointer wrap.
    const uintptr_t bar0Va = static_cast<uintptr_t>(0xFFFFFF9000000000ull);
    const uint64_t bar0Bounds[2] = { 256ull << 20, 16ull << 30 };
    for (uint64_t bound : bar0Bounds) {
        const uint64_t off = 0x02800000ull;
        uintptr_t cpuOut = 0u;
        assert(bar0_fallback_span(bar0Va, bound, vramBase, vramBase + off, bo16m, &cpuOut));
        assert(cpuOut == bar0Va + static_cast<uintptr_t>(off));

        // Exact end of BAR0 succeeds.
        const uint64_t endOff = bound - bo16m;
        cpuOut = 0u;
        assert(bar0_fallback_span(bar0Va, bound, vramBase, vramBase + endOff, bo16m, &cpuOut));
        assert(cpuOut == bar0Va + static_cast<uintptr_t>(endOff));

        // 1 byte past bound fails closed and zeroes output.
        cpuOut = static_cast<uintptr_t>(0xDEADBEEFull);
        assert(!bar0_fallback_span(bar0Va, bound, vramBase, vramBase + endOff + 1ull, bo16m, &cpuOut));
        assert(cpuOut == 0u);
    }

    uintptr_t badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(0u, 256ull << 20, vramBase, vramBase + 0x02800000ull, bo16m, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, 0ull, 0x02800000ull, bo16m, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 0ull, vramBase, vramBase, bo16m, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, vramBase, vramBase, 0ull, &badCpu));
    assert(badCpu == 0u);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, vramBase, vramBase, bo16m, nullptr));
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, vramBase, vramBase - 4096ull, bo16m, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, vramBase, 0x01000000ull, bo16m, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(bar0Va, 256ull << 20, vramBase, vramBase + (256ull << 20), 4096ull, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    const uintptr_t nearTop = ~static_cast<uintptr_t>(0) - 0xFFFu;
    assert(!bar0_fallback_span(nearTop, 256ull << 20, vramBase, vramBase + 0x1000ull, 4096ull, &badCpu));
    assert(badCpu == 0u);
    badCpu = static_cast<uintptr_t>(0xCAFEBABEull);
    assert(!bar0_fallback_span(nearTop, 256ull << 20, vramBase, vramBase, 0x2000ull, &badCpu));
    assert(badCpu == 0u);
}

void test_paging_and_lock_order() {
    // Pageoff fast-skip when !gpuDirty.
    assert(decide_pageoff(false, true, false, true) == PagingAction::kSkipNoOp);
    assert(decide_pageoff(true, true, false, false) == PagingAction::kSdmaTransfer);
    assert(decide_pageoff(true, true, true, true) == PagingAction::kBar0Fallback);
    assert(decide_pageoff(true, true, true, false) == PagingAction::kFailClosed);

    // Pageon fast-skip when vramValid && seed matches.
    assert(decide_pageon(7u, 7u, true, true, false, false) == PagingAction::kSkipNoOp);
    assert(decide_pageon(8u, 7u, true, true, false, false) == PagingAction::kSdmaTransfer);
    assert(decide_pageon(7u, 7u, false, true, false, false) == PagingAction::kSdmaTransfer);
    assert(decide_pageon(8u, 7u, true, false, false, true) == PagingAction::kBar0Fallback);
    assert(decide_pageon(8u, 7u, true, false, false, false) == PagingAction::kFailClosed);

    // Bulk linear vs row-by-row stride mismatch transfer plan (including non-256B surf_bpr).
    const TransferPlan bulk = plan_paging_transfer(7680u, 7680u, 1080u, 8388608ull, 8294400ull);
    assert(bulk.ok && bulk.bulkLinear && bulk.totalBytes == 8294400ull);
    const TransferPlan rows = plan_paging_transfer(512u, 400u, 100u, 53248ull, 40000ull);
    assert(rows.ok && !rows.bulkLinear && rows.rowBytes == 400u && rows.rows == 100u && rows.totalBytes == 40000ull);
    // Live-resize non-256B 3100x1800 BGRA8 (surf_bpr=12400 -> vram_pitch=12544):
    // must plan 2D row-by-row copy of 12400 B/row (NOT flat vram_pitch*height into smaller SysMem).
    const LinearLayout non256 = compute_linear_layout(3100u, 1800u, 12400u, 4u, 12400ull * 1800ull);
    assert(non256.ok && non256.vramPitch == 12544u && non256.allocSize == align_up_page(12544ull * 1800ull));
    const TransferPlan rows2 = plan_paging_transfer(non256.vramPitch, 12400u, 1800u, non256.allocSize, 12400ull * 1800ull);
    assert(rows2.ok && !rows2.bulkLinear && rows2.rowBytes == 12400u && rows2.vramPitch == 12544u &&
           rows2.surfBpr == 12400u && rows2.rows == 1800u && rows2.totalBytes == 12400ull * 1800ull);
    // Reject undersized BO, undersized mdLen, or zero height when pitch != surfBpr (never flat bulk!).
    assert(!plan_paging_transfer(512u, 400u, 100u, 1024ull, 40000ull).ok);
    assert(!plan_paging_transfer(12544u, 12400u, 1800u, non256.allocSize, 12400ull * 1800ull - 1ull).ok);
    assert(!plan_paging_transfer(12544u, 12400u, 0u, non256.allocSize, 12400ull * 1800ull).ok);
    assert(!plan_paging_transfer(12544u, 0u, 1800u, non256.allocSize, 12400ull * 1800ull).ok);

    // Lock-order verifier: valid pageoff sequence.
    LockOrderChecker lc{};
    assert(lc.acquire(LockId::kIOSurfaceLock));
    assert(lc.acquire(LockId::kAccelCacheGate));
    assert(lc.acquire(LockId::kResRegLock));
    assert(lc.release(LockId::kResRegLock));
    assert(lc.check_wire_md_allowed());
    assert(lc.acquire(LockId::kGfxOffGuard));
    assert(lc.acquire(LockId::kSdmaLock));
    assert(lc.release(LockId::kSdmaLock));
    assert(lc.release(LockId::kGfxOffGuard));
    assert(lc.release(LockId::kAccelCacheGate));
    assert(lc.release(LockId::kIOSurfaceLock));
    assert(!lc.violated && lc.heldMask == 0u);

    // Violation 1: wiring IOMemoryDescriptor under gResRegLock or Rank 1 Session::lock.
    LockOrderChecker bad1{};
    assert(bad1.acquire(LockId::kResRegLock));
    assert(!bad1.check_wire_md_allowed() && bad1.violated);

    LockOrderChecker bad2{};
    assert(bad2.acquire(LockId::kSessionLock));
    assert(!bad2.check_wire_md_allowed() && bad2.violated);

    // Violation 2: acquiring Rank 0/1/2/3 under leaf gResRegLock.
    LockOrderChecker bad3{};
    assert(bad3.acquire(LockId::kResRegLock));
    assert(!bad3.acquire(LockId::kVramPoolLock) && bad3.violated);

    // Violation 3: acquiring external IOSurfaceLock under Rank 1 Session::lock.
    LockOrderChecker bad4{};
    assert(bad4.acquire(LockId::kSessionLock));
    assert(!bad4.acquire(LockId::kIOSurfaceLock) && bad4.violated);

    // Violation 4: rank inversion (Rank 3 -> Rank 0).
    LockOrderChecker bad5{};
    assert(bad5.acquire(LockId::kSdmaLock));
    assert(!bad5.acquire(LockId::kGfxOffGuard) && bad5.violated);
}

void test_refcounted_registry_and_zero_trust() {
    auto reg = std::make_unique<PureResRegistry>();

    const uint64_t taskA = 0xAAAA0001ull;
    const uint64_t taskB = 0xBBBB0002ull;
    const uint64_t vmPtr = 0xFFFFFF8020001000ull;
    const uint64_t resA  = 0xFFFFFF8020002000ull;
    const uint64_t resB  = 0xFFFFFF8020003000ull;
    const uint64_t surf  = 0xFFFFFF8020004000ull;
    const uint64_t mc    = 0x8004000000ull;

    // 1. GarnetVidMemory allocates shared BO (refcnt=1).
    const uint32_t bi = reg->alloc_vidmem(vmPtr, mc, 4ull << 20, 7680u, true);
    assert(bi != 0xFFFFFFFFu && reg->bos[bi].refcnt == 1u);

    // 2. Two processes (App taskA + WindowServer taskB) wrap the same VidMemory.
    assert(reg->res_initialize(resA, vmPtr, surf, taskA, 0u, 0u));
    assert(reg->res_initialize(resB, vmPtr, surf, taskB, 0u, 0u));
    assert(reg->bos[bi].refcnt == 3u);

    // 3. Zero-trust import: taskA binds (iosurfId=101, resId=7); wrong taskC rejected.
    assert(reg->import_for_task(0xCCCC0003ull, 101u, 7u) == 0xFFFFFFFFu);
    assert(reg->import_for_task(taskA, 101u, 7u) == bi);
    assert(reg->bos[bi].refcnt == 4u);
    // Spoofed iosurface_id against already-bound BO rejected even for taskB.
    assert(reg->import_for_task(taskB, 999u, 8u) == 0xFFFFFFFFu);
    // Matching iosurface_id for taskB succeeds.
    assert(reg->import_for_task(taskB, 101u, 8u) == bi);
    assert(reg->bos[bi].refcnt == 5u);

    // 4. GarnetVidMemory frees BEFORE session aliases -> VRAM MUST NOT be freed yet!
    reg->vidmem_dealloc_or_free(vmPtr);
    assert(reg->bos[bi].inUse && reg->bos[bi].refcnt == 4u && reg->deferredFrees == 0u);
    reg->res_free(resA);
    reg->res_free(resB);
    assert(reg->bos[bi].inUse && reg->bos[bi].refcnt == 2u && reg->deferredFrees == 0u);
    // Drop taskA session BO handle -> still held by taskB.
    reg->release_bo(bi);
    assert(reg->bos[bi].inUse && reg->bos[bi].refcnt == 1u && reg->deferredFrees == 0u);
    // Drop final taskB session BO handle -> deferred free fires once!
    reg->release_bo(bi);
    assert(!reg->bos[bi].inUse && reg->deferredFrees == 1u && reg->lastFreedMc == mc);

    // 5. Hung GPU must not reclaim VRAM on final release.
    const uint32_t bi2 = reg->alloc_vidmem(vmPtr + 0x100u, mc + 0x1000000ull, 4ull << 20, 7680u, false);
    assert(bi2 != 0xFFFFFFFFu);
    reg->vidmem_dealloc_or_free(vmPtr + 0x100u, true);
    assert(!reg->bos[bi2].inUse && reg->deferredFrees == 1u);
}

void test_abi_2_2_contracts() {
    static_assert(GARNET_NATIVE_ABI_MINOR >= 2u, "ABI minor >= 2");
    static_assert(RDNA4N_SEL_IOACCEL_RES_IMPORT == 59u, "sel 59");
    static_assert(RDNA4N_SEL_IOACCEL_RES_SYNC_STATE == 60u, "sel 60");
    static_assert(RDNA4N_SEL_COUNT_2_2 == 61u, "61 selectors");
    static_assert(RDNA4N_CAP_IOACCEL_RES == (1u << 23), "cap bit 23");
    static_assert(GARNET_CAP_IOACCEL_RES == (1ull << 6), "ops cap bit 6");
    static_assert(GARNET_MM_FREE == 3u, "GARNET_MM_FREE == 3");
    static_assert(RDNA4N_IOACCEL_SYNC_F_FOR_WRITE == (1u << 3), "FOR_WRITE flag bit 3");
    static_assert((RDNA4N_IOACCEL_SYNC_F_FOR_WRITE &
                   (RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ | RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN |
                    RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON)) == 0u,
                  "FOR_WRITE bit must be disjoint from prior SYNC_SEED input flags");

    // Multi-secondary display indices preserve exact dispIdx (not collapsed to 1) while
    // mapping 0 -> PRIMARY_PLANE and 1..N -> SECONDARY_PLANE.
    PrimarySurfaceSet pss {};
    pss.mark_display(0x1000ull, 0u);
    pss.mark_display(0x2000ull, 1u);
    pss.mark_display(0x3000ull, 2u);
    assert(pss.display_index(0x1000ull) == 0u && pss.contains(0x1000ull) && !pss.is_secondary(0x1000ull));
    assert(pss.display_index(0x2000ull) == 1u && !pss.contains(0x2000ull) && pss.is_secondary(0x2000ull));
    assert(pss.display_index(0x3000ull) == 2u && !pss.contains(0x3000ull) && pss.is_secondary(0x3000ull));
    assert(display_plane_sync_flags(true, 0u, RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE,
                                    RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE) == RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE);
    assert(display_plane_sync_flags(false, 2u, RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE,
                                    RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE) == RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE);
    assert(display_plane_sync_flags(false, PrimarySurfaceSet::kUnknownDisp,
                                    RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE,
                                    RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE) == 0u);

    // Wire validation for selectors 59 and 60.
    assert(garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_IOACCEL_RES_IMPORT, 0u, 0u,
        sizeof(rdna4n_ioaccel_res_import_in), sizeof(rdna4n_ioaccel_res_import_out), true, true));
    assert(!garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_IOACCEL_RES_IMPORT, 1u, 0u,
        sizeof(rdna4n_ioaccel_res_import_in), sizeof(rdna4n_ioaccel_res_import_out), true, true));
    assert(garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, 0u, 0u,
        sizeof(rdna4n_ioaccel_res_sync_in), sizeof(rdna4n_ioaccel_res_sync_out), true, true));
    assert(!garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, 0u, 0u,
        sizeof(rdna4n_ioaccel_res_sync_in) - 4u, sizeof(rdna4n_ioaccel_res_sync_out), true, true));

    // Role permissions: WindowServer and Apps allowed on both routes.
    using namespace rdna4native::policy;
    assert(selector_permitted(kRouteAccelerator, false, false, RDNA4N_SEL_IOACCEL_RES_IMPORT, false));
    assert(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_IOACCEL_RES_IMPORT, false));
    assert(selector_permitted(kRouteAccelerator, false, false, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, false));
    assert(selector_permitted(kRouteAccelerator, false, true, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, false));
    assert(selector_permitted(kRouteBringup, false, true, RDNA4N_SEL_IOACCEL_RES_IMPORT, false));
    assert(selector_permitted(kRouteBringup, false, true, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE, false));
}

void test_mem_get_length_target_selection() {
    constexpr uint64_t kSysFn  = 0xffffff8001001000ull;
    constexpr uint64_t kVidFn  = 0xffffff8001002000ull;
    constexpr uint64_t kFwdFn  = 0xffffff8009003000ull; // AuxKC GarnetSysMemory / GarnetVidMemory forwarder

    // Direct family vtable pointers (BootKC late-bind or unsubclassed objects) hit fast path.
    assert(select_mem_get_length_target(kSysFn, kSysFn, kVidFn, false, false) == MemLenTarget::kCallSlotFn);
    assert(select_mem_get_length_target(kVidFn, kSysFn, kVidFn, false, false) == MemLenTarget::kCallSlotFn);

    // AuxKC forwarder thunks resolve to the verified IOAcceleratorFamily2 base getter when
    // OSMetaClass ancestry proves IOAccelSysMemory or IOAccelVidMemory.
    assert(select_mem_get_length_target(kFwdFn, kSysFn, kVidFn, true, false) == MemLenTarget::kCallSysMemBase);
    assert(select_mem_get_length_target(kFwdFn, kSysFn, kVidFn, false, true) == MemLenTarget::kCallVidMemBase);

    // Non-memory / null pointers fail closed.
    assert(select_mem_get_length_target(kFwdFn, kSysFn, kVidFn, false, false) == MemLenTarget::kReject);
    assert(select_mem_get_length_target(0ull, kSysFn, kVidFn, true, false) == MemLenTarget::kReject);
    assert(select_mem_get_length_target(kFwdFn, 0ull, kVidFn, true, false) == MemLenTarget::kReject);
    assert(select_mem_get_length_target(kFwdFn, kSysFn, 0ull, false, true) == MemLenTarget::kReject);
}

void test_vram_recycle_pool_security_and_bounds() {
    // Slab rounding for cold >=1 MiB allocations keeps upward drag frames hitting the pool.
    assert(ioaccel_slab_alloc_bytes(4096ull) == 4096ull);
    assert(ioaccel_slab_alloc_bytes(524288ull) == 524288ull);
    assert(ioaccel_slab_alloc_bytes(14ull << 20) == (14ull << 20));
    assert(ioaccel_slab_alloc_bytes((14ull << 20) + 4096ull) == (15ull << 20));
    assert(ioaccel_slab_alloc_bytes(kMaxIoAccelBoBytes) == kMaxIoAccelBoBytes);
    assert(ioaccel_slab_alloc_bytes(kMaxIoAccelBoBytes + 4096ull) == 0ull);

    auto pool = std::make_unique<PureVramRecyclePool>();
    const uint64_t uidA  = 100001ull;
    const uint64_t uidB  = 200002ull;
    const uint64_t uidAWrap = 300003ull; // Same recycled PID after process exit!
    const int32_t  pidA  = 101;
    const int32_t  pidB  = 202;

    PurePooledVram ev[kVramRecyclePoolCap] {};
    uint32_t nEv = 0u;

    // 1. Security invariant: zero ownerUid / non-positive pid / wasShared / oversized (>64 MiB) NEVER pool.
    PurePooledVram badEntry {};
    badEntry.gpuVa = 0x8000000000ull;
    badEntry.size = 16ull << 20;
    badEntry.ownerUid = 0ull;
    badEntry.ownerPid = pidA;
    assert(!pool->retire_push(badEntry, ev, &nEv, kVramRecyclePoolCap));
    badEntry.ownerUid = uidA;
    badEntry.ownerPid = 0;
    assert(!pool->retire_push(badEntry, ev, &nEv, kVramRecyclePoolCap));
    badEntry.ownerPid = pidA;
    badEntry.wasShared = true;
    assert(!pool->retire_push(badEntry, ev, &nEv, kVramRecyclePoolCap));
    badEntry.wasShared = false;
    badEntry.size = kVramRecycleMaxEntryBytes + 4096ull;
    assert(!pool->retire_push(badEntry, ev, &nEv, kVramRecyclePoolCap));
    assert(pool->count == 0u && pool->totalBytes == 0ull);

    // 2. Retire 15 MiB visible BO owned by (uidA, pidA), retiring at gfx=10, kcq=5.
    PurePooledVram e1 {};
    e1.gpuVa = 0x8010000000ull;
    e1.size = 15ull << 20;
    e1.alignment = 4096ull;
    e1.ownerUid = uidA;
    e1.ownerPid = pidA;
    e1.vis = true;
    e1.wasShared = false;
    e1.retireGfxSeq = 10ull;
    e1.retireKcqSeq = 5ull;
    assert(pool->retire_push(e1, ev, &nEv, kVramRecyclePoolCap) && nEv == 0u);
    assert(pool->count == 1u && pool->totalBytes == (15ull << 20));

    PurePooledVram got {};
    // 2a. GPU not yet idle -> MUST NOT reuse!
    assert(!pool->acquire_same_owner(uidA, pidA, true, 14ull << 20, 9ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidA, pidA, true, 14ull << 20, 10ull, 4ull, &got));

    // 2b. Cross-uid or PID-wrap reuse (same pidA, new monotonic uidAWrap) MUST NOT reuse!
    assert(!pool->acquire_same_owner(uidB, pidB, true, 14ull << 20, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidB, pidA, true, 14ull << 20, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidAWrap, pidA, true, 14ull << 20, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidA, pidB, true, 14ull << 20, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(0ull, pidA, true, 14ull << 20, 10ull, 5ull, &got));

    // 2c. Visibility mismatch or slack out-of-range (> +2 MiB / < allocBytes) MUST NOT reuse!
    assert(!pool->acquire_same_owner(uidA, pidA, false, 14ull << 20, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidA, pidA, true, (15ull << 20) + 4096ull, 10ull, 5ull, &got));
    assert(!pool->acquire_same_owner(uidA, pidA, true, 8ull << 20, 10ull, 5ull, &got));

    // 2d. Same (uidA, pidA), !wasShared, vis=true, GPU-idle, within slack -> HIT!
    assert(pool->acquire_same_owner(uidA, pidA, true, (14ull << 20) + 4096ull, 10ull, 5ull, &got));
    assert(got.gpuVa == e1.gpuVa && got.size == e1.size && pool->count == 0u && pool->totalBytes == 0ull);

    // 2d2. Recycled VRAM skips SDMA zeroing ONLY for exact-geometry linear blocks; any
    //      size, width/height/pitch, BPE, DCC, or swizzle change — and all recycled
    //      SW_64KB_2D tiled allocations or unknown-geometry requests — must zero.
    {
        PurePooledVram linHit = got;
        linHit.size        = 16ull << 20;
        linHit.swizzleMode = kSwizzleLinear;
        linHit.bpe         = 4u;
        linHit.dcc         = false;
        linHit.width       = 2560u;
        linHit.height      = 1600u;
        linHit.vramPitch   = 10240u;
        assert(!pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 15ull << 20, kSwizzleLinear, 4u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 8u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, true, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, false, 2048u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, false, 2560u, 1440u, 10240u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, false, 2560u, 1600u, 10496u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzleLinear, 4u, false, 0u, 0u, 0u));
        assert(pooled_vram_needs_zero(linHit, 16ull << 20, kSwizzle64k2d, 4u, false, 2560u, 1600u, 10240u));

        PurePooledVram tiledHit = linHit;
        tiledHit.swizzleMode = kSwizzle64k2d;
        assert(pooled_vram_needs_zero(tiledHit, 16ull << 20, kSwizzle64k2d, 4u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(tiledHit, 16ull << 20, kSwizzleLinear, 4u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(tiledHit, 16ull << 20, kSwizzle64k2d, 8u, false, 2560u, 1600u, 10240u));
        assert(pooled_vram_needs_zero(tiledHit, 16ull << 20, kSwizzle64k2d, 4u, true, 2560u, 1600u, 10240u));
    }

    // 2e. Registry-level cross-process sharing marks was_shared=true so BO NEVER enters unzeroed pool!
    {
        auto reg = std::make_unique<PureResRegistry>();
        // Single-process unshared BO pools cleanly on release.
        const uint32_t bSolo = reg->alloc_vidmem(0x1000ull, 0x8050000000ull, 16ull << 20, 7680u, true, uidA, pidA);
        assert(bSolo != 0xFFFFFFFFu);
        assert(reg->res_initialize(0x2000ull, 0x1000ull, 0x3000ull, 0xAAAAull, 1u, 11u, uidA));
        reg->vidmem_dealloc_or_free(0x1000ull);
        reg->res_free(0x2000ull);
        assert(reg->recyclePool.count == 1u && reg->deferredFrees == 0u);

        // Cross-process consumer (e.g. WindowServer uidB) imports or initializes -> was_shared=true -> NEVER pools!
        const uint32_t bShared = reg->alloc_vidmem(0x1100ull, 0x8060000000ull, 16ull << 20, 7680u, true, uidA, pidA);
        assert(bShared != 0xFFFFFFFFu);
        assert(reg->res_initialize(0x2100ull, 0x1100ull, 0x3100ull, 0xAAAAull, 2u, 22u, uidA));
        // Even a read-only cross-process res_initialize (WindowServer) sets was_shared=true!
        assert(reg->res_initialize(0x2200ull, 0x1100ull, 0x3100ull, 0xBBBBull, 0u, 22u, uidB));
        assert(reg->bos[bShared].was_shared);
        reg->vidmem_dealloc_or_free(0x1100ull);
        reg->res_free(0x2100ull);
        reg->res_free(0x2200ull);
        assert(reg->recyclePool.count == 1u && reg->deferredFrees == 1u && reg->lastFreedMc == 0x8060000000ull);

        // Cross-task publish_write also marks was_shared=true and clears owner_uid!
        const uint32_t bPub = reg->alloc_vidmem(0x1200ull, 0x8070000000ull, 16ull << 20, 7680u, true, uidA, pidA);
        assert(reg->res_initialize(0x2300ull, 0x1200ull, 0x3200ull, 0xAAAAull, 3u, 33u, uidA));
        assert(reg->import_for_task(0xAAAAull, 33u, 3u, uidA, true) == bPub);
        assert(!reg->bos[bPub].was_shared);
        assert(reg->publish_write(0xAAAAull, 33u, 3u, uidB));
        assert(reg->bos[bPub].was_shared && reg->bos[bPub].owner_uid == 0ull);
        reg->vidmem_dealloc_or_free(0x1200ull);
        reg->res_free(0x2300ull);
        reg->release_bo(bPub);
        assert(reg->recyclePool.count == 1u && reg->deferredFrees == 2u && reg->lastFreedMc == 0x8070000000ull);
    }

    // 3. Best-fit selection & byte/entry cap eviction (128 MiB cap, 16-entry cap).
    PurePooledVram eBig = e1;
    eBig.gpuVa = 0x8020000000ull;
    eBig.size = 16ull << 20;
    PurePooledVram eSmall = e1;
    eSmall.gpuVa = 0x8030000000ull;
    eSmall.size = 14ull << 20;
    assert(pool->retire_push(eBig, ev, &nEv, kVramRecyclePoolCap));
    assert(pool->retire_push(eSmall, ev, &nEv, kVramRecyclePoolCap));
    assert(pool->acquire_same_owner(uidA, pidA, true, 14ull << 20, 10ull, 5ull, &got));
    assert(got.gpuVa == eSmall.gpuVa); // Best-fit picks 14 MiB over 16 MiB.
    assert(pool->acquire_same_owner(uidA, pidA, true, 14ull << 20, 10ull, 5ull, &got));
    assert(got.gpuVa == eBig.gpuVa);

    // Byte cap eviction: push three 48 MiB entries -> third evicts oldest so total <= 128 MiB.
    for (uint32_t i = 0u; i < 3u; ++i) {
        PurePooledVram b = e1;
        b.gpuVa = 0x8100000000ull + (static_cast<uint64_t>(i) << 26);
        b.size = 48ull << 20;
        assert(pool->retire_push(b, ev, &nEv, kVramRecyclePoolCap));
        if (i < 2u) assert(nEv == 0u);
        else        assert(nEv == 1u && ev[0].gpuVa == 0x8100000000ull);
    }
    assert(pool->totalBytes == (96ull << 20) && pool->count == 2u);

    // 4. PID flush (task exit), pressure flush_all, and GPU hang discard_on_hang.
    PurePooledVram pB = e1;
    pB.gpuVa = 0x8200000000ull;
    pB.size = 16ull << 20;
    pB.ownerUid = uidB;
    pB.ownerPid = pidB;
    assert(pool->retire_push(pB, ev, &nEv, kVramRecyclePoolCap));
    assert(pool->count == 3u);
    assert(pool->flush_pid(pidA, ev, kVramRecyclePoolCap) == 2u);
    assert(pool->count == 1u && pool->totalBytes == (16ull << 20));
    assert(pool->flush_all(ev, kVramRecyclePoolCap) == 1u);
    assert(pool->count == 0u && pool->totalBytes == 0ull);

    assert(pool->retire_push(pB, ev, &nEv, kVramRecyclePoolCap));
    pool->discard_on_hang();
    assert(pool->count == 0u && pool->totalBytes == 0ull);

    // 5. Unresolved _proc_uniqueid (ownerUid == 0) fail-closed invariant:
    //    0 NEVER aliases 0, disables unzeroed recycle pooling, and preserves task_t isolation.
    assert(!same_proc_uid(0ull, 0ull));
    assert(!same_proc_uid(0ull, uidA));
    assert(!same_proc_uid(uidA, 0ull));
    assert(!same_proc_uid(uidA, uidB));
    assert(same_proc_uid(uidA, uidA));
    {
        auto reg = std::make_unique<PureResRegistry>();
        const uint32_t bZero = reg->alloc_vidmem(0x4000ull, 0x8090000000ull, 16ull << 20, 7680u, true, 0ull, pidA);
        assert(bZero != 0xFFFFFFFFu && reg->bos[bZero].was_shared);
        assert(reg->res_initialize(0x5000ull, 0x4000ull, 0x6000ull, 0xAAAAull, 4u, 44u, 0ull));
        assert(reg->bos[bZero].was_shared);
        // Zero-trust ownerTask check still rejects foreign task even when both callerUid == 0.
        assert(reg->import_for_task(0xBBBBull, 44u, 4u, 0ull, true) == 0xFFFFFFFFu);
        assert(reg->import_for_task(0xAAAAull, 44u, 4u, 0ull, true) == bZero);
        assert(reg->publish_write(0xAAAAull, 44u, 4u, 0ull));
        assert(reg->bos[bZero].was_shared && reg->bos[bZero].owner_uid == 0ull);
        reg->vidmem_dealloc_or_free(0x4000ull);
        reg->res_free(0x5000ull);
        reg->release_bo(bZero);
        // Never enters recyclePool -> must go through deferred free + SDMA zeroing.
        assert(reg->recyclePool.count == 0u && reg->deferredFrees == 1u && reg->lastFreedMc == 0x8090000000ull);

        // Existing valid-owner BO touched by an unresolved (0) caller immediately marks was_shared.
        const uint32_t bMixed = reg->alloc_vidmem(0x4100ull, 0x80A0000000ull, 16ull << 20, 7680u, true, uidA, pidA);
        assert(bMixed != 0xFFFFFFFFu && !reg->bos[bMixed].was_shared);
        assert(reg->res_initialize(0x5100ull, 0x4100ull, 0x6100ull, 0xAAAAull, 5u, 55u, uidA));
        assert(reg->import_for_task(0xAAAAull, 55u, 5u, 0ull, true) == bMixed);
        assert(reg->bos[bMixed].was_shared && reg->bos[bMixed].owner_uid == 0ull);
        reg->vidmem_dealloc_or_free(0x4100ull);
        reg->res_free(0x5100ull);
        reg->release_bo(bMixed);
        assert(reg->recyclePool.count == 0u && reg->deferredFrees == 2u && reg->lastFreedMc == 0x80A0000000ull);
    }
}

void test_zero_quarantine_producer_wait_and_multiplane() {
    // P1-5: SDMA zero timeout / unresolved fence quarantines VRAM range until SDMA reset/confirmed clear
    // (applies uniformly to both ioaccel_res and n1c_bo_create, including Full-BAR visible BOs).
    assert(should_quarantine_zero_failure(kIoTimeout, false));
    assert(should_quarantine_zero_failure(kIoTimeout, true));
    assert(should_quarantine_zero_failure(static_cast<int32_t>(0xE00002BCu), true));
    assert(!should_quarantine_zero_failure(static_cast<int32_t>(0xE00002CDu), false));
    assert(!should_quarantine_zero_failure(kIoSuccess, false));

    auto q = std::make_unique<PureVramQuarantine>();
    assert(q->push(0x8300000000ull, 0ull, 16ull << 20, 4096ull, false));
    assert(q->count == 1u && q->totalQuarantinedEver == 1u);
    PurePooledVram reclaimed[kVramQuarantineCap] {};
    // While SDMA is unresolved/unconfirmed, quarantined ranges MUST NOT be drained/freed!
    assert(q->drain_if_safe(false, reclaimed, kVramQuarantineCap) == 0u && q->count == 1u);
    PurePooledVram single {};
    assert(!q->pop_one_safe(false, &single) && q->count == 1u);
    // Once SDMA is reset and confirmed clear, ranges reclaim cleanly.
    assert(q->pop_one_safe(true, &single) && q->count == 0u);
    assert(single.gpuVa == 0x8300000000ull && single.size == (16ull << 20));
    assert(q->push(0x8300000000ull, 0ull, 16ull << 20, 4096ull, false));
    assert(q->drain_if_safe(true, reclaimed, kVramQuarantineCap) == 1u && q->count == 0u);
    assert(reclaimed[0].gpuVa == 0x8300000000ull && reclaimed[0].size == (16ull << 20));
    // Hang discards quarantine without returning ranges to vram_alloc.
    assert(q->push(0x8310000000ull, 0ull, 4ull << 20, 4096ull, true));
    q->discard_on_hang();
    assert(q->count == 0u);

    // P1-6: wait_producer_bounded fails closed on timeout instead of copying stale/in-flight VRAM.
    constexpr int32_t kErrNotFound = static_cast<int32_t>(0xE00002F0u);
    assert(producer_wait_result(false, true, kIoSuccess, true, kIoTimeout, true, kIoTimeout) == kIoSuccess);
    assert(producer_wait_result(false, true, kIoTimeout, true, kIoSuccess, true, kIoSuccess) == kIoTimeout);
    assert(producer_wait_result(false, true, kErrNotFound, true, kIoTimeout, false, kIoSuccess) == kIoTimeout);
    assert(producer_wait_result(false, false, kIoSuccess, true, kIoSuccess, true, kIoTimeout) == kIoTimeout);
    assert(producer_wait_result(false, false, kIoSuccess, true, kIoSuccess, true, kIoSuccess) == kIoSuccess);
    assert(producer_wait_result(true, true, kIoTimeout, true, kIoTimeout, true, kIoTimeout) == kIoSuccess);

    // Multi-plane IOSurface guard prevents dropping chroma planes while allowing single-plane
    // 64B/16B-aligned and padded (kIOSurfaceAllocSize / 64 KiB-aligned) surfaces when planeCount == 1u
    // is positively confirmed from the live IOSurface.
    const uint64_t nv12SmLen = 1920ull * 1080ull + 1920ull * 540ull; // 3,110,400 bytes
    assert(is_multiplane_iosurface(2u, 1920u, 1080u, nv12SmLen));
    assert(is_multiplane_iosurface(3u, 1920u, 1080u, nv12SmLen));
    assert(is_multiplane_iosurface(0u, 1920u, 1080u, nv12SmLen)); // Caught when planeCount unknown (0u)!
    assert(is_multiplane_vidmem(2u, 1920u, 1080u, nv12SmLen));
    assert(is_multiplane_vidmem(3u, 1920u, 1080u, nv12SmLen));
    assert(is_multiplane_vidmem(0u, 1920u, 1080u, nv12SmLen));
    assert(!is_multiplane_iosurface(1u, 7680u, 1080u, align_up_page(7680ull * 1080ull)));
    assert(!is_multiplane_iosurface(1u, 12400u, 1800u, align_up_page(12400ull * 1800ull)));
    // Confirmed single-plane (planeCount == 1u) with kIOSurfaceAllocSize / 64K-aligned padding
    // exceeding align_up_page(bpr*h) + 4096 MUST NOT be falsely classified as multi-plane.
    const uint64_t padded64kSysLen = align_up_64k(7680ull * 1080ull) + 65536ull;
    const uint64_t padded64kVmLen  = align_up_64k(4608ull * 700ull) + 65536ull;
    assert(!is_multiplane_iosurface(1u, 7680u, 1080u, padded64kSysLen));
    assert(!is_multiplane_vidmem(1u, 4416u, 700u, padded64kVmLen));
    assert(is_multiplane_iosurface(0u, 7680u, 1080u, padded64kSysLen)); // Unknown planeCount keeps heuristic
    assert(is_multiplane_vidmem(0u, 4416u, 700u, padded64kVmLen));
    // Non-256B resize widths (64B-aligned IOSurfaces) have vmLen = align_up_page(align_up_256(bpr) * h).
    assert(!is_multiplane_vidmem(1u, 4416u, 700u, align_up_page(4608ull * 700ull)));
    assert(!is_multiplane_vidmem(0u, 8832u, 1400u, align_up_page(8960ull * 1400ull)));
    assert(!is_multiplane_vidmem(1u, 5952u, 691u, align_up_page(6144ull * 691ull)));
    assert(!is_multiplane_vidmem(1u, 4160u, 1025u, align_up_page(4352ull * 1025ull)));

    // compute_linear_layout fails closed on multi-plane (planeCount > 1 or unknown planeCount == 0),
    // while accepting confirmed single-plane (planeCount == 1) padded IOSurfaces.
    assert(!compute_linear_layout(1920u, 1080u, 1920u, 0u, nv12SmLen, 2u).ok);
    assert(!compute_linear_layout(1920u, 1080u, 1920u, 0u, nv12SmLen, 0u).ok);
    const LinearLayout paddedSingleLin = compute_linear_layout(1920u, 1080u, 7680u, 4u, padded64kSysLen, 1u);
    assert(paddedSingleLin.ok && paddedSingleLin.vramPitch == 7680u &&
           paddedSingleLin.allocSize == align_up_page(padded64kSysLen));
    // compute_tiled_64k_2d_layout accepts confirmed single-plane padded IOSurfaces and rejects multi-plane.
    assert(compute_tiled_64k_2d_layout(1920u, 1080u, 7680u, 4u, padded64kSysLen, 1u).ok);
    assert(!compute_tiled_64k_2d_layout(1920u, 1080u, 7680u, 4u, padded64kSysLen, 2u).ok);
    assert(!compute_tiled_64k_2d_layout(1920u, 1080u, 7680u, 4u, padded64kSysLen, 0u).ok);
    // plan_paging_transfer rejects mismatched vramPitch on multi-plane (or unknown-plane) surfaces,
    // accepts confirmed single-plane padded surfaces, and pitch==bpr copies full mdLen.
    assert(!plan_paging_transfer(2048u, 1920u, 1080u, 4ull << 20, nv12SmLen, 2u).ok);
    assert(!plan_paging_transfer(2048u, 1920u, 1080u, 4ull << 20, nv12SmLen, 0u).ok);
    const TransferPlan paddedSinglePlan = plan_paging_transfer(4608u, 4416u, 700u, padded64kVmLen, padded64kVmLen, 1u);
    assert(paddedSinglePlan.ok && !paddedSinglePlan.bulkLinear && paddedSinglePlan.rows == 700u);
    const TransferPlan nv12Full = plan_paging_transfer(1920u, 1920u, 1080u, 4ull << 20, nv12SmLen, 2u);
    assert(nv12Full.ok && nv12Full.bulkLinear && nv12Full.totalBytes == nv12SmLen);
}

void test_primary_surface_set() {
    PrimarySurfaceSet s {};
    assert(!s.contains(0ull) && !s.contains(0x1000ull));
    assert(!s.is_secondary(0ull) && !s.is_secondary(0x1000ull));
    assert(s.display_index(0x1000ull) == PrimarySurfaceSet::kUnknownDisp);
    s.mark(0ull, true);
    assert(!s.contains(0ull) && !s.is_secondary(0ull));
    s.mark(0x1000ull, true);
    assert(s.contains(0x1000ull) && !s.is_secondary(0x1000ull) && s.display_index(0x1000ull) == 0u);
    s.mark(0x1000ull, false);
    assert(!s.contains(0x1000ull) && s.is_secondary(0x1000ull) && s.display_index(0x1000ull) == 1u);
    s.mark_display(0x1800ull, 2u);
    assert(!s.contains(0x1800ull) && s.is_secondary(0x1800ull) && s.display_index(0x1800ull) == 2u);
    // Promoting a secondary surface to primary updates role cleanly.
    s.mark_display(0x1800ull, 0u);
    assert(s.contains(0x1800ull) && !s.is_secondary(0x1800ull) && s.display_index(0x1800ull) == 0u);
    // Erasing freed surfaces removes them to kUnknownDisp and never inserts or evicts live entries.
    s.erase(0x1000ull);
    assert(!s.contains(0x1000ull) && !s.is_secondary(0x1000ull) &&
           s.display_index(0x1000ull) == PrimarySurfaceSet::kUnknownDisp);
    for (uint32_t i = 0u; i < PrimarySurfaceSet::kCap * 2u; ++i) {
        const uint64_t unrelated = 0x50000ull + i * 0x100ull;
        s.erase(unrelated);
        assert(!s.contains(unrelated) && !s.is_secondary(unrelated) &&
               s.display_index(unrelated) == PrimarySurfaceSet::kUnknownDisp);
    }
    assert(s.contains(0x1800ull) && s.display_index(0x1800ull) == 0u);
    s.erase(0x1800ull);
    assert(!s.contains(0x1800ull) && s.display_index(0x1800ull) == PrimarySurfaceSet::kUnknownDisp);
    s.clear();

    // Fill capacity and verify LRU eviction preserves hot primary surfaces.
    for (uint32_t i = 1u; i <= PrimarySurfaceSet::kCap; ++i) {
        s.mark(0x2000ull + i * 0x100ull, true);
    }
    // Touch the first entry so the second becomes oldest.
    s.mark(0x2100ull, true);
    s.mark(0x9900ull, true);
    assert(s.contains(0x2100ull) && s.contains(0x9900ull) && !s.contains(0x2200ull));
    s.clear();
    assert(!s.contains(0x2100ull) && !s.contains(0x9900ull) &&
           s.display_index(0x2100ull) == PrimarySurfaceSet::kUnknownDisp);

    // Sync flag derivation distinguishes primary, confirmed secondary, and unknown surfaces.
    assert(display_plane_sync_flags(true, 0u, 8u, 16u) == 8u);
    assert(display_plane_sync_flags(false, 0u, 8u, 16u) == 8u);
    assert(display_plane_sync_flags(false, 1u, 8u, 16u) == 16u);
    assert(display_plane_sync_flags(false, 2u, 8u, 16u) == 16u);
    assert(display_plane_sync_flags(false, PrimarySurfaceSet::kUnknownDisp, 8u, 16u) == 0u);
}

} // namespace

void test_tiled_64k_2d_layout_and_negotiation() {
    using namespace garnet_ioaccel;

    // Boot-arg kill-switch default-ON unless garnet-tiled-scanout=0.
    assert(tiled_scanout_boot_enabled(false, 0u));
    assert(tiled_scanout_boot_enabled(true, 1u));
    assert(!tiled_scanout_boot_enabled(true, 0u));

    // Exact GFX12 SW_64KB_2D alignments per BPE.
    uint32_t wa = 0u, ha = 0u;
    assert(tiled_64k_2d_align(1u, &wa, &ha) && wa == 256u && ha == 256u);
    assert(tiled_64k_2d_align(2u, &wa, &ha) && wa == 256u && ha == 128u);
    assert(tiled_64k_2d_align(4u, &wa, &ha) && wa == 128u && ha == 128u);
    assert(tiled_64k_2d_align(8u, &wa, &ha) && wa == 128u && ha == 64u);
    assert(tiled_64k_2d_align(16u, &wa, &ha) && wa == 64u && ha == 64u);
    assert(!tiled_64k_2d_align(3u, &wa, &ha));

    // Unambiguous BPE inference for >= 64x64 surfaces; tiny or weird strides fall back to 0 (linear).
    assert(infer_tiled_scanout_bpe(1920u, 1080u, 7680u) == 4u);
    assert(infer_tiled_scanout_bpe(1920u, 1080u, 15360u) == 8u);
    assert(infer_tiled_scanout_bpe(2560u, 1600u, 10240u) == 4u);
    assert(infer_tiled_scanout_bpe(2560u, 1600u, 20480u) == 8u);
    assert(infer_tiled_scanout_bpe(3840u, 2160u, 15360u) == 4u);
    assert(infer_tiled_scanout_bpe(64u, 64u, 256u) == 4u);
    assert(infer_tiled_scanout_bpe(64u, 64u, 512u) == 8u);
    assert(infer_tiled_scanout_bpe(32u, 32u, 128u) == 0u);     // < 64x64 stays linear
    assert(infer_tiled_scanout_bpe(1920u, 1080u, 7682u) == 0u); // non-4B multiple stays linear

    // 1920x1080 4-BPP: pitch=1920 (128-aligned) * 4 = 7680, alignedH=1152 (128-aligned), size=8,847,360
    const Tiled64k2dLayout l1080 = compute_tiled_64k_2d_layout(1920u, 1080u, 7680u, 4u);
    assert(l1080.ok && l1080.pitchPx == 1920u && l1080.vramPitch == 7680u &&
           l1080.alignedHeight == 1152u && l1080.baseAlign == 65536ull &&
           l1080.allocSize == 7680ull * 1152ull && (l1080.allocSize % 65536ull) == 0ull);

    // 2560x1600 8-BPP FP16: pitch=2560 * 8 = 20480, alignedH=1600 (64-aligned)
    const Tiled64k2dLayout l2560 = compute_tiled_64k_2d_layout(2560u, 1600u, 20480u, 8u);
    assert(l2560.ok && l2560.pitchPx == 2560u && l2560.vramPitch == 20480u &&
           l2560.alignedHeight == 1600u && l2560.allocSize == 20480ull * 1600ull);

    // Non-128-aligned width (3008x1692 4-BPP): pitchPx=3072, alignedH=1792
    const Tiled64k2dLayout l3008 = compute_tiled_64k_2d_layout(3008u, 1692u, 12032u, 4u);
    assert(l3008.ok && l3008.pitchPx == 3072u && l3008.vramPitch == 12288u &&
           l3008.alignedHeight == 1792u && l3008.allocSize == 12288ull * 1792ull);

    // Status encoding preserves linear=0 and packs SW_64KB_2D in bits [18:16].
    assert(encode_import_status(0u, kSwizzleLinear) == 0u);
    assert(encode_import_status(0u, kSwizzle64k2d) == (3u << 16));
    assert((encode_import_status(0u, kSwizzle64k2d) & 0xFFFFu) == 0u);
    assert(((encode_import_status(0u, kSwizzle64k2d) >> 16) & 0x7u) == 3u);

    // Cross-process swizzle negotiation rules.
    uint32_t bpe = 0u;
    uint8_t sw = 0u;
    // New BO: kernel ON + client allows -> SW_64KB_2D
    assert(resolve_import_swizzle(true, true, false, 0u, 1920u, 1080u, 7680u, &bpe, &sw) &&
           sw == kSwizzle64k2d && bpe == 4u);
    // New BO: kernel OFF (garnet-tiled-scanout=0) -> linear
    assert(resolve_import_swizzle(false, true, false, 0u, 1920u, 1080u, 7680u, &bpe, &sw) &&
           sw == kSwizzleLinear);
    // Existing tiled BO + linear-only importer -> MUST REJECT (cross-process safety!)
    assert(!resolve_import_swizzle(true, false, true, kSwizzle64k2d, 1920u, 1080u, 7680u, &bpe, &sw));
    // Existing tiled BO + tiled-aware importer -> succeeds with SW_64KB_2D
    assert(resolve_import_swizzle(true, true, true, kSwizzle64k2d, 1920u, 1080u, 7680u, &bpe, &sw) &&
           sw == kSwizzle64k2d && bpe == 4u);
    // Existing linear BO + tiled-aware importer -> stays linear (never reinterprets!)
    assert(resolve_import_swizzle(true, true, true, kSwizzleLinear, 1920u, 1080u, 7680u, &bpe, &sw) &&
           sw == kSwizzleLinear);

    // GFX12 Inline DCC boot-arg default-ON + kill-switch, status encoding, and cross-process safety.
    assert(dcc_scanout_boot_enabled(false, 0u));
    assert(dcc_scanout_boot_enabled(true, 1u));
    assert(!dcc_scanout_boot_enabled(true, 0u));

    const uint32_t stDcc256 = encode_import_status(0u, kSwizzle64k2d, true, kDccMaxBlock256B);
    assert((stDcc256 & 0xFFFFu) == 0u);
    assert(((stDcc256 >> 16) & 0x7u) == kSwizzle64k2d);
    assert((stDcc256 & (1u << 19)) != 0u);
    assert(((stDcc256 >> 20) & 0x3u) == kDccMaxBlock256B);
    const uint32_t stDcc128 = encode_import_status(0u, kSwizzle64k2d, true, kDccMaxBlock128B);
    assert(((stDcc128 >> 20) & 0x3u) == kDccMaxBlock128B);
    // Linear status never sets DCC bit even if caller passes dcc=true.
    assert((encode_import_status(0u, kSwizzleLinear, true, kDccMaxBlock256B) & (1u << 19)) == 0u);

    bool dcc = false;
    uint8_t blk = 0u;
    // New BO: kernel tiled+DCC ON + client allows both -> SW_64KB_2D + DCC 256B (or 128B if requested)
    assert(resolve_import_swizzle_dcc(true, true, true, true, false, false, 0u, false, 2u,
                                      2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk) &&
           sw == kSwizzle64k2d && dcc && blk == kDccMaxBlock256B && bpe == 4u);
    assert(resolve_import_swizzle_dcc(true, true, true, true, true, false, 0u, false, 2u,
                                      2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk) &&
           sw == kSwizzle64k2d && dcc && blk == kDccMaxBlock128B);
    // New BO: kernel DCC OFF (garnet-dcc-scanout=0) -> SW_64KB_2D non-DCC
    assert(resolve_import_swizzle_dcc(true, false, true, true, false, false, 0u, false, 2u,
                                      2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk) &&
           sw == kSwizzle64k2d && !dcc);
    // Existing DCC BO + non-DCC tiled importer -> MUST REJECT with kClientNoDcc (UNSUPPORTED telemetry)
    ImportSwizzleReject rej = ImportSwizzleReject::kNone;
    assert(!resolve_import_swizzle_dcc(true, true, true, false, false, true, kSwizzle64k2d, true,
                                       kDccMaxBlock256B, 2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk,
                                       &rej));
    assert(rej == ImportSwizzleReject::kClientNoDcc);
    assert(import_swizzle_reject_is_unsupported(rej));
    // Existing tiled BO + linear-only importer -> MUST REJECT with kClientNoTiled (UNSUPPORTED telemetry)
    rej = ImportSwizzleReject::kNone;
    assert(!resolve_import_swizzle_dcc(true, true, false, false, false, true, kSwizzle64k2d, false,
                                       kDccMaxBlock256B, 2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk,
                                       &rej));
    assert(rej == ImportSwizzleReject::kClientNoTiled);
    assert(import_swizzle_reject_is_unsupported(rej));
    // Invalid existing BO geometry -> kBadGeom (BAD_ARG, not UNSUPPORTED)
    rej = ImportSwizzleReject::kNone;
    assert(!resolve_import_swizzle_dcc(true, true, true, true, false, true, kSwizzleLinear, true,
                                       kDccMaxBlock256B, 2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk,
                                       &rej));
    assert(rej == ImportSwizzleReject::kBadGeom);
    assert(!import_swizzle_reject_is_unsupported(rej));
    // ShaderWrite creator (clientAllowsDcc=false) creates non-DCC tiled BO; WindowServer (clientAllowsDcc=true)
    // subsequently imports that BO cleanly without DCC!
    rej = ImportSwizzleReject::kNone;
    assert(resolve_import_swizzle_dcc(true, true, true, false, false, false, 0u, false, 2u,
                                      2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk, &rej) &&
           sw == kSwizzle64k2d && !dcc && rej == ImportSwizzleReject::kNone);
    assert(resolve_import_swizzle_dcc(true, true, true, true, true, true, sw, dcc, blk,
                                      2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk, &rej) &&
           sw == kSwizzle64k2d && !dcc && rej == ImportSwizzleReject::kNone);
    // Existing DCC BO + DCC-aware importer -> succeeds preserving existing block size (128B)
    assert(resolve_import_swizzle_dcc(true, true, true, true, false, true, kSwizzle64k2d, true,
                                      kDccMaxBlock128B, 2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk) &&
           sw == kSwizzle64k2d && dcc && blk == kDccMaxBlock128B);
    // Existing non-DCC tiled BO + DCC-aware importer -> stays non-DCC (never reinterprets!)
    assert(resolve_import_swizzle_dcc(true, true, true, true, false, true, kSwizzle64k2d, false,
                                      kDccMaxBlock256B, 2560u, 1440u, 10240u, &bpe, &sw, &dcc, &blk) &&
           sw == kSwizzle64k2d && !dcc);
}

static void test_dcc_zero_path_seed_publish_and_pageon_status() {
    using namespace garnet_ioaccel;

    // 1. Coherent VRAM zeroing path selection: DCC BOs MUST use SDMA7 COPY_TILED_SUB_WINDOW
    //    WRITE_CM=2 over the PTE.DCC=1 VMID 0 GART window (never CP_DMA, which ignores PTE.D).
    assert(choose_ioaccel_bo_zero_path(false, false) == IoAccelBoZeroPath::kSkip);
    assert(choose_ioaccel_bo_zero_path(false, true) == IoAccelBoZeroPath::kSkip);
    assert(choose_ioaccel_bo_zero_path(true, false) == IoAccelBoZeroPath::kSdma);
    assert(choose_ioaccel_bo_zero_path(true, true) == IoAccelBoZeroPath::kSdmaDcc);

    // 1b. 256 KiB alignment + 128 MiB cap for GFX12 Inline DCC scanout BOs (matches VMID 15 FRAG=6).
    assert(align_up_256k(0ull) == 0ull);
    assert(align_up_256k(1ull) == kDcc256kAlign);
    assert(align_up_256k(kTiled64kAlign) == kDcc256kAlign);
    assert(align_up_256k(kDcc256kAlign) == kDcc256kAlign);
    assert(align_up_256k(kDcc256kAlign + 1ull) == 2ull * kDcc256kAlign);
    assert(align_up_256k(0xFFFFFFFFFFFFFFFFull) == 0ull);
    {
        uint64_t outBytes = 0ull;
        uint64_t outAlign = 0ull;
        // Non-DCC keeps caller bytes and alignment unchanged.
        assert(compute_dcc_alloc_geometry(65536ull, kTiled64kAlign, false, &outBytes, &outAlign));
        assert(outBytes == 65536ull && outAlign == kTiled64kAlign);
        // DCC bumps 64 KiB -> 256 KiB size & alignment.
        assert(compute_dcc_alloc_geometry(65536ull, kTiled64kAlign, true, &outBytes, &outAlign));
        assert(outBytes == kDcc256kAlign && outAlign == kDcc256kAlign);
        // DCC preserves larger caller alignment while rounding size up to 256 KiB.
        assert(compute_dcc_alloc_geometry((17ull << 20) + 65536ull, 1ull << 20, true, &outBytes, &outAlign));
        assert(outBytes == (17ull << 20) + kDcc256kAlign && outAlign == (1ull << 20));
        // Exact 128 MiB succeeds; >128 MiB fails closed so caller drops DCC.
        assert(compute_dcc_alloc_geometry(kDccGartWindowBytes, kTiled64kAlign, true, &outBytes, &outAlign));
        assert(outBytes == kDccGartWindowBytes && outAlign == kDcc256kAlign);
        assert(!compute_dcc_alloc_geometry(kDccGartWindowBytes + kTiled64kAlign, kTiled64kAlign, true,
                                           &outBytes, &outAlign));
        assert(!compute_dcc_alloc_geometry(0ull, kTiled64kAlign, true, &outBytes, &outAlign));
        assert(!compute_dcc_alloc_geometry(0xFFFFFFFFFFFFFFFFull, kTiled64kAlign, true, &outBytes, &outAlign));
    }

    // 1c. SDMA7 DCC zero tile-strip planner covers any 64 KiB-aligned size <= 128 MiB exactly.
    {
        DccZeroPlan p{};
        // Reject invalid inputs: 0, non-64K, > window, zero window.
        assert(!plan_sdma7_dcc_zero(0ull, kDccGartWindowBytes, &p));
        assert(!plan_sdma7_dcc_zero(4096ull, kDccGartWindowBytes, &p));
        assert(!plan_sdma7_dcc_zero(kDccGartWindowBytes + kTiled64kAlign, kDccGartWindowBytes, &p));
        assert(!plan_sdma7_dcc_zero(kDcc256kAlign, 0ull, &p));
        assert(!plan_sdma7_dcc_zero(2ull << 20, 1ull << 20, &p));

        // 64 KiB: tail-only (128 x 128 x 4B = 64 KiB).
        assert(plan_sdma7_dcc_zero(65536ull, kDccGartWindowBytes, &p));
        assert(p.valid && p.bulkHeightPx == 0u && p.tailByteOffset == 0ull &&
               p.tailWidthPx == 128u && p.tailHeightPx == 128u);

        // 256 KiB: tail-only (128 x 512 x 4B = 256 KiB).
        assert(plan_sdma7_dcc_zero(kDcc256kAlign, kDccGartWindowBytes, &p));
        assert(p.valid && p.bulkHeightPx == 0u && p.tailByteOffset == 0ull &&
               p.tailWidthPx == 128u && p.tailHeightPx == 512u);

        // 1 MiB exact: bulk-only (2048 x 128 x 4B = 1 MiB).
        assert(plan_sdma7_dcc_zero(1ull << 20, kDccGartWindowBytes, &p));
        assert(p.valid && p.bulkWidthPx == 2048u && p.bulkHeightPx == 128u &&
               p.bulkStripHeightPx == 128u && p.tailHeightPx == 0u);

        // 17.25 MiB (17 MiB + 256 KiB): bulk + tail with exact byte coverage.
        const uint64_t sz17 = (17ull << 20) + kDcc256kAlign;
        assert(plan_sdma7_dcc_zero(sz17, kDccGartWindowBytes, &p));
        assert(p.valid && p.bulkWidthPx == 2048u && p.bulkHeightPx == 17u * 128u &&
               p.bulkStripHeightPx == 128u && p.tailByteOffset == (17ull << 20) &&
               p.tailWidthPx == 128u && p.tailHeightPx == 512u);
        const uint64_t covered =
            static_cast<uint64_t>(p.bulkWidthPx) * p.bulkHeightPx * 4ull +
            static_cast<uint64_t>(p.tailWidthPx) * p.tailHeightPx * 4ull;
        assert(covered == sz17);

        // 128 MiB max: bulk-only (2048 x 16384 x 4B = 128 MiB, within kMaxSurfaceDim).
        assert(plan_sdma7_dcc_zero(kDccGartWindowBytes, kDccGartWindowBytes, &p));
        assert(p.valid && p.bulkWidthPx == 2048u && p.bulkHeightPx == 16384u &&
               p.bulkStripHeightPx == 128u && p.tailHeightPx == 0u);
    }

    // 2. Monotonic synced-seed advancement across overlapping PUBLISH_WRITE calls.
    assert(advance_synced_seed(0u, 0u) == 0u);
    assert(advance_synced_seed(0u, 7u) == 7u);
    assert(advance_synced_seed(7u, 0u) == 7u);
    assert(advance_synced_seed(7u, 7u) == 7u);
    assert(advance_synced_seed(7u, 8u) == 8u);
    assert(advance_synced_seed(8u, 7u) == 8u);
    assert(advance_synced_seed(0xFFFFFFFFu, 1u) == 1u);
    assert(advance_synced_seed(1u, 0xFFFFFFFFu) == 1u);

    // 3. Pageon decision: suppresses spurious pageon during PUBLISH_WRITE dirtyLevel() or stale seed.
    assert(!should_pageon_for_seed(false, false, false, 0u, 1u, 0u));
    assert(should_pageon_for_seed(true, false, false, 0u, 0u, 0u));
    assert(should_pageon_for_seed(true, false, true, 1u, 5u, 5u));
    // Active PUBLISH_WRITE dirtyLevel() suppresses spurious pageon on already-valid VRAM.
    assert(!should_pageon_for_seed(true, true, true, 1u, 9u, 8u));
    // Matching or lagging seeds never trigger SDMA pageon.
    assert(!should_pageon_for_seed(true, true, true, 0u, 8u, 8u));
    assert(!should_pageon_for_seed(true, true, true, 0u, 7u, 8u));
    assert(!should_pageon_for_seed(true, true, false, 0u, 7u, 8u));
    // Strictly newer CPU seed triggers pageon (including 32-bit wraparound).
    assert(should_pageon_for_seed(true, true, true, 0u, 9u, 8u));
    assert(should_pageon_for_seed(true, true, false, 0u, 9u, 8u));
    assert(should_pageon_for_seed(true, true, true, 0u, 1u, 0xFFFFFFFFu));
    // Seed 0 on valid VRAM only pages on when GPU is not dirty; non-zero curSeed with 0 lastSeed pages on.
    assert(!should_pageon_for_seed(true, true, true, 0u, 0u, 5u));
    assert(should_pageon_for_seed(true, true, false, 0u, 0u, 5u));
    assert(should_pageon_for_seed(true, true, true, 0u, 1u, 0u));

    // 4. Import status bit 22 (PAGEON_DONE) encoding across linear, tiled, DCC, and error codes.
    const uint32_t stLinNo = encode_import_status(0u, kSwizzleLinear, false, kDccMaxBlock256B, false);
    const uint32_t stLinPg = encode_import_status(0u, kSwizzleLinear, false, kDccMaxBlock256B, true);
    assert(stLinNo == 0u);
    assert((stLinPg & 0xFFFFu) == 0u && (stLinPg & kImportStatusPageonDoneBit) != 0u);

    const uint32_t stDccPg = encode_import_status(0u, kSwizzle64k2d, true, kDccMaxBlock128B, true);
    assert((stDccPg & 0xFFFFu) == 0u);
    assert(((stDccPg >> 16) & 0x7u) == kSwizzle64k2d);
    assert((stDccPg & (1u << 19)) != 0u);
    assert(((stDccPg >> 20) & 0x3u) == kDccMaxBlock128B);
    assert((stDccPg & kImportStatusPageonDoneBit) != 0u);

    // Non-zero error code NEVER sets PAGEON_DONE bit.
    const uint32_t stErr = encode_import_status(5u, kSwizzle64k2d, true, kDccMaxBlock256B, true);
    assert((stErr & 0xFFFFu) == 5u && (stErr & kImportStatusPageonDoneBit) == 0u);

    // 5. Scanout prepare/lookup pageon decision (publish_dirty_inflight + live_seed).
    assert(should_scanout_prepare_pageon(false, false, 0u, false, 0u, 0u));
    assert(should_scanout_prepare_pageon(false, true, 1u, true, 5u, 5u));
    // Never clobber an in-flight GPU publish when VRAM is already valid.
    assert(!should_scanout_prepare_pageon(true, true, 1u, true, 9u, 8u));
    assert(!should_scanout_prepare_pageon(true, false, 2u, true, 9u, 8u));
    // Valid VRAM with GPU dirty only pages on when liveSeed is strictly newer.
    assert(!should_scanout_prepare_pageon(true, true, 0u, false, 0u, 8u));
    assert(!should_scanout_prepare_pageon(true, true, 0u, true, 8u, 8u));
    assert(!should_scanout_prepare_pageon(true, true, 0u, true, 7u, 8u));
    assert(should_scanout_prepare_pageon(true, true, 0u, true, 9u, 8u));
    assert(should_scanout_prepare_pageon(true, true, 0u, true, 1u, 0xFFFFFFFFu));
    // Valid VRAM without GPU dirty skips pageon when liveSeed matches, lags, or is unavailable.
    assert(!should_scanout_prepare_pageon(true, false, 0u, true, 8u, 8u));
    assert(!should_scanout_prepare_pageon(true, false, 0u, true, 7u, 8u));
    assert(should_scanout_prepare_pageon(true, false, 0u, true, 9u, 8u));
    assert(!should_scanout_prepare_pageon(true, false, 0u, false, 0u, 0u));
}

static void test_accel_lock_pair_verifier_and_token_match() {
    // Real x86-64 IOAcceleratorFamily2::acceleratorLock / acceleratorUnlock machine bytes
    // (lock_busy at 0x14ba6da2, unlock_busy at 0x14ba6db4, IOLock* at +0x88).
    static const uint8_t kLockCode[] = {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x89, 0xfb, 0x4c, 0x8d, 0xb7, 0x90, 0x00, 0x00,
        0x00, 0x4c, 0x89, 0xf7, 0xe8, 0x73, 0x39, 0x4a, 0xeb, 0x48, 0x8b, 0xbb, 0x88, 0x00, 0x00, 0x00,
        0xe8, 0x47, 0x38, 0x4a, 0xeb, 0x4c, 0x89, 0xf7, 0xe8, 0x59, 0x39, 0x4a, 0xeb, 0x48, 0x89, 0xdf,
        0xe8, 0xc7, 0xa5, 0x03, 0x00, 0x48, 0x8b, 0x03, 0x48, 0x8b, 0x80, 0x50, 0x08, 0x00, 0x00, 0x48,
        0x8d, 0x35, 0xfc, 0x09, 0x05, 0x00, 0x48, 0x89, 0xdf, 0x31, 0xd2, 0x5b, 0x41, 0x5e, 0x5d, 0xff,
        0xe0, 0x90,
    };
    static const uint8_t kUnlockCode[] = {
        0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x07, 0x48, 0x8d, 0x35, 0xdd,
        0x09, 0x05, 0x00, 0x31, 0xd2, 0xff, 0x90, 0x58, 0x08, 0x00, 0x00, 0x48, 0x89, 0xdf, 0xe8, 0x99,
        0xa5, 0x03, 0x00, 0x48, 0x8b, 0xbb, 0x88, 0x00, 0x00, 0x00, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d,
        0xe9, 0xeb, 0x37, 0x4a, 0xeb, 0x90,
    };
    static const uint8_t kBareLockBusy[] = {
        0x55, 0x48, 0x89, 0xe5, 0x48, 0x81, 0xc7, 0x58, 0x01, 0x00, 0x00, 0x5d, 0xe9, 0x7f, 0x93, 0x46,
        0xeb, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    };
    constexpr uint64_t kSlide = 0xffffff7fa0000000ull;
    constexpr uint64_t kLockVm = kSlide + 0x14b6c7a6ull;
    constexpr uint64_t kUnlockVm = kSlide + 0x14b6c7f8ull;
    constexpr uint64_t kLockBusyVm = kSlide + 0x14ba6da2ull;
    constexpr uint64_t kUnlockBusyVm = kSlide + 0x14ba6db4ull;

    uint32_t off = 0u;
    assert(garnet_ioaccel::validate_accel_lock_pair(
        kLockCode, sizeof(kLockCode), kLockVm,
        kUnlockCode, sizeof(kUnlockCode), kUnlockVm,
        kLockBusyVm, kUnlockBusyVm, &off));
    assert(off == 0x88u);

    // Must fail closed on bare lock_busy/unlock_busy stubs.
    off = 0xdeadbeefu;
    assert(!garnet_ioaccel::validate_accel_lock_pair(
        kBareLockBusy, sizeof(kBareLockBusy), kLockBusyVm,
        kUnlockCode, sizeof(kUnlockCode), kUnlockVm,
        kLockBusyVm, kUnlockBusyVm, &off));
    assert(off == 0u);

    // Must fail closed on mismatched IOLock* offset between lock and unlock.
    uint8_t badUnlock[sizeof(kUnlockCode)];
    std::memcpy(badUnlock, kUnlockCode, sizeof(badUnlock));
    badUnlock[0x26] = 0x90u; // 0x88 -> 0x90
    assert(!garnet_ioaccel::validate_accel_lock_pair(
        kLockCode, sizeof(kLockCode), kLockVm,
        badUnlock, sizeof(badUnlock), kUnlockVm,
        kLockBusyVm, kUnlockBusyVm, &off));

    // Must fail closed on wrong lock_busy target address.
    assert(!garnet_ioaccel::validate_accel_lock_pair(
        kLockCode, sizeof(kLockCode), kLockVm,
        kUnlockCode, sizeof(kUnlockCode), kUnlockVm,
        kLockBusyVm + 0x10ull, kUnlockBusyVm, &off));

    // Must fail closed if mov rdi,[base+off] is missing before call lock_busy.
    uint8_t noMutexLock[sizeof(kLockCode)];
    std::memcpy(noMutexLock, kLockCode, sizeof(noMutexLock));
    noMutexLock[0x19] = 0x90u;
    assert(!garnet_ioaccel::validate_accel_lock_pair(
        noMutexLock, sizeof(noMutexLock), kLockVm,
        kUnlockCode, sizeof(kUnlockCode), kUnlockVm,
        kLockBusyVm, kUnlockBusyVm, &off));

    // ABA-safe (res_self, seq, accel_ptr) re-validation under acceleratorLock -> gResRegLock.
    int resA = 1, resB = 2, accelA = 3, accelB = 4;
    assert(garnet_ioaccel::res_entry_matches_token(true, &resA, 42ull, &accelA, &resA, 42ull, &accelA));
    assert(!garnet_ioaccel::res_entry_matches_token(false, &resA, 42ull, &accelA, &resA, 42ull, &accelA));
    assert(!garnet_ioaccel::res_entry_matches_token(true, &resA, 43ull, &accelA, &resA, 42ull, &accelA));
    assert(!garnet_ioaccel::res_entry_matches_token(true, &resB, 42ull, &accelA, &resA, 42ull, &accelA));
    assert(!garnet_ioaccel::res_entry_matches_token(true, &resA, 42ull, &accelB, &resA, 42ull, &accelA));
    assert(!garnet_ioaccel::res_entry_matches_token(true, &resA, 0ull, &accelA, &resA, 0ull, &accelA));

    // An import that allocated without the lock binds its BO only to the same live resource.
    int vmA = 5, vmB = 6;
    const garnet_ioaccel::ResIdentity want { &resA, 42ull, &vmA };
    assert(garnet_ioaccel::res_identity_matches(want, true, 42ull, &vmA));
    assert(!garnet_ioaccel::res_identity_matches(want, false, 0ull, nullptr));   // freed
    assert(!garnet_ioaccel::res_identity_matches(want, true, 43ull, &vmA));      // address reused
    assert(!garnet_ioaccel::res_identity_matches(want, true, 42ull, &vmB));      // new backing
    assert(!garnet_ioaccel::res_identity_matches({ &resA, 0ull, &vmA }, true, 0ull, &vmA));
}

void test_live_shared_bo_list_and_s3_range_dedup() {
    struct MockBo {
        uint32_t refcnt { 1u };
        uint64_t gpu_mc { 0ull };
        uint64_t size { 0ull };
        bool     vis { true };
        bool     dcc { false };
        uint8_t  dcc_max_block { kDccMaxBlock256B };
        MockBo  *live_prev { nullptr };
        MockBo  *live_next { nullptr };
        bool     live_linked { false };
    };

    LiveSharedBoList<MockBo> list {};
    assert(list.head == nullptr && list.count == 0u);

    // Simulate producer allocating 3 shared BOs, then releasing its VidMemory (gVmTable)
    // ref on boOrphan while a consumer session (e.g. WindowServer) still holds a ref.
    MockBo bo1 {};
    bo1.gpu_mc = 0x10000000ull; bo1.size = 0x40000ull; bo1.vis = true; bo1.dcc = true; bo1.dcc_max_block = kDccMaxBlock128B;
    MockBo boOrphan {};
    boOrphan.refcnt = 2u; // 1 producer gVmTable + 1 consumer Session::bo[].sharedVramBo
    boOrphan.gpu_mc = 0x20000000ull; boOrphan.size = 0x80000ull; boOrphan.vis = false; boOrphan.dcc = true; boOrphan.dcc_max_block = kDccMaxBlock64B;
    MockBo boAlias {};
    boAlias.gpu_mc = 0x20000000ull; boAlias.size = 0x40000ull; boAlias.vis = false; boAlias.dcc = false;

    list.link(&bo1);
    list.link(&boOrphan);
    list.link(&boAlias);
    list.link(&boOrphan); // Duplicate link is a no-op.
    assert(list.count == 3u);

    // Producer frees its VidMemory -> refcnt drops 2 -> 1; BO remains linked until refcnt == 0.
    --boOrphan.refcnt;
    assert(boOrphan.refcnt == 1u && boOrphan.live_linked);

    // S3 collection must still snapshot boOrphan AND deduplicate boAlias while preserving DCC & max size.
    S3VramRangeSnap snaps[2] {};
    uint32_t count = 0u;
    for (const MockBo *b = list.head; b; b = b->live_next) {
        assert(s3_vram_range_merge_or_append(snaps, 2u, &count, b->gpu_mc, b->size, !b->vis,
                                             b->dcc, b->dcc_max_block));
    }
    assert(count == 2u);
    bool saw1 = false, sawOrphan = false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (snaps[i].mc == 0x10000000ull) {
            saw1 = true;
            assert(snaps[i].size == 0x40000ull && !snaps[i].hi && snaps[i].dcc &&
                   snaps[i].dccMaxBlock == kDccMaxBlock128B);
        } else if (snaps[i].mc == 0x20000000ull) {
            sawOrphan = true;
            assert(snaps[i].size == 0x80000ull && snaps[i].hi && snaps[i].dcc &&
                   snaps[i].dccMaxBlock == kDccMaxBlock64B);
        }
    }
    assert(saw1 && sawOrphan);

    // Overflow returns false cleanly so s3_collect_vram_ranges grows its snapshot buffer.
    assert(!s3_vram_range_merge_or_append(snaps, 2u, &count, 0x30000000ull, 0x10000ull, false, false, kDccMaxBlock256B));

    // Unlink middle, head, tail, and double-unlink safety.
    list.unlink(&boOrphan);
    assert(!boOrphan.live_linked && list.count == 2u);
    list.unlink(&boOrphan);
    assert(list.count == 2u);
    list.unlink(&boAlias);
    assert(list.count == 1u && list.head == &bo1 && bo1.live_prev == nullptr && bo1.live_next == nullptr);
    list.unlink(&bo1);
    assert(list.count == 0u && list.head == nullptr);
}

static void test_slot_end() {
    struct Entry { bool inUse; } table[8] {};
    garnet_ioaccel::SlotEnd end;
    end.trim(table);
    assert(end.value == 0u);
    for (uint32_t slot : { 0u, 5u, 2u }) {
        table[slot].inUse = true;
        end.used(slot);
    }
    assert(end.value == 6u);
    table[2].inUse = false;
    end.trim(table);
    assert(end.value == 6u);
    table[5].inUse = false;
    end.trim(table);
    assert(end.value == 1u);
}

// setPurgeable(Empty) strips the BO of its VRAM but leaves it in the tables. Backing the resource
// again must replace it everywhere, with the prepare counts, or every later import fails.
void test_purged_bo_is_replaced_when_backed_again() {
    struct Vram { uint64_t size { 0ull }; };
    struct Bo { Vram vram {}; uint32_t refcnt { 1u }; uint32_t prepare_depth { 0u }; };
    struct Entry { bool inUse { false }; uint32_t prepare_depth { 0u }; Bo *bo { nullptr }; };
    const auto retain = [](Bo *b) { ++b->refcnt; };

    Bo dead {}, next {}, other {};
    next.vram.size = 4096ull;
    other.vram.size = 4096ull;
    dead.refcnt = 3u;
    dead.prepare_depth = 3u;
    assert(!shared_bo_backed<Bo>(nullptr) && !shared_bo_backed(&dead) && shared_bo_backed(&next));

    // Storage, its client wrapper and an unrelated live entry; the last slot is stale.
    Entry t[4] = { { true, 1u, &dead }, { true, 2u, &dead }, { true, 1u, &other }, { false, 5u, &dead } };
    ReplacedBoRefs<Bo> replaced {};
    bind_backing_bo(t, 4u, t[0], &next, replaced, retain);
    assert(t[0].bo == &next && t[1].bo == &next);
    assert(t[2].bo == &other && t[3].bo == &dead);
    assert(next.refcnt == 3u && next.prepare_depth == 3u && dead.prepare_depth == 0u);
    assert(replaced.bo[0] == &dead && replaced.refs[0] == 2u && replaced.bo[1] == nullptr);

    // Entries with live backing keep it; an entry without a BO just takes the new one.
    bind_backing_bo(t, 4u, t[2], &next, replaced, retain);
    assert(t[2].bo == &other && next.refcnt == 3u);
    Entry fresh { true, 4u, nullptr };
    bind_backing_bo(&fresh, 1u, fresh, &next, replaced, retain);
    assert(fresh.bo == &next && next.refcnt == 4u && next.prepare_depth == 7u);
    assert(replaced.refs[0] == 2u);

    // One allocation can meet four different purged BOs: the slot can hold a new one after the unlock.
    Bo gone[4] {};
    ReplacedBoRefs<Bo> four {};
    for (Bo &b : gone) four.add(&b);
    for (uint32_t i = 0u; i < 4u; ++i) assert(four.bo[i] == &gone[i] && four.refs[i] == 1u);
}

void test_umq_safe_purgeable_and_selective_s3() {
    // 1. State validation & KeepCurrent query behavior.
    assert(is_valid_purge_state(kPurgeNonVolatile));
    assert(is_valid_purge_state(kPurgeVolatile));
    assert(is_valid_purge_state(kPurgeEmpty));
    assert(is_valid_purge_state(kPurgeKeepCurrent));
    assert(!is_valid_purge_state(4u));
    assert(!is_valid_purge_state(0xFFFFFFFFu));

    PurgeableState st {};
    assert(effective_purgeable_state(st) == kPurgeNonVolatile);
    const PurgeTransitionResult bad = transition_purgeable_state(st, 99u, false, false, true);
    assert(!bad.ok && bad.action == PurgeAction::kInvalidRequest);

    const PurgeTransitionResult q0 = transition_purgeable_state(st, kPurgeKeepCurrent, true, false, true);
    assert(q0.ok && q0.oldState == kPurgeNonVolatile && q0.newState == kPurgeNonVolatile &&
           q0.action == PurgeAction::kNone);

    // 2. Active UMQ-mapped BO refuses live discard for both Volatile and Empty (fail closed!).
    const PurgeTransitionResult rMappedEmpty = transition_purgeable_state(
        st, kPurgeEmpty, /*umqMapped=*/true, /*scanoutPinned=*/false, /*hasBackingVram=*/true);
    assert(!rMappedEmpty.ok && rMappedEmpty.action == PurgeAction::kRefuseMapped &&
           rMappedEmpty.oldState == kPurgeNonVolatile &&
           rMappedEmpty.newState == kPurgeNonVolatile && !rMappedEmpty.newPurged);
    assert(!can_discard_purgeable_live(PurgeableState{ kPurgeEmpty, false }, true, false, true));
    assert(!can_discard_purgeable_live(PurgeableState{ kPurgeVolatile, false }, true, false, true));

    // Marking an active UMQ-mapped BO Volatile records metadata only (no live discard).
    const PurgeTransitionResult rVol = transition_purgeable_state(
        st, kPurgeVolatile, /*umqMapped=*/true, /*scanoutPinned=*/false, /*hasBackingVram=*/true);
    assert(rVol.ok && rVol.action == PurgeAction::kNone &&
           rVol.oldState == kPurgeNonVolatile && rVol.newState == kPurgeVolatile && !rVol.newPurged);
    st.state = static_cast<uint8_t>(rVol.newState);
    st.purged = rVol.newPurged;

    // Requesting Empty on a Volatile UMQ-mapped BO still fails closed without mutating state.
    const PurgeTransitionResult rVolMappedEmpty = transition_purgeable_state(
        st, kPurgeEmpty, /*umqMapped=*/true, /*scanoutPinned=*/false, /*hasBackingVram=*/true);
    assert(!rVolMappedEmpty.ok && rVolMappedEmpty.action == PurgeAction::kRefuseMapped &&
           rVolMappedEmpty.oldState == kPurgeVolatile && rVolMappedEmpty.newState == kPurgeVolatile &&
           !rVolMappedEmpty.newPurged);

    // Scanout-pinned BO also refuses live discard for both Volatile and Empty.
    const PurgeTransitionResult rScanoutEmpty = transition_purgeable_state(
        st, kPurgeEmpty, /*umqMapped=*/false, /*scanoutPinned=*/true, /*hasBackingVram=*/true);
    assert(!rScanoutEmpty.ok && rScanoutEmpty.action == PurgeAction::kRefuseMapped &&
           !rScanoutEmpty.newPurged);
    assert(!can_discard_purgeable_live(st, false, true, true));

    // 3. Unmapped, unpinned Volatile BO becomes eligible for live discard; Empty discards immediately.
    assert(can_discard_purgeable_live(st, /*umqMapped=*/false, /*scanoutPinned=*/false, true));
    const PurgeTransitionResult rDiscard = transition_purgeable_state(
        st, kPurgeEmpty, /*umqMapped=*/false, /*scanoutPinned=*/false, /*hasBackingVram=*/true);
    assert(rDiscard.ok && rDiscard.action == PurgeAction::kDiscardNow &&
           rDiscard.oldState == kPurgeVolatile && rDiscard.newState == kPurgeEmpty &&
           rDiscard.newPurged);
    st.state = static_cast<uint8_t>(rDiscard.newState);
    st.purged = rDiscard.newPurged;

    // Once reclaimed (hasBackingVram=false), KeepCurrent and NonVolatile honestly report kPurgeEmpty.
    const PurgeTransitionResult qReclaimed = transition_purgeable_state(
        st, kPurgeKeepCurrent, false, false, /*hasBackingVram=*/false);
    assert(qReclaimed.ok && qReclaimed.oldState == kPurgeEmpty && qReclaimed.newPurged);
    const PurgeTransitionResult rReclaimedEmpty = transition_purgeable_state(
        st, kPurgeEmpty, false, false, /*hasBackingVram=*/false);
    assert(rReclaimedEmpty.ok && rReclaimedEmpty.action == PurgeAction::kNone &&
           rReclaimedEmpty.oldState == kPurgeEmpty && rReclaimedEmpty.newPurged);
    const PurgeTransitionResult rReclaimedNonVol = transition_purgeable_state(
        st, kPurgeNonVolatile, false, false, /*hasBackingVram=*/false);
    assert(rReclaimedNonVol.ok && rReclaimedNonVol.oldState == kPurgeEmpty &&
           rReclaimedNonVol.newState == kPurgeNonVolatile && rReclaimedNonVol.newPurged);

    // 4. Quiesced S3 selective discard: discards Volatile BOs (even if UMQ-mapped because MES
    //    UMQs are stopped during S3) without queueing SDMA copy ranges, preserves NonVolatile
    //    live & orphaned gLiveSharedBos ranges + DCC dedup, and preserves scanout-pinned BOs.
    struct MockS3Bo {
        uint64_t       gpu_mc        { 0ull };
        uint64_t       size          { 0ull };
        uint64_t       vram_size     { 0ull };
        bool           vis           { true };
        bool           dcc           { false };
        uint8_t        dcc_max_block { kDccMaxBlock256B };
        bool           scanoutPinned { false };
        PurgeableState purge         {};
        MockS3Bo      *live_prev     { nullptr };
        MockS3Bo      *live_next     { nullptr };
        bool           live_linked   { false };
    };

    LiveSharedBoList<MockS3Bo> live {};
    MockS3Bo boNonVol { 0x10000000ull, 0x40000ull, 0x40000ull, true, true, kDccMaxBlock128B, false, { kPurgeNonVolatile, false } };
    MockS3Bo boOrphan { 0x20000000ull, 0x80000ull, 0x80000ull, false, true, kDccMaxBlock64B, false, { kPurgeNonVolatile, false } };
    MockS3Bo boAlias  { 0x20000000ull, 0x40000ull, 0x40000ull, false, false, kDccMaxBlock256B, false, { kPurgeNonVolatile, false } };
    MockS3Bo boVolUmq { 0x30000000ull, 0x100000ull, 0x100000ull, true, true, kDccMaxBlock256B, false, { kPurgeVolatile, false } };
    MockS3Bo boVolPin { 0x40000000ull, 0x20000ull, 0x20000ull, true, false, kDccMaxBlock256B, true, { kPurgeVolatile, false } };
    MockS3Bo boEmpty  { 0ull, 0ull, 0ull, true, false, kDccMaxBlock256B, false, { kPurgeEmpty, true } };
    live.link(&boNonVol);
    live.link(&boOrphan);
    live.link(&boAlias);
    live.link(&boVolUmq);
    live.link(&boVolPin);
    live.link(&boEmpty);

    // Unquiesced S3 refuses to discard Volatile BOs (fail closed).
    assert(!s3_should_discard_purgeable(boVolUmq.purge, false, /*s3Quiesced=*/false));
    const S3SharedBoSelectResult unq = classify_shared_bo_for_s3(
        boVolUmq.purge, false, /*s3Quiesced=*/false, boVolUmq.size, boVolUmq.vram_size);
    assert(unq.pushRange && !unq.markPurged);

    // Quiesced S3 discards boVolUmq and preserves boNonVol, boOrphan(+dedup boAlias), and boVolPin.
    S3VramRangeSnap snaps[8] {};
    uint32_t snapCount = 0u;
    uint32_t discardedCount = 0u;
    uint64_t discardedBytes = 0ull;
    for (MockS3Bo *b = live.head; b; b = b->live_next) {
        const S3SharedBoSelectResult sel = classify_shared_bo_for_s3(
            b->purge, b->scanoutPinned, /*s3Quiesced=*/true, b->size, b->vram_size);
        if (sel.pushRange) {
            assert(s3_vram_range_merge_or_append(
                snaps, 8u, &snapCount, b->gpu_mc, b->size, !b->vis, b->dcc, b->dcc_max_block));
        } else if (sel.markPurged) {
            b->purge.purged = true;
            ++discardedCount;
            discardedBytes += b->size;
        }
    }
    assert(discardedCount == 1u && discardedBytes == 0x100000ull);
    assert(boVolUmq.purge.purged && !boNonVol.purge.purged && !boOrphan.purge.purged && !boVolPin.purge.purged);
    assert(snapCount == 3u);

    bool sawNonVol = false, sawOrphan = false, sawVolPin = false, sawVolUmq = false;
    for (uint32_t i = 0u; i < snapCount; ++i) {
        if (snaps[i].mc == 0x10000000ull) {
            sawNonVol = true;
            assert(snaps[i].size == 0x40000ull && !snaps[i].hi && snaps[i].dcc &&
                   snaps[i].dccMaxBlock == kDccMaxBlock128B);
        } else if (snaps[i].mc == 0x20000000ull) {
            sawOrphan = true;
            assert(snaps[i].size == 0x80000ull && snaps[i].hi && snaps[i].dcc &&
                   snaps[i].dccMaxBlock == kDccMaxBlock64B);
        } else if (snaps[i].mc == 0x40000000ull) {
            sawVolPin = true;
            assert(snaps[i].size == 0x20000ull && !snaps[i].hi && !snaps[i].dcc);
        } else if (snaps[i].mc == 0x30000000ull) {
            sawVolUmq = true;
        }
    }
    assert(sawNonVol && sawOrphan && sawVolPin && !sawVolUmq);

    // 5. Returning NonVolatile after S3 discard honestly reports kPurgeEmpty once, then
    //    restores NonVolatile ownership on the still-allocated VRAM backing.
    const PurgeTransitionResult wakeRestore = transition_purgeable_state(
        boVolUmq.purge, kPurgeNonVolatile, /*umqMapped=*/true, /*scanoutPinned=*/false,
        /*hasBackingVram=*/true);
    assert(wakeRestore.ok && wakeRestore.action == PurgeAction::kNone &&
           wakeRestore.oldState == kPurgeEmpty &&
           wakeRestore.newState == kPurgeNonVolatile && !wakeRestore.newPurged);
    boVolUmq.purge.state = static_cast<uint8_t>(wakeRestore.newState);
    boVolUmq.purge.purged = wakeRestore.newPurged;

    const PurgeTransitionResult postWakeQuery = transition_purgeable_state(
        boVolUmq.purge, kPurgeNonVolatile, true, false, true);
    assert(postWakeQuery.ok && postWakeQuery.oldState == kPurgeNonVolatile && !postWakeQuery.newPurged);
}

void test_driver_allocation_accounting() {
    GarnetPidAllocEntry buf[4] {};
    DriverAllocAccumulator acc {};
    acc.init(buf, 4u);

    // Session BOs for PID 100: 1 private VRAM (4 MiB), 1 GTT (2 MiB), and 1 sharedVramBo alias (8 MiB).
    // The sharedVramBo alias MUST be skipped here so gLiveSharedBos counts it exactly once.
    acc.add_session_bo(100, 4ull << 20, /*isVram=*/true, /*isGtt=*/false, /*hasSharedAlias=*/false);
    acc.add_session_bo(100, 2ull << 20, /*isVram=*/false, /*isGtt=*/true, /*hasSharedAlias=*/false);
    acc.add_session_bo(100, 8ull << 20, /*isVram=*/true, /*isGtt=*/false, /*hasSharedAlias=*/true);

    // Second process (PID 200) also imports the same 8 MiB sharedVramBo -> also skipped in session pass.
    acc.add_session_bo(200, 8ull << 20, /*isVram=*/true, /*isGtt=*/false, /*hasSharedAlias=*/true);
    acc.add_session_bo(200, 1ull << 20, /*isVram=*/false, /*isGtt=*/true, /*hasSharedAlias=*/false);

    // gLiveSharedBos pass:
    // - 8 MiB live shared BO owned by PID 100 (counted ONCE, zero double-counting)
    // - 16 MiB purged shared BO owned by PID 100 (MUST be excluded)
    // - 3 MiB unattributed/kernel shared BO (pid 0 -> driverVramBytes)
    acc.add_shared_bo(100, 8ull << 20, /*purged=*/false);
    acc.add_shared_bo(100, 16ull << 20, /*purged=*/true);
    acc.add_shared_bo(0, 3ull << 20, /*purged=*/false);

    // Driver-private PT arena VRAM + driver GTT zero page.
    acc.add_driver_vram(512ull << 10);
    acc.add_driver_gtt(4096ull);
    // Kernel session BO (pid <= 0) also routes into driver-private totals.
    acc.add_session_bo(0, 64ull << 10, /*isVram=*/true, /*isGtt=*/false, /*hasSharedAlias=*/false);
    acc.add_session_bo(-1, 8192ull, /*isVram=*/false, /*isGtt=*/true, /*hasSharedAlias=*/false);

    assert(acc.summary.pidCount == 2u);
    assert(acc.summary.overflowCount == 0u);
    assert(buf[0].pid == 100 && buf[0].boCount == 3u &&
           buf[0].vramBytes == (12ull << 20) && buf[0].gttBytes == (2ull << 20) &&
           buf[0].sharedBytes == (8ull << 20));
    assert(buf[1].pid == 200 && buf[1].boCount == 1u &&
           buf[1].vramBytes == 0ull && buf[1].gttBytes == (1ull << 20) &&
           buf[1].sharedBytes == 0ull);
    assert(acc.summary.driverVramBytes == ((3ull << 20) + (512ull << 10) + (64ull << 10)));
    assert(acc.summary.driverGttBytes == (4096ull + 8192ull));
    assert(acc.summary.totalVramBytes == ((12ull << 20) + acc.summary.driverVramBytes));
    assert(acc.summary.totalGttBytes == ((3ull << 20) + acc.summary.driverGttBytes));

    // Bounded buffer overflow safety: canary slot past maxEntries must never be overwritten.
    GarnetPidAllocEntry bounded[3] {};
    bounded[2].pid = 0x7777;
    bounded[2].vramBytes = 0xDEADBEEFull;
    DriverAllocAccumulator bAcc {};
    bAcc.init(bounded, 2u);
    bAcc.add_session_bo(10, 1ull << 20, true, false, false);
    bAcc.add_session_bo(20, 2ull << 20, true, false, false);
    bAcc.add_session_bo(30, 3ull << 20, true, false, false); // overflows cap=2
    bAcc.add_shared_bo(40, 4ull << 20, false);              // overflows cap=2
    bAcc.add_session_bo(10, 1ull << 20, false, true, false); // existing PID still updates cleanly
    assert(bAcc.summary.pidCount == 2u);
    assert(bAcc.summary.overflowCount == 2u);
    assert(bounded[0].pid == 10 && bounded[0].vramBytes == (1ull << 20) &&
           bounded[0].gttBytes == (1ull << 20) && bounded[0].boCount == 2u);
    assert(bounded[1].pid == 20 && bounded[1].vramBytes == (2ull << 20) && bounded[1].boCount == 1u);
    assert(bAcc.summary.totalVramBytes == (10ull << 20));
    assert(bAcc.summary.totalGttBytes == (1ull << 20));
    assert(bounded[2].pid == 0x7777 && bounded[2].vramBytes == 0xDEADBEEFull);

    // Null output buffer / zero cap safely counts totals and overflows with zero writes.
    DriverAllocAccumulator nullAcc {};
    nullAcc.init(nullptr, 8u);
    nullAcc.add_session_bo(50, 2ull << 20, true, false, false);
    nullAcc.add_driver_vram(1ull << 20);
    assert(nullAcc.summary.pidCount == 0u && nullAcc.summary.overflowCount == 1u &&
           nullAcc.summary.driverVramBytes == (1ull << 20) &&
           nullAcc.summary.totalVramBytes == (3ull << 20));
}

void test_protected_iosurface_ws_gate_prologue_and_subrange() {
    // 1. Strict UID-88 + exact "WindowServer" security gate (fail closed for all others).
    static_assert(kProtectedIosurfWindowServerUid == 88u, "WindowServer UID must be 88");
    assert(protected_iosurface_caller_allowed(88u, "WindowServer"));
    // (b) UID 0 + "WindowServer" MUST be rejected (even root cannot invoke protected import).
    assert(!protected_iosurface_caller_allowed(0u, "WindowServer"));
    assert(!protected_iosurface_caller_allowed(501u, "WindowServer"));
    // (c) UID 88 + non-exact process names MUST be rejected.
    assert(!protected_iosurface_caller_allowed(88u, "WindowServer2"));
    assert(!protected_iosurface_caller_allowed(88u, "Safari"));
    assert(!protected_iosurface_caller_allowed(88u, "WindowServe"));
    assert(!protected_iosurface_caller_allowed(88u, "windowserver"));
    assert(!protected_iosurface_caller_allowed(88u, " WindowServer"));
    assert(!protected_iosurface_caller_allowed(88u, ""));
    assert(!protected_iosurface_caller_allowed(88u, nullptr));

    // 2. BootKC x86-64 function prologue verification (fail closed on bad stubs/data).
    const uint8_t framedStub[]    = { 0x55u, 0x48u, 0x89u, 0xE5u, 0x41u, 0x57u, 0x41u, 0x56u };
    const uint8_t cetFramedStub[] = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x55u, 0x48u, 0x89u, 0xE5u };
    const uint8_t leafPtrGetter[] = { 0x48u, 0x8Bu, 0x87u, 0x90u, 0x00u, 0x00u, 0x00u, 0xC3u };
    const uint8_t leafU32Getter[] = { 0x8Bu, 0x47u, 0x40u, 0xC3u };
    const uint8_t int3Trap[]      = { 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu };
    const uint8_t ud2Trap[]       = { 0x0Fu, 0x0Bu, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u };
    const uint8_t zeroes[]        = { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    const uint8_t bareRet[]       = { 0xC3u, 0x90u, 0x90u, 0x90u };

    assert(verify_x86_func_prologue(framedStub, sizeof(framedStub), false));
    assert(verify_x86_func_prologue(cetFramedStub, sizeof(cetFramedStub), false));
    assert(!verify_x86_func_prologue(leafPtrGetter, sizeof(leafPtrGetter), false));
    assert(verify_x86_func_prologue(leafPtrGetter, sizeof(leafPtrGetter), true, 8u));
    assert(!verify_x86_func_prologue(leafU32Getter, sizeof(leafU32Getter), true, 8u));
    assert(verify_x86_func_prologue(leafU32Getter, sizeof(leafU32Getter), true, 4u));
    assert(!verify_x86_func_prologue(int3Trap, sizeof(int3Trap), true));
    assert(!verify_x86_func_prologue(ud2Trap, sizeof(ud2Trap), true));
    assert(!verify_x86_func_prologue(zeroes, sizeof(zeroes), true));
    assert(!verify_x86_func_prologue(bareRet, sizeof(bareRet), true));
    assert(!verify_x86_func_prologue(nullptr, 8u, true));
    assert(!verify_x86_func_prologue(framedStub, 3u, true));

    // 3. Subrange planner for IOSubMemoryDescriptor::withSubRange (page-aligned, bounded).
    const ProtectedIosurfSubrangePlan p0 =
        plan_protected_iosurf_subrange(4ull << 20, 0ull, 1920ull * 1080ull);
    assert(p0.ok && p0.useSubRange && p0.pageStart == 0ull && p0.inPageOffset == 0ull &&
           p0.mapBytes == align_up_page(1920ull * 1080ull));

    // Full-range mapping sets useSubRange=false while still providing valid pageStart/mapBytes.
    const ProtectedIosurfSubrangePlan pFull =
        plan_protected_iosurf_subrange(4ull << 20, 0ull, 4ull << 20);
    assert(pFull.ok && !pFull.useSubRange && pFull.pageStart == 0ull &&
           pFull.inPageOffset == 0ull && pFull.mapBytes == (4ull << 20));

    // Plane 1 starting at a 256B-aligned non-4K offset inside the parent descriptor.
    const uint64_t uvOff = 2073600ull; // 1920*1080 = 0x1FA400 (256B aligned, inPageOffset = 0x400)
    const ProtectedIosurfSubrangePlan pUv =
        plan_protected_iosurf_subrange(4ull << 20, uvOff, 1920ull * 540ull);
    assert(pUv.ok && pUv.useSubRange && pUv.pageStart == (uvOff & ~4095ull) &&
           pUv.inPageOffset == 0x400ull && (pUv.mapBytes & 4095ull) == 0ull &&
           pUv.pageStart + pUv.mapBytes <= (4ull << 20));

    // Reject unaligned mdLen, misaligned (<256B) plane offset, out-of-bounds span, or >cap.
    assert(!plan_protected_iosurf_subrange(4097ull, 0ull, 4096ull).ok);
    assert(!plan_protected_iosurf_subrange(4ull << 20, 128ull, 4096ull).ok);
    assert(!plan_protected_iosurf_subrange(4ull << 20, (4ull << 20) - 4096ull, 8192ull).ok);
    assert(!plan_protected_iosurf_subrange(512ull << 20, 0ull, (256ull << 20) + 4096ull).ok);
    assert(!plan_protected_iosurf_subrange(4ull << 20, 0ull, 0ull).ok);

    // 4. Selector 62 ABI wire contract (40 B in, 32 B out) and reserved slot 61.
    static_assert(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT == 62u, "sel 62");
    static_assert(RDNA4N_SEL_COUNT_MAX == 63u, "63 selector slots");
    assert(!garnet::native_abi::selector_wire_args_ok(61u, 0u, 0u, 0u, 0u, false, false));
    assert(garnet::native_abi::selector_is_retired_unsupported(61u));
    assert(!garnet::native_abi::selector_is_retired_unsupported(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT));
    assert(garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, 0u, 0u,
        sizeof(rdna4n_protected_iosurf_import_in),
        sizeof(rdna4n_protected_iosurf_import_out), true, true));
    assert(!garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, 1u, 0u,
        sizeof(rdna4n_protected_iosurf_import_in),
        sizeof(rdna4n_protected_iosurf_import_out), true, true));
    assert(!garnet::native_abi::selector_wire_args_ok(
        RDNA4N_SEL_PROTECTED_IOSURF_IMPORT, 0u, 0u,
        sizeof(rdna4n_protected_iosurf_import_in) - 4u,
        sizeof(rdna4n_protected_iosurf_import_out), true, true));
}

int main() {
    struct Descriptor {
        unsigned depth = 1u;
        unsigned allowed = 1u;
        unsigned last = 0u;
        int prepare(unsigned direction) {
            if (direction & ~allowed) return -1;
            last = direction;
            ++depth;
            return 0;
        }
        int complete(unsigned direction) {
            assert(last == direction && depth == 2u);
            --depth;
            return 0;
        }
    } descriptor;
    unsigned transfers = 0u;
    auto copy = [&]() { ++transfers; return 0; };
    assert(garnet_ioaccel::with_paging_descriptor(descriptor, false, 1u, 2u, copy) == 0);
    assert(descriptor.depth == 1u && descriptor.last == 1u && transfers == 1u);
    assert(garnet_ioaccel::with_paging_descriptor(descriptor, true, 1u, 2u, copy) == -1);
    assert(descriptor.depth == 1u && transfers == 1u);
    descriptor.allowed = 3u;
    assert(garnet_ioaccel::with_paging_descriptor(descriptor, true, 1u, 2u, [] { return -2; }) == -2);
    assert(descriptor.depth == 1u && descriptor.last == 2u);
    test_offset_prober_happy_and_shifted();
    test_offset_prober_fail_closed();
    test_gating_layout_and_placement();
    test_paging_and_lock_order();
    test_refcounted_registry_and_zero_trust();
    test_abi_2_2_contracts();
    test_mem_get_length_target_selection();
    test_vram_recycle_pool_security_and_bounds();
    test_zero_quarantine_producer_wait_and_multiplane();
    test_primary_surface_set();
    test_tiled_64k_2d_layout_and_negotiation();
    test_dcc_zero_path_seed_publish_and_pageon_status();
    test_accel_lock_pair_verifier_and_token_match();
    test_live_shared_bo_list_and_s3_range_dedup();
    test_slot_end();
    test_purged_bo_is_replaced_when_backed_again();
    test_umq_safe_purgeable_and_selective_s3();
    test_driver_allocation_accounting();
    test_protected_iosurface_ws_gate_prologue_and_subrange();
    std::printf("garnet_ioaccel_res_pure_test: ALL PASS\n");
    return 0;
}
