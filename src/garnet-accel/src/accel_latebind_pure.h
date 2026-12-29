//
//  accel_latebind_pure.h — 14-class IOAcceleratorFamily2 + IOFramebuffer
//  deferred late-binding gate for GarnetAccel.kext (GARNET_BOOTKC_LATEBIND=1 /
//  garnet-bootkc=1). Enforces parity with garnetaccel::gate_compare() using
//  dynamic SystemKernelExtensions.kc symbol-to-slot resolution and a verified
//  multi-build fallback table (25G83, 25G332).
//
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "garnetaccel_pure.h"

namespace garnetaccel_latebind {

constexpr uint32_t kAccelClassCount        = 15u;
constexpr uint32_t kVtableHeaderPtrs       = 2u;
constexpr uint32_t kMaxClassSlots          = 512u;
constexpr uint32_t kMinClassSlots          = 32u;
constexpr uint32_t kMinParentClassSize     = 0x40u;
constexpr uint32_t kMaxParentClassSize     = 16384u;
// Verified IOGraphicsAccelerator2 instance size and embedded IOAccelConfig offset/size
// (late_accel_probe writes IOAccelConfig directly at +0xc88; fail closed on size drift).
constexpr uint32_t kIOGraphicsAccel2VerifiedParentSize = 0x0dd8u;
constexpr uint32_t kIOAccelConfigOffset                = 0x0c88u;
constexpr uint32_t kIOAccelConfigSize                  = 0x0090u;
constexpr uint64_t kKernelCanonicalMin     = 0xFFFFFF7F00000000ULL;
constexpr uint64_t kPageMask               = 0xFFFULL;
constexpr uint64_t kMaxSysKCFileBytes      = 512ULL * 1024ULL * 1024ULL;
constexpr uint32_t kMaxSymtabEntries       = 2000000u;
constexpr uint32_t kMaxStrtabBytes         = 32u * 1024u * 1024u;

constexpr uint32_t kMachMagic64            = 0xFEEDFACFu;
constexpr uint32_t kCpuTypeX86_64          = 0x01000007u;
constexpr uint32_t kFileTypeFileset        = 12u;
constexpr uint32_t kFileTypeKextBundle     = 11u;
constexpr uint32_t kLcSymtab               = 0x00000002u;
constexpr uint32_t kLcSegment64            = 0x00000019u;
constexpr uint32_t kLcUuid                 = 0x0000001Bu;
constexpr uint32_t kLcFilesetEntry         = 0x80000035u;

constexpr char kSysKCPath[]                = "/System/Library/KernelCollections/SystemKernelExtensions.kc";
constexpr char kIOGraphicsBundleID[]       = "com.apple.iokit.IOGraphicsFamily";
constexpr char kIOAccel2BundleID[]         = "com.apple.iokit.IOAcceleratorFamily2";

// Non-virtual SysKC direct-call symbols required from IOAcceleratorFamily2 and IOGraphicsFamily.
constexpr char kSymInitConfigStructure[] =
    "__ZN22IOGraphicsAccelerator225initializeConfigStructureEv";
constexpr char kSymIOAccelTaskInit[] =
    "__ZN11IOAccelTask4initEP22IOGraphicsAccelerator2jPP16IORangeAllocator";
constexpr char kSymIOFramebufferHandleEvent[] =
    "__ZN13IOFramebuffer11handleEventEiPv";
constexpr char kSymIOFramebufferConvertCursor[] =
    "__ZN13IOFramebuffer18convertCursorImageEPvP26IOHardwareCursorDescriptorP20IOHardwareCursorInfo";
constexpr char kSymIOFramebufferSetCursorImage[] =
    "__ZN13IOFramebuffer14setCursorImageEPv";
constexpr char kSymIOFramebufferSetCursorState[] =
    "__ZN13IOFramebuffer14setCursorStateEiib";
constexpr char kSymIOAccelStatsAddChannel[] =
    "__ZN18IOAccelStatistics210addChannelEPKcy";
constexpr char kSymIOAccelStatsSetChannelValue[] =
    "__ZN18IOAccelStatistics215setChannelValueEyy";
constexpr char kSymIOGraphicsAccelReportRestart[] =
    "__ZN22IOGraphicsAccelerator216reportGPURestartEP17IOAccelSubmitter2PKcjy";
constexpr char kSymIOAccelAllocInfoDeclareSysMem[] =
    "__ZN21IOAccelAllocationInfo29declareAdditionalSystemMemoryEyiPKc";
constexpr char kSymIOAccelDisplayPipeReportVRR[] =
    "__ZN18IOAccelDisplayPipe18reportVRRStampInfoEP34IOAccelDisplayPipeVRRTimeStampInfo";

enum AccelOwnerFamily : uint8_t {
    kOwnerIOAccel2    = 0,
    kOwnerIOGraphics  = 1,
};

struct AccelClassSpec {
    const char      *leafName;
    const char      *parentName;
    const char      *parentMetaSym;
    const char      *parentVtableSym;
    const char      *parentC2Sym;
    const char      *parentD2Sym;
    uint32_t         expectedParentSize;
    uint32_t         expectedNSlots;
    uint32_t         expectedPureSlots;
    AccelOwnerFamily owner;
};

// 15-class manifest matching src/garnet-accel/gates/leaves.py (25G332 reference baseline).
constexpr AccelClassSpec kAccel15ClassSpecs[kAccelClassCount] = {
    { "GarnetAccelerator",      "IOGraphicsAccelerator2",
      "__ZN22IOGraphicsAccelerator210gMetaClassE", "__ZTV22IOGraphicsAccelerator2",
      "__ZN22IOGraphicsAccelerator2C2EPK11OSMetaClass", "__ZN22IOGraphicsAccelerator2D2Ev",
      0x0dd8u, 350u, 17u, kOwnerIOAccel2 },
    { "GarnetEventMachine",     "IOAccelEventMachineFast2",
      "__ZN24IOAccelEventMachineFast210gMetaClassE", "__ZTV24IOAccelEventMachineFast2",
      "__ZN24IOAccelEventMachineFast2C2EPK11OSMetaClass", "__ZN24IOAccelEventMachineFast2D2Ev",
      0x0d30u, 95u, 4u, kOwnerIOAccel2 },
    { "GarnetTask",             "IOAccelTask",
      "__ZN11IOAccelTask10gMetaClassE", "__ZTV11IOAccelTask",
      "__ZN11IOAccelTaskC2EPK11OSMetaClass", "__ZN11IOAccelTaskD2Ev",
      0x0258u, 51u, 0u, kOwnerIOAccel2 },
    { "GarnetDisplayMachine",   "IOAccelDisplayMachine",
      "__ZN21IOAccelDisplayMachine10gMetaClassE", "__ZTV21IOAccelDisplayMachine",
      "__ZN21IOAccelDisplayMachineC2EPK11OSMetaClass", "__ZN21IOAccelDisplayMachineD2Ev",
      0x0178u, 284u, 2u, kOwnerIOAccel2 },
    { "GarnetSysMemory",        "IOAccelSysMemory",
      "__ZN16IOAccelSysMemory10gMetaClassE", "__ZTV16IOAccelSysMemory",
      "__ZN16IOAccelSysMemoryC2EPK11OSMetaClass", "__ZN16IOAccelSysMemoryD2Ev",
      0x0198u, 66u, 0u, kOwnerIOAccel2 },
    { "GarnetMemoryMap",        "IOAccelMemoryMap",
      "__ZN16IOAccelMemoryMap10gMetaClassE", "__ZTV16IOAccelMemoryMap",
      "__ZN16IOAccelMemoryMapC2EPK11OSMetaClass", "__ZN16IOAccelMemoryMapD2Ev",
      0x0118u, 57u, 3u, kOwnerIOAccel2 },
    { "GarnetVidMemory",        "IOAccelVidMemory",
      "__ZN16IOAccelVidMemory10gMetaClassE", "__ZTV16IOAccelVidMemory",
      "__ZN16IOAccelVidMemoryC2EPK11OSMetaClass", "__ZN16IOAccelVidMemoryD2Ev",
      0x0110u, 69u, 3u, kOwnerIOAccel2 },
    { "GarnetResource",         "IOAccelResource2",
      "__ZN16IOAccelResource210gMetaClassE", "__ZTV16IOAccelResource2",
      "__ZN16IOAccelResource2C2EPK11OSMetaClass", "__ZN16IOAccelResource2D2Ev",
      0x0180u, 79u, 7u, kOwnerIOAccel2 },
    { "Garnet2DContext",        "IOAccel2DContext2",
      "__ZN17IOAccel2DContext210gMetaClassE", "__ZTV17IOAccel2DContext2",
      "__ZN17IOAccel2DContext2C2EPK11OSMetaClass", "__ZN17IOAccel2DContext2D2Ev",
      0x1100u, 368u, 2u, kOwnerIOAccel2 },
    { "GarnetSharedUserClient", "IOAccelSharedUserClient2",
      "__ZN24IOAccelSharedUserClient210gMetaClassE", "__ZTV24IOAccelSharedUserClient2",
      "__ZN24IOAccelSharedUserClient2C2EPK11OSMetaClass", "__ZN24IOAccelSharedUserClient2D2Ev",
      0x0168u, 308u, 0u, kOwnerIOAccel2 },
    { "GarnetCommandQueue",     "IOAccelCommandQueue",
      "__ZN19IOAccelCommandQueue10gMetaClassE", "__ZTV19IOAccelCommandQueue",
      "__ZN19IOAccelCommandQueueC2EPK11OSMetaClass", "__ZN19IOAccelCommandQueueD2Ev",
      0x06a8u, 337u, 0u, kOwnerIOAccel2 },
    { "GarnetDisplayPipe",      "IOAccelDisplayPipe",
      "__ZN18IOAccelDisplayPipe10gMetaClassE", "__ZTV18IOAccelDisplayPipe",
      "__ZN18IOAccelDisplayPipeC2EPK11OSMetaClass", "__ZN18IOAccelDisplayPipeD2Ev",
      0x0318u, 306u, 0u, kOwnerIOAccel2 },
    { "GarnetStatistics",       "IOAccelStatistics2",
      "__ZN18IOAccelStatistics210gMetaClassE", "__ZTV18IOAccelStatistics2",
      "__ZN18IOAccelStatistics2C2EPK11OSMetaClass", "__ZN18IOAccelStatistics2D2Ev",
      0x0068u, 48u, 0u, kOwnerIOAccel2 },
    { "IOAccelGarnetSubmitter", "IOAccelSubmitter2",
      "__ZN17IOAccelSubmitter210gMetaClassE", "__ZTV17IOAccelSubmitter2",
      "__ZN17IOAccelSubmitter2C2EPK11OSMetaClass", "__ZN17IOAccelSubmitter2D2Ev",
      0x0568u, 316u, 5u, kOwnerIOAccel2 },
    { "GarnetFramebuffer",      "IOFramebuffer",
      "__ZN13IOFramebuffer10gMetaClassE", "__ZTV13IOFramebuffer",
      "__ZN13IOFramebufferC2EPK11OSMetaClass", "__ZN13IOFramebufferD2Ev",
      0x01d0u, 350u, 8u, kOwnerIOGraphics },
};

struct AccelBuildClassLayout {
    uint32_t parentSize;
    uint32_t nSlots;
    uint32_t pureSlots;
};

struct MacOSBuildId {
    uint16_t major;
    char     train;
    uint16_t minor;
};

inline bool parse_macos_build_id(const char *s, MacOSBuildId &out) {
    if (!s || !*s) return false;
    uint32_t maj = 0u;
    uint32_t majDigits = 0u;
    while (*s >= '0' && *s <= '9') {
        maj = maj * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
        ++majDigits;
        if (majDigits > 4u || maj > 9999u) return false;
    }
    if (majDigits == 0u || *s < 'A' || *s > 'Z') return false;
    const char tr = *s++;
    uint32_t minv = 0u;
    uint32_t minDigits = 0u;
    while (*s >= '0' && *s <= '9') {
        minv = minv * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
        ++minDigits;
        if (minDigits > 4u || minv > 9999u) return false;
    }
    if (minDigits == 0u || *s != '\0') return false;
    out.major = static_cast<uint16_t>(maj);
    out.train = tr;
    out.minor = static_cast<uint16_t>(minv);
    return true;
}

struct AccelBuildLayout {
    MacOSBuildId          build;
    uint32_t              totalSlots;
    AccelBuildClassLayout classes[kAccelClassCount];
};

// Verified macOS 26.x multi-build fallback table (25G83 = 3,056 slots, 25G332 = 3,084 slots).
constexpr AccelBuildLayout kVerifiedBuildLayouts[] = {
    {
        { 25u, 'G', 83u },
        3056u,
        {
            { 0x0dd8u, 344u, 17u }, // IOGraphicsAccelerator2
            { 0x0d30u,  95u,  4u }, // IOAccelEventMachineFast2
            { 0x0258u,  51u,  0u }, // IOAccelTask
            { 0x0178u, 280u,  2u }, // IOAccelDisplayMachine
            { 0x0198u,  66u,  0u }, // IOAccelSysMemory
            { 0x0118u,  57u,  3u }, // IOAccelMemoryMap
            { 0x0110u,  69u,  3u }, // IOAccelVidMemory
            { 0x0180u,  79u,  7u }, // IOAccelResource2
            { 0x1100u, 364u,  2u }, // IOAccel2DContext2
            { 0x0168u, 304u,  0u }, // IOAccelSharedUserClient2
            { 0x06a8u, 333u,  0u }, // IOAccelCommandQueue
            { 0x0318u, 304u,  0u }, // IOAccelDisplayPipe
            { 0x0068u,  48u,  0u }, // IOAccelStatistics2
            { 0x0568u, 312u,  5u }, // IOAccelSubmitter2
            { 0x01d0u, 350u,  8u }, // IOFramebuffer
        },
    },
    {
        { 25u, 'G', 332u },
        3084u,
        {
            { 0x0dd8u, 350u, 17u },
            { 0x0d30u,  95u,  4u },
            { 0x0258u,  51u,  0u },
            { 0x0178u, 284u,  2u },
            { 0x0198u,  66u,  0u },
            { 0x0118u,  57u,  3u },
            { 0x0110u,  69u,  3u },
            { 0x0180u,  79u,  7u },
            { 0x1100u, 368u,  2u },
            { 0x0168u, 308u,  0u },
            { 0x06a8u, 337u,  0u },
            { 0x0318u, 306u,  0u },
            { 0x0068u,  48u,  0u },
            { 0x0568u, 316u,  5u },
            { 0x01d0u, 350u,  8u },
        },
    },
};
constexpr uint32_t kVerifiedBuildLayoutCount =
    static_cast<uint32_t>(sizeof(kVerifiedBuildLayouts) / sizeof(kVerifiedBuildLayouts[0]));

constexpr uint32_t sum_build_layout_slots(const AccelBuildLayout &lay) {
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < kAccelClassCount; ++i) total += lay.classes[i].nSlots;
    return total;
}

