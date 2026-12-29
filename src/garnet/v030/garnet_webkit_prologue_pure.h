// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Adaptive WebKitMmapHook multi-prologue x86_64 decoder (macOS 15 / Darwin 24.x
// and macOS 26 / Darwin 25.x) and AMFIAnchor native-clearance auto-skip state
// machine protecting Safari WebGPU and AppleGVA VT XPC helpers.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet::v030 {

constexpr uint16_t kDarwinMacOs15Major    = 24u;
constexpr uint16_t kDarwinMacOs26Major    = 25u;
constexpr uint64_t kKextCanonicalMin      = 0xFFFFFF7F80000000ull; // x86_64 macOS KEXT __TEXT base
constexpr uint64_t kKernelCanonicalMin    = 0xFFFFFF8000000000ull; // x86_64 XNU kernel __TEXT base

constexpr size_t   kMinDetourBytes        = 14u; // FF 25 00 00 00 00 <u64 target>
constexpr size_t   kMaxPrologueBytes      = 32u;
constexpr size_t   kTrampolineCapBytes    = 64u; // >= kMaxPrologueBytes + kMinDetourBytes
constexpr int32_t  kVmProtExecute         = 0x04;

struct DarwinVersion {
    uint16_t major { 0u };
    uint16_t minor { 0u };
    uint16_t patch { 0u };
};

constexpr bool is_supported_darwin_version(DarwinVersion v) {
    return v.major == kDarwinMacOs15Major || v.major == kDarwinMacOs26Major;
}

constexpr bool is_kernel_canonical_addr(uint64_t addr) {
    return addr >= kKernelCanonicalMin;
}

constexpr bool is_kext_or_kernel_addr(uint64_t addr) {
    return addr >= kKextCanonicalMin;
}

enum class PrologueProfile : uint8_t {
    kNone                  = 0u,
    kDarwin24FramePointer  = 1u,
    kDarwin25ExtendedFrame = 2u,
    kCetEndbr64Frame       = 3u,
    kPaddedEntryFrame      = 4u,
};

inline const char *prologue_profile_name(PrologueProfile p) {
    switch (p) {
    case PrologueProfile::kNone:                  return "none";
    case PrologueProfile::kDarwin24FramePointer:  return "darwin24-frame-pointer";
    case PrologueProfile::kDarwin25ExtendedFrame: return "darwin25-extended-frame";
    case PrologueProfile::kCetEndbr64Frame:       return "cet-endbr64-frame";
    case PrologueProfile::kPaddedEntryFrame:      return "padded-entry-frame";
    }
    return "unknown";
}

struct DecodedMultiPrologue {
    size_t          len            { 0u };
    uint32_t        insnCount      { 0u };
    PrologueProfile profile        { PrologueProfile::kNone };
    bool            hasEndbr64     { false };
    bool            hasLeadingPad  { false };
    bool            hasStackCanary { false };
    uint8_t         bytes[kMaxPrologueBytes] {};
};

namespace detail {

inline void write_le64(uint8_t *p, uint64_t v) {
    for (size_t i = 0u; i < 8u; ++i) {
        p[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
    }
}

inline uint64_t read_le64(const uint8_t *p) {
    uint64_t v = 0ull;
    for (size_t i = 0u; i < 8u; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8u);
    }
    return v;
}

inline void copy_bytes(uint8_t *dst, const uint8_t *src, size_t n) {
    for (size_t i = 0u; i < n; ++i) dst[i] = src[i];
}

inline bool str_has_prefix(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix != '\0') {
        if (*s != *prefix) return false;
        ++s;
        ++prefix;
    }
    return true;
}

