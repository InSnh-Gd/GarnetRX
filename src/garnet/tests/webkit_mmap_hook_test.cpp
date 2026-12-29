//
//  webkit_mmap_hook_test.cpp — Host ASan+UBSan unit tests for Garnet's
//  version-independent _mac_file_check_mmap hook (Option B).
//
#include "webkit_mmap_hook_pure.h"
#include "garnet_vfs_guard_pure.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace garnet_webkit;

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

static void push_le32(std::vector<uint8_t> &v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
}

static void push_le64(std::vector<uint8_t> &v, uint64_t x) {
    for (int i = 0; i < 8; ++i) v.push_back(static_cast<uint8_t>((x >> (i * 8)) & 0xFFu));
}

static std::vector<uint8_t> build_synthetic_kernel_macho(bool includeAllSyms, bool includeMpRend) {
    struct SymSpec { const char *name; uint64_t addr; uint8_t ntype; };
    std::vector<SymSpec> syms;
    syms.push_back({ "_unrelated_debug", 0xFFFFFF8000100000ULL, 0x24u }); // STAB: must ignore
    syms.push_back({ "_current_proc",    0xFFFFFF8000210040ULL, 0x0Fu });
    syms.push_back({ "_vn_getpath",      0xFFFFFF8000320180ULL, 0x0Fu });
    syms.push_back({ "_proc_best_name",  0xFFFFFF8000430220ULL, 0x0Eu });
    syms.push_back({ "_fg_get_vnode",    0xFFFFFF8000540300ULL, 0x0Eu });
    if (includeAllSyms) {
        syms.push_back({ "_mac_file_check_mmap", 0xFFFFFF8000650440ULL, 0x0Fu });
    }
    if (includeMpRend) {
        syms.push_back({ "_mp_rendezvous_no_intrs", 0xFFFFFF8000112200ULL, 0x0Fu });
    }
    syms.push_back({ "_mac_file_check_mmap_downgrade", 0xFFFFFF8000650990ULL, 0x0Fu }); // prefix collision guard

    std::vector<uint8_t> strtab;
    strtab.push_back(0);
    std::vector<uint32_t> strOffs;
    for (const auto &s : syms) {
        strOffs.push_back(static_cast<uint32_t>(strtab.size()));
        const size_t n = std::strlen(s.name);
        for (size_t i = 0; i <= n; ++i) strtab.push_back(static_cast<uint8_t>(s.name[i]));
    }

    std::vector<uint8_t> symtab;
    for (size_t i = 0; i < syms.size(); ++i) {
        push_le32(symtab, strOffs[i]);
        symtab.push_back(syms[i].ntype);
        symtab.push_back(1u); // n_sect
        symtab.push_back(0u);
        symtab.push_back(0u);
        push_le64(symtab, syms[i].addr);
    }

    // mach_header_64 (32 B) + dummy LC_UUID (24 B) + LC_SYMTAB (24 B) = 80 B
    const uint32_t symoff = 0x100u;
    const uint32_t stroff = symoff + static_cast<uint32_t>(symtab.size());
    const size_t totalSize = stroff + strtab.size();

    std::vector<uint8_t> file(totalSize, 0u);
    auto set32 = [&](size_t off, uint32_t v) {
        for (int i = 0; i < 4; ++i) file[off + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    };
    set32(0,  0xFEEDFACFu); // MH_MAGIC_64
    set32(4,  0x01000007u); // CPU_TYPE_X86_64
    set32(8,  3u);          // CPU_SUBTYPE_X86_64_ALL
    set32(12, 2u);          // MH_EXECUTE
    set32(16, 2u);          // ncmds
    set32(20, 48u);         // sizeofcmds (24 + 24)

    // LC_UUID at +32
    set32(32, 0x1Bu);
    set32(36, 24u);

    // LC_SYMTAB at +56
    set32(56, 0x2u);
    set32(60, 24u);
    set32(64, symoff);
    set32(68, static_cast<uint32_t>(syms.size()));
    set32(72, stroff);
    set32(76, static_cast<uint32_t>(strtab.size()));

    std::memcpy(file.data() + symoff, symtab.data(), symtab.size());
    std::memcpy(file.data() + stroff, strtab.data(), strtab.size());
    return file;
}

static void test_boot_arg() {
    check("boot-arg absent => default ON", enabled_by_boot_arg(false, 0u));
    check("boot-arg =1 => ON", enabled_by_boot_arg(true, 1u));
    check("boot-arg =0 => kill-switch OFF", !enabled_by_boot_arg(true, 0u));

    // VT/replayd MACF allowance defaults ON unless garnet-webkitgpu=0 or garnet-gva=0 disables it.
    check("vt/replayd MACF default ON when both boot-args absent",
          vt_xpc_mmap_boot_enabled(false, 0u, false, 0u));
    check("vt/replayd MACF ON when garnet-gva=1",
          vt_xpc_mmap_boot_enabled(false, 0u, true, 1u));
    check("vt/replayd MACF OFF when garnet-gva=0",
          !vt_xpc_mmap_boot_enabled(false, 0u, true, 0u));
    check("vt/replayd MACF OFF when garnet-webkitgpu=0 (even with garnet-gva=1)",
          !vt_xpc_mmap_boot_enabled(true, 0u, true, 1u));
    check("vt/replayd MACF OFF when garnet-webkitgpu=0 and garnet-gva absent",
          !vt_xpc_mmap_boot_enabled(true, 0u, false, 0u));

    // v030 multi-prologue decoder + AMFIAnchor auto-skip kill-switch (garnet-webkit-prologues=0)
    check("webkit-prologues default ON when boot-arg absent",
          prologues_boot_enabled(false, 0u));
    check("webkit-prologues ON when =1",
          prologues_boot_enabled(true, 1u));
    check("webkit-prologues OFF when =0",
          !prologues_boot_enabled(true, 0u));
    check("kAutoSkippedAmfiNative and kUnsupportedDarwin status names valid and non-retryable",
          std::strcmp(status_name(HookStatus::kAutoSkippedAmfiNative), "auto-skipped-amfi-native") == 0 &&
          std::strcmp(status_name(HookStatus::kUnsupportedDarwin), "unsupported-darwin") == 0 &&
          !should_retry_deferred(HookStatus::kAutoSkippedAmfiNative) &&
          !should_retry_deferred(HookStatus::kUnsupportedDarwin));
}

static void test_macho_and_dual_anchor_slide() {
    const auto img = build_synthetic_kernel_macho(true, true);
    SymtabLayout lay {};
    check("parse_macho64_symtab succeeds",
          parse_macho64_symtab(img.data(), img.size(), img.size(), lay));
    check("symtab nsyms matches", lay.nsyms == 8u);

    DiskSymbols syms {};
    // Feed in 32-byte chunks (2 entries at a time) to verify chunked scanning
    const uint8_t *symBase = img.data() + lay.symoff;
    const size_t symBytes = static_cast<size_t>(lay.nsyms) * 16u;
    const char *strBase = reinterpret_cast<const char *>(img.data() + lay.stroff);
    for (size_t off = 0; off < symBytes; off += 32u) {
        const size_t n = (symBytes - off < 32u) ? (symBytes - off) : 32u;
        scan_nlist64_chunk(symBase + off, n, strBase, lay.strsize, syms);
    }
    check("all required disk symbols resolved", has_required_symbols(syms));
    check("exact _mac_file_check_mmap not shadowed by _downgrade",
          syms.macFileCheckMmap == 0xFFFFFF8000650440ULL);
    check("optional _mp_rendezvous_no_intrs resolved",
          syms.mpRendezvousNoIntrs == 0xFFFFFF8000112200ULL);

    // Dual-anchor slide (simulate BootKC +0xe8000 + KASLR +0x12340000 = +0x12428000)
    const uint64_t slide = 0x12428000ULL;
    ResolvedTargets tgt {};
    check("dual-anchor slide succeeds",
          resolve_runtime_targets(syms, syms.currentProc + slide, syms.vnGetpath + slide, tgt)
              == HookStatus::kInstalled);
    check("resolved slide matches", tgt.slide == slide);
    check("resolved macFileCheckMmap matches",
          tgt.macFileCheckMmap == syms.macFileCheckMmap + slide);
    check("resolved fgGetVnode matches",
          tgt.fgGetVnode == syms.fgGetVnode + slide);
    check("resolved procBestName matches",
          tgt.procBestName == syms.procBestName + slide);

    // Mismatched second anchor fails closed
    check("mismatched dual anchor fails closed",
          resolve_runtime_targets(syms, syms.currentProc + slide, syms.vnGetpath + slide + 0x1000ULL, tgt)
              == HookStatus::kSlideMismatch);
    // Unaligned slide fails closed
    check("unaligned slide fails closed",
          resolve_runtime_targets(syms, syms.currentProc + slide + 0x10ULL, syms.vnGetpath + slide + 0x10ULL, tgt)
              == HookStatus::kSlideMismatch);
    // Non-canonical runtime anchor fails closed
    check("non-canonical anchor fails closed",
          resolve_runtime_targets(syms, 0x00007FFF00001000ULL, 0x00007FFF00002000ULL, tgt)
              == HookStatus::kBadTargetAddr);

    // Missing required symbol fails closed
    const auto missing = build_synthetic_kernel_macho(false, false);
    SymtabLayout lay2 {};
    check("missing-sym image parses header",
          parse_macho64_symtab(missing.data(), missing.size(), missing.size(), lay2));
    DiskSymbols syms2 {};
    scan_nlist64_chunk(missing.data() + lay2.symoff, lay2.nsyms * 16u,
                       reinterpret_cast<const char *>(missing.data() + lay2.stroff),
                       lay2.strsize, syms2);
    check("missing _mac_file_check_mmap fails closed",
          resolve_runtime_targets(syms2, 0xFFFFFF8010210040ULL, 0xFFFFFF8010320180ULL, tgt)
              == HookStatus::kSymbolsMissing);

    // Corrupted Mach-O magic fails closed
    auto badMagic = img;
    badMagic[0] ^= 0xFFu;
    check("bad Mach-O magic fails closed",
          !parse_macho64_symtab(badMagic.data(), badMagic.size(), badMagic.size(), lay2));
}

static void test_prologue_decoder_and_encoding() {
    // 1. Live macOS 26.7.2 (25G332) _mac_file_check_mmap 17-byte prologue
    const uint8_t live25g332[] = {
        0x55,                               // push rbp
        0x48, 0x89, 0xE5,                   // mov rbp, rsp
        0x41, 0x57,                         // push r15
        0x41, 0x56,                         // push r14
        0x41, 0x55,                         // push r13
        0x41, 0x54,                         // push r12
        0x53,                               // push rbx
        0x48, 0x83, 0xEC, 0x28,             // sub $0x28, rsp  (total 17 B)
        0x49, 0x89, 0xF6,                   // mov rsi, r14 (next insn, should not be stolen)
    };
    DecodedPrologue p {};
    check("25G332 live prologue decodes", decode_safe_prologue(live25g332, sizeof(live25g332), p));
    check("25G332 prologue exact boundary = 17 B", p.len == 17u);
    check("25G332 stolen bytes preserved", std::memcmp(p.bytes, live25g332, 17u) == 0);

    uint8_t detour[kMaxPrologueBytes] {};
    uint8_t tramp[kTrampolineCapBytes] {};
    size_t trampLen = 0u;
    const uint64_t hookAddr   = 0xFFFFFF7F91234560ULL;
    const uint64_t resumeAddr = 0xFFFFFF8000650440ULL + p.len;
    check("encode_detour succeeds", encode_detour(detour, sizeof(detour), p.len, hookAddr));
    check("detour jmp opcode FF 25 00 00 00 00",
          detour[0] == 0xFFu && detour[1] == 0x25u &&
          detour[2] == 0x00u && detour[3] == 0x00u &&
          detour[4] == 0x00u && detour[5] == 0x00u);
    check("detour target address encoded", read_le64(detour + 6u) == hookAddr);
    check("detour trailing padding is NOPs",
          detour[14] == 0x90u && detour[15] == 0x90u && detour[16] == 0x90u);

    check("encode_trampoline succeeds",
          encode_trampoline(tramp, sizeof(tramp), p, resumeAddr, trampLen));
    check("trampoline length = 17 + 14 = 31", trampLen == 31u);
    check("trampoline prefix matches stolen prologue", std::memcmp(tramp, live25g332, 17u) == 0);
    check("trampoline jump target matches resumeAddr", read_le64(tramp + 17u + 6u) == resumeAddr);

    // 2. Future compiler variant: endbr64 + fewer pushes + sub imm32, rsp + mov reg, [rbp-0x30]
    const uint8_t future1[] = {
        0xF3, 0x0F, 0x1E, 0xFA,             // endbr64 (4)
        0x55,                               // push rbp (5)
        0x48, 0x89, 0xE5,                   // mov rbp, rsp (8)
        0x41, 0x57,                         // push r15 (10)
        0x48, 0x81, 0xEC, 0x20, 0x01, 0x00, 0x00, // sub $0x120, rsp (17)
        0x48, 0x89, 0x7D, 0xD0,             // mov rdi, [rbp-0x30]
    };
    check("future endbr64 + sub imm32 prologue decodes",
          decode_safe_prologue(future1, sizeof(future1), p) && p.len == 17u);

    // 3. Future variant with reg-to-reg moves & stack save
    const uint8_t future2[] = {
        0x55,                               // push rbp (1)
        0x48, 0x89, 0xE5,                   // mov rbp, rsp (4)
        0x41, 0x56,                         // push r14 (6)
        0x53,                               // push rbx (7)
        0x48, 0x83, 0xEC, 0x10,             // sub $0x10, rsp (11)
        0x49, 0x89, 0xFE,                   // mov rdi, r14 (14)
    };
    check("future 14-byte exact prologue decodes",
          decode_safe_prologue(future2, sizeof(future2), p) && p.len == 14u);

    // 4. Reject RIP-relative instruction inside first 14 bytes (e.g. mov rax, [rip+disp32]: 48 8B 05 xx xx xx xx)
    const uint8_t badRipRel[] = {
        0x55, 0x48, 0x89, 0xE5,
        0x41, 0x57,
        0x48, 0x8B, 0x05, 0x10, 0x20, 0x00, 0x00, // RIP-relative load!
        0x53, 0x90, 0x90
    };
    check("RIP-relative load in prologue rejected (fail-closed)",
          !decode_safe_prologue(badRipRel, sizeof(badRipRel), p));

    // 5. Reject CALL inside first 14 bytes
    const uint8_t badCall[] = {
        0x55, 0x48, 0x89, 0xE5,
        0x41, 0x57, 0x41, 0x56,
        0xE8, 0x00, 0x00, 0x00, 0x00,
        0x53, 0x90
    };
    check("CALL in prologue rejected (fail-closed)",
          !decode_safe_prologue(badCall, sizeof(badCall), p));

    // 6. Reject missing frame-pointer prologue
    const uint8_t badNoFrame[] = {
        0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
        0x53, 0x48, 0x83, 0xEC, 0x28, 0x90, 0x90, 0x90
    };
    check("non-frame-pointer prologue rejected",
          !decode_safe_prologue(badNoFrame, sizeof(badNoFrame), p));
}

static void test_runtime_policy() {
    const char *goodMetal = "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal";
    const char *goodVt    = "/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/libgarnetvt.dylib";
    const char *goodStandaloneRadv = "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib";
    const char *goodRadv  = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib";
    const char *goodM2vrt = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_m2vrt.dylib";
    const char *goodXlate = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnetxlate.dylib";
    const char *goodFx    = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnetfx.dylib";
    const char *goodVaGva = "/Library/GPUBundles/GarnetVADriver.bundle/Contents/MacOS/GarnetVADriver";
    const char *dupVaRadv = "/Library/GPUBundles/GarnetVADriver.bundle/Contents/Resources/libvulkan_radeon.dylib";

    // Positive cases: exact installed binaries, root-owned (uid 0), non-group/world-writable (0755)
    check("WebKit.GPU + GarnetMetal + root/0755 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0755u, false));
    check("WebKit.GPU + libgarnetvt.dylib + root/0755 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodVt, true, 0u, 0755u, false));
    check("WebKit.WebContent + standalone libvulkan_radeon + root/0755 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x4, "com.apple.WebKit.WebContent", true, false, goodStandaloneRadv, true, 0u, 0755u, false));
    check("WebKit.WebContent + legacy bundled libvulkan_radeon + root/0755 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x4, "com.apple.WebKit.WebContent", true, false, goodRadv, true, 0u, 0755u, false));
    check("WebKit.GPU + libgarnet_m2vrt.dylib + root/0555 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodM2vrt, true, 0u, 0555u, false));
    check("WebKit.GPU + libgarnetxlate.dylib + root/0555 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodXlate, true, 0u, 0555u, false));
    check("WebKit.GPU + libgarnetfx.dylib + root/0755 => ALLOW",
          should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodFx, true, 0u, 0755u, false));

    // Video XPC helpers and replayd: canonical and 15/16-char BSD p_comm forms;
    // GarnetVADriver.bundle is gated by vtXpcEnabled (garnet-gva=0 disables it), while
    // GarnetMetal.bundle binaries remain open to all non-denylisted clients.
    const char *const kVideoProcs[] = {
        "VTDecoderXPCService",
        "VTDecoderXPCServiceZonto",
        "VTDecoderXPCSer",
        "VTDecoderXPCServ",
        "VTEncoderXPCService",
        "VTEncoderXPCServiceZonto",
        "VTEncoderXPCSer",
        "VTEncoderXPCServ",
        "replayd",
    };
    for (const char *proc : kVideoProcs) {
        check("video proc + GarnetVADriver refused when garnet-gva MACF switch OFF",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, false));
        check("video proc + GarnetVADriver + root/0755 allowed when ON",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, true));
        check("video proc + shared GarnetMetal RADV allowed when ON",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodRadv, true, 0u, 0755u, true));
        check("video proc + libgarnetvt.dylib allowed when ON",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVt, true, 0u, 0755u, true));
        check("video proc + GarnetMetal allowed when ON",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodMetal, true, 0u, 0755u, true));
    }

    // Denylist policy: all ordinary GPU/media/browser/Electron/sandboxed clients allowed
    // for exact installed Garnet bundle binaries (with GarnetVADriver still gated by vtXpcEnabled).
    const char *const kGeneralClientProcs[] = {
        "com.apple.Safari",
        "Douyin",
        "Douyin Helper (GPU)",
        "Electron Helper (GPU)",
        "Google Chrome Helper (GPU)",
        "mediaanalysisd",
        "GarnetVideoDecoder",
        "QuickLookSatellite",
        "Bilibili",
    };
    for (const char *proc : kGeneralClientProcs) {
        check("general client + GarnetMetal allowed",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodMetal, true, 0u, 0755u, false));
        check("general client + shared RADV allowed",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodRadv, true, 0u, 0755u, false));
        check("general client + GarnetVADriver refused when garnet-gva OFF",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, false));
        check("general client + GarnetVADriver allowed when garnet-gva ON",
              should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, true));
        check("general client refused when present in dynamic app-denylist",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodMetal, true, 0u, 0755u, true, true));
        check("general client + GarnetVADriver refused when present in dynamic app-denylist",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, true, true));
    }

    // No duplicate RADV binary inside GarnetVADriver.bundle; must share GarnetMetal.bundle RADV.
    check("duplicate GarnetVADriver libvulkan_radeon.dylib refused",
          !should_allow_webkit_mmap(1, true, 0x5, "VTDecoderXPCService", true, false, dupVaRadv, true, 0u, 0755u, true));

    // Writable or non-root GarnetVADriver refused even for allowed video helper
    check("GarnetVADriver non-root (uid=501) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "VTDecoderXPCService", true, false, goodVaGva, true, 501u, 0755u, true));
    check("GarnetVADriver group-writable (0775) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "VTEncoderXPCService", true, false, goodVaGva, true, 0u, 0775u, true));
    check("GarnetVADriver world-writable (0757) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "replayd", true, false, goodVaGva, true, 0u, 0757u, true));

    // Minimal static denylist: null/empty names and core kernel/trust/signing daemons
    // fail closed for both Metal and GVA bundles.
    const char *const kDeniedProcs[] = {
        "",
        "kernel_task",
        "launchd",
        "amfid",
        "securityd",
        "trustd",
    };
    for (const char *proc : kDeniedProcs) {
        check("denylisted proc refused for GarnetMetal",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodMetal, true, 0u, 0755u, true));
        check("denylisted proc refused for GarnetVADriver",
              !should_allow_webkit_mmap(1, true, 0x5, proc, true, false, goodVaGva, true, 0u, 0755u, true));
    }
    check("VTDecoderXPCService still rejects non-allowlisted bundle file when ON",
          !should_allow_webkit_mmap(1, true, 0x5, "VTDecoderXPCService", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/other.dylib",
                                    true, 0u, 0755u, true));

    // Fast path: origRet == 0 must NEVER trigger override
    check("origRet == 0 fast path returns false",
          !should_allow_webkit_mmap(0, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0755u, true));

    // Ownership and mode hardening (root-owned, non-g/w writable)
    check("missing vnode attrs refused (fail-closed)",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, false, 0u, 0755u, false));
    check("non-root owner (uid=501) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 501u, 0755u, false));
    check("group-writable mode (0775) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0775u, false));
    check("world-writable mode (0757) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0757u, false));
    check("group+world-writable mode (0777) refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0777u, false));

    // Negative security boundaries
    check("missing maxprot pointer refused",
          !should_allow_webkit_mmap(1, false, 0x5, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0755u, false));
    check("non-exec prot refused",
          !should_allow_webkit_mmap(1, true, 0x1, "com.apple.WebKit.GPU", true, false, goodMetal, true, 0u, 0755u, false));
    check("null process name refused",
          !should_allow_webkit_mmap(1, true, 0x5, nullptr, true, false, goodMetal, true, 0u, 0755u, true));
    check("non-regular file refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", false, false, goodMetal, true, 0u, 0755u, false));
    check("MNT_NOEXEC mount refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, true, goodMetal, true, 0u, 0755u, false));
    check("arbitrary file inside GarnetMetal.bundle refused (exact allowlist)",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/Evil.dylib",
                                    true, 0u, 0755u, false));
    check("other GPUBundle refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/Evil.bundle/Contents/MacOS/Evil", true, 0u, 0755u, false));
    check("bundle root dir itself refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/", true, 0u, 0755u, false));
    check("path traversal /../ refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/../Evil.dylib", true, 0u, 0755u, false));
    check("path traversal trailing /.. refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/Contents/..", true, 0u, 0755u, false));
    check("control char in path refused",
          !should_allow_webkit_mmap(1, true, 0x5, "com.apple.WebKit.GPU", true, false,
                                    "/Library/GPUBundles/GarnetMetal.bundle/a\nb", true, 0u, 0755u, false));
}