static_assert(sum_build_layout_slots(kVerifiedBuildLayouts[0]) == kVerifiedBuildLayouts[0].totalSlots,
              "verified build layout [0] sum must equal declared totalSlots");
static_assert(sum_build_layout_slots(kVerifiedBuildLayouts[1]) == kVerifiedBuildLayouts[1].totalSlots,
              "verified build layout [1] sum must equal declared totalSlots");

inline const AccelBuildLayout *find_verified_build_layout(const char *buildTag) {
    MacOSBuildId parsed {};
    if (!parse_macos_build_id(buildTag, parsed)) return nullptr;
    for (uint32_t i = 0u; i < kVerifiedBuildLayoutCount; ++i) {
        const MacOSBuildId &b = kVerifiedBuildLayouts[i].build;
        if (b.major == parsed.major && b.train == parsed.train && b.minor == parsed.minor) {
            return &kVerifiedBuildLayouts[i];
        }
    }
    return nullptr;
}

// Validate a 32-character lowercase hexadecimal kext build UUID string.
inline bool build_uuid_well_formed(const char *s, bool rejectAllZero = false) {
    if (!s) return false;
    bool anyNonZero = false;
    for (size_t i = 0u; i < 32u; ++i) {
        const char c = s[i];
        const bool isHex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!isHex) return false;
        if (c != '0') anyNonZero = true;
    }
    if (s[32u] != '\0') return false;
    return !rejectAllZero || anyNonZero;
}