inline bool str_equals(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

// Decode x86_64 1..9 byte canonical NOP encodings. Returns 0 if not a NOP.
inline size_t decode_nop_insn(const uint8_t *code, size_t avail, size_t pos) {
    if (pos >= avail) return 0u;
    const uint8_t b0 = code[pos];
    if (b0 == 0x90u) return 1u;
    if (b0 == 0x66u && pos + 1u < avail) {
        if (code[pos + 1u] == 0x90u) return 2u;
        if (pos + 5u < avail && code[pos + 1u] == 0x0Fu && code[pos + 2u] == 0x1Fu) {
            const uint8_t m = code[pos + 3u];
            if (m == 0x44u && code[pos + 4u] == 0x00u) return 6u;
            if (m == 0x84u && pos + 8u < avail && code[pos + 4u] == 0x00u) return 9u;
        }
        return 0u;
    }
    if (b0 == 0x0Fu && pos + 2u < avail && code[pos + 1u] == 0x1Fu) {
        const uint8_t m = code[pos + 2u];
        if (m == 0x00u) return 3u;
        if (m == 0x40u && pos + 3u < avail) return 4u;
        if (m == 0x44u && pos + 4u < avail && code[pos + 3u] == 0x00u) return 5u;
        if (m == 0x80u && pos + 6u < avail) return 7u;
        if (m == 0x84u && pos + 7u < avail && code[pos + 3u] == 0x00u) return 8u;
    }
    return 0u;
}

// Decode one position-independent ModRM operand starting at opcode byte `opPos`.
// Fail-closed: rejects RIP-relative (mod==00 && rm==5) and disp32-only SIB
// (mod==00 && rm==4 && sib.base==5).
inline size_t decode_safe_modrm_insn(const uint8_t *code, size_t avail,
                                     size_t startPos, size_t opPos,
                                     bool allowRegReg, size_t immBytes,
                                     int reqRegField = -1) {
    if (opPos + 1u >= avail) return 0u;
    const uint8_t modrm = code[opPos + 1u];
    const uint8_t mod   = (modrm >> 6) & 0x3u;
    const uint8_t reg   = (modrm >> 3) & 0x7u;
    const uint8_t rm    = modrm & 0x7u;
    if (reqRegField >= 0 && static_cast<int>(reg) != reqRegField) {
        return 0u;
    }

    size_t end = opPos + 2u;
    if (mod == 3u) {
        if (!allowRegReg) return 0u;
    } else if (mod == 0u) {
        if (rm == 5u) return 0u; // RIP-relative [rip + disp32]
        if (rm == 4u) {
            if (end >= avail) return 0u;
            const uint8_t sib = code[end++];
            if ((sib & 0x7u) == 5u) return 0u; // absolute [disp32] / [idx*s + disp32]
        }
    } else {
        if (rm == 4u) {
            if (end >= avail) return 0u;
            ++end; // SIB byte
        }
        const size_t disp = (mod == 1u) ? 1u : 4u;
        if (disp > avail - end) return 0u;
        end += disp;
    }

    if (immBytes > avail - end) return 0u;
    end += immBytes;
    return end - startPos;
}

inline size_t decode_body_insn(const uint8_t *code, size_t avail, size_t pos,
                               bool &usesExtended, bool &hasStackCanary) {
    if (pos >= avail) return 0u;

    const size_t nopLen = decode_nop_insn(code, avail, pos);
    if (nopLen != 0u) return nopLen;

    const uint8_t b0 = code[pos];

    // push r64 (50..57)
    if (b0 >= 0x50u && b0 <= 0x57u) return 1u;

    // 32-bit mov r/m32, r32 (89) or mov r32, r/m32 (8B)
    if (b0 == 0x89u || b0 == 0x8Bu) {
        return decode_safe_modrm_insn(code, avail, pos, pos, true, 0u);
    }

    // 32-bit xor reg, reg (31 / 33)
    if (b0 == 0x31u || b0 == 0x33u) {
        if (pos + 1u >= avail) return 0u;
        return ((code[pos + 1u] & 0xC0u) == 0xC0u) ? 2u : 0u;
    }

    // mov r32, imm32 (B8..BF)
    if (b0 >= 0xB8u && b0 <= 0xBFu) {
        if (pos + 5u > avail) return 0u;
        usesExtended = true;
        return 5u;
    }

    // mov r/m32, imm32 (C7 /0) — common stack local zeroing in Darwin 24/25 Clang
    if (b0 == 0xC7u) {
        const size_t len = decode_safe_modrm_insn(code, avail, pos, pos, true, 4u, 0);
        if (len != 0u) usesExtended = true;
        return len;
    }

    // GS-segment stack-canary load: mov rax, gs:[disp32] (65 48 8B 04 25 <disp32>)
    if (b0 == 0x65u) {
        if (pos + 9u <= avail &&
            code[pos + 1u] == 0x48u && code[pos + 2u] == 0x8Bu &&
            code[pos + 3u] == 0x04u && code[pos + 4u] == 0x25u) {
            hasStackCanary = true;
            usesExtended   = true;
            return 9u;
        }
        return 0u;
    }

    // REX prefix (40..4F)
    if (b0 >= 0x40u && b0 <= 0x4Fu) {
        if (pos + 1u >= avail) return 0u;
        const uint8_t b1 = code[pos + 1u];

        // REX.B push r8..r15: 41 50..57
        if (b0 == 0x41u && b1 >= 0x50u && b1 <= 0x57u) return 2u;

        // sub/and imm8, rsp: 48 83 EC/E4 imm8
        if (b0 == 0x48u && b1 == 0x83u && pos + 3u < avail &&
            (code[pos + 2u] == 0xECu || code[pos + 2u] == 0xE4u)) {
            return 4u;
        }

        // sub imm32, rsp: 48 81 EC imm32
        if (b0 == 0x48u && b1 == 0x81u && pos + 6u < avail && code[pos + 2u] == 0xECu) {
            usesExtended = true;
            return 7u;
        }

        // REX mov r/m, r (89) or mov r, r/m (8B)
        if (b1 == 0x89u || b1 == 0x8Bu) {
            return decode_safe_modrm_insn(code, avail, pos, pos + 1u, true, 0u);
        }

        // REX lea r, m (8D) — memory operand only, never RIP-relative
        if (b1 == 0x8Du) {
            return decode_safe_modrm_insn(code, avail, pos, pos + 1u, false, 0u);
        }

        // REX xor reg, reg (31 / 33)
        if (b1 == 0x31u || b1 == 0x33u) {
            if (pos + 2u >= avail) return 0u;
            return ((code[pos + 2u] & 0xC0u) == 0xC0u) ? 3u : 0u;
        }

        // REX.B mov r8d..r15d, imm32 (41 B8..BF)
        if (b0 == 0x41u && b1 >= 0xB8u && b1 <= 0xBFu) {
            if (pos + 6u > avail) return 0u;
            usesExtended = true;
            return 6u;
        }

        // REX mov r/m32|64, imm32 (40..4F C7 /0)
        if (b1 == 0xC7u) {
            const size_t len = decode_safe_modrm_insn(code, avail, pos, pos + 1u, true, 4u, 0);
            if (len != 0u) usesExtended = true;
            return len;
        }

        return 0u;
    }

    return 0u;
}

} // namespace detail