static void test_deferred_root_mount_transitions() {
    // BootKC early start before mountroot defers instead of failing permanently.
    const HookStatus initialBootKC = classify_kernel_open_failure(/*isBootKCLateBind=*/true, /*isRetry=*/false);
    check("BootKC initial open failure defers to kDeferredRootMount",
          initialBootKC == HookStatus::kDeferredRootMount
          && std::strcmp(status_name(initialBootKC), "deferred-root-mount") == 0);
    check("should_retry_deferred triggers only for kDeferredRootMount",
          should_retry_deferred(HookStatus::kDeferredRootMount)
          && !should_retry_deferred(HookStatus::kNotEvaluated)
          && !should_retry_deferred(HookStatus::kDisabledByBootArg)
          && !should_retry_deferred(HookStatus::kKernelOpenFailed)
          && !should_retry_deferred(HookStatus::kInstalled)
          && !should_retry_deferred(HookStatus::kUninstalled));

    // Retry after mountroot becomes terminal on failure (no retry loop).
    const HookStatus retryFail = classify_kernel_open_failure(/*isBootKCLateBind=*/true, /*isRetry=*/true);
    check("BootKC deferred retry open failure transitions to kKernelOpenFailed",
          retryFail == HookStatus::kKernelOpenFailed
          && !should_retry_deferred(retryFail));

    // Non-BootKC (AuxKC) fails immediately without deferring.
    const HookStatus auxFail = classify_kernel_open_failure(/*isBootKCLateBind=*/false, /*isRetry=*/false);
    check("AuxKC open failure does not defer",
          auxFail == HookStatus::kKernelOpenFailed);
}