enum class AccelLateBindVerdict : uint32_t {
    kOk = 0,
    kDisabled,
    kSlideMismatch,
    kUuidMismatch,
    kClassSizeMismatch,
    kVtableBadHeader,
    kVtableNullOrTruncated,
    kVtableExtended,
    kNonCanonicalSlot,
    kC2PrologueInvalid,
    kD2PrologueInvalid,
    kNonVirtualPrologueInvalid,
    kSynthBufferInvalid,
    kGateCompareFailed,
    kVtablePureMismatch,
    kMetaClassRegFailed,
    kSysKcIoFailed,
    kSymbolResolutionFailed,
    kLayoutUnverified,
    kLayoutMismatch,
    kWaitingSysKC,
    kTimedOut,
};

inline const char *verdict_name(AccelLateBindVerdict v) {
    switch (v) {
    case AccelLateBindVerdict::kOk:                        return "ok";
    case AccelLateBindVerdict::kDisabled:                  return "disabled";
    case AccelLateBindVerdict::kSlideMismatch:             return "slide-mismatch";
    case AccelLateBindVerdict::kUuidMismatch:              return "uuid-mismatch";
    case AccelLateBindVerdict::kClassSizeMismatch:         return "class-size-mismatch";
    case AccelLateBindVerdict::kVtableBadHeader:           return "vtable-bad-header";
    case AccelLateBindVerdict::kVtableNullOrTruncated:     return "vtable-null-or-truncated";
    case AccelLateBindVerdict::kVtableExtended:            return "vtable-extended";
    case AccelLateBindVerdict::kNonCanonicalSlot:          return "non-canonical-slot";
    case AccelLateBindVerdict::kC2PrologueInvalid:         return "c2-prologue-invalid";
    case AccelLateBindVerdict::kD2PrologueInvalid:         return "d2-prologue-invalid";
    case AccelLateBindVerdict::kNonVirtualPrologueInvalid: return "nonvirtual-prologue-invalid";
    case AccelLateBindVerdict::kSynthBufferInvalid:        return "synth-buffer-invalid";
    case AccelLateBindVerdict::kGateCompareFailed:         return "gate-compare-failed";
    case AccelLateBindVerdict::kVtablePureMismatch:        return "vtable-pure-mismatch";
    case AccelLateBindVerdict::kMetaClassRegFailed:        return "metaclass-reg-failed";
    case AccelLateBindVerdict::kSysKcIoFailed:             return "syskc-io-failed";
    case AccelLateBindVerdict::kSymbolResolutionFailed:    return "symbol-resolution-failed";
    case AccelLateBindVerdict::kLayoutUnverified:          return "layout-unverified";
    case AccelLateBindVerdict::kLayoutMismatch:            return "layout-mismatch";
    case AccelLateBindVerdict::kWaitingSysKC:              return "waiting-syskc";
    case AccelLateBindVerdict::kTimedOut:                  return "timeout";
    }
    return "unknown";
}

constexpr uint32_t kDeferredTimeoutMs    = 45000u;
constexpr uint32_t kRetryPollMs          = 500u;
constexpr uint32_t kDemandLoadIntervalMs = 2000u;

// Only transient boot-order readiness errors may retry; every slide, UUID,
// class-size, vtable, prologue, and gate_compare mismatch fails closed immediately.
inline bool is_retryable_verdict(AccelLateBindVerdict v) {
    return v == AccelLateBindVerdict::kSymbolResolutionFailed ||
           v == AccelLateBindVerdict::kSysKcIoFailed;
}

enum class AccelRetryAction : uint8_t {
    kDone = 0,
    kRetry,
    kTimeout,
    kFailClosed,
};

struct AccelRetryDecision {
    AccelRetryAction     action            { AccelRetryAction::kFailClosed };
    AccelLateBindVerdict terminalVerdict   { AccelLateBindVerdict::kDisabled };
    uint32_t             sleepMs           { 0u };
    bool                 requestDemandLoad { false };
};

inline AccelRetryDecision evaluate_retry_step(AccelLateBindVerdict attemptVerdict,
                                              uint32_t elapsedMs,
                                              uint32_t lastDemandLoadMs,
                                              bool gfxJustArrived,
                                              uint32_t timeoutMs = kDeferredTimeoutMs,
                                              uint32_t pollMs = kRetryPollMs,
                                              uint32_t demandIntervalMs = kDemandLoadIntervalMs) {
    if (attemptVerdict == AccelLateBindVerdict::kOk) {
        return { AccelRetryAction::kDone, AccelLateBindVerdict::kOk, 0u, false };
    }
    if (!is_retryable_verdict(attemptVerdict)) {
        return { AccelRetryAction::kFailClosed, attemptVerdict, 0u, false };
    }
    if (elapsedMs >= timeoutMs) {
        return { AccelRetryAction::kTimeout, AccelLateBindVerdict::kTimedOut, 0u, false };
    }
    const uint32_t rem = timeoutMs - elapsedMs;
    const uint32_t sleepMs = (rem < pollMs) ? rem : pollMs;
    const bool cadenceDue = (elapsedMs >= lastDemandLoadMs) && ((elapsedMs - lastDemandLoadMs) >= demandIntervalMs);
    return { AccelRetryAction::kRetry, AccelLateBindVerdict::kWaitingSysKC, sleepMs, gfxJustArrived || cadenceDue };
}

// Opt-in activation honoring both garnet-aux=0 and garnet-bootkc=0 kill switches.
inline bool bootkc_accel_enabled(bool compiledLateBind, bool auxOn,
                                 bool bootkcArgPresent, uint32_t bootkcArgValue) {
    if (!auxOn) return false;
    if (bootkcArgPresent && bootkcArgValue == 0u) return false;
    return compiledLateBind || (bootkcArgPresent && bootkcArgValue != 0u);
}