// Decode a position-independent x86_64 kernel function prologue covering at
// least kMinDetourBytes (14 B) and at most kMaxPrologueBytes (32 B) on an exact
// instruction boundary. Fails closed on branches, calls, RIP-relative operands,
// missing frame-pointer entry, or unknown opcodes.
inline bool decode_multi_prologue(const uint8_t *code, size_t avail,
                                  DarwinVersion darwin,
                                  DecodedMultiPrologue &out) {
    out = DecodedMultiPrologue {};
    if (!is_supported_darwin_version(darwin) || !code || avail < kMinDetourBytes) {
        return false;
    }
    const size_t limit = avail < kMaxPrologueBytes ? avail : kMaxPrologueBytes;

    size_t pos = 0u;
    uint32_t insns = 0u;
    bool hasEndbr64 = false;
    bool hasLeadingPad = false;
    bool usesExtended = false;
    bool hasStackCanary = false;

    // Optional CET endbr64 (F3 0F 1E FA)
    if (limit >= 4u && code[0] == 0xF3u && code[1] == 0x0Fu &&
        code[2] == 0x1Eu && code[3] == 0xFAu) {
        pos = 4u;
        ++insns;
        hasEndbr64 = true;
    }

    // Optional leading NOP padding before frame setup (patchable-function-entry)
    while (pos < limit) {
        const size_t nopLen = detail::decode_nop_insn(code, limit, pos);
        if (nopLen == 0u) break;
        pos += nopLen;
        ++insns;
        hasLeadingPad = true;
    }

    // Require SysV frame-pointer entry: push rbp (55); mov rbp, rsp (48 89 E5 / 48 8B EC)
    if (pos + 4u > limit || code[pos] != 0x55u) return false;
    const bool movRbpRsp =
        (code[pos + 1u] == 0x48u && code[pos + 2u] == 0x89u && code[pos + 3u] == 0xE5u) ||
        (code[pos + 1u] == 0x48u && code[pos + 2u] == 0x8Bu && code[pos + 3u] == 0xECu);
    if (!movRbpRsp) return false;
    pos += 4u;
    insns += 2u;

    while (pos < kMinDetourBytes) {
        const size_t insnLen = detail::decode_body_insn(code, limit, pos, usesExtended, hasStackCanary);
        if (insnLen == 0u || pos + insnLen > limit) return false;
        pos += insnLen;
        ++insns;
    }

    if (pos > kMaxPrologueBytes) return false;

    out.len            = pos;
    out.insnCount      = insns;
    out.hasEndbr64     = hasEndbr64;
    out.hasLeadingPad  = hasLeadingPad;
    out.hasStackCanary = hasStackCanary;
    if (hasEndbr64) {
        out.profile = PrologueProfile::kCetEndbr64Frame;
    } else if (hasLeadingPad) {
        out.profile = PrologueProfile::kPaddedEntryFrame;
    } else if (usesExtended || darwin.major == kDarwinMacOs26Major) {
        out.profile = PrologueProfile::kDarwin25ExtendedFrame;
    } else {
        out.profile = PrologueProfile::kDarwin24FramePointer;
    }
    detail::copy_bytes(out.bytes, code, pos);
    return true;
}