static void test_iobsd_deferred_vfs_state_machine() {
    using namespace garnet_vfs;

    // Mandatory fail-closed root_mounted predicate requires BOTH IOBSD and rootvnode.
    check("root_mounted_check requires both IOBSD and rootvnode",
          !root_mounted_check(false, false) &&
          !root_mounted_check(true, false) &&
          !root_mounted_check(false, true) &&
          root_mounted_check(true, true));

    // Nominal BootKC sequence: arm -> IOBSD published before rootvnode -> defer -> root mounted -> run once -> dedup -> teardown.
    DeferredVfsState st {};
    check("first mark_notifier_armed succeeds; duplicate rejected",
          st.mark_notifier_armed() && !st.mark_notifier_armed());
    check("on_iobsd_published schedules deferred work when not triggered",
          st.on_iobsd_published() && st.is_iobsd_published());
    check("enter_dispatch increments inFlight and leave_dispatch drains it",
          st.enter_dispatch() && st.has_in_flight());
    check("try_claim_once(false) defers without burning once-flag",
          st.try_claim_once(false) == DeferredVfsAction::kDeferUntilRootMounted &&
          !st.is_triggered());
    check("try_claim_once(true) succeeds exactly once and deduplicates subsequent calls",
          st.try_claim_once(true) == DeferredVfsAction::kRunOnce &&
          st.is_triggered() &&
          st.try_claim_once(true) == DeferredVfsAction::kAlreadyTriggered &&
          !st.on_iobsd_published());
    st.leave_dispatch();
    check("inFlight returns to zero after leave_dispatch", !st.has_in_flight());
    check("begin_teardown returns true exactly once for notifier removal",
          st.begin_teardown() && !st.begin_teardown() && st.is_stopping());
    check("post-teardown calls refuse arming, dispatch, and trigger",
          !st.mark_notifier_armed() &&
          !st.on_iobsd_published() &&
          !st.enter_dispatch() &&
          st.try_claim_once(true) == DeferredVfsAction::kStopping);

    // Bounded root-mount retry cap prevents infinite rescheduling if root never mounts.
    DeferredVfsState capped {};
    check("bounded retry cap stops after kMaxRootMountRetries", capped.mark_notifier_armed());
    for (uint32_t i = 0u; i < DeferredVfsState::kMaxRootMountRetries; ++i) {
        if (capped.try_claim_once(false) != DeferredVfsAction::kDeferUntilRootMounted) {
            check("retry before cap returns kDeferUntilRootMounted", false);
            break;
        }
    }
    check("retry at cap returns kNone without tripping once-flag",
          capped.try_claim_once(false) == DeferredVfsAction::kNone && !capped.is_triggered());

    // Multi-threaded double-invocation & teardown race under ASan+UBSan.
    DeferredVfsState race {};
    (void)race.mark_notifier_armed();
    std::atomic<uint32_t> runCount { 0u };
    std::atomic<uint32_t> removeCount { 0u };
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&]() {
            (void)race.on_iobsd_published();
            if (race.enter_dispatch()) {
                if (race.try_claim_once(true) == DeferredVfsAction::kRunOnce) {
                    runCount.fetch_add(1u, std::memory_order_relaxed);
                }
                race.leave_dispatch();
            }
            if (race.begin_teardown()) {
                removeCount.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }
    for (auto &w : workers) w.join();
    check("concurrent IOBSD notifications trigger at most once and remove notifier exactly once",
          runCount.load() <= 1u && removeCount.load() == 1u &&
          !race.has_in_flight() && race.is_stopping());
}

int main() {
    test_boot_arg();
    test_macho_and_dual_anchor_slide();
    test_prologue_decoder_and_encoding();
    test_runtime_policy();
    test_deferred_root_mount_transitions();
    test_iobsd_deferred_vfs_state_machine();
    std::printf("webkit_mmap_hook_test: %d passed, %d failed\n", gPassed, gFailed);
    return gFailed ? 1 : 0;
}