// Optional BootKC IOReport tier: disabled by garnet-aux=0 or garnet-ioreport=0, or
// gracefully skipped when optional IOReport symbols/prologues/slots are absent.
inline bool bootkc_ioreport_active(bool auxOn, bool ioreportArgPresent, uint32_t ioreportArgVal,
                                   bool symsOk, bool prologuesOk, bool slotsOk) {
    return auxOn && garnetaccel::ioreport_enabled(ioreportArgPresent, ioreportArgVal) &&
           symsOk && prologuesOk && slotsOk;
}

inline bool is_valid_syskc_disk_addr(uint64_t addr) {
    return (addr > 0ULL && addr < kMaxSysKCFileBytes) || (addr >= kKernelCanonicalMin);
}

inline bool valid_prologue(const uint8_t bytes[8], uint64_t addr, uint64_t textLo, uint64_t textHi) {
    if (!bytes || addr < kKernelCanonicalMin || textHi <= textLo || addr < textLo || addr >= textHi) {
        return false;
    }
    const uint8_t *p = bytes;
    if (p[0] == 0xF3u && p[1] == 0x0Fu && p[2] == 0x1Eu && p[3] == 0xFAu) {
        p += 4u;
    }
    return p[0] == 0x55u && p[1] == 0x48u &&
           ((p[2] == 0x89u && p[3] == 0xE5u) ||
            (p[2] == 0x8Bu && p[3] == 0xECu));
}

// ---- Freestanding Mach-O MH_FILESET / LC_SYMTAB helpers for SystemKernelExtensions.kc ----

inline uint32_t read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t read_le64(const uint8_t *p) {
    return static_cast<uint64_t>(read_le32(p))
         | (static_cast<uint64_t>(read_le32(p + 4)) << 32);
}

constexpr size_t kInitConfigScanBytes = 64u;

struct AccelConfigOffsetEvidence {
    bool     hasTable   { false };
    uint32_t tableOff   { 0u };
    bool     hasDerived { false };
    uint32_t derivedOff { 0u };
};

enum class ConfigOffsetDecision : uint8_t {
    kOk = 0,
    kFailClosed,
};

// Parse-only scan of the first 64 bytes of IOGraphicsAccelerator2::initializeConfigStructure
// to extract the first [rdi + disp32] (or add rdi, imm32) embedded IOAccelConfig offset.
inline bool derive_config_offset_from_code(const uint8_t *code, size_t len, uint32_t &outOffset) {
    outOffset = 0u;
    if (!code || len < 7u) return false;
    const size_t scanLen = (len < kInitConfigScanBytes) ? len : kInitConfigScanBytes;

    auto acceptDisp = [&](uint32_t disp) -> bool {
        if (disp < 0x100u || disp >= kMaxParentClassSize || (disp & 7u) != 0u) {
            return false;
        }
        outOffset = disp;
        return true;
    };

    size_t i = 0u;
    if (scanLen >= 4u && code[0] == 0xF3u && code[1] == 0x0Fu && code[2] == 0x1Eu && code[3] == 0xFAu) {
        i = 4u; // optional endbr64 prefix
    }

    while (i < scanLen) {
        const uint8_t b0 = code[i];

        // REX.W (0x48) or REX.WR (0x4C) with REX.B=0 so rm==7 strictly selects rdi (not r15).
        if ((b0 == 0x48u || b0 == 0x4Cu) && i + 7u <= scanLen) {
            const uint8_t op = code[i + 1u];
            const uint8_t modrm = code[i + 2u];
            if ((op == 0x8Du || op == 0x89u || op == 0x8Bu) && (modrm & 0xC7u) == 0x87u) {
                if (acceptDisp(read_le32(code + i + 3u))) return true;
                i += 7u;
                continue;
            }
            if (b0 == 0x48u && op == 0x81u && modrm == 0xC7u) {
                // add rdi, imm32
                if (acceptDisp(read_le32(code + i + 3u))) return true;
                i += 7u;
                continue;
            }
            if (b0 == 0x48u && op == 0xC7u && modrm == 0x87u && i + 11u <= scanLen) {
                // mov qword ptr [rdi + disp32], imm32
                if (acceptDisp(read_le32(code + i + 3u))) return true;
                i += 11u;
                continue;
            }
        }

        // mov dword ptr [rdi + disp32], imm32
        if (b0 == 0xC7u && i + 10u <= scanLen && code[i + 1u] == 0x87u) {
            if (acceptDisp(read_le32(code + i + 2u))) return true;
            i += 10u;
            continue;
        }

        // movups/movaps [rdi + disp32], xmm
        if (b0 == 0x0Fu && i + 7u <= scanLen &&
            (code[i + 1u] == 0x11u || code[i + 1u] == 0x29u) &&
            (code[i + 2u] & 0xC7u) == 0x87u) {
            if (acceptDisp(read_le32(code + i + 3u))) return true;
            i += 7u;
            continue;
        }

        ++i;
    }
    return false;
}

// Reconcile table and code-derived IOAccelConfig offset evidence before writing +0xc88.
// Known verified builds require the table offset (and any derived offset) to match
// kIOAccelConfigOffset. Dynamic KC mode strictly requires code-derived confirmation
// plus the verified IOGraphicsAccelerator2 parent class size.
inline ConfigOffsetDecision reconcile_accel_config_offset(const AccelConfigOffsetEvidence &ev,
                                                          uint32_t liveParentSize,
                                                          bool isDynamicMode) {
    if (liveParentSize != kIOGraphicsAccel2VerifiedParentSize) {
        return ConfigOffsetDecision::kFailClosed;
    }
    if (isDynamicMode || !ev.hasTable) {
        return (ev.hasDerived && ev.derivedOff == kIOAccelConfigOffset)
            ? ConfigOffsetDecision::kOk
            : ConfigOffsetDecision::kFailClosed;
    }
    if (ev.tableOff != kIOAccelConfigOffset) {
        return ConfigOffsetDecision::kFailClosed;
    }
    if (ev.hasDerived && ev.derivedOff != kIOAccelConfigOffset) {
        return ConfigOffsetDecision::kFailClosed;
    }
    return ConfigOffsetDecision::kOk;
}

inline bool cstr_equals_bounded(const uint8_t *buf, size_t maxLen, const char *target) {
    if (!buf || !target) return false;
    size_t i = 0u;
    while (i < maxLen && target[i] != '\0') {
        if (buf[i] != static_cast<uint8_t>(target[i])) return false;
        ++i;
    }
    if (target[i] != '\0') return false;
    return (i == maxLen) || (buf[i] == 0u);
}

struct FilesetEntrySlice {
    uint64_t vmaddr  { 0ULL };
    uint64_t fileoff { 0ULL };
};

struct SubimageMeta {
    uint8_t  uuid[16]   {};
    bool     hasUuid    { false };
    uint32_t symoff     { 0u };
    uint32_t nsyms      { 0u };
    uint32_t stroff     { 0u };
    uint32_t strsize    { 0u };
    bool     hasSymtab  { false };
    uint64_t textVmAddr { 0ULL };
    uint64_t textVmSize { 0ULL };
    bool     hasTextSeg { false };
};

struct SymbolQuery {
    const char *name     { nullptr };
    uint64_t    diskAddr { 0ULL };
    bool        found    { false };
};