inline bool encode_detour(uint8_t *out, size_t outCap, size_t prologueLen, uint64_t hookTarget) {
    if (!out || prologueLen < kMinDetourBytes || prologueLen > kMaxPrologueBytes ||
        prologueLen > outCap || !is_kext_or_kernel_addr(hookTarget)) {
        return false;
    }
    out[0] = 0xFFu;
    out[1] = 0x25u;
    out[2] = 0x00u;
    out[3] = 0x00u;
    out[4] = 0x00u;
    out[5] = 0x00u;
    detail::write_le64(out + 6u, hookTarget);
    for (size_t i = kMinDetourBytes; i < prologueLen; ++i) {
        out[i] = 0x90u;
    }
    return true;
}

inline bool encode_trampoline(uint8_t *out, size_t outCap,
                              const DecodedMultiPrologue &p,
                              uint64_t resumeAddr, size_t &outLen) {
    outLen = 0u;
    if (!out || p.len < kMinDetourBytes || p.len > kMaxPrologueBytes ||
        !is_kernel_canonical_addr(resumeAddr)) {
        return false;
    }
    const size_t need = p.len + kMinDetourBytes;
    if (need > outCap) return false;
    detail::copy_bytes(out, p.bytes, p.len);
    out[p.len + 0u] = 0xFFu;
    out[p.len + 1u] = 0x25u;
    out[p.len + 2u] = 0x00u;
    out[p.len + 3u] = 0x00u;
    out[p.len + 4u] = 0x00u;
    out[p.len + 5u] = 0x00u;
    detail::write_le64(out + p.len + 6u, resumeAddr);
    outLen = need;
    return true;
}

