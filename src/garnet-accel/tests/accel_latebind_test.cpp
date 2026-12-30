//
//  accel_latebind_test.cpp — Host ASan/UBSan test suite for the 14-class /
//  2,768-slot GarnetAccel BootKC late-binding gate (accel_latebind_pure.h).
//
#include "accel_latebind_pure.h"
#include "GarnetUserspaceABI.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

namespace {

int gPass = 0;
int gFail = 0;

void check(const char *name, bool cond) {
    if (cond) {
        ++gPass;
    } else {
        ++gFail;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

struct Fixture14 {
    static constexpr uint64_t  kAccTextLo = 0xFFFFFF7F9584E000ULL;
    static constexpr uint64_t  kAccTextHi = 0xFFFFFF7F9594E000ULL;
    static constexpr uint64_t  kGfxTextLo = 0xFFFFFF7F959CD000ULL;
    static constexpr uint64_t  kGfxTextHi = 0xFFFFFF7F95A4D000ULL;
    static constexpr uintptr_t kOwnLo     = static_cast<uintptr_t>(0xFFFFFF8006000000ULL);
    static constexpr uintptr_t kOwnHi     = static_cast<uintptr_t>(0xFFFFFF8006100000ULL);

    std::vector<uintptr_t> famVt[garnetaccel_latebind::kAccelClassCount];
    std::vector<uintptr_t> synthVt[garnetaccel_latebind::kAccelClassCount];
    uint16_t               ovrSlots[garnetaccel_latebind::kAccelClassCount][3];
    uintptr_t              ovrFns[garnetaccel_latebind::kAccelClassCount][3];
    garnetaccel_latebind::ObservedClassBinding bindings[garnetaccel_latebind::kAccelClassCount];
    garnetaccel_latebind::NonVirtualFnCheck initCfg {};
    garnetaccel_latebind::NonVirtualFnCheck taskInit {};

    Fixture14() {
        using namespace garnetaccel_latebind;
        const uint8_t goodPrologue[4] = { 0x55u, 0x48u, 0x89u, 0xE5u };

        initCfg.liveAddr = kAccTextLo + 0x1000ULL;
        memcpy(initCfg.prologue, goodPrologue, 4u);
        taskInit.liveAddr = kAccTextLo + 0x1800ULL;
        memcpy(taskInit.prologue, goodPrologue, 4u);

        for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
            const AccelClassSpec &spec = kAccel15ClassSpecs[c];
            const uint64_t tLo = (spec.owner == kOwnerIOAccel2) ? kAccTextLo : kGfxTextLo;
            famVt[c].assign(spec.expectedNSlots + kVtableHeaderPtrs + 1u, 0u);
            synthVt[c].assign(spec.expectedNSlots + kVtableHeaderPtrs + 1u, 0xDEADBEEFu);

            famVt[c][0] = 0u;
            famVt[c][1] = 0u;
            for (uint32_t s = 0u; s < spec.expectedNSlots; ++s) {
                famVt[c][kVtableHeaderPtrs + s] =
                    static_cast<uintptr_t>(tLo + 0x4000ULL + c * 0x2000ULL + s * 0x10ULL);
            }
            famVt[c][kVtableHeaderPtrs + spec.expectedNSlots] = 0u;

            ovrSlots[c][0] = 0u; // D1
            ovrSlots[c][1] = 1u; // D0
            ovrSlots[c][2] = 7u; // getMetaClass
            ovrFns[c][0] = kOwnLo + 0x100u + c * 0x40u;
            ovrFns[c][1] = kOwnLo + 0x110u + c * 0x40u;
            ovrFns[c][2] = kOwnLo + 0x120u + c * 0x40u;

            ObservedClassBinding &b = bindings[c];
            b.liveClassSize = spec.expectedParentSize;
            b.liveVtWithHdr = famVt[c].data();
            b.c2Addr = tLo + 0x2000ULL + c * 0x40ULL;
            memcpy(b.c2Prologue, goodPrologue, 4u);
            b.d2Addr = tLo + 0x2800ULL + c * 0x40ULL;
            memcpy(b.d2Prologue, goodPrologue, 4u);
            b.synthVtWithHdr = synthVt[c].data();
            b.synthCapPtrs = synthVt[c].size();
            b.overrideSlots = ovrSlots[c];
            b.overrideFns = ovrFns[c];
            b.numOverrides = 3u;
        }
    }

    garnetaccel_latebind::AccelLateBindReport run(bool slideOk = true, bool uuidOk = true) {
        return garnetaccel_latebind::verify_and_synthesize_all_15_classes(
            slideOk, uuidOk,
            kAccTextLo, kAccTextHi,
            kGfxTextLo, kGfxTextHi,
            initCfg, taskInit,
            bindings,
            kOwnLo, kOwnHi);
    }
};

} // anonymous namespace

int main() {
    using namespace garnetaccel_latebind;

    // 1. Kill-switch and opt-in activation matrix
    check("default AuxKC (compiled=0, no boot-arg) stays disabled",
          !bootkc_accel_enabled(false, true, false, 0u));
    check("garnet-aux=0 disables BootKC accel even when compiled=1",
          !bootkc_accel_enabled(true, false, false, 0u));
    check("garnet-bootkc=0 disables BootKC accel even when compiled=1 and auxOn=true",
          !bootkc_accel_enabled(true, true, true, 0u));
    check("compiled=1 + auxOn=true + no kill-switch activates BootKC accel",
          bootkc_accel_enabled(true, true, false, 0u));
    check("compiled=0 + auxOn=true + garnet-bootkc=1 opts into diagnostic check",
          bootkc_accel_enabled(false, true, true, 1u));

    // 2. Happy path: all 15 classes / 3,084 slots verified & synthesized
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run();
        check("all 15 classes / 3,084 slots pass gate_compare and set readyToRegister=true",
              rep.verdict == AccelLateBindVerdict::kOk
              && rep.readyToRegister
              && rep.classesVerified == 15u
              && rep.totalSlotsChecked == 3084u);
    }