inline bool parse_fileset_entry(const uint8_t *hdrBuf, size_t hdrLen,
                                uint64_t fileSize, const char *targetBundleID,
                                FilesetEntrySlice &out) {
    out = FilesetEntrySlice {};
    if (!hdrBuf || !targetBundleID || hdrLen < 32u || fileSize < 32u || fileSize > kMaxSysKCFileBytes) {
        return false;
    }
    if (read_le32(hdrBuf + 0u) != kMachMagic64 ||
        read_le32(hdrBuf + 4u) != kCpuTypeX86_64 ||
        read_le32(hdrBuf + 12u) != kFileTypeFileset) {
        return false;
    }
    const uint32_t ncmds = read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = read_le32(hdrBuf + 20u);
    if (ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u ||
        32ULL + static_cast<uint64_t>(sizeofcmds) > fileSize) {
        return false;
    }
    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return false;
        const uint32_t cmd = read_le32(hdrBuf + off);
        const uint32_t cmdsize = read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) return false;
        if (cmd == kLcFilesetEntry && cmdsize >= 32u) {
            const uint64_t vmaddr = read_le64(hdrBuf + off + 8u);
            const uint64_t fileoff = read_le64(hdrBuf + off + 16u);
            const uint32_t nameOff = read_le32(hdrBuf + off + 24u);
            if (nameOff >= 24u && nameOff < cmdsize &&
                cstr_equals_bounded(hdrBuf + off + nameOff, static_cast<size_t>(cmdsize - nameOff), targetBundleID)) {
                if (fileoff + 32ULL > fileSize || !is_valid_syskc_disk_addr(vmaddr)) return false;
                out.vmaddr = vmaddr;
                out.fileoff = fileoff;
                return true;
            }
        }
        off += static_cast<size_t>(cmdsize);
    }
    return false;
}

inline bool parse_subimage_meta(const uint8_t *hdrBuf, size_t hdrLen,
                                uint64_t fileSize, bool requireSymtab,
                                SubimageMeta &out) {
    out = SubimageMeta {};
    if (!hdrBuf || hdrLen < 32u) return false;
    const uint32_t magic = read_le32(hdrBuf + 0u);
    const uint32_t cputype = read_le32(hdrBuf + 4u);
    const uint32_t filetype = read_le32(hdrBuf + 12u);
    const uint32_t ncmds = read_le32(hdrBuf + 16u);
    const uint32_t sizeofcmds = read_le32(hdrBuf + 20u);
    if (magic != kMachMagic64 || cputype != kCpuTypeX86_64 ||
        (filetype != kFileTypeKextBundle && filetype != kFileTypeFileset) ||
        ncmds == 0u || sizeofcmds < 8u || sizeofcmds > hdrLen - 32u) {
        return false;
    }
    size_t off = 32u;
    const size_t end = 32u + static_cast<size_t>(sizeofcmds);
    for (uint32_t i = 0u; i < ncmds; ++i) {
        if (off + 8u > end) return false;
        const uint32_t cmd = read_le32(hdrBuf + off);
        const uint32_t cmdsize = read_le32(hdrBuf + off + 4u);
        if (cmdsize < 8u || cmdsize > end - off) return false;
        if (cmd == kLcUuid && cmdsize >= 24u) {
            memcpy(out.uuid, hdrBuf + off + 8u, 16u);
            out.hasUuid = true;
        } else if (cmd == kLcSymtab && cmdsize >= 24u) {
            const uint32_t symoff = read_le32(hdrBuf + off + 8u);
            const uint32_t nsyms = read_le32(hdrBuf + off + 12u);
            const uint32_t stroff = read_le32(hdrBuf + off + 16u);
            const uint32_t strsize = read_le32(hdrBuf + off + 20u);
            if (nsyms > 0u && nsyms <= kMaxSymtabEntries && strsize > 0u && strsize <= kMaxStrtabBytes) {
                const uint64_t symEnd = static_cast<uint64_t>(symoff) + static_cast<uint64_t>(nsyms) * 16ULL;
                const uint64_t strEnd = static_cast<uint64_t>(stroff) + static_cast<uint64_t>(strsize);
                if (fileSize == 0ULL || (symEnd <= fileSize && strEnd <= fileSize)) {
                    out.symoff = symoff;
                    out.nsyms = nsyms;
                    out.stroff = stroff;
                    out.strsize = strsize;
                    out.hasSymtab = true;
                }
            }
        } else if (cmd == kLcSegment64 && cmdsize >= 72u) {
            const uint8_t *segName = hdrBuf + off + 8u;
            if (cstr_equals_bounded(segName, 16u, "__TEXT") ||
                cstr_equals_bounded(segName, 16u, "__TEXT_EXEC")) {
                const uint64_t vmaddr = read_le64(hdrBuf + off + 24u);
                const uint64_t vmsize = read_le64(hdrBuf + off + 32u);
                if (vmsize > 0ULL && is_valid_syskc_disk_addr(vmaddr) &&
                    (!out.hasTextSeg || cstr_equals_bounded(segName, 16u, "__TEXT_EXEC"))) {
                    out.textVmAddr = vmaddr;
                    out.textVmSize = vmsize;
                    out.hasTextSeg = true;
                }
            }
        }
        off += static_cast<size_t>(cmdsize);
    }
    return out.hasUuid && out.hasTextSeg && (!requireSymtab || out.hasSymtab);
}

inline bool resolve_symtab_queries(const uint8_t *nlistBuf, uint32_t nsyms,
                                   const uint8_t *strBuf, uint32_t strsize,
                                   SymbolQuery *queries, uint32_t nQueries) {
    if (!nlistBuf || !strBuf || !queries || nQueries == 0u ||
        nsyms == 0u || nsyms > kMaxSymtabEntries || strsize == 0u || strsize > kMaxStrtabBytes) {
        return false;
    }
    uint32_t remaining = 0u;
    for (uint32_t q = 0u; q < nQueries; ++q) {
        queries[q].diskAddr = 0ULL;
        queries[q].found = false;
        if (queries[q].name && queries[q].name[0] != '\0') ++remaining;
    }
    if (remaining == 0u) return false;
    for (uint32_t i = 0u; i < nsyms && remaining > 0u; ++i) {
        const uint8_t *ent = nlistBuf + static_cast<size_t>(i) * 16u;
        const uint32_t strx = read_le32(ent + 0u);
        const uint8_t ntype = ent[4u];
        const uint64_t nval = read_le64(ent + 8u);
        if ((ntype & 0xE0u) != 0u || (ntype & 0x0Eu) == 0u) continue;
        if (strx >= strsize || !is_valid_syskc_disk_addr(nval)) continue;
        const size_t avail = static_cast<size_t>(strsize - strx);
        for (uint32_t q = 0u; q < nQueries; ++q) {
            if (queries[q].found || !queries[q].name) continue;
            if (cstr_equals_bounded(strBuf + strx, avail, queries[q].name)) {
                queries[q].diskAddr = nval;
                queries[q].found = true;
                --remaining;
                break;
            }
        }
    }
    return remaining == 0u;
}

inline bool verify_dual_anchor_slide(uint64_t liveGfxMeta, uint64_t diskGfxMeta,
                                     uint64_t liveAccMeta, uint64_t diskAccMeta,
                                     uint64_t &outSlide) {
    outSlide = 0ULL;
    if (liveGfxMeta < kKernelCanonicalMin || !is_valid_syskc_disk_addr(diskGfxMeta) ||
        liveAccMeta < kKernelCanonicalMin || !is_valid_syskc_disk_addr(diskAccMeta)) {
        return false;
    }
    const uint64_t sGfx = liveGfxMeta - diskGfxMeta;
    const uint64_t sAcc = liveAccMeta - diskAccMeta;
    if (sGfx != sAcc || (sGfx & kPageMask) != 0ULL) return false;
    outSlide = sGfx;
    return true;
}