// Consumer and pure v0.3.0 bundle allowlists (permits libgarnet_m2vrt.dylib
// and active Garnet bundle binaries only; retired translator dylibs fail closed).
inline bool is_webkit_consumer(const char *procName) {
    return detail::str_has_prefix(procName, "com.apple.WebKit");
}

inline bool is_applegva_vt_consumer(const char *procName) {
    if (!procName) return false;
    static constexpr const char *kAllowedVideoProcs[] = {
        "VTDecoderXPCService",
        "VTDecoderXPCServiceZonto",
        "VTDecoderXPCServ",
        "VTDecoderXPCSer",
        "VTEncoderXPCService",
        "VTEncoderXPCServiceZonto",
        "VTEncoderXPCServ",
        "VTEncoderXPCSer",
        "replayd",
    };
    for (const char *allowed : kAllowedVideoProcs) {
        if (detail::str_equals(procName, allowed)) return true;
    }
    return false;
}

inline bool is_allowlisted_garnet_bundle_binary(const char *path) {
    if (!path) return false;
    static constexpr const char *kAllowedPaths[] = {
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal",
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib",
        "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib",
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib",
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_m2vrt.dylib",
        "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnetfx.dylib",
        "/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver",
    };
    for (const char *allowed : kAllowedPaths) {
        if (detail::str_equals(path, allowed)) return true;
    }
    return false;
}

inline bool is_safe_root_binary_attrs(bool attrsValid, uint32_t fileUid, uint32_t fileMode) {
    return attrsValid && fileUid == 0u && (fileMode & 0022u) == 0u;
}

struct BootHookConfig {
    bool     webkitBootArgPresent { false };
    uint32_t webkitBootArgVal     { 1u };
    bool     gvaBootArgPresent    { false };
    uint32_t gvaBootArgVal        { 1u };
    bool     forceHookOverride    { false };
};

struct AmfiClearanceProbe {
    bool probeCompleted           { false };
    bool amfiAnchorActive         { false };
    bool bundleSignaturesValid    { false };
    bool seatbeltAllowsWebKit     { false };
    bool seatbeltAllowsVtXpc      { false };
};

enum class AdaptiveHookState : uint32_t {
    kUnprobed = 0u,
    kDisabledByBootArg,
    kUnsupportedDarwin,
    kAutoSkippedAmfiNative,
    kPendingPatch,
    kPrologueRejected,
    kArmedActive,
    kDisarmed,
};

inline const char *adaptive_hook_state_name(AdaptiveHookState s) {
    switch (s) {
    case AdaptiveHookState::kUnprobed:              return "unprobed";
    case AdaptiveHookState::kDisabledByBootArg:     return "disabled-by-boot-arg";
    case AdaptiveHookState::kUnsupportedDarwin:     return "unsupported-darwin";
    case AdaptiveHookState::kAutoSkippedAmfiNative: return "auto-skipped-amfi-native";
    case AdaptiveHookState::kPendingPatch:          return "pending-patch";
    case AdaptiveHookState::kPrologueRejected:      return "prologue-rejected";
    case AdaptiveHookState::kArmedActive:           return "armed-active";
    case AdaptiveHookState::kDisarmed:              return "disarmed";
    }
    return "unknown";
}

enum class HookPatchAction : uint8_t {
    kNone = 0u,
    kInstallPatch,
    kRemovePatch,
};

struct MmapExemptRequest {
    int32_t     origRet               { 0 };
    bool        hasMaxProt            { false };
    int32_t     prot                  { 0 };
    const char *procName              { nullptr };
    bool        isRegularFile         { false };
    bool        mountNoExec           { true };
    const char *path                  { nullptr };
    bool        attrsValid            { false };
    uint32_t    fileUid               { 0xFFFFFFFFu };
    uint32_t    fileMode              { 0777u };
    bool        amfiSignatureVerified { false };
};