    // 3. Planted negative controls (every single one must fail closed with readyToRegister=false)
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run(/*slideOk=*/false, /*uuidOk=*/true);
        check("planted negative: dual-anchor slide mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kSlideMismatch && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        const AccelLateBindReport rep = fx.run(/*slideOk=*/true, /*uuidOk=*/false);
        check("planted negative: live LC_UUID mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kUuidMismatch && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[0].liveClassSize += 8u; // GarnetAccelerator size shifted
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetAccelerator +8 byte class size shift fails closed",
              rep.verdict == AccelLateBindVerdict::kClassSizeMismatch
              && rep.failingClassIdx == 0u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[13].liveClassSize += 8u; // IOAccelGarnetSubmitter size shifted
        const AccelLateBindReport rep = fx.run();
        check("planted negative: IOAccelGarnetSubmitter +8 byte class size shift fails closed",
              rep.verdict == AccelLateBindVerdict::kClassSizeMismatch
              && rep.failingClassIdx == 13u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[14].liveClassSize -= 8u; // GarnetFramebuffer size shifted
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetFramebuffer -8 byte class size shift fails closed",
              rep.verdict == AccelLateBindVerdict::kClassSizeMismatch
              && rep.failingClassIdx == 14u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        // Extend GarnetDisplayPipe (class 11) vtable past expected 306 slots
        fx.famVt[11][kVtableHeaderPtrs + 306u] = static_cast<uintptr_t>(Fixture14::kAccTextLo + 0x9990ULL);
        const AccelLateBindReport rep = fx.run();
        check("planted negative: GarnetDisplayPipe extended vtable fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableExtended
              && rep.failingClassIdx == 11u && rep.failingSlot == 306u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        // Truncate Garnet2DContext (class 8) vtable
        fx.famVt[8][kVtableHeaderPtrs + 367u] = 0u;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: Garnet2DContext truncated vtable fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableNullOrTruncated
              && rep.failingClassIdx == 8u && rep.failingSlot == 367u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.famVt[3][1] = 0x1234u; // corrupt RTTI slot in Itanium header
        const AccelLateBindReport rep = fx.run();
        check("planted negative: corrupted Itanium vtable header fails closed",
              rep.verdict == AccelLateBindVerdict::kVtableBadHeader
              && rep.failingClassIdx == 3u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[5].c2Prologue[0] = 0x90u;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: corrupted parent C2 prologue fails closed",
              rep.verdict == AccelLateBindVerdict::kC2PrologueInvalid
              && rep.failingClassIdx == 5u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.bindings[10].d2Addr = Fixture14::kAccTextHi + 0x100ULL;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: parent D2 outside owning __TEXT fails closed",
              rep.verdict == AccelLateBindVerdict::kD2PrologueInvalid
              && rep.failingClassIdx == 10u && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.taskInit.prologue[0] = 0xCCu;
        const AccelLateBindReport rep = fx.run();
        check("planted negative: IOAccelTask::init prologue mismatch fails closed",
              rep.verdict == AccelLateBindVerdict::kNonVirtualPrologueInvalid && !rep.readyToRegister);
    }
    {
        Fixture14 fx;
        fx.ovrFns[11][2] = Fixture14::kOwnHi + 0x20u; // override outside own kext text
        const AccelLateBindReport rep = fx.run();
        check("planted negative: override pointer outside own kext text caught by gate_compare",
              rep.verdict == AccelLateBindVerdict::kGateCompareFailed
              && rep.failingClassIdx == 11u
              && rep.gateVerdict == garnetaccel::kGateOverrideOutside
              && !rep.readyToRegister);
    }

    // 4. Multi-build verified layouts (25G332=3084 slots, 25G83=3056 slots) + synthetic shifted macOS 26.x build
    {
        const AccelBuildLayout *lay332 = find_verified_build_layout("25G332");
        const AccelBuildLayout *lay83  = find_verified_build_layout("25G83");
        check("multi-build table contains verified 25G332 (3084 slots) and 25G83 (3056 slots)",
              lay332 != nullptr && lay332->totalSlots == 3084u
              && lay83 != nullptr && lay83->totalSlots == 3056u);

        // Verify 25G83 layout passes full 15-class gate with 3,056 slots.
        if (lay83) {
            std::vector<uintptr_t> fam83[kAccelClassCount];
            std::vector<uintptr_t> synth83[kAccelClassCount];
            uint16_t ovrS[kAccelClassCount][3];
            uintptr_t ovrF[kAccelClassCount][3];
            ObservedClassBinding b83[kAccelClassCount] {};
            const uint8_t goodPrologue[4] = { 0x55u, 0x48u, 0x89u, 0xE5u };
            NonVirtualFnCheck ic { Fixture14::kAccTextLo + 0x1000ULL, { 0x55u, 0x48u, 0x89u, 0xE5u } };
            NonVirtualFnCheck ti { Fixture14::kAccTextLo + 0x1800ULL, { 0x55u, 0x48u, 0x89u, 0xE5u } };
            for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
                const uint32_t ns = lay83->classes[c].nSlots;
                const uint64_t tLo = (kAccel15ClassSpecs[c].owner == kOwnerIOAccel2)
                                         ? Fixture14::kAccTextLo : Fixture14::kGfxTextLo;
                fam83[c].assign(ns + kVtableHeaderPtrs + 1u, 0u);
                synth83[c].assign(ns + kVtableHeaderPtrs + 1u, 0u);
                for (uint32_t s = 0u; s < ns; ++s) {
                    fam83[c][kVtableHeaderPtrs + s] =
                        static_cast<uintptr_t>(tLo + 0x4000ULL + c * 0x2000ULL + s * 0x10ULL);
                }
                ovrS[c][0] = 0u; ovrS[c][1] = 1u; ovrS[c][2] = 7u;
                ovrF[c][0] = Fixture14::kOwnLo + 0x100u + c * 0x40u;
                ovrF[c][1] = Fixture14::kOwnLo + 0x110u + c * 0x40u;
                ovrF[c][2] = Fixture14::kOwnLo + 0x120u + c * 0x40u;
                b83[c].liveClassSize = lay83->classes[c].parentSize;
                b83[c].liveVtWithHdr = fam83[c].data();
                b83[c].c2Addr = tLo + 0x2000ULL + c * 0x40ULL;
                memcpy(b83[c].c2Prologue, goodPrologue, 4u);
                b83[c].d2Addr = tLo + 0x2800ULL + c * 0x40ULL;
                memcpy(b83[c].d2Prologue, goodPrologue, 4u);
                b83[c].synthVtWithHdr = synth83[c].data();
                b83[c].synthCapPtrs = synth83[c].size();
                b83[c].overrideSlots = ovrS[c];
                b83[c].overrideFns = ovrF[c];
                b83[c].numOverrides = 3u;
            }
            AccelResolvedLayout res83 {};
            const AccelLateBindVerdict lv = resolve_15_class_layout(b83, /*allowDynamic=*/false, res83);
            const AccelLateBindReport rep83 = verify_and_synthesize_all_15_classes_for_layout(
                true, true,
                Fixture14::kAccTextLo, Fixture14::kAccTextHi,
                Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
                ic, ti, b83, res83, Fixture14::kOwnLo, Fixture14::kOwnHi);
            check("25G83 multi-build layout (3,056 slots) resolves and passes 15-class gate",
                  lv == AccelLateBindVerdict::kOk
                  && !res83.fromDynamicDiscovery
                  && res83.totalSlots == 3056u
                  && rep83.verdict == AccelLateBindVerdict::kOk
                  && rep83.readyToRegister
                  && rep83.totalSlotsChecked == 3056u);
        }

        // Synthetic shifted-slot macOS 26.x build (+2 slots on all 15 classes = 3,114 slots)
        // resolved dynamically via live vtable measurement + symbol-to-slot resolution.
        {
            std::vector<uintptr_t> famDyn[kAccelClassCount];
            std::vector<uintptr_t> synthDyn[kAccelClassCount];
            uint16_t ovrS[kAccelClassCount][3];
            uintptr_t ovrF[kAccelClassCount][3];
            ObservedClassBinding bDyn[kAccelClassCount] {};
            const uint8_t goodPrologue[4] = { 0x55u, 0x48u, 0x89u, 0xE5u };
            NonVirtualFnCheck ic { Fixture14::kAccTextLo + 0x1000ULL, { 0x55u, 0x48u, 0x89u, 0xE5u } };
            NonVirtualFnCheck ti { Fixture14::kAccTextLo + 0x1800ULL, { 0x55u, 0x48u, 0x89u, 0xE5u } };
            uint32_t expectedTotal = 0u;
            for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
                const uint32_t ns = kAccel15ClassSpecs[c].expectedNSlots + 2u;
                expectedTotal += ns;
                const uint64_t tLo = (kAccel15ClassSpecs[c].owner == kOwnerIOAccel2)
                                         ? Fixture14::kAccTextLo : Fixture14::kGfxTextLo;
                famDyn[c].assign(ns + kVtableHeaderPtrs + 1u, 0u);
                synthDyn[c].assign(ns + kVtableHeaderPtrs + 1u, 0u);
                for (uint32_t s = 0u; s < ns; ++s) {
                    famDyn[c][kVtableHeaderPtrs + s] =
                        static_cast<uintptr_t>(tLo + 0x4000ULL + c * 0x2000ULL + s * 0x10ULL);
                }
                ovrS[c][0] = 0u; ovrS[c][1] = 1u; ovrS[c][2] = 7u;
                ovrF[c][0] = Fixture14::kOwnLo + 0x100u + c * 0x40u;
                ovrF[c][1] = Fixture14::kOwnLo + 0x110u + c * 0x40u;
                ovrF[c][2] = Fixture14::kOwnLo + 0x120u + c * 0x40u;
                bDyn[c].liveClassSize = (c == 0u)
                    ? kIOGraphicsAccel2VerifiedParentSize
                    : (kAccel15ClassSpecs[c].expectedParentSize + 8u);
                bDyn[c].liveVtWithHdr = famDyn[c].data();
                bDyn[c].c2Addr = tLo + 0x2000ULL + c * 0x40ULL;
                memcpy(bDyn[c].c2Prologue, goodPrologue, 4u);
                bDyn[c].d2Addr = tLo + 0x2800ULL + c * 0x40ULL;
                memcpy(bDyn[c].d2Prologue, goodPrologue, 4u);
                bDyn[c].synthVtWithHdr = synthDyn[c].data();
                bDyn[c].synthCapPtrs = synthDyn[c].size();
                bDyn[c].overrideSlots = ovrS[c];
                bDyn[c].overrideFns = ovrF[c];
                bDyn[c].numOverrides = 3u;
            }
            // Without dynamic discovery enabled, unknown shifted build must fail closed.
            AccelResolvedLayout failRes {};
            check("planted negative: unknown shifted build fails closed when dynamic discovery disabled",
                  resolve_15_class_layout(bDyn, /*allowDynamic=*/false, failRes) != AccelLateBindVerdict::kOk);

            // With dynamic KC symbol resolution enabled, shifted 3,114-slot build resolves & passes gate.
            AccelResolvedLayout dynRes {};
            const AccelLateBindVerdict dynV = resolve_15_class_layout(bDyn, /*allowDynamic=*/true, dynRes);
            const AccelLateBindReport repDyn = verify_and_synthesize_all_15_classes_for_layout(
                true, true,
                Fixture14::kAccTextLo, Fixture14::kAccTextHi,
                Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
                ic, ti, bDyn, dynRes, Fixture14::kOwnLo, Fixture14::kOwnHi);
            check("dynamic resolver handles synthetic shifted macOS 26.x build (2,796 slots)",
                  dynV == AccelLateBindVerdict::kOk
                  && dynRes.fromDynamicDiscovery
                  && dynRes.totalSlots == expectedTotal
                  && repDyn.verdict == AccelLateBindVerdict::kOk
                  && repDyn.readyToRegister
                  && repDyn.totalSlotsChecked == expectedTotal);

            // Arming gate contract: arm_latebind_from_report must NEVER arm unless readyToRegister == true.
            bool armed = false;
            AccelLateBindVerdict vOut = AccelLateBindVerdict::kDisabled;
            AccelLateBindReport badRep = repDyn;
            badRep.readyToRegister = false;
            badRep.verdict = AccelLateBindVerdict::kGateCompareFailed;
            check("arming gate refuses to arm when verify_and_synthesize report is not ready",
                  !arm_latebind_from_report(badRep, armed, vOut) && !armed
                  && vOut == AccelLateBindVerdict::kGateCompareFailed);
            check("arming gate arms only when verify_and_synthesize report passes",
                  arm_latebind_from_report(repDyn, armed, vOut) && armed
                  && vOut == AccelLateBindVerdict::kOk);

            // Direct LC_SYMTAB symbol-to-slot resolution on shifted IOAccelDisplayPipe vtable.
            auto push32 = [](std::vector<uint8_t> &v, uint32_t x) {
                for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
            };
            auto push64 = [](std::vector<uint8_t> &v, uint64_t x) {
                for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
            };
            constexpr uint64_t kSlide = 0x200000ULL;
            constexpr uint16_t kShiftedPerfTxnSlot = 279u;
            const char *symName = "__ZN18IOAccelDisplayPipe18performTransactionEPv";
            std::vector<uint8_t> strtab(1u, 0u);
            const uint32_t strx = static_cast<uint32_t>(strtab.size());
            for (size_t i = 0; i <= strlen(symName); ++i) strtab.push_back(static_cast<uint8_t>(symName[i]));
            std::vector<uint8_t> nlist;
            push32(nlist, strx);
            nlist.push_back(0x0Fu); nlist.push_back(1u); nlist.push_back(0u); nlist.push_back(0u);
            push64(nlist, static_cast<uint64_t>(famDyn[11][kVtableHeaderPtrs + kShiftedPerfTxnSlot]) - kSlide);

            uint16_t foundSlot = 0u;
            check("resolve_vtable_slot_by_symbol derives shifted slot 279 from LC_SYMTAB",
                  resolve_vtable_slot_by_symbol(nlist.data(), 1u, strtab.data(),
                                                static_cast<uint32_t>(strtab.size()),
                                                kSlide, famDyn[11].data(),
                                                dynRes.classes[11].nSlots,
                                                symName, foundSlot)
                  && foundSlot == kShiftedPerfTxnSlot);
            check("resolve_vtable_slot_by_symbol fails closed on unknown symbol",
                  !resolve_vtable_slot_by_symbol(nlist.data(), 1u, strtab.data(),
                                                 static_cast<uint32_t>(strtab.size()),
                                                 kSlide, famDyn[11].data(),
                                                 dynRes.classes[11].nSlots,
                                                 "__ZN18IOAccelDisplayPipe7missingEv", foundSlot));

            // Dynamic discovery MUST fail closed on missing symbol (never fall back to verified slot).
            uint16_t checkedSlot = 0xFFFFu;
            check("resolve_vtable_slot_checked fails closed on missing symbol under dynamic discovery",
                  !resolve_vtable_slot_checked(nlist.data(), 1u, strtab.data(),
                                               static_cast<uint32_t>(strtab.size()),
                                               kSlide, famDyn[11].data(),
                                               dynRes.classes[11].nSlots,
                                               "__ZN18IOAccelDisplayPipe7missingEv",
                                               /*fromDynamicDiscovery=*/true,
                                               /*verifiedFallbackSlot=*/277, checkedSlot));
            check("resolve_vtable_slot_checked permits verified fallback only on verified builds",
                  resolve_vtable_slot_checked(nlist.data(), 1u, strtab.data(),
                                              static_cast<uint32_t>(strtab.size()),
                                              kSlide, famDyn[11].data(),
                                              dynRes.classes[11].nSlots,
                                              "__ZN18IOAccelDisplayPipe7missingEv",
                                              /*fromDynamicDiscovery=*/false,
                                              /*verifiedFallbackSlot=*/277, checkedSlot)
                  && checkedSlot == 277u);

            // Dynamic discovery MUST fail closed when IOGraphicsAccelerator2 (+0xc88) class size drifts.
            bDyn[0].liveClassSize = kIOGraphicsAccel2VerifiedParentSize + 8u;
            AccelResolvedLayout driftRes {};
            check("planted negative: dynamic discovery rejects IOGraphicsAccelerator2 size drift",
                  resolve_15_class_layout(bDyn, /*allowDynamic=*/true, driftRes) ==
                      AccelLateBindVerdict::kClassSizeMismatch
                  && !driftRes.valid);
            bDyn[0].liveClassSize = kIOGraphicsAccel2VerifiedParentSize;
        }
    }

    // 7. Deferred BootKC retry policy for GarnetAccel.kext
    {
        check("only kSymbolResolutionFailed and kSysKcIoFailed are retryable",
              is_retryable_verdict(AccelLateBindVerdict::kSymbolResolutionFailed)
              && is_retryable_verdict(AccelLateBindVerdict::kSysKcIoFailed)
              && !is_retryable_verdict(AccelLateBindVerdict::kSlideMismatch)
              && !is_retryable_verdict(AccelLateBindVerdict::kUuidMismatch)
              && !is_retryable_verdict(AccelLateBindVerdict::kGateCompareFailed)
              && !is_retryable_verdict(AccelLateBindVerdict::kLayoutUnverified));

        const AccelRetryDecision r0 = evaluate_retry_step(AccelLateBindVerdict::kSymbolResolutionFailed, 500u, 0u, false);
        check("early missing parent class defers with waiting-syskc",
              r0.action == AccelRetryAction::kRetry
              && r0.terminalVerdict == AccelLateBindVerdict::kWaitingSysKC
              && r0.sleepMs == kRetryPollMs && !r0.requestDemandLoad);

        const AccelRetryDecision rGfx = evaluate_retry_step(AccelLateBindVerdict::kSymbolResolutionFailed, 17000u, 16500u, true);
        check("IOGraphicsFamily arrival triggers immediate demand-load",
              rGfx.action == AccelRetryAction::kRetry && rGfx.requestDemandLoad);

        const AccelRetryDecision rOk = evaluate_retry_step(AccelLateBindVerdict::kOk, 17500u, 17000u, false);
        check("retry succeeds cleanly once families are resident",
              rOk.action == AccelRetryAction::kDone && rOk.terminalVerdict == AccelLateBindVerdict::kOk);

        const AccelRetryDecision rGate = evaluate_retry_step(AccelLateBindVerdict::kGateCompareFailed, 1000u, 0u, false);
        check("gate_compare failure fails closed immediately without retry",
              rGate.action == AccelRetryAction::kFailClosed
              && rGate.terminalVerdict == AccelLateBindVerdict::kGateCompareFailed);

        const AccelRetryDecision rTo = evaluate_retry_step(AccelLateBindVerdict::kSymbolResolutionFailed, kDeferredTimeoutMs, 44000u, false);
        check("bounded 45 s timeout fails closed with kTimedOut",
              rTo.action == AccelRetryAction::kTimeout
              && rTo.terminalVerdict == AccelLateBindVerdict::kTimedOut
              && strcmp(verdict_name(rTo.terminalVerdict), "timeout") == 0);
    }

    // 8. Pure-virtual slot discovery & full 51-pure-slot runtime delegation gate
    {
        constexpr uintptr_t kPureVirt = static_cast<uintptr_t>(0xFFFFFF8000210000ULL);
        Fixture14 fx;
        std::vector<uint16_t> ovrS[kAccelClassCount];
        std::vector<uintptr_t> ovrF[kAccelClassCount];

        for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
            const uint32_t pureN = kAccel15ClassSpecs[c].expectedPureSlots;
            ovrS[c] = { 0u, 1u, 7u };
            ovrF[c] = {
                Fixture14::kOwnLo + 0x100u + c * 0x400u,
                Fixture14::kOwnLo + 0x110u + c * 0x400u,
                Fixture14::kOwnLo + 0x120u + c * 0x400u,
            };
            for (uint32_t p = 0u; p < pureN; ++p) {
                const uint16_t ps = static_cast<uint16_t>(35u + p);
                fx.famVt[c][kVtableHeaderPtrs + ps] = kPureVirt;
                ovrS[c].push_back(ps);
                ovrF[c].push_back(Fixture14::kOwnLo + 0x200u + c * 0x400u + p * 8u);
            }
            fx.bindings[c].overrideSlots = ovrS[c].data();
            fx.bindings[c].overrideFns   = ovrF[c].data();
            fx.bindings[c].numOverrides  = static_cast<uint32_t>(ovrS[c].size());
        }

        uintptr_t foundPure = 0u;
        check("find_unique_pure_virtual_addr locates ___cxa_pure_virtual from IOGraphicsAccelerator2",
              find_unique_pure_virtual_addr(fx.bindings[0].liveVtWithHdr,
                                            kAccel15ClassSpecs[0].expectedNSlots,
                                            Fixture14::kAccTextLo, Fixture14::kAccTextHi,
                                            kAccel15ClassSpecs[0].expectedPureSlots,
                                            foundPure) && foundPure == kPureVirt);

        uint16_t accPureSlots[17] {};
        uint32_t accPureCount = 0u;
        check("discover_pure_virtual_slots enumerates all 17 IOGraphicsAccelerator2 pure slots",
              discover_pure_virtual_slots(fx.bindings[0].liveVtWithHdr,
                                          kAccel15ClassSpecs[0].expectedNSlots,
                                          foundPure, accPureSlots, 17u, accPureCount)
              && accPureCount == 17u && accPureSlots[0] == 35u && accPureSlots[16] == 51u);

        const AccelLateBindReport repOk = verify_and_synthesize_all_15_classes(
            true, true,
            Fixture14::kAccTextLo, Fixture14::kAccTextHi,
            Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
            fx.initCfg, fx.taskInit, fx.bindings,
            Fixture14::kOwnLo, Fixture14::kOwnHi,
            foundPure);
        check("15-class delegation with all 51 pure virtuals overridden passes gate",
              repOk.verdict == AccelLateBindVerdict::kOk && repOk.readyToRegister);

        // Planted negative: drop last pure override on GarnetFramebuffer (class 14)
        fx.bindings[14].numOverrides -= 1u;
        const AccelLateBindReport repUnpatched = verify_and_synthesize_all_15_classes(
            true, true,
            Fixture14::kAccTextLo, Fixture14::kAccTextHi,
            Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
            fx.initCfg, fx.taskInit, fx.bindings,
            Fixture14::kOwnLo, Fixture14::kOwnHi,
            foundPure);
        check("planted negative: unpatched pure-virtual slot fails closed with kVtablePureMismatch",
              repUnpatched.verdict == AccelLateBindVerdict::kVtablePureMismatch
              && repUnpatched.failingClassIdx == 14u && !repUnpatched.readyToRegister);
        fx.bindings[14].numOverrides += 1u;

        // Planted negative: extra pure virtual in parent vtable fails closed
        fx.famVt[2][kVtableHeaderPtrs + 20u] = kPureVirt; // GarnetTask expects 0 pure virtuals
        const AccelLateBindReport repExtraPure = verify_and_synthesize_all_15_classes(
            true, true,
            Fixture14::kAccTextLo, Fixture14::kAccTextHi,
            Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
            fx.initCfg, fx.taskInit, fx.bindings,
            Fixture14::kOwnLo, Fixture14::kOwnHi,
            foundPure);
        check("planted negative: unexpected parent pure-virtual count fails closed",
              repExtraPure.verdict == AccelLateBindVerdict::kVtablePureMismatch
              && repExtraPure.failingClassIdx == 2u && !repExtraPure.readyToRegister);
        fx.famVt[2][kVtableHeaderPtrs + 20u] = static_cast<uintptr_t>(Fixture14::kAccTextLo + 0x8888ULL);

        // Planted negative: duplicate override slot rejected
        ovrS[2].push_back(7u);
        ovrF[2].push_back(Fixture14::kOwnLo + 0x999u);
        fx.bindings[2].overrideSlots = ovrS[2].data();
        fx.bindings[2].overrideFns   = ovrF[2].data();
        fx.bindings[2].numOverrides  = static_cast<uint32_t>(ovrS[2].size());
        const AccelLateBindReport repDup = verify_and_synthesize_all_15_classes(
            true, true,
            Fixture14::kAccTextLo, Fixture14::kAccTextHi,
            Fixture14::kGfxTextLo, Fixture14::kGfxTextHi,
            fx.initCfg, fx.taskInit, fx.bindings,
            Fixture14::kOwnLo, Fixture14::kOwnHi,
            foundPure);
        check("planted negative: duplicate override slot fails closed",
              repDup.verdict == AccelLateBindVerdict::kGateCompareFailed
              && repDup.failingClassIdx == 2u && repDup.failingSlot == 7u && !repDup.readyToRegister);

        uint64_t zbSlide = 0ULL;
        check("zero-based KC VM offsets compute page-aligned dual-anchor slide cleanly",
              is_valid_syskc_disk_addr(0x14B65000ULL)
              && !is_valid_syskc_disk_addr(0ULL)
              && verify_dual_anchor_slide(0xFFFFFF7F94D23040ULL, 0x14D23040ULL,
                                          0xFFFFFF7F94BE65F0ULL, 0x14BE65F0ULL,
                                          zbSlide)
              && zbSlide == 0xFFFFFF7F80000000ULL);

        // Prologue heuristic tests (endbr64 acceptance, __TEXT bounds, garbage rejection)
        {
            const uint8_t stdP[8]      = { 0x55u, 0x48u, 0x89u, 0xE5u, 0x00u, 0x00u, 0x00u, 0x00u };
            const uint8_t endbrP[8]    = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x55u, 0x48u, 0x89u, 0xE5u };
            const uint8_t endbrAltP[8] = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x55u, 0x48u, 0x8Bu, 0xECu };
            const uint8_t endbrBad[8]  = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x90u, 0x90u, 0x90u, 0x90u };
            const uint8_t junkP[8]     = { 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu, 0xCCu };
            const uint64_t addr = Fixture14::kAccTextLo + 0x1200ULL;
            check("valid_prologue accepts standard frame and endbr64-prefixed frame prologues",
                  valid_prologue(stdP, addr, Fixture14::kAccTextLo, Fixture14::kAccTextHi)
                  && valid_prologue(endbrP, addr, Fixture14::kAccTextLo, Fixture14::kAccTextHi)
                  && valid_prologue(endbrAltP, addr, Fixture14::kAccTextLo, Fixture14::kAccTextHi));
            check("valid_prologue rejects addresses outside owning __TEXT even with endbr64",
                  !valid_prologue(endbrP, Fixture14::kAccTextHi + 0x10ULL, Fixture14::kAccTextLo, Fixture14::kAccTextHi)
                  && !valid_prologue(endbrP, Fixture14::kAccTextLo - 0x10ULL, Fixture14::kAccTextLo, Fixture14::kAccTextHi));
            check("valid_prologue rejects garbage bytes and endbr64 followed by non-frame opcodes",
                  !valid_prologue(junkP, addr, Fixture14::kAccTextLo, Fixture14::kAccTextHi)
                  && !valid_prologue(endbrBad, addr, Fixture14::kAccTextLo, Fixture14::kAccTextHi));
        }

        // Build UUID handshake format validation
        check("build_uuid_well_formed accepts valid 32-char lowercase hex UUID",
              build_uuid_well_formed("fedcba98765432100123456789abcdef", true));
        check("build_uuid_well_formed enforces rejectAllZero on release UUIDs",
              build_uuid_well_formed("00000000000000000000000000000000", false)
              && !build_uuid_well_formed("00000000000000000000000000000000", true));
        check("build_uuid_well_formed rejects malformed UUIDs",
              !build_uuid_well_formed(nullptr)
              && !build_uuid_well_formed("FEDCBA98765432100123456789abcdef")
              && !build_uuid_well_formed("0123456789abcdef")
              && !build_uuid_well_formed("0123456789abcdef0123456789abcdef0")
              && !build_uuid_well_formed("0123456789abcdef0123456789abcdez"));

        // IOAccelConfig +0xc88 dual-evidence code scanner & reconciliation truth table
        {
            // 1. Hit: push rbp; mov rbp, rsp; lea rdi, [rdi + 0xc88]
            const uint8_t codeLeaRdi[] = {
                0x55u, 0x48u, 0x89u, 0xE5u,
                0x48u, 0x8Du, 0xBFu, 0x88u, 0x0Cu, 0x00u, 0x00u,
                0xC3u
            };
            // Hit with lea rax, [rdi + 0xc88] after endbr64
            const uint8_t codeEndbrLeaRax[] = {
                0xF3u, 0x0Fu, 0x1Eu, 0xFAu,
                0x55u, 0x48u, 0x89u, 0xE5u,
                0x48u, 0x8Du, 0x87u, 0x88u, 0x0Cu, 0x00u, 0x00u
            };
            // Hit with mov dword ptr [rdi + 0xc88], 1
            const uint8_t codeMovImm[] = {
                0x55u, 0x48u, 0x89u, 0xE5u,
                0xC7u, 0x87u, 0x88u, 0x0Cu, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u
            };
            // 2. Shifted offset: lea rdi, [rdi + 0xc90]
            const uint8_t codeShifted[] = {
                0x55u, 0x48u, 0x89u, 0xE5u,
                0x48u, 0x8Du, 0xBFu, 0x90u, 0x0Cu, 0x00u, 0x00u
            };
            // 3. Truncated instruction at end of buffer
            const uint8_t codeTrunc[] = {
                0x55u, 0x48u, 0x89u, 0xE5u,
                0x48u, 0x8Du, 0xBFu, 0x88u, 0x0Cu
            };
            // 4. Non-rdi base register: lea rdi, [rsi + 0xc88] (modrm 0xBE) and [r15 + 0xc88] (REX.B=1, 0x49)
            const uint8_t codeNonRdi[] = {
                0x55u, 0x48u, 0x89u, 0xE5u,
                0x48u, 0x8Du, 0xBEu, 0x88u, 0x0Cu, 0x00u, 0x00u,
                0x49u, 0x8Du, 0xBFu, 0x88u, 0x0Cu, 0x00u, 0x00u
            };

            uint32_t off = 0u;
            check("derive_config_offset_from_code extracts +0xc88 from lea rdi,[rdi+0xc88]",
                  derive_config_offset_from_code(codeLeaRdi, sizeof(codeLeaRdi), off) && off == kIOAccelConfigOffset);
            check("derive_config_offset_from_code extracts +0xc88 after endbr64 + lea rax,[rdi+0xc88]",
                  derive_config_offset_from_code(codeEndbrLeaRax, sizeof(codeEndbrLeaRax), off) && off == kIOAccelConfigOffset);
            check("derive_config_offset_from_code extracts +0xc88 from mov dword [rdi+0xc88], imm32",
                  derive_config_offset_from_code(codeMovImm, sizeof(codeMovImm), off) && off == kIOAccelConfigOffset);
            check("derive_config_offset_from_code reports shifted offset +0xc90 accurately",
                  derive_config_offset_from_code(codeShifted, sizeof(codeShifted), off) && off == 0x0c90u);
            check("derive_config_offset_from_code rejects truncated instruction safely",
                  !derive_config_offset_from_code(codeTrunc, sizeof(codeTrunc), off));
            check("derive_config_offset_from_code ignores non-rdi base registers (rsi / r15)",
                  !derive_config_offset_from_code(codeNonRdi, sizeof(codeNonRdi), off));

            // Reconcile truth table
            const AccelConfigOffsetEvidence bothMatch  { true, kIOAccelConfigOffset, true, kIOAccelConfigOffset };
            const AccelConfigOffsetEvidence tableOnly  { true, kIOAccelConfigOffset, false, 0u };
            const AccelConfigOffsetEvidence derivedOnly{ false, 0u, true, kIOAccelConfigOffset };
            const AccelConfigOffsetEvidence disagree   { true, kIOAccelConfigOffset, true, 0x0c90u };
            const AccelConfigOffsetEvidence noneEv     { false, 0u, false, 0u };

            check("reconcile passes verified build when table and derived both equal +0xc88",
                  reconcile_accel_config_offset(bothMatch, kIOGraphicsAccel2VerifiedParentSize, false) == ConfigOffsetDecision::kOk);
            check("reconcile fails closed on verified build when derived disagrees with table",
                  reconcile_accel_config_offset(disagree, kIOGraphicsAccel2VerifiedParentSize, false) == ConfigOffsetDecision::kFailClosed);
            check("reconcile allows exact verified build table fallback when no disassembly pattern matched",
                  reconcile_accel_config_offset(tableOnly, kIOGraphicsAccel2VerifiedParentSize, false) == ConfigOffsetDecision::kOk);
            check("reconcile passes dynamic mode when derived equals +0xc88 and parent size matches",
                  reconcile_accel_config_offset(derivedOnly, kIOGraphicsAccel2VerifiedParentSize, true) == ConfigOffsetDecision::kOk);
            check("reconcile fails closed in dynamic mode without derived evidence",
                  reconcile_accel_config_offset(noneEv, kIOGraphicsAccel2VerifiedParentSize, true) == ConfigOffsetDecision::kFailClosed
                  && reconcile_accel_config_offset(tableOnly, kIOGraphicsAccel2VerifiedParentSize, true) == ConfigOffsetDecision::kFailClosed);
            check("reconcile fails closed when parent class size drifts",
                  reconcile_accel_config_offset(bothMatch, kIOGraphicsAccel2VerifiedParentSize + 8u, false) == ConfigOffsetDecision::kFailClosed
                  && reconcile_accel_config_offset(derivedOnly, kIOGraphicsAccel2VerifiedParentSize + 8u, true) == ConfigOffsetDecision::kFailClosed);
            check("kLayoutMismatch verdict is non-retryable and named layout-mismatch",
                  !is_retryable_verdict(AccelLateBindVerdict::kLayoutMismatch)
                  && strcmp(verdict_name(AccelLateBindVerdict::kLayoutMismatch), "layout-mismatch") == 0);
        }

        // Userspace G-ABI 32-byte read-only gate tests
        {
            using namespace garnet_uabi;
            auto makeRecord = [](uint32_t magic, uint16_t fmt, uint16_t flags,
                                 uint32_t uc, uint16_t maj, uint16_t minMinor) {
                GarnetUserspaceAbiRecord r {};
                r.magic          = magic;
                r.fmt            = fmt;
                r.flags          = flags;
                r.ucAbi          = uc;
                r.nativeMajor    = maj;
                r.nativeMinMinor = minMinor;
                for (uint8_t i = 0u; i < 16u; ++i) r.buildUuid[i] = static_cast<uint8_t>(0xA0u + i);
                return r;
            };
            GarnetUabiDetail det {};

            const auto okRec = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 0u,
                                          kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor);
            check("garnet_uabi_check accepts matching 32-byte G-ABI record",
                  garnet_uabi_check(reinterpret_cast<const uint8_t *>(&okRec), sizeof(okRec),
                                    kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor, &det) == GarnetUabiVerdict::kOk
                  && det.ucAbi == kGarnetUabiExpectedUc
                  && det.nativeMajor == kGarnetUabiNativeMajor
                  && det.nativeMinMinor == kGarnetUabiNativeMinor);

            const auto olderMinRec = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 0u,
                                                kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, 0u);
            check("garnet_uabi_check accepts userspace requiring older minor <= kernelMinor",
                  garnet_uabi_check(reinterpret_cast<const uint8_t *>(&olderMinRec), sizeof(olderMinRec),
                                    kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor, &det) == GarnetUabiVerdict::kOk);

            check("garnet_uabi_check returns kMissing for null+0",
                  garnet_uabi_check(nullptr, 0u, kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kMissing);

            check("garnet_uabi_check returns kBadFormat for wrong size",
                  garnet_uabi_check(reinterpret_cast<const uint8_t *>(&okRec), 31u,
                                    kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kBadFormat);

            const auto badMagic = makeRecord(0xDEADBEEFu, kGarnetUabiFormat, 0u,
                                             kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor);
            const auto badFmt   = makeRecord(kGarnetUabiMagic, 2u, 0u,
                                             kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor);
            const auto badFlags = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 1u,
                                             kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor);
            check("garnet_uabi_check returns kBadFormat for bad magic, fmt, or non-zero flags",
                  garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badMagic), sizeof(badMagic),
                                    kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kBadFormat
                  && garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badFmt), sizeof(badFmt),
                                       kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kBadFormat
                  && garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badFlags), sizeof(badFlags),
                                       kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kBadFormat);

            const auto badUc  = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 0u,
                                           kGarnetUabiExpectedUc + 1u, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor);
            const auto badMaj = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 0u,
                                           kGarnetUabiExpectedUc, kGarnetUabiNativeMajor + 1u, kGarnetUabiNativeMinor);
            const auto badMin = makeRecord(kGarnetUabiMagic, kGarnetUabiFormat, 0u,
                                           kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor + 1u);
            check("garnet_uabi_check returns kMismatch when ucAbi, nativeMajor, or nativeMinMinor mismatches",
                  garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badUc), sizeof(badUc),
                                    kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor, &det) == GarnetUabiVerdict::kMismatch
                  && det.ucAbi == kGarnetUabiExpectedUc + 1u
                  && garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badMaj), sizeof(badMaj),
                                       kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kMismatch
                  && garnet_uabi_check(reinterpret_cast<const uint8_t *>(&badMin), sizeof(badMin),
                                       kGarnetUabiExpectedUc, kGarnetUabiNativeMajor, kGarnetUabiNativeMinor) == GarnetUabiVerdict::kMismatch);
        }
    }

    // 9. IOAccelStatistics2 IOReport slot resolution (slots 39/40/41) fails closed under dynamic discovery
    {
        Fixture14 fx;
        auto push32 = [](std::vector<uint8_t> &v, uint32_t x) {
            for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
        };
        auto push64 = [](std::vector<uint8_t> &v, uint64_t x) {
            for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
        };

        constexpr uint64_t kSlide = 0x100000ULL;
        const uint32_t stSlots = kAccel15ClassSpecs[12].expectedNSlots;
        const char *stSyms[3] = {
            "__ZN18IOAccelStatistics213setupChannelsEv",
            "__ZN18IOAccelStatistics215configureReportEP19IOReportChannelListjPvS2_",
            "__ZN18IOAccelStatistics212updateReportEP19IOReportChannelListjPvS2_",
        };
        const uint16_t stSlotIds[3] = { 39u, 40u, 41u };
        std::vector<uint8_t> strtab(1u, 0u);
        std::vector<uint8_t> nlist;
        for (int i = 0; i < 3; ++i) {
            const uint32_t sx = static_cast<uint32_t>(strtab.size());
            for (size_t k = 0; k <= strlen(stSyms[i]); ++k) strtab.push_back(static_cast<uint8_t>(stSyms[i][k]));
            push32(nlist, sx);
            nlist.push_back(0x0Fu); nlist.push_back(1u); nlist.push_back(0u); nlist.push_back(0u);
            push64(nlist, static_cast<uint64_t>(fx.famVt[12][kVtableHeaderPtrs + stSlotIds[i]]) - kSlide);
        }

        uint16_t resolved[3] = {};
        check("IOAccelStatistics2 IOReport slots 39/40/41 resolve dynamically via symtab",
              resolve_vtable_slot_checked(nlist.data(), 3u, strtab.data(),
                                          static_cast<uint32_t>(strtab.size()),
                                          kSlide, fx.famVt[12].data(), stSlots,
                                          stSyms[0], true, 39, resolved[0]) && resolved[0] == 39u &&
              resolve_vtable_slot_checked(nlist.data(), 3u, strtab.data(),
                                          static_cast<uint32_t>(strtab.size()),
                                          kSlide, fx.famVt[12].data(), stSlots,
                                          stSyms[1], true, 40, resolved[1]) && resolved[1] == 40u &&
              resolve_vtable_slot_checked(nlist.data(), 3u, strtab.data(),
                                          static_cast<uint32_t>(strtab.size()),
                                          kSlide, fx.famVt[12].data(), stSlots,
                                          stSyms[2], true, 41, resolved[2]) && resolved[2] == 41u);

        uint16_t missingSlot = 0xFFFFu;
        check("IOAccelStatistics2 IOReport non-virtual symbol queries fail closed when absent",
              !resolve_vtable_slot_checked(nlist.data(), 3u, strtab.data(),
                                           static_cast<uint32_t>(strtab.size()),
                                           kSlide, fx.famVt[12].data(), stSlots,
                                           kSymIOAccelStatsAddChannel, true, 0, missingSlot));

        SymbolQuery missQ[2] = {
            { kSymIOAccelStatsAddChannel, 0ULL, false },
            { kSymIOAccelStatsSetChannelValue, 0ULL, false },
        };
        check("resolve_symtab_queries reports missing addChannel/setChannelValue cleanly for optional probe",
              !resolve_symtab_queries(nlist.data(), 3u, strtab.data(),
                                      static_cast<uint32_t>(strtab.size()), missQ, 2u));

        // Optional BootKC IOReport tier: absent symbols, invalid prologues, missing slots, or
        // garnet-ioreport=0 skip IOReport without failing the 15-class BootKC late-bind!
        check("bootkc_ioreport_active honors garnet-ioreport=0 kill-switch and optional symbol/prologue/slot checks",
              bootkc_ioreport_active(true, false, 0u, true, true, true) &&
              bootkc_ioreport_active(true, true, 1u, true, true, true) &&
              !bootkc_ioreport_active(false, false, 0u, true, true, true) &&
              !bootkc_ioreport_active(true, true, 0u, true, true, true) &&
              !bootkc_ioreport_active(true, false, 0u, false, true, true) &&
              !bootkc_ioreport_active(true, false, 0u, true, false, true) &&
              !bootkc_ioreport_active(true, false, 0u, true, true, false));

        // Simulate BootKC late-bind succeeding when IOAccelStatistics2 only overrides slot 36
        // (writePerformanceStats) and skips optional IOReport slots 39/40/41.
        std::vector<uint16_t> statsSlots = { 0u, 1u, 7u, 36u };
        std::vector<uintptr_t> statsFns = {
            Fixture14::kOwnLo + 0x10u, Fixture14::kOwnLo + 0x20u,
            Fixture14::kOwnLo + 0x30u, Fixture14::kOwnLo + 0x40u
        };
        fx.bindings[12].overrideSlots = statsSlots.data();
        fx.bindings[12].overrideFns   = statsFns.data();
        fx.bindings[12].numOverrides  = static_cast<uint32_t>(statsSlots.size());
        const AccelLateBindReport repNoIorep = fx.run();
        check("15-class BootKC late-bind succeeds when optional IOReport overrides are skipped",
              repNoIorep.verdict == AccelLateBindVerdict::kOk && repNoIorep.readyToRegister);
        fx.bindings[12].overrideSlots = fx.ovrSlots[12];
        fx.bindings[12].overrideFns   = fx.ovrFns[12];
        fx.bindings[12].numOverrides  = 3u;
    }

    // 10. IOFramebuffer BootKC late-bind cursor slot resolution (strict symtab, zero guessed slots)
    {
        Fixture14 fx;
        auto push32 = [](std::vector<uint8_t> &v, uint32_t x) {
            for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
        };
        auto push64 = [](std::vector<uint8_t> &v, uint64_t x) {
            for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
        };

        constexpr uint64_t kSlide = 0x200000ULL;
        const uint32_t fbSlots = kAccel15ClassSpecs[14].expectedNSlots;
        auto buildSymtab = [&](uint16_t convSlot, uint16_t imgSlot, uint16_t stSlot,
                               bool includeSt, std::vector<uint8_t> &nlist,
                               std::vector<uint8_t> &strtab) -> uint32_t {
            nlist.clear();
            strtab.assign(1u, 0u);
            const char *syms[3] = {
                kSymIOFramebufferConvertCursor,
                kSymIOFramebufferSetCursorImage,
                kSymIOFramebufferSetCursorState,
            };
            const uint16_t slots[3] = { convSlot, imgSlot, stSlot };
            const uint32_t count = includeSt ? 3u : 2u;
            for (uint32_t i = 0u; i < count; ++i) {
                const uint32_t sx = static_cast<uint32_t>(strtab.size());
                for (size_t k = 0; k <= strlen(syms[i]); ++k) {
                    strtab.push_back(static_cast<uint8_t>(syms[i][k]));
                }
                push32(nlist, sx);
                nlist.push_back(0x0Fu); nlist.push_back(1u); nlist.push_back(0u); nlist.push_back(0u);
                push64(nlist, static_cast<uint64_t>(fx.famVt[14][kVtableHeaderPtrs + slots[i]]) - kSlide);
            }
            return count;
        };

        std::vector<uint8_t> nlist, strtab;
        // Standard Tahoe slots (268 / 334 / 335).
        uint32_t ns = buildSymtab(268u, 334u, 335u, true, nlist, strtab);
        FbCursorSlots cs = resolve_fb_cursor_slots(
            nlist.data(), ns, strtab.data(), static_cast<uint32_t>(strtab.size()),
            kSlide, fx.famVt[14].data(), fbSlots);
        check("resolve_fb_cursor_slots resolves standard IOFramebuffer cursor slots 268/334/335",
              cs.available && cs.convertCursor == 268u &&
              cs.setCursorImage == 334u && cs.setCursorState == 335u);

        // Shifted future-macOS vtable slots (zero hardcoded slot assumptions).
        ns = buildSymtab(272u, 331u, 332u, true, nlist, strtab);
        cs = resolve_fb_cursor_slots(
            nlist.data(), ns, strtab.data(), static_cast<uint32_t>(strtab.size()),
            kSlide, fx.famVt[14].data(), fbSlots);
        check("resolve_fb_cursor_slots dynamically follows shifted cursor slots 272/331/332",
              cs.available && cs.convertCursor == 272u &&
              cs.setCursorImage == 331u && cs.setCursorState == 332u);

        // Missing symbol fails closed cleanly without breaking late-bind.
        ns = buildSymtab(268u, 334u, 335u, false, nlist, strtab);
        cs = resolve_fb_cursor_slots(
            nlist.data(), ns, strtab.data(), static_cast<uint32_t>(strtab.size()),
            kSlide, fx.famVt[14].data(), fbSlots);
        check("resolve_fb_cursor_slots fails closed when setCursorState symbol is absent",
              !cs.available && cs.convertCursor == 0u &&
              cs.setCursorImage == 0u && cs.setCursorState == 0u);

        // Colliding slots fail closed.
        ns = buildSymtab(268u, 334u, 334u, true, nlist, strtab);
        cs = resolve_fb_cursor_slots(
            nlist.data(), ns, strtab.data(), static_cast<uint32_t>(strtab.size()),
            kSlide, fx.famVt[14].data(), fbSlots);
        check("resolve_fb_cursor_slots rejects colliding setCursorImage/setCursorState slots",
              !cs.available);

        // Ambiguous duplicate vtable address fails closed.
        const uintptr_t savedSlot = fx.famVt[14][kVtableHeaderPtrs + 333u];
        fx.famVt[14][kVtableHeaderPtrs + 333u] = fx.famVt[14][kVtableHeaderPtrs + 334u];
        ns = buildSymtab(268u, 334u, 335u, true, nlist, strtab);
        cs = resolve_fb_cursor_slots(
            nlist.data(), ns, strtab.data(), static_cast<uint32_t>(strtab.size()),
            kSlide, fx.famVt[14].data(), fbSlots);
        check("resolve_fb_cursor_slots rejects ambiguous duplicate vtable entry", !cs.available);
        fx.famVt[14][kVtableHeaderPtrs + 333u] = savedSlot;

        // 15-class BootKC gate passes with GarnetFramebuffer overriding cursor slots 334/335.
        std::vector<uint16_t> fbOvr = { 0u, 1u, 7u, 334u, 335u };
        std::vector<uintptr_t> fbFns = {
            Fixture14::kOwnLo + 0x10u, Fixture14::kOwnLo + 0x20u,
            Fixture14::kOwnLo + 0x30u, Fixture14::kOwnLo + 0x40u,
            Fixture14::kOwnLo + 0x50u
        };
        fx.bindings[14].overrideSlots = fbOvr.data();
        fx.bindings[14].overrideFns   = fbFns.data();
        fx.bindings[14].numOverrides  = static_cast<uint32_t>(fbOvr.size());
        const AccelLateBindReport repCur = fx.run();
        check("15-class BootKC gate passes with GarnetFramebuffer cursor overrides on slots 334/335",
              repCur.verdict == AccelLateBindVerdict::kOk && repCur.readyToRegister);
    }

    // 11. ABI 8 override synthesis: GarnetAccelerator (309/315/316/347), GarnetVidMemory (44),
    //     and GarnetDisplayPipe (276/295) + non-virtual symbol name checks.
    {
        Fixture14 fx;
        std::vector<uint16_t> accOvr = { 0u, 1u, 7u, 309u, 315u, 316u, 347u };
        std::vector<uintptr_t> accFns;
        for (size_t i = 0u; i < accOvr.size(); ++i) accFns.push_back(Fixture14::kOwnLo + 0x200u + i * 0x10u);
        fx.bindings[0].overrideSlots = accOvr.data();
        fx.bindings[0].overrideFns   = accFns.data();
        fx.bindings[0].numOverrides  = static_cast<uint32_t>(accOvr.size());

        std::vector<uint16_t> vmOvr = { 0u, 1u, 7u, 44u };
        std::vector<uintptr_t> vmFns;
        for (size_t i = 0u; i < vmOvr.size(); ++i) vmFns.push_back(Fixture14::kOwnLo + 0x400u + i * 0x10u);
        fx.bindings[6].overrideSlots = vmOvr.data();
        fx.bindings[6].overrideFns   = vmFns.data();
        fx.bindings[6].numOverrides  = static_cast<uint32_t>(vmOvr.size());

        std::vector<uint16_t> dpOvr = { 0u, 1u, 7u, 276u, 295u };
        std::vector<uintptr_t> dpFns;
        for (size_t i = 0u; i < dpOvr.size(); ++i) dpFns.push_back(Fixture14::kOwnLo + 0x600u + i * 0x10u);
        fx.bindings[11].overrideSlots = dpOvr.data();
        fx.bindings[11].overrideFns   = dpFns.data();
        fx.bindings[11].numOverrides  = static_cast<uint32_t>(dpOvr.size());

        const AccelLateBindReport rep8 = fx.run();
        check("15-class BootKC gate passes with ABI 8 overrides (accel 309/315/316/347, vm 44, pipe 276/295)",
              rep8.verdict == AccelLateBindVerdict::kOk && rep8.readyToRegister);
        check("ABI 8 non-virtual SysKC symbols well-formed",
              strstr(kSymIOGraphicsAccelReportRestart, "reportGPURestart") != nullptr &&
              strstr(kSymIOAccelAllocInfoDeclareSysMem, "declareAdditionalSystemMemory") != nullptr &&
              strstr(kSymIOAccelDisplayPipeReportVRR, "reportVRRStampInfo") != nullptr);
    }

    printf("accel_latebind_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