inline bool verify_live_uuid(const uint8_t a[16], const uint8_t b[16]) {
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0u; i < 16u; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0u;
}

inline bool resolve_vtable_slot_by_symbol(const uint8_t *nlistBuf, uint32_t nsyms,
                                          const uint8_t *strBuf, uint32_t strsize,
                                          uint64_t slide,
                                          const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                          const char *symName, uint16_t &outSlot) {
    outSlot = 0u;
    if (!liveVtWithHdr || !symName || nslots == 0u || nslots > kMaxClassSlots) return false;
    SymbolQuery q[1] = { { symName, 0ULL, false } };
    if (!resolve_symtab_queries(nlistBuf, nsyms, strBuf, strsize, q, 1u)) return false;
    const uint64_t target = q[0].diskAddr + slide;
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    uint32_t matches = 0u;
    for (uint32_t s = 0u; s < nslots; ++s) {
        if (static_cast<uint64_t>(slots[s]) == target) {
            outSlot = static_cast<uint16_t>(s);
            ++matches;
        }
    }
    return matches == 1u;
}

// Resolve a vtable slot by LC_SYMTAB symbol. Under dynamic KC discovery (unrecognized
// macOS build), fail closed whenever symbol resolution misses instead of falling back
// to verified-table slot indices or delta arithmetic.
inline bool resolve_vtable_slot_checked(const uint8_t *nlistBuf, uint32_t nsyms,
                                        const uint8_t *strBuf, uint32_t strsize,
                                        uint64_t slide,
                                        const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                        const char *symName,
                                        bool fromDynamicDiscovery,
                                        int32_t verifiedFallbackSlot,
                                        uint16_t &outSlot) {
    outSlot = 0u;
    if (nlistBuf && strBuf && resolve_vtable_slot_by_symbol(
            nlistBuf, nsyms, strBuf, strsize, slide, liveVtWithHdr, nslots, symName, outSlot)) {
        return true;
    }
    if (fromDynamicDiscovery) return false;
    if (verifiedFallbackSlot < 0 || static_cast<uint32_t>(verifiedFallbackSlot) >= nslots) {
        return false;
    }
    outSlot = static_cast<uint16_t>(verifiedFallbackSlot);
    return true;
}

struct FbCursorSlots {
    bool     available      { false };
    uint16_t convertCursor  { 0u };
    uint16_t setCursorImage { 0u };
    uint16_t setCursorState { 0u };
};

// Dynamically resolve IOFramebuffer cursor vtable slots strictly by LC_SYMTAB symbol
// lookup (zero guessed slot indices). Fails closed (available=false) if any symbol is
// missing, ambiguous, out of range, or collides with another resolved cursor slot.
inline FbCursorSlots resolve_fb_cursor_slots(const uint8_t *gfxNl, uint32_t gfxNsyms,
                                             const uint8_t *gfxStr, uint32_t gfxStrSize,
                                             uint64_t slide,
                                             const uintptr_t *liveFbVtWithHdr,
                                             uint32_t fbNSlots) {
    FbCursorSlots out {};
    if (!gfxNl || !gfxStr || !liveFbVtWithHdr || fbNSlots == 0u || fbNSlots > kMaxClassSlots) {
        return out;
    }
    uint16_t conv = 0u, setImg = 0u, setSt = 0u;
    if (!resolve_vtable_slot_by_symbol(gfxNl, gfxNsyms, gfxStr, gfxStrSize, slide,
                                       liveFbVtWithHdr, fbNSlots,
                                       kSymIOFramebufferConvertCursor, conv) ||
        !resolve_vtable_slot_by_symbol(gfxNl, gfxNsyms, gfxStr, gfxStrSize, slide,
                                       liveFbVtWithHdr, fbNSlots,
                                       kSymIOFramebufferSetCursorImage, setImg) ||
        !resolve_vtable_slot_by_symbol(gfxNl, gfxNsyms, gfxStr, gfxStrSize, slide,
                                       liveFbVtWithHdr, fbNSlots,
                                       kSymIOFramebufferSetCursorState, setSt)) {
        return out;
    }
    if (conv == 0u || setImg == 0u || setSt == 0u ||
        conv == setImg || conv == setSt || setImg == setSt ||
        conv >= fbNSlots || setImg >= fbNSlots || setSt >= fbNSlots) {
        return out;
    }
    out.available      = true;
    out.convertCursor  = conv;
    out.setCursorImage = setImg;
    out.setCursorState = setSt;
    return out;
}

inline bool find_unique_pure_virtual_addr(const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                          uint64_t ownerTextLo, uint64_t ownerTextHi,
                                          uint32_t expectedPureCount, uintptr_t &outPureAddr) {
    outPureAddr = 0u;
    if (!liveVtWithHdr || nslots == 0u || nslots > kMaxClassSlots || expectedPureCount == 0u) {
        return false;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    uint32_t uniqueCandidates = 0u;
    for (uint32_t i = 0u; i < nslots; ++i) {
        const uintptr_t cand = slots[i];
        if (cand == 0u || (static_cast<uint64_t>(cand) >= ownerTextLo && static_cast<uint64_t>(cand) < ownerTextHi)) {
            continue;
        }
        bool seenEarlier = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (slots[j] == cand) { seenEarlier = true; break; }
        }
        if (seenEarlier) continue;
        uint32_t hits = 0u;
        for (uint32_t j = i; j < nslots; ++j) {
            if (slots[j] == cand) ++hits;
        }
        if (hits == expectedPureCount) {
            outPureAddr = cand;
            ++uniqueCandidates;
        }
    }
    return uniqueCandidates == 1u && outPureAddr != 0u;
}

inline bool discover_pure_virtual_slots(const uintptr_t *liveVtWithHdr, uint32_t nslots,
                                        uintptr_t pureVirtualAddr, uint16_t *outSlots,
                                        uint32_t maxOut, uint32_t &outCount) {
    outCount = 0u;
    if (!liveVtWithHdr || nslots == 0u || nslots > kMaxClassSlots || pureVirtualAddr == 0u) {
        return false;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t i = 0u; i < nslots; ++i) {
        if (slots[i] == pureVirtualAddr) {
            if (!outSlots || outCount >= maxOut) return false;
            outSlots[outCount++] = static_cast<uint16_t>(i);
        }
    }
    return true;
}

struct ObservedClassBinding {
    uint32_t         liveClassSize  { 0u };
    const uintptr_t *liveVtWithHdr  { nullptr };
    uint64_t         c2Addr         { 0ULL };
    uint8_t          c2Prologue[8]  {};
    uint64_t         d2Addr         { 0ULL };
    uint8_t          d2Prologue[8]  {};
    uintptr_t       *synthVtWithHdr { nullptr };
    size_t           synthCapPtrs   { 0u };
    const uint16_t  *overrideSlots  { nullptr };
    const uintptr_t *overrideFns    { nullptr };
    uint32_t         numOverrides   { 0u };
};

struct NonVirtualFnCheck {
    uint64_t liveAddr    { 0ULL };
    uint8_t  prologue[8] {};
};