struct AdaptiveHookTelemetry {
    DarwinVersion     darwin               {};
    AdaptiveHookState state                { AdaptiveHookState::kUnprobed };
    PrologueProfile   prologueProfile      { PrologueProfile::kNone };
    size_t            prologueBytes        { 0u };
    bool              patchActive          { false };
    bool              amfiNativeWebKit     { false };
    bool              amfiNativeVtXpc      { false };
    bool              armedWebKit          { false };
    bool              armedVtXpc           { false };
    uint64_t          autoSkipTransitions  { 0ull };
    uint64_t          webkitAllowCount     { 0ull };
    uint64_t          vtXpcAllowCount      { 0ull };
    uint64_t          deniedCount          { 0ull };
};

// State machine governing AMFIAnchor native-clearance probing, auto-skip when
// Seatbelt natively permits signed GPUBundles, and fail-closed Darwin 24/25
// prologue patching when Safari WebGPU or AppleGVA VT XPC still need exemption.
class AdaptiveWebKitHookMachine {
public:
    void reset() {
        *this = AdaptiveWebKitHookMachine {};
    }

    AdaptiveHookState configure(DarwinVersion darwin, const BootHookConfig &cfg) {
        reset();
        darwin_ = darwin;
        cfg_    = cfg;

        const bool webkitEnabled = !cfg.webkitBootArgPresent || cfg.webkitBootArgVal != 0u;
        if (!webkitEnabled) {
            state_ = AdaptiveHookState::kDisabledByBootArg;
            return state_;
        }
        if (!is_supported_darwin_version(darwin)) {
            state_ = AdaptiveHookState::kUnsupportedDarwin;
            return state_;
        }

        wantWebKit_ = true;
        wantVtXpc_  = !cfg.gvaBootArgPresent || cfg.gvaBootArgVal != 0u;
        state_      = AdaptiveHookState::kUnprobed;
        return state_;
    }

    // Evaluate AMFIAnchor + Seatbelt native clearance probe. Auto-skips kernel
    // text patching only when every enabled consumer is natively cleared.
    HookPatchAction applyAmfiProbe(const AmfiClearanceProbe &probe) {
        if (state_ == AdaptiveHookState::kDisabledByBootArg ||
            state_ == AdaptiveHookState::kUnsupportedDarwin ||
            state_ == AdaptiveHookState::kDisarmed) {
            return HookPatchAction::kNone;
        }

        const bool nativeTrustOk = probe.probeCompleted &&
                                   probe.amfiAnchorActive &&
                                   probe.bundleSignaturesValid &&
                                   !cfg_.forceHookOverride;
        nativeWebKitCleared_ = nativeTrustOk && probe.seatbeltAllowsWebKit;
        nativeVtXpcCleared_  = nativeTrustOk && probe.seatbeltAllowsVtXpc;

        const bool needWebKit = wantWebKit_ && !nativeWebKitCleared_;
        const bool needVtXpc  = wantVtXpc_ && !nativeVtXpcCleared_;

        if (!needWebKit && !needVtXpc) {
            const bool wasPatched = patchActive_;
            armWebKit_   = false;
            armVtXpc_    = false;
            patchActive_ = false;
            prologue_    = DecodedMultiPrologue {};
            state_       = AdaptiveHookState::kAutoSkippedAmfiNative;
            ++autoSkipTransitions_;
            return wasPatched ? HookPatchAction::kRemovePatch : HookPatchAction::kNone;
        }

        armWebKit_ = needWebKit;
        armVtXpc_  = needVtXpc;

        if (state_ == AdaptiveHookState::kArmedActive && patchActive_) {
            return HookPatchAction::kNone;
        }
        state_ = AdaptiveHookState::kPendingPatch;
        return HookPatchAction::kInstallPatch;
    }