struct AccelResolvedLayout {
    bool                  valid                { false };
    bool                  fromDynamicDiscovery { false };
    bool                  hasMatchedBuild      { false };
    MacOSBuildId          matchedBuild         {};
    uint32_t              totalSlots           { 0u };
    AccelBuildClassLayout classes[kAccelClassCount] {};
};

struct AccelLateBindReport {
    AccelLateBindVerdict verdict           { AccelLateBindVerdict::kOk };
    bool                 readyToRegister   { false };
    uint32_t             failingClassIdx   { 0u };
    uint32_t             failingSlot       { 0u };
    uint32_t             classesVerified   { 0u };
    uint32_t             totalSlotsChecked { 0u };
    garnetaccel::GateVerdict gateVerdict   { garnetaccel::kGateOk };
};

inline AccelLateBindVerdict measure_live_vtable_slots(const uintptr_t *liveVtWithHdr,
                                                      uint32_t &outNSlots) {
    outNSlots = 0u;
    if (!liveVtWithHdr || liveVtWithHdr[0] != 0u || liveVtWithHdr[1] != 0u) {
        return AccelLateBindVerdict::kVtableBadHeader;
    }
    const uintptr_t *slots = liveVtWithHdr + kVtableHeaderPtrs;
    for (uint32_t s = 0u; s <= kMaxClassSlots; ++s) {
        if (slots[s] == 0u) {
            if (s < kMinClassSlots) return AccelLateBindVerdict::kVtableNullOrTruncated;
            outNSlots = s;
            return AccelLateBindVerdict::kOk;
        }
        if (static_cast<uint64_t>(slots[s]) < kKernelCanonicalMin) {
            return AccelLateBindVerdict::kNonCanonicalSlot;
        }
    }
    return AccelLateBindVerdict::kVtableExtended;
}

// Match observed 14-class live sizes & measured vtable lengths against the verified
// multi-build table (25G83, 25G332); when allowDynamicDiscovery is true (backed by
// SystemKernelExtensions.kc LC_SYMTAB + slide/UUID proof), accept any structurally
// valid macOS 26.x layout dynamically. Fails closed otherwise.
inline AccelLateBindVerdict resolve_15_class_layout(const ObservedClassBinding bindings[kAccelClassCount],
                                                    bool allowDynamicDiscovery,
                                                    AccelResolvedLayout &out) {
    out = AccelResolvedLayout {};
    uint32_t measuredSlots[kAccelClassCount] {};
    uint32_t sumSlots = 0u;

    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const uint32_t sz = bindings[c].liveClassSize;
        if (sz < kMinParentClassSize || sz > kMaxParentClassSize || (sz & 7u) != 0u) {
            return AccelLateBindVerdict::kClassSizeMismatch;
        }
        const AccelLateBindVerdict mv = measure_live_vtable_slots(bindings[c].liveVtWithHdr, measuredSlots[c]);
        if (mv != AccelLateBindVerdict::kOk) return mv;
        sumSlots += measuredSlots[c];
    }

    // 1. Check verified multi-build table first (25G83, 25G332).
    for (uint32_t b = 0u; b < kVerifiedBuildLayoutCount; ++b) {
        const AccelBuildLayout &lay = kVerifiedBuildLayouts[b];
        if (lay.totalSlots != sumSlots) continue;
        bool exact = true;
        for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
            if (bindings[c].liveClassSize != lay.classes[c].parentSize ||
                measuredSlots[c] != lay.classes[c].nSlots) {
                exact = false;
                break;
            }
        }
        if (exact) {
            out.valid = true;
            out.fromDynamicDiscovery = false;
            out.hasMatchedBuild = true;
            out.matchedBuild = lay.build;
            out.totalSlots = lay.totalSlots;
            for (uint32_t c = 0u; c < kAccelClassCount; ++c) out.classes[c] = lay.classes[c];
            return AccelLateBindVerdict::kOk;
        }
    }

    // 2. Dynamic KC layout discovery path for arbitrary macOS 26.x builds.
    // Fail closed if IOGraphicsAccelerator2 (class 0) size drifted, because
    // late_accel_probe populates IOAccelConfig at fixed offset +0xc88.
    if (!allowDynamicDiscovery) {
        return AccelLateBindVerdict::kLayoutUnverified;
    }
    if (bindings[0].liveClassSize != kIOGraphicsAccel2VerifiedParentSize) {
        return AccelLateBindVerdict::kClassSizeMismatch;
    }
    out.valid = true;
    out.fromDynamicDiscovery = true;
    out.hasMatchedBuild = false;
    out.matchedBuild = MacOSBuildId {};
    out.totalSlots = sumSlots;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        out.classes[c].parentSize = bindings[c].liveClassSize;
        out.classes[c].nSlots = measuredSlots[c];
        out.classes[c].pureSlots = kAccel15ClassSpecs[c].expectedPureSlots;
    }
    return AccelLateBindVerdict::kOk;
}