    // Validate SMP rendezvous availability and decode the target function
    // prologue before arming the hook. Always fails closed on mismatch.
    bool commitProloguePatch(const uint8_t *code, size_t avail, bool hasMpRendezvous) {
        if (state_ != AdaptiveHookState::kPendingPatch) {
            return false;
        }
        if (!hasMpRendezvous) {
            prologue_    = DecodedMultiPrologue {};
            patchActive_ = false;
            armWebKit_   = false;
            armVtXpc_    = false;
            state_       = AdaptiveHookState::kPrologueRejected;
            return false;
        }
        DecodedMultiPrologue decoded {};
        if (!decode_multi_prologue(code, avail, darwin_, decoded)) {
            prologue_    = DecodedMultiPrologue {};
            patchActive_ = false;
            armWebKit_   = false;
            armVtXpc_    = false;
            state_       = AdaptiveHookState::kPrologueRejected;
            return false;
        }
        prologue_    = decoded;
        patchActive_ = true;
        state_       = AdaptiveHookState::kArmedActive;
        return true;
    }

    bool disarm() {
        if (state_ == AdaptiveHookState::kDisarmed) return false;
        patchActive_ = false;
        armWebKit_   = false;
        armVtXpc_    = false;
        state_       = AdaptiveHookState::kDisarmed;
        return true;
    }

    // Runtime MACF policy decision. Requires armed state, Seatbelt denial,
    // PROT_EXEC, root-owned non-g/w-writable allowlisted bundle binary,
    // AMFIAnchor signature verification, and an armed consumer process.
    bool shouldExemptMmap(const MmapExemptRequest &req) {
        if (state_ != AdaptiveHookState::kArmedActive || !patchActive_) {
            return false;
        }
        if (req.origRet == 0) {
            return false;
        }
        if (!req.hasMaxProt || (req.prot & kVmProtExecute) == 0 ||
            !req.isRegularFile || req.mountNoExec ||
            !req.amfiSignatureVerified ||
            !is_safe_root_binary_attrs(req.attrsValid, req.fileUid, req.fileMode) ||
            !is_allowlisted_garnet_bundle_binary(req.path)) {
            ++deniedCount_;
            return false;
        }

        if (armWebKit_ && is_webkit_consumer(req.procName)) {
            ++webkitAllowCount_;
            return true;
        }
        if (armVtXpc_ && is_applegva_vt_consumer(req.procName)) {
            ++vtXpcAllowCount_;
            return true;
        }

        ++deniedCount_;
        return false;
    }

    AdaptiveHookState           state() const { return state_; }
    const DecodedMultiPrologue &prologue() const { return prologue_; }
    bool                        isPatchActive() const { return patchActive_; }

    AdaptiveHookTelemetry telemetry() const {
        AdaptiveHookTelemetry t {};
        t.darwin              = darwin_;
        t.state               = state_;
        t.prologueProfile     = prologue_.profile;
        t.prologueBytes       = prologue_.len;
        t.patchActive         = patchActive_;
        t.amfiNativeWebKit    = nativeWebKitCleared_;
        t.amfiNativeVtXpc     = nativeVtXpcCleared_;
        t.armedWebKit         = armWebKit_;
        t.armedVtXpc          = armVtXpc_;
        t.autoSkipTransitions = autoSkipTransitions_;
        t.webkitAllowCount    = webkitAllowCount_;
        t.vtXpcAllowCount     = vtXpcAllowCount_;
        t.deniedCount         = deniedCount_;
        return t;
    }

private:
    DarwinVersion        darwin_              {};
    BootHookConfig       cfg_                 {};
    AdaptiveHookState    state_               { AdaptiveHookState::kUnprobed };
    DecodedMultiPrologue prologue_            {};
    bool                 wantWebKit_          { false };
    bool                 wantVtXpc_           { false };
    bool                 nativeWebKitCleared_ { false };
    bool                 nativeVtXpcCleared_  { false };
    bool                 armWebKit_           { false };
    bool                 armVtXpc_            { false };
    bool                 patchActive_         { false };
    uint64_t             autoSkipTransitions_ { 0ull };
    uint64_t             webkitAllowCount_    { 0ull };
    uint64_t             vtXpcAllowCount_     { 0ull };
    uint64_t             deniedCount_         { 0ull };
};

} // namespace garnet::v030