// Fail-closed 15-class structural verification + runtime vtable synthesis +
// garnetaccel::gate_compare() parity check against a resolved layout.
inline AccelLateBindReport verify_and_synthesize_all_15_classes_for_layout(
    bool slideVerified,
    bool uuidVerified,
    uint64_t accTextLo, uint64_t accTextHi,
    uint64_t gfxTextLo, uint64_t gfxTextHi,
    const NonVirtualFnCheck &initCfgFn,
    const NonVirtualFnCheck &taskInitFn,
    const ObservedClassBinding bindings[kAccelClassCount],
    const AccelResolvedLayout &layout,
    uintptr_t ownTextLo, uintptr_t ownTextHi,
    uintptr_t pureVirtualAddr = 0u) {

    AccelLateBindReport rep {};
    if (!layout.valid || layout.totalSlots == 0u) {
        rep.verdict = AccelLateBindVerdict::kLayoutUnverified;
        return rep;
    }
    if (!slideVerified) {
        rep.verdict = AccelLateBindVerdict::kSlideMismatch;
        return rep;
    }
    if (!uuidVerified) {
        rep.verdict = AccelLateBindVerdict::kUuidMismatch;
        return rep;
    }
    if (!valid_prologue(initCfgFn.prologue, initCfgFn.liveAddr, accTextLo, accTextHi) ||
        !valid_prologue(taskInitFn.prologue, taskInitFn.liveAddr, accTextLo, accTextHi)) {
        rep.verdict = AccelLateBindVerdict::kNonVirtualPrologueInvalid;
        return rep;
    }

    uint32_t expectedTotal = 0u;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) {
        const AccelClassSpec &spec = kAccel15ClassSpecs[c];
        const AccelBuildClassLayout &clsLay = layout.classes[c];
        const ObservedClassBinding &obs = bindings[c];
        const uint64_t textLo = (spec.owner == kOwnerIOAccel2) ? accTextLo : gfxTextLo;
        const uint64_t textHi = (spec.owner == kOwnerIOAccel2) ? accTextHi : gfxTextHi;

        if (clsLay.nSlots == 0u || clsLay.nSlots > kMaxClassSlots) {
            rep.verdict = AccelLateBindVerdict::kLayoutUnverified;
            rep.failingClassIdx = c;
            return rep;
        }
        expectedTotal += clsLay.nSlots;

        if (!garnetaccel::size_ok(obs.liveClassSize, clsLay.parentSize)) {
            rep.verdict = AccelLateBindVerdict::kClassSizeMismatch;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!valid_prologue(obs.c2Prologue, obs.c2Addr, textLo, textHi)) {
            rep.verdict = AccelLateBindVerdict::kC2PrologueInvalid;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!valid_prologue(obs.d2Prologue, obs.d2Addr, textLo, textHi)) {
            rep.verdict = AccelLateBindVerdict::kD2PrologueInvalid;
            rep.failingClassIdx = c;
            return rep;
        }
        if (!obs.liveVtWithHdr || obs.liveVtWithHdr[0] != 0u || obs.liveVtWithHdr[1] != 0u) {
            rep.verdict = AccelLateBindVerdict::kVtableBadHeader;
            rep.failingClassIdx = c;
            return rep;
        }
        const uintptr_t *famSlots = obs.liveVtWithHdr + kVtableHeaderPtrs;
        for (uint32_t s = 0u; s < clsLay.nSlots; ++s) {
            if (famSlots[s] == 0u) {
                rep.verdict = AccelLateBindVerdict::kVtableNullOrTruncated;
                rep.failingClassIdx = c;
                rep.failingSlot = s;
                return rep;
            }
            if (static_cast<uint64_t>(famSlots[s]) < kKernelCanonicalMin) {
                rep.verdict = AccelLateBindVerdict::kNonCanonicalSlot;
                rep.failingClassIdx = c;
                rep.failingSlot = s;
                return rep;
            }
        }
        if (famSlots[clsLay.nSlots] != 0u) {
            rep.verdict = AccelLateBindVerdict::kVtableExtended;
            rep.failingClassIdx = c;
            rep.failingSlot = clsLay.nSlots;
            return rep;
        }

        if (pureVirtualAddr != 0u) {
            uint32_t pureCount = 0u;
            for (uint32_t s = 0u; s < clsLay.nSlots; ++s) {
                if (famSlots[s] == pureVirtualAddr) ++pureCount;
            }
            if (pureCount != clsLay.pureSlots) {
                rep.verdict = AccelLateBindVerdict::kVtablePureMismatch;
                rep.failingClassIdx = c;
                rep.failingSlot = pureCount;
                return rep;
            }
        }

        const size_t needPtrs = static_cast<size_t>(clsLay.nSlots) + kVtableHeaderPtrs + 1u;
        if (!obs.synthVtWithHdr || obs.synthCapPtrs < needPtrs ||
            (obs.numOverrides > 0u && (!obs.overrideSlots || !obs.overrideFns))) {
            rep.verdict = AccelLateBindVerdict::kSynthBufferInvalid;
            rep.failingClassIdx = c;
            return rep;
        }

        // Clone parent vtable (header + slots) + trailing zero terminator, then patch overrides.
        memcpy(obs.synthVtWithHdr, obs.liveVtWithHdr,
               (static_cast<size_t>(clsLay.nSlots) + kVtableHeaderPtrs) * sizeof(uintptr_t));
        obs.synthVtWithHdr[kVtableHeaderPtrs + clsLay.nSlots] = 0u;
        for (uint32_t k = 0u; k < obs.numOverrides; ++k) {
            const uint16_t slot = obs.overrideSlots[k];
            if (slot >= clsLay.nSlots) {
                rep.verdict = AccelLateBindVerdict::kGateCompareFailed;
                rep.failingClassIdx = c;
                rep.failingSlot = slot;
                return rep;
            }
            for (uint32_t prev = 0u; prev < k; ++prev) {
                if (obs.overrideSlots[prev] == slot) {
                    rep.verdict = AccelLateBindVerdict::kGateCompareFailed;
                    rep.failingClassIdx = c;
                    rep.failingSlot = slot;
                    return rep;
                }
            }
            obs.synthVtWithHdr[kVtableHeaderPtrs + slot] = obs.overrideFns[k];
        }

        if (pureVirtualAddr != 0u) {
            const uintptr_t *synthSlots = obs.synthVtWithHdr + kVtableHeaderPtrs;
            for (uint32_t s = 0u; s < clsLay.nSlots; ++s) {
                if (synthSlots[s] == pureVirtualAddr) {
                    rep.verdict = AccelLateBindVerdict::kVtablePureMismatch;
                    rep.failingClassIdx = c;
                    rep.failingSlot = s;
                    return rep;
                }
            }
        }

        // Run the exact same garnetaccel::gate_compare() used by the AuxKC runtime layout gate.
        const garnetaccel::GateResult gr = garnetaccel::gate_compare(
            obs.synthVtWithHdr + kVtableHeaderPtrs,
            famSlots,
            clsLay.nSlots,
            obs.overrideSlots,
            obs.numOverrides,
            ownTextLo,
            ownTextHi);
        if (gr.v != garnetaccel::kGateOk) {
            rep.verdict = AccelLateBindVerdict::kGateCompareFailed;
            rep.failingClassIdx = c;
            rep.failingSlot = gr.slot;
            rep.gateVerdict = gr.v;
            return rep;
        }

        rep.classesVerified += 1u;
        rep.totalSlotsChecked += gr.compared;
    }

    if (expectedTotal != layout.totalSlots) {
        rep.verdict = AccelLateBindVerdict::kLayoutUnverified;
        return rep;
    }
    rep.verdict = AccelLateBindVerdict::kOk;
    rep.readyToRegister = (rep.classesVerified == kAccelClassCount) &&
                          (rep.totalSlotsChecked == layout.totalSlots);
    return rep;
}

// Convenience wrapper verifying against the latest verified fallback layout in the table.
inline AccelLateBindReport verify_and_synthesize_all_15_classes(
    bool slideVerified,
    bool uuidVerified,
    uint64_t accTextLo, uint64_t accTextHi,
    uint64_t gfxTextLo, uint64_t gfxTextHi,
    const NonVirtualFnCheck &initCfgFn,
    const NonVirtualFnCheck &taskInitFn,
    const ObservedClassBinding bindings[kAccelClassCount],
    uintptr_t ownTextLo, uintptr_t ownTextHi,
    uintptr_t pureVirtualAddr = 0u) {

    AccelResolvedLayout refLayout {};
    const AccelBuildLayout &lay = kVerifiedBuildLayouts[kVerifiedBuildLayoutCount - 1u];
    refLayout.valid = true;
    refLayout.fromDynamicDiscovery = false;
    refLayout.hasMatchedBuild = true;
    refLayout.matchedBuild = lay.build;
    refLayout.totalSlots = lay.totalSlots;
    for (uint32_t c = 0u; c < kAccelClassCount; ++c) refLayout.classes[c] = lay.classes[c];
    return verify_and_synthesize_all_15_classes_for_layout(
        slideVerified, uuidVerified,
        accTextLo, accTextHi,
        gfxTextLo, gfxTextHi,
        initCfgFn, taskInitFn,
        bindings, refLayout,
        ownTextLo, ownTextHi,
        pureVirtualAddr);
}

// Fail-closed arming gate: runtime late-binding may ONLY transition to armed == true
// after verify_and_synthesize_all_15_classes_for_layout() returns kOk + readyToRegister.
inline bool arm_latebind_from_report(const AccelLateBindReport &rep,
                                     bool &armedOut,
                                     AccelLateBindVerdict &verdictOut) {
    if (rep.verdict == AccelLateBindVerdict::kOk && rep.readyToRegister) {
        verdictOut = AccelLateBindVerdict::kOk;
        armedOut = true;
        return true;
    }
    verdictOut = (rep.verdict == AccelLateBindVerdict::kOk)
                     ? AccelLateBindVerdict::kGateCompareFailed
                     : rep.verdict;
    armedOut = false;
    return false;
}

} // namespace garnetaccel_latebind
