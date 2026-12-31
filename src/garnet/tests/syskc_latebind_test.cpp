//
//  syskc_latebind_test.cpp — Host ASan/UBSan tests for syskc_latebind_pure.h
//  covering MH_FILESET parsing, dual-anchor KASLR slide & live LC_UUID proof,
//  IOFramebuffer 350-slot vtable gate, x86_64 prologue checks, runtime vtable
//  synthesis, and planted-defect fail-closed negative controls.
//
#include "syskc_latebind_pure.h"
#include "GarnetKextLock.h"
#include "GarnetNativeABI.h"
#include "GarnetUserClientABI.h"
#include "GarnetUserspaceABI.h"

static_assert(garnet_uabi::kGarnetUabiExpectedUc == RDNA4_UC_ABI_VERSION,
              "GarnetUserspaceABI.h ucAbi constant must match GarnetUserClientABI.h");
static_assert(garnet_uabi::kGarnetUabiNativeMajor == GARNET_NATIVE_ABI_VERSION,
              "GarnetUserspaceABI.h nativeMajor constant must match GarnetNativeABI.h");
static_assert(garnet_uabi::kGarnetUabiNativeMinor == GARNET_NATIVE_ABI_MINOR,
              "GarnetUserspaceABI.h nativeMinor constant must match GarnetNativeABI.h");

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

void push_le32(std::vector<uint8_t> &buf, uint32_t v) {
    for (int i = 0; i < 4; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

/* A boot collection with only what the kext lock lookup reads. */
struct FakeBootKC {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(0x3000u);
    int live = 0;

    void put(size_t off, uint64_t v, size_t len) { memcpy(&bytes[off], &v, len); }
    explicit FakeBootKC(bool with_unlock = true) {
        put(0u, 0xFEEDFACFu, 4u);
        put(16u, 1u, 4u);
        put(32u, 0x80000035u, 4u);
        put(36u, 56u, 4u);
        put(48u, 0x1000u, 8u);
        put(56u, 32u, 4u);
        memcpy(&bytes[64], "com.apple.kernel", 17u);
        put(0x1000u, 0xFEEDFACFu, 4u);
        put(0x1010u, 1u, 4u);
        put(0x1020u, 2u, 4u);
        put(0x1024u, 24u, 4u);
        put(0x1028u, 0x2000u, 4u);
        put(0x102Cu, 4u, 4u);
        put(0x1030u, 0x2100u, 4u);
        put(0x1034u, 0x200u, 4u);
        const char *names[4] = {"__ZN11OSMetaClass10preModLoadEPKc", "__ZN11OSMetaClass11postModLoadEPv",
                                "_OSKextResetPgoCountersLock",
                                with_unlock ? "_OSKextResetPgoCountersUnlock" : "_other"};
        size_t str = 1u;
        for (size_t i = 0u; i < 4u; ++i) {
            memcpy(&bytes[0x2100u + str], names[i], strlen(names[i]) + 1u);
            put(0x2000u + 16u * i, str, 4u);
            put(0x2004u + 16u * i, 0x0Fu, 1u);
            put(0x2008u + 16u * i, 0xFFFFFF8000A00000ull + 0x100u * i, 8u);
            str += strlen(names[i]) + 1u;
        }
    }
    uint64_t size() const { return bytes.size(); }
    bool read(uint64_t off, void *dst, size_t len) {
        if (off > bytes.size() || len > bytes.size() - off) return false;
        memcpy(dst, &bytes[off], len);
        return true;
    }
    void *alloc(size_t len) { ++live; return malloc(len); }
    void free(void *p, size_t) { --live; ::free(p); }
};

void test_kext_lock() {
    constexpr uint64_t kPre = 0xFFFFFF8000A00000ull, kPost = kPre + 0x100u, kSlide = 0x12345000ull;
    garnet_kext_lock::Addresses a;
    FakeBootKC good;
    check("kext lock functions are found and slid",
          garnet_kext_lock::resolve(good, kPre + kSlide, kPost + kSlide, a) &&
              a.lock == kPre + 0x200u + kSlide && a.unlock == kPre + 0x300u + kSlide && good.live == 0);
    a = {};
    check("kext lock lookup refuses another kernel's collection",
          !garnet_kext_lock::resolve(good, kPre + kSlide, kPost + kSlide + 0x1000u, a) &&
              !garnet_kext_lock::resolve(good, kPre + 0x10u, kPost + 0x10u, a) && a.lock == 0u);
    FakeBootKC partial(false);
    check("kext lock lookup needs both functions",
          !garnet_kext_lock::resolve(partial, kPre, kPost, a) && a.lock == 0u && partial.live == 0);
    bool refused = true;
    for (const size_t off : {size_t{36u}, size_t{48u}, size_t{56u}, size_t{0x1024u}, size_t{0x1028u}, size_t{0x102Cu},
                             size_t{0x1030u}, size_t{0x1034u}}) {
        FakeBootKC bad;
        bad.put(off, 0xFFFFFFF0u, 4u);
        refused = refused && !garnet_kext_lock::resolve(bad, kPre, kPost, a) && bad.live == 0;
    }
    check("kext lock lookup refuses sizes and offsets outside the file", refused);
    FakeBootKC cut;
    cut.bytes.resize(0x2050u);
    check("kext lock lookup refuses a short file", !garnet_kext_lock::resolve(cut, kPre, kPost, a) && cut.live == 0);
}

void push_le64(std::vector<uint8_t> &buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}

struct SyntheticSubimage {
    std::vector<uint8_t> hdr;
    std::vector<uint8_t> nlist;
    std::vector<uint8_t> strtab;
    uint8_t uuid[16];
    uint64_t textVm;
    uint64_t textSize;
};

SyntheticSubimage build_subimage(const uint8_t uuid[16],
                                 uint64_t textVm, uint64_t textSize,
                                 uint32_t symoff, uint32_t stroff,
                                 const std::vector<std::pair<const char *, uint64_t>> &syms) {
    SyntheticSubimage out {};
    memcpy(out.uuid, uuid, 16u);
    out.textVm = textVm;
    out.textSize = textSize;

    out.strtab.push_back(0u);
    for (const auto &s : syms) {
        const uint32_t strx = static_cast<uint32_t>(out.strtab.size());
        const size_t slen = strlen(s.first);
        for (size_t i = 0; i <= slen; ++i) {
            out.strtab.push_back(static_cast<uint8_t>(s.first[i]));
        }
        // nlist_64: n_strx(4), n_type(1), n_sect(1), n_desc(2), n_value(8)
        push_le32(out.nlist, strx);
        out.nlist.push_back(0x0Fu); // N_EXT | N_SECT
        out.nlist.push_back(1u);
        out.nlist.push_back(0u);
        out.nlist.push_back(0u);
        push_le64(out.nlist, s.second);
    }

    // Build load commands: LC_UUID (24) + LC_SEGMENT_64 __TEXT (72) + LC_SYMTAB (24) = 120 bytes
    const uint32_t sizeofcmds = 24u + 72u + 24u;
    push_le32(out.hdr, garnet_latebind::kMachMagic64);
    push_le32(out.hdr, garnet_latebind::kCpuTypeX86_64);
    push_le32(out.hdr, 3u); // cpusubtype
    push_le32(out.hdr, garnet_latebind::kFileTypeKextBundle);
    push_le32(out.hdr, 3u); // ncmds
    push_le32(out.hdr, sizeofcmds);
    push_le32(out.hdr, 0u); // flags
    push_le32(out.hdr, 0u); // reserved

    // LC_UUID
    push_le32(out.hdr, garnet_latebind::kLcUuid);
    push_le32(out.hdr, 24u);
    for (int i = 0; i < 16; ++i) out.hdr.push_back(uuid[i]);

    // LC_SEGMENT_64 "__TEXT"
    push_le32(out.hdr, garnet_latebind::kLcSegment64);
    push_le32(out.hdr, 72u);
    const char segName[16] = "__TEXT";
    for (int i = 0; i < 16; ++i) out.hdr.push_back(static_cast<uint8_t>(segName[i]));
    push_le64(out.hdr, textVm);
    push_le64(out.hdr, textSize);
    push_le64(out.hdr, 0ULL);
    push_le64(out.hdr, 0ULL);
    push_le32(out.hdr, 5u);
    push_le32(out.hdr, 5u);
    push_le32(out.hdr, 0u);
    push_le32(out.hdr, 0u);

    // LC_SYMTAB
    push_le32(out.hdr, garnet_latebind::kLcSymtab);
    push_le32(out.hdr, 24u);
    push_le32(out.hdr, symoff);
    push_le32(out.hdr, static_cast<uint32_t>(syms.size()));
    push_le32(out.hdr, stroff);
    push_le32(out.hdr, static_cast<uint32_t>(out.strtab.size()));

    return out;
}

std::vector<uint8_t> build_fileset_header(
    const std::vector<std::tuple<const char *, uint64_t, uint64_t>> &entries) {
    std::vector<uint8_t> cmds;
    for (const auto &e : entries) {
        const char *name = std::get<0>(e);
        const uint64_t vm = std::get<1>(e);
        const uint64_t fo = std::get<2>(e);
        const size_t nameLen = strlen(name) + 1u;
        const uint32_t cmdSize = static_cast<uint32_t>((32u + nameLen + 7u) & ~size_t(7u));
        push_le32(cmds, garnet_latebind::kLcFilesetEntry);
        push_le32(cmds, cmdSize);
        push_le64(cmds, vm);
        push_le64(cmds, fo);
        push_le32(cmds, 32u); // entry_id offset
        push_le32(cmds, 0u);  // reserved
        for (size_t i = 0; i < nameLen; ++i) cmds.push_back(static_cast<uint8_t>(name[i]));
        while (cmds.size() % 8u != 0u) cmds.push_back(0u);
    }

    std::vector<uint8_t> hdr;
    push_le32(hdr, garnet_latebind::kMachMagic64);
    push_le32(hdr, garnet_latebind::kCpuTypeX86_64);
    push_le32(hdr, 3u);
    push_le32(hdr, garnet_latebind::kFileTypeFileset);
    push_le32(hdr, static_cast<uint32_t>(entries.size()));
    push_le32(hdr, static_cast<uint32_t>(cmds.size()));
    push_le32(hdr, 0u);
    push_le32(hdr, 0u);
    hdr.insert(hdr.end(), cmds.begin(), cmds.end());
    return hdr;
}

} // anonymous namespace

int main() {
    using namespace garnet_latebind;

    // 1. Boot-arg & compile-flag activation matrix
    check("default AuxKC (compiled=0, no boot-arg) stays disabled",
          !bootkc_latebind_active(false, false, 0u));
    check("default AuxKC with garnet-bootkc=1 enables diagnostic mode",
          bootkc_latebind_active(false, true, 1u));
    check("BootKC build (compiled=1, no boot-arg) is active",
          bootkc_latebind_active(true, false, 0u));
    check("BootKC build with garnet-bootkc=0 kill-switch disables cleanly",
          !bootkc_latebind_active(true, true, 0u));

    // 2. Build synthetic MH_FILESET containing IOGraphicsFamily + IOAcceleratorFamily2
    constexpr uint64_t kGfxVm = 0xFFFFFF7F959CD000ULL;
    constexpr uint64_t kAccVm = 0xFFFFFF7F9584E000ULL;
    constexpr uint64_t kGfxFileOff = 0x1000ULL;
    constexpr uint64_t kAccFileOff = 0x4000ULL;
    constexpr uint64_t kFileSize   = 0x10000ULL;

    const std::vector<uint8_t> fsHdr = build_fileset_header({
        { kIOGraphicsBundleID, kGfxVm, kGfxFileOff },
        { kIOAccel2BundleID,   kAccVm, kAccFileOff },
    });

    FilesetEntrySlice gfxSlice {};
    check("parse_fileset_entry finds IOGraphicsFamily",
          parse_fileset_entry(fsHdr.data(), fsHdr.size(), kFileSize, kIOGraphicsBundleID, gfxSlice) == LateBindStatus::kOk
          && gfxSlice.vmaddr == kGfxVm && gfxSlice.fileoff == kGfxFileOff);

    FilesetEntrySlice accSlice {};
    check("parse_fileset_entry finds IOAcceleratorFamily2",
          parse_fileset_entry(fsHdr.data(), fsHdr.size(), kFileSize, kIOAccel2BundleID, accSlice) == LateBindStatus::kOk
          && accSlice.vmaddr == kAccVm && accSlice.fileoff == kAccFileOff);

    FilesetEntrySlice missingSlice {};
    check("parse_fileset_entry rejects missing bundle ID",
          parse_fileset_entry(fsHdr.data(), fsHdr.size(), kFileSize, "com.apple.iokit.NonExistent", missingSlice) == LateBindStatus::kMissingFileset);

    std::vector<uint8_t> badFs = fsHdr;
    badFs[0] = 0x00u;
    check("parse_fileset_entry rejects corrupted Mach-O magic",
          parse_fileset_entry(badFs.data(), badFs.size(), kFileSize, kIOGraphicsBundleID, missingSlice) == LateBindStatus::kInvalidHeader);

    // 3. Parse subimage LC_UUID + LC_SYMTAB + __TEXT and resolve symbols
    const uint8_t gfxUuid[16] = {
        0x74, 0xAA, 0x64, 0x83, 0x11, 0x22, 0x33, 0x44,
        0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB, 0xCC
    };
    const uint64_t kDiskFbMeta = kGfxVm + 0x20000ULL;
    const uint64_t kDiskFbVt   = kGfxVm + 0x21000ULL;
    const uint64_t kDiskFbC2   = kGfxVm + 0x02000ULL;
    const uint64_t kDiskFbD2   = kGfxVm + 0x02400ULL;
    const uint64_t kDiskFbHe   = kGfxVm + 0x03100ULL;

    const SyntheticSubimage gfxImg = build_subimage(
        gfxUuid, kGfxVm, 0x18000ULL, 0x2000u, 0x2800u,
        {
            { kSymIOFramebufferMeta,        kDiskFbMeta },
            { kSymIOFramebufferVtable,      kDiskFbVt   },
            { kSymIOFramebufferC2,          kDiskFbC2   },
            { kSymIOFramebufferD2,          kDiskFbD2   },
            { kSymIOFramebufferHandleEvent, kDiskFbHe   },
        });

    SubimageMeta meta {};
    check("parse_subimage_meta parses UUID, symtab, and __TEXT",
          parse_subimage_meta(gfxImg.hdr.data(), gfxImg.hdr.size(), kFileSize, true, meta) == LateBindStatus::kOk
          && meta.hasUuid && meta.hasSymtab && meta.hasTextSeg
          && meta.nsyms == 5u && meta.textVmAddr == kGfxVm && meta.textVmSize == 0x18000ULL);

    SymbolQuery queries[5] = {
        { kSymIOFramebufferMeta,        0ULL, false },
        { kSymIOFramebufferVtable,      0ULL, false },
        { kSymIOFramebufferC2,          0ULL, false },
        { kSymIOFramebufferD2,          0ULL, false },
        { kSymIOFramebufferHandleEvent, 0ULL, false },
    };
    check("resolve_symtab_queries resolves all 5 IOFramebuffer symbols",
          resolve_symtab_queries(gfxImg.nlist.data(), meta.nsyms, gfxImg.strtab.data(), meta.strsize, queries, 5u) == LateBindStatus::kOk
          && queries[0].diskAddr == kDiskFbMeta
          && queries[1].diskAddr == kDiskFbVt
          && queries[2].diskAddr == kDiskFbC2
          && queries[3].diskAddr == kDiskFbD2
          && queries[4].diskAddr == kDiskFbHe);

    SymbolQuery missingQ[1] = { { "__ZN13IOFramebuffer11missingFuncEv", 0ULL, false } };
    check("resolve_symtab_queries fails closed on missing symbol",
          resolve_symtab_queries(gfxImg.nlist.data(), meta.nsyms, gfxImg.strtab.data(), meta.strsize, missingQ, 1u) == LateBindStatus::kMissingSymbol);

    // 4. Gate 1: Dual-anchor slide & live LC_UUID proof + planted negative controls
    constexpr uint64_t kSlide = 0x1234000ULL;
    const uint64_t kDiskAccMeta = kAccVm + 0x40000ULL;
    uint64_t computedSlide = 0ULL;
    check("verify_dual_anchor_slide succeeds when both families share page-aligned slide",
          verify_dual_anchor_slide(kDiskFbMeta + kSlide, kDiskFbMeta,
                                   kDiskAccMeta + kSlide, kDiskAccMeta,
                                   computedSlide) == LateBindStatus::kOk
          && computedSlide == kSlide);

    check("planted negative: mismatched slideGfx != slideAcc fails closed",
          verify_dual_anchor_slide(kDiskFbMeta + kSlide, kDiskFbMeta,
                                   kDiskAccMeta + kSlide + 0x1000ULL, kDiskAccMeta,
                                   computedSlide) == LateBindStatus::kSlideMismatch);

    check("planted negative: non-page-aligned slide fails closed",
          verify_dual_anchor_slide(kDiskFbMeta + kSlide + 0x10ULL, kDiskFbMeta,
                                   kDiskAccMeta + kSlide + 0x10ULL, kDiskAccMeta,
                                   computedSlide) == LateBindStatus::kSlideUnaligned);

    check("planted negative: non-canonical kernel address fails closed",
          verify_dual_anchor_slide(0x00007FFF00001000ULL, kDiskFbMeta,
                                   kDiskAccMeta + kSlide, kDiskAccMeta,
                                   computedSlide) == LateBindStatus::kNonCanonicalAddress);

    uint8_t liveUuid[16];
    memcpy(liveUuid, gfxUuid, 16u);
    check("verify_live_uuid passes on exact 16-byte match",
          verify_live_uuid(gfxUuid, liveUuid) == LateBindStatus::kOk);
    liveUuid[7] ^= 0x01u;
    check("planted negative: 1-bit LC_UUID flip fails closed",
          verify_live_uuid(gfxUuid, liveUuid) == LateBindStatus::kUuidMismatch);

    // 5. Gate 2A: x86_64 prologue & __TEXT range check (including optional endbr64 prefix)
    const uint8_t goodPrologue[8]     = { 0x55u, 0x48u, 0x89u, 0xE5u, 0x41u, 0x57u, 0x41u, 0x56u };
    const uint8_t endbrPrologue[8]    = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x55u, 0x48u, 0x89u, 0xE5u };
    const uint8_t endbrAltPrologue[8] = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x55u, 0x48u, 0x8Bu, 0xECu };
    const uint8_t endbrBadPrologue[8] = { 0xF3u, 0x0Fu, 0x1Eu, 0xFAu, 0x90u, 0x90u, 0x90u, 0x90u };
    const uint8_t badPrologue[8]      = { 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u, 0x90u };
    const uint64_t slidTextLo = kGfxVm + kSlide;
    const uint64_t slidTextHi = slidTextLo + 0x18000ULL;
    check("verify_x86_64_prologue passes for push rbp; mov rbp, rsp inside __TEXT",
          verify_x86_64_prologue(goodPrologue, kDiskFbHe + kSlide, slidTextLo, slidTextHi) == LateBindStatus::kOk);
    check("verify_x86_64_prologue accepts optional endbr64 prefix before frame prologue",
          verify_x86_64_prologue(endbrPrologue, kDiskFbHe + kSlide, slidTextLo, slidTextHi) == LateBindStatus::kOk
          && verify_x86_64_prologue(endbrAltPrologue, kDiskFbHe + kSlide, slidTextLo, slidTextHi) == LateBindStatus::kOk);
    check("planted negative: altered prologue bytes (and endbr64 + garbage) fail closed",
          verify_x86_64_prologue(badPrologue, kDiskFbHe + kSlide, slidTextLo, slidTextHi) == LateBindStatus::kPrologueInvalid
          && verify_x86_64_prologue(endbrBadPrologue, kDiskFbHe + kSlide, slidTextLo, slidTextHi) == LateBindStatus::kPrologueInvalid);
    check("planted negative: address outside owning __TEXT fails closed even with endbr64",
          verify_x86_64_prologue(goodPrologue, slidTextHi + 0x100ULL, slidTextLo, slidTextHi) == LateBindStatus::kPrologueOutsideText
          && verify_x86_64_prologue(endbrPrologue, slidTextHi + 0x100ULL, slidTextLo, slidTextHi) == LateBindStatus::kPrologueOutsideText);

    // 6. Gate 2B: 350-slot IOFramebuffer vtable structural check + planted defects
    constexpr uintptr_t kPureAddr = static_cast<uintptr_t>(0xFFFFFF8000123450ULL);
    std::vector<uintptr_t> parentVt(kIOFramebufferNSlots + kVtableHeaderPtrs + 1u, 0u);
    parentVt[0] = 0u;
    parentVt[1] = 0u;
    for (uint32_t i = 0u; i < kIOFramebufferNSlots; ++i) {
        parentVt[kVtableHeaderPtrs + i] = static_cast<uintptr_t>(slidTextLo + 0x1000ULL + i * 0x10ULL);
    }
    parentVt[kVtableHeaderPtrs + kPrimaryFbSlotGetApertureRange] = kPureAddr;
    parentVt[kVtableHeaderPtrs + kIOFramebufferNSlots] = 0u; // exact terminator

    const ParentClassSpec fbSpec = { "AMDGarnetPrimaryFramebuffer", "IOFramebuffer", kIOFramebufferClassSize, kIOFramebufferNSlots };
    const VtableSlotCheck slotChecks[3] = {
        { kPrimaryFbSlotStart,            static_cast<uint64_t>(parentVt[kVtableHeaderPtrs + kPrimaryFbSlotStart]), false },
        { kPrimaryFbSlotGetApertureRange, 0ULL, true },
        { kPrimaryFbSlotSetInterruptState, static_cast<uint64_t>(parentVt[kVtableHeaderPtrs + kPrimaryFbSlotSetInterruptState]), false },
    };

    VtableGateDetail det = verify_parent_vtable(parentVt.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
    check("verify_parent_vtable passes for valid 464-byte / 350-slot IOFramebuffer",
          det.status == LateBindStatus::kOk && det.checkedSlots == kIOFramebufferNSlots);

    det = verify_parent_vtable(parentVt.data(), kIOFramebufferClassSize + 8u, fbSpec, slotChecks, 3u, kPureAddr);
    check("planted negative: class size shifted +8 bytes fails closed",
          det.status == LateBindStatus::kClassSizeMismatch);

    {
        auto bad = parentVt;
        bad[0] = 1u;
        det = verify_parent_vtable(bad.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
        check("planted negative: non-zero Itanium header fails closed", det.status == LateBindStatus::kVtableBadHeader);
    }
    {
        auto bad = parentVt;
        bad[kVtableHeaderPtrs + kIOFramebufferNSlots] = static_cast<uintptr_t>(slidTextLo + 0x5000ULL);
        det = verify_parent_vtable(bad.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
        check("planted negative: extended vtable (missing zero terminator) fails closed",
              det.status == LateBindStatus::kVtableNotTerminated);
    }
    {
        auto bad = parentVt;
        bad[kVtableHeaderPtrs + kIOFramebufferNSlots - 1u] = 0u;
        det = verify_parent_vtable(bad.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
        check("planted negative: truncated vtable fails closed",
              det.status == LateBindStatus::kVtableSlotNull && det.failingSlot == kIOFramebufferNSlots - 1u);
    }
    {
        auto bad = parentVt;
        bad[kVtableHeaderPtrs + kPrimaryFbSlotStart] += 0x20u;
        det = verify_parent_vtable(bad.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
        check("planted negative: shifted slot address fails closed",
              det.status == LateBindStatus::kVtableSlotMismatch && det.failingSlot == kPrimaryFbSlotStart);
    }
    {
        auto bad = parentVt;
        bad[kVtableHeaderPtrs + kPrimaryFbSlotGetApertureRange] = static_cast<uintptr_t>(slidTextLo + 0x9990ULL);
        det = verify_parent_vtable(bad.data(), kIOFramebufferClassSize, fbSpec, slotChecks, 3u, kPureAddr);
        check("planted negative: non-pure slot where pure virtual expected fails closed",
              det.status == LateBindStatus::kVtablePureMismatch && det.failingSlot == kPrimaryFbSlotGetApertureRange);
    }

    // 7. Runtime vtable synthesis + parity check + pure-virtual elimination + planted defects
    constexpr uintptr_t kOwnLo = static_cast<uintptr_t>(0xFFFFFF8005A00000ULL);
    constexpr uintptr_t kOwnHi = static_cast<uintptr_t>(0xFFFFFF8005C00000ULL);
    std::vector<uintptr_t> leafVt(kIOFramebufferNSlots + kVtableHeaderPtrs + 1u, 0xDEADBEEFu);

    // Mark all 8 IOFramebuffer pure-virtual slots in parentVt and verify fail-closed if any remains unpatched.
    for (uint32_t i = 0u; i < kIOFramebufferPureCount; ++i) {
        parentVt[kVtableHeaderPtrs + kIOFramebufferPureSlots[i]] = kPureAddr;
    }

    const SlotPatch partialPatches[4] = {
        { kPrimaryFbSlotD1,           kOwnLo + 0x100u },
        { kPrimaryFbSlotD0,           kOwnLo + 0x140u },
        { kPrimaryFbSlotGetMetaClass, kOwnLo + 0x180u },
        { kPrimaryFbSlotStart,        kOwnLo + 0x200u },
    };
    uint32_t failSlot = 0u;
    check("planted negative: unpatched ___cxa_pure_virtual slot fails closed with kSynthPureRemaining",
          synthesize_vtable(leafVt.data(), leafVt.size(), parentVt.data(), kIOFramebufferNSlots,
                            partialPatches, 4u, kOwnLo, kOwnHi, &failSlot, kPureAddr) == LateBindStatus::kSynthPureRemaining
          && failSlot == kPrimaryFbSlotGetApertureRange);

    const SlotPatch fullPatches[12] = {
        { kPrimaryFbSlotD1,                  kOwnLo + 0x100u },
        { kPrimaryFbSlotD0,                  kOwnLo + 0x140u },
        { kPrimaryFbSlotGetMetaClass,        kOwnLo + 0x180u },
        { kPrimaryFbSlotStart,               kOwnLo + 0x200u },
        { kPrimaryFbSlotGetApertureRange,    kOwnLo + 0x240u },
        { kPrimaryFbSlotGetPixelFormats,     kOwnLo + 0x280u },
        { kPrimaryFbSlotGetDisplayModeCount, kOwnLo + 0x2C0u },
        { kPrimaryFbSlotGetDisplayModes,     kOwnLo + 0x300u },
        { kPrimaryFbSlotGetInfoForMode,      kOwnLo + 0x340u },
        { kPrimaryFbSlotGetPixelFmtsForMode, kOwnLo + 0x380u },
        { kPrimaryFbSlotGetPixelInfo,        kOwnLo + 0x3C0u },
        { kPrimaryFbSlotGetCurrentMode,      kOwnLo + 0x400u },
    };
    check("synthesize_vtable clones 350 slots, patches all 8 pure-virtual slots, and verifies 0 pure virtuals remain",
          synthesize_vtable(leafVt.data(), leafVt.size(), parentVt.data(), kIOFramebufferNSlots,
                            fullPatches, 12u, kOwnLo, kOwnHi, &failSlot, kPureAddr) == LateBindStatus::kOk
          && leafVt[kVtableHeaderPtrs + kPrimaryFbSlotStart] == kOwnLo + 0x200u
          && leafVt[kVtableHeaderPtrs + kPrimaryFbSlotGetVRAMRange] == parentVt[kVtableHeaderPtrs + kPrimaryFbSlotGetVRAMRange]
          && leafVt[kVtableHeaderPtrs + kIOFramebufferNSlots] == 0u);

    const SlotPatch badOutside[1] = { { kPrimaryFbSlotStart, kOwnHi + 0x10u } };
    check("planted negative: patch outside own kext text fails closed",
          synthesize_vtable(leafVt.data(), leafVt.size(), parentVt.data(), kIOFramebufferNSlots,
                            badOutside, 1u, kOwnLo, kOwnHi, &failSlot) == LateBindStatus::kSynthPatchOutsideOwnText);

    const SlotPatch badDup[2] = {
        { kPrimaryFbSlotStart, kOwnLo + 0x200u },
        { kPrimaryFbSlotStart, kOwnLo + 0x240u },
    };
    check("planted negative: duplicate slot patch fails closed",
          synthesize_vtable(leafVt.data(), leafVt.size(), parentVt.data(), kIOFramebufferNSlots,
                            badDup, 2u, kOwnLo, kOwnHi, &failSlot) == LateBindStatus::kSynthDuplicatePatch);

    const SlotPatch badOob[1] = { { static_cast<uint16_t>(kIOFramebufferNSlots), kOwnLo + 0x200u } };
    check("planted negative: out-of-range slot patch fails closed",
          synthesize_vtable(leafVt.data(), leafVt.size(), parentVt.data(), kIOFramebufferNSlots,
                            badOob, 1u, kOwnLo, kOwnHi, &failSlot) == LateBindStatus::kSynthBadPatchSlot);

    check("validate_late_instance_layout passes for valid 464-byte parent + extra",
          validate_late_instance_layout(464u, 464u, 496u) == LateBindStatus::kOk);
    check("planted negative: extra overlapping parent storage fails closed",
          validate_late_instance_layout(464u, 456u, 496u) == LateBindStatus::kLayoutInvalid);

    // 8. Dynamic KC symbol-to-slot resolver + multi-build fallback (25G332, 25G83, shifted-slot 26.x)
    {
        // Build a synthetic shifted-slot macOS 26.x IOFramebuffer vtable:
        // 354 slots (+4 shift in IOService/IOFramebuffer), class size 472 bytes.
        constexpr uint32_t kShift = 4u;
        constexpr uint32_t kShiftedNSlots = 354u;
        constexpr uint32_t kShiftedClassSize = 472u;
        std::vector<uintptr_t> shiftedVt(kShiftedNSlots + kVtableHeaderPtrs + 1u, 0u);
        for (uint32_t i = 0u; i < kShiftedNSlots; ++i) {
            shiftedVt[kVtableHeaderPtrs + i] =
                static_cast<uintptr_t>(slidTextLo + 0x10000ULL + i * 0x20ULL);
        }
        // Place the 8 pure virtual slots at shifted positions: (309+4)=313 and (312+4..318+4)=316..322.
        const uint16_t shiftedPure[kIOFramebufferPureCount] = {
            313u, 316u, 317u, 318u, 319u, 320u, 321u, 322u
        };
        for (uint32_t i = 0u; i < kIOFramebufferPureCount; ++i) {
            shiftedVt[kVtableHeaderPtrs + shiftedPure[i]] = kPureAddr;
        }
        shiftedVt[kVtableHeaderPtrs + kShiftedNSlots] = 0u;

        // Build LC_SYMTAB mapping IOFramebuffer's concrete virtual methods to their shifted disk addresses.
        // IOFramebuffer::probe is omitted to exercise proven IOService inheritance via __ZTV9IOService.
        auto diskOf = [&](uint32_t slot) -> uint64_t {
            return static_cast<uint64_t>(shiftedVt[kVtableHeaderPtrs + slot]) - kSlide;
        };
        std::vector<uintptr_t> shiftedSvcVt(260u + kVtableHeaderPtrs + 1u, 0u);
        for (uint32_t i = 0u; i < 260u; ++i) {
            shiftedSvcVt[kVtableHeaderPtrs + i] =
                static_cast<uintptr_t>(slidTextLo + 0x50000ULL + i * 0x20ULL);
        }
        // IOFramebuffer inherits IOService::probe at shifted slot (183 + kShift).
        shiftedSvcVt[kVtableHeaderPtrs + 183u + kShift] = shiftedVt[kVtableHeaderPtrs + 183u + kShift];
        shiftedSvcVt[kVtableHeaderPtrs + 260u] = 0u;

        auto makeShiftedSyms = [&](bool includeProbe, const char *dropSym) {
            std::vector<std::pair<const char *, uint64_t>> syms = {
                { kSymIOFramebufferD1,                 diskOf(0u) },
                { kSymIOFramebufferD0,                 diskOf(1u) },
                { kSymIOFramebufferGetMetaClass,       diskOf(7u) },
                { kSymIOFramebufferFree,               diskOf(kPrimaryFbSlotFree) },
                { kSymIOFramebufferSetProperties,      diskOf(kPrimaryFbSlotSetProperties + kShift) },
                { kSymIOFramebufferStart,              diskOf(kPrimaryFbSlotStart + kShift) },
                { kSymIOFramebufferStop,               diskOf(kPrimaryFbSlotStop + kShift) },
                { kSymIOFramebufferMessage,            diskOf(kPrimaryFbSlotMessage + kShift) },
                { kSymIOFramebufferDoI2CRequest,       diskOf(kPrimaryFbSlotDoI2CRequest + kShift) },
                { kSymIOFramebufferSetGammaTable5,     diskOf(kPrimaryFbSlotSetGammaTable5 + kShift) },
                { kSymIOFramebufferIsConsoleDevice,    diskOf(kPrimaryFbSlotIsConsoleDevice + kShift) },
                { kSymIOFramebufferGetVRAMRange,       diskOf(kPrimaryFbSlotGetVRAMRange + kShift) },
                { kSymIOFramebufferEnableController,   diskOf(kPrimaryFbSlotEnableController + kShift) },
                { kSymIOFramebufferSetDisplayMode,     diskOf(kPrimaryFbSlotSetDisplayMode + kShift) },
                { kSymIOFramebufferGetStartupMode,     diskOf(kPrimaryFbSlotGetStartupMode + kShift) },
                { kSymIOFramebufferSetCLUT,            diskOf(kPrimaryFbSlotSetCLUTWithEntries + kShift) },
                { kSymIOFramebufferSetGammaTable4,     diskOf(kPrimaryFbSlotSetGammaTable4 + kShift) },
                { kSymIOFramebufferSetAttribute,       diskOf(kPrimaryFbSlotSetAttribute + kShift) },
                { kSymIOFramebufferGetAttribute,       diskOf(kPrimaryFbSlotGetAttribute + kShift) },
                { kSymIOFramebufferGetTimingInfo,      diskOf(kPrimaryFbSlotGetTimingInfo + kShift) },
                { kSymIOFramebufferValidateTiming,     diskOf(kPrimaryFbSlotValidateTiming + kShift) },
                { kSymIOFramebufferSetDetailedTimings, diskOf(kPrimaryFbSlotSetDetailedTimings + kShift) },
                { kSymIOFramebufferGetConnectionCount, diskOf(kPrimaryFbSlotGetConnectionCount + kShift) },
                { kSymIOFramebufferSetAttrForConn,     diskOf(kPrimaryFbSlotSetAttrForConn + kShift) },
                { kSymIOFramebufferGetAttrForConn,     diskOf(kPrimaryFbSlotGetAttrForConn + kShift) },
                { kSymIOFramebufferSetCursorImage,     diskOf(kPrimaryFbSlotSetCursorImage + kShift) },
                { kSymIOFramebufferSetCursorState,     diskOf(kPrimaryFbSlotSetCursorState + kShift) },
                { kSymIOFramebufferHasDDCConnect,      diskOf(kPrimaryFbSlotHasDDCConnect + kShift) },
                { kSymIOFramebufferGetDDCBlock,        diskOf(kPrimaryFbSlotGetDDCBlock + kShift) },
                { kSymIOFramebufferRegisterInterrupt,  diskOf(kPrimaryFbSlotRegisterInterrupt + kShift) },
                { kSymIOFramebufferUnregisterInterrupt,diskOf(kPrimaryFbSlotUnregisterInterrupt + kShift) },
                { kSymIOFramebufferSetInterruptState,  diskOf(kPrimaryFbSlotSetInterruptState + kShift) },
            };
            if (includeProbe) {
                syms.push_back({ kSymIOFramebufferProbe, diskOf(kPrimaryFbSlotProbe + kShift) });
            }
            if (dropSym) {
                std::vector<std::pair<const char *, uint64_t>> filtered;
                for (const auto &kv : syms) {
                    if (strcmp(kv.first, dropSym) != 0) filtered.push_back(kv);
                }
                return filtered;
            }
            return syms;
        };

        const SyntheticSubimage shiftedImg = build_subimage(
            gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, makeShiftedSyms(true, nullptr));

        PrimaryFbResolvedLayout dynLayout {};
        const LateBindStatus dynSt = resolve_ioframebuffer_layout(
            shiftedImg.nlist.data(), static_cast<uint32_t>(shiftedImg.nlist.size() / 16u),
            shiftedImg.strtab.data(), static_cast<uint32_t>(shiftedImg.strtab.size()),
            kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, dynLayout, shiftedSvcVt.data());
        check("dynamic resolver derives shifted macOS 26.x IOFramebuffer slots (354 slots, +4 shift)",
              dynSt == LateBindStatus::kOk
              && dynLayout.fromDynamicResolver
              && dynLayout.nslots == kShiftedNSlots
              && dynLayout.classSize == kShiftedClassSize
              && dynLayout.slots.probe == 183u + kShift
              && dynLayout.slots.start == 184u + kShift
              && dynLayout.slots.getApertureRange == 309u + kShift
              && dynLayout.slots.getVRAMRange == 310u + kShift
              && dynLayout.slots.enableController == 311u + kShift
              && dynLayout.slots.getPixelFormats == 312u + kShift
              && dynLayout.slots.getCurrentMode == 318u + kShift
              && dynLayout.slots.setDisplayMode == 319u + kShift);

        // P2 fail-closed negative: missing concrete IOFramebuffer symbol in dynamic mode MUST fail closed
        // (no blind baseline+shift structural slot guessing).
        {
            const SyntheticSubimage missFbImg = build_subimage(
                gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u,
                makeShiftedSyms(true, kSymIOFramebufferSetInterruptState));
            PrimaryFbResolvedLayout badLay {};
            check("P2 planted negative: missing concrete IOFramebuffer symbol fails closed in dynamic mode",
                  resolve_ioframebuffer_layout(
                      missFbImg.nlist.data(), static_cast<uint32_t>(missFbImg.nlist.size() / 16u),
                      missFbImg.strtab.data(), static_cast<uint32_t>(missFbImg.strtab.size()),
                      kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, badLay, shiftedSvcVt.data()) ==
                      LateBindStatus::kVtableSlotMismatch);
        }

        // P2 inherited slot proof: missing IOFramebuffer::probe succeeds iff proven equal in __ZTV9IOService,
        // and fails closed without __ZTV9IOService or when __ZTV9IOService[probe] disagrees.
        {
            const SyntheticSubimage inheritedProbeImg = build_subimage(
                gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, makeShiftedSyms(false, nullptr));
            PrimaryFbResolvedLayout inhLay {};
            check("P2 inherited probe proven against __ZTV9IOService succeeds",
                  resolve_ioframebuffer_layout(
                      inheritedProbeImg.nlist.data(), static_cast<uint32_t>(inheritedProbeImg.nlist.size() / 16u),
                      inheritedProbeImg.strtab.data(), static_cast<uint32_t>(inheritedProbeImg.strtab.size()),
                      kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, inhLay, shiftedSvcVt.data()) ==
                      LateBindStatus::kOk &&
                  inhLay.slots.probe == 183u + kShift);

            PrimaryFbResolvedLayout noSvcLay {};
            check("P2 planted negative: missing probe without __ZTV9IOService fails closed",
                  resolve_ioframebuffer_layout(
                      inheritedProbeImg.nlist.data(), static_cast<uint32_t>(inheritedProbeImg.nlist.size() / 16u),
                      inheritedProbeImg.strtab.data(), static_cast<uint32_t>(inheritedProbeImg.strtab.size()),
                      kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, noSvcLay, nullptr) ==
                      LateBindStatus::kVtableSlotMismatch);

            auto badSvcVt = shiftedSvcVt;
            badSvcVt[kVtableHeaderPtrs + 183u + kShift] += 0x10u;
            PrimaryFbResolvedLayout badSvcLay {};
            check("P2 planted negative: mismatched __ZTV9IOService[probe] fails closed",
                  resolve_ioframebuffer_layout(
                      inheritedProbeImg.nlist.data(), static_cast<uint32_t>(inheritedProbeImg.nlist.size() / 16u),
                      inheritedProbeImg.strtab.data(), static_cast<uint32_t>(inheritedProbeImg.strtab.size()),
                      kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, badSvcLay, badSvcVt.data()) ==
                      LateBindStatus::kVtableSlotMismatch);
        }

        // Synthesize leaf vtable using dynamically resolved shifted slots and verify 0 pure virtuals remain.
        std::vector<uintptr_t> shiftedLeaf(kShiftedNSlots + kVtableHeaderPtrs + 1u, 0u);
        const SlotPatch shiftedPatches[13] = {
            { dynLayout.slots.d1,                  kOwnLo + 0x100u },
            { dynLayout.slots.d0,                  kOwnLo + 0x140u },
            { dynLayout.slots.getMetaClass,        kOwnLo + 0x180u },
            { dynLayout.slots.probe,               kOwnLo + 0x1C0u },
            { dynLayout.slots.start,               kOwnLo + 0x200u },
            { dynLayout.slots.getApertureRange,    kOwnLo + 0x240u },
            { dynLayout.slots.getPixelFormats,     kOwnLo + 0x280u },
            { dynLayout.slots.getDisplayModeCount, kOwnLo + 0x2C0u },
            { dynLayout.slots.getDisplayModes,     kOwnLo + 0x300u },
            { dynLayout.slots.getInfoForMode,      kOwnLo + 0x340u },
            { dynLayout.slots.getPixelFmtsForMode, kOwnLo + 0x380u },
            { dynLayout.slots.getPixelInfo,        kOwnLo + 0x3C0u },
            { dynLayout.slots.getCurrentMode,      kOwnLo + 0x400u },
        };
        check("synthesize_vtable succeeds on dynamically resolved 354-slot shifted build",
              synthesize_vtable(shiftedLeaf.data(), shiftedLeaf.size(), shiftedVt.data(), dynLayout.nslots,
                                shiftedPatches, 13u, kOwnLo, kOwnHi, &failSlot, kPureAddr) == LateBindStatus::kOk);

        // Multi-build verified layout table fallback when LC_SYMTAB lacks optional method symbols (25G332 & 25G83).
        PrimaryFbResolvedLayout fb25g332 {};
        const LateBindStatus st332 = resolve_ioframebuffer_layout(
            nullptr, 0u, nullptr, 0u, kSlide, parentVt.data(), 464u, kPureAddr, fb25g332);
        check("multi-build fallback matches verified 25G332 IOFramebuffer layout",
              st332 == LateBindStatus::kOk && !fb25g332.fromDynamicResolver
              && fb25g332.nslots == 350u && fb25g332.classSize == 464u
              && fb25g332.hasMatchedBuild);

        // Verify 25G83 entry exists in multi-build layout table.
        check("verified IOFramebuffer layout table includes both 25G83 and 25G332",
              find_verified_ioframebuffer_layout("25G83") != nullptr
              && find_verified_ioframebuffer_layout("25G332") != nullptr);

        // Unverified shifted layout WITHOUT symtab must fail closed.
        PrimaryFbResolvedLayout fbUnknown {};
        const LateBindStatus stUnk = resolve_ioframebuffer_layout(
            nullptr, 0u, nullptr, 0u, kSlide, shiftedVt.data(), kShiftedClassSize, kPureAddr, fbUnknown);
        check("planted negative: unverified shifted layout without symtab fails closed",
              stUnk != LateBindStatus::kOk);
    }

    // 9. Deferred BootKC retry policy: retry transient boot-order misses, fail closed on ABI mismatch, bound at 45 s
    {
        check("only kMissingSymbol and kOpenFailed are retryable",
              is_retryable_status(LateBindStatus::kMissingSymbol)
              && is_retryable_status(LateBindStatus::kOpenFailed)
              && !is_retryable_status(LateBindStatus::kUuidMismatch)
              && !is_retryable_status(LateBindStatus::kSlideMismatch)
              && !is_retryable_status(LateBindStatus::kClassSizeMismatch)
              && !is_retryable_status(LateBindStatus::kVtableSlotMismatch));

        // Simulated boot timeline: missing at 0..17 s, IOGraphicsFamily arrives at 17 s -> immediate demand load, armed at 17.5 s.
        const RetryDecision d0 = evaluate_retry_step(LateBindStatus::kMissingSymbol, 500u, 0u, false);
        check("early miss defers with kRetry and waiting-syskc",
              d0.action == RetryAction::kRetry && d0.terminalStatus == LateBindStatus::kWaitingSysKC
              && d0.sleepMs == kRetryPollMs && !d0.requestDemandLoad);

        const RetryDecision dCad = evaluate_retry_step(LateBindStatus::kMissingSymbol, 2000u, 0u, false);
        check("demand-load cadence triggers at 2000 ms",
              dCad.action == RetryAction::kRetry && dCad.requestDemandLoad);

        const RetryDecision dGfx = evaluate_retry_step(LateBindStatus::kMissingSymbol, 17000u, 16500u, true);
        check("IOGraphicsFamily arrival triggers immediate IOAcceleratorFamily2 demand-load",
              dGfx.action == RetryAction::kRetry && dGfx.requestDemandLoad);

        const RetryDecision dOk = evaluate_retry_step(LateBindStatus::kOk, 17500u, 17000u, false);
        check("deferred retry transitions to kDone/kOk once families load",
              dOk.action == RetryAction::kDone && dOk.terminalStatus == LateBindStatus::kOk);

        // Non-retryable security/ABI mismatch fails closed immediately without waiting for timeout.
        const RetryDecision dUuid = evaluate_retry_step(LateBindStatus::kUuidMismatch, 1000u, 0u, false);
        check("UUID mismatch fails closed immediately without retry",
              dUuid.action == RetryAction::kFailClosed && dUuid.terminalStatus == LateBindStatus::kUuidMismatch);

        // Bounded timeout fails closed cleanly at kDeferredTimeoutMs (45 s).
        const RetryDecision dTail = evaluate_retry_step(LateBindStatus::kMissingSymbol, kDeferredTimeoutMs - 150u, 44000u, false);
        check("final sleep clamps to remaining timeout budget",
              dTail.action == RetryAction::kRetry && dTail.sleepMs == 150u);

        const RetryDecision dTo = evaluate_retry_step(LateBindStatus::kMissingSymbol, kDeferredTimeoutMs, 44000u, false);
        check("bounded timeout fails closed with kTimedOut",
              dTo.action == RetryAction::kTimeout && dTo.terminalStatus == LateBindStatus::kTimedOut
              && strcmp(status_name(dTo.terminalStatus), "timeout") == 0);
    }

    // 10. Full 41-slot PrimaryFbSlotMap (inherited IOService::probe, setProperties=96) & IOI2CInterface layout
    {
        auto parentDiskOf = [&](uint32_t slot) -> uint64_t {
            return static_cast<uint64_t>(parentVt[kVtableHeaderPtrs + slot]) - kSlide;
        };
        std::vector<uintptr_t> baseSvcVt(260u + kVtableHeaderPtrs + 1u, 0u);
        for (uint32_t i = 0u; i < 260u; ++i) {
            baseSvcVt[kVtableHeaderPtrs + i] =
                static_cast<uintptr_t>(slidTextLo + 0x60000ULL + i * 0x20ULL);
        }
        baseSvcVt[kVtableHeaderPtrs + kPrimaryFbSlotProbe] = parentVt[kVtableHeaderPtrs + kPrimaryFbSlotProbe];
        baseSvcVt[kVtableHeaderPtrs + 260u] = 0u;

        std::vector<std::pair<const char *, uint64_t>> realKcSyms = {
            { kSymIOFramebufferD1,                 parentDiskOf(0u) },
            { kSymIOFramebufferD0,                 parentDiskOf(1u) },
            { kSymIOFramebufferGetMetaClass,       parentDiskOf(7u) },
            { kSymIOFramebufferFree,               parentDiskOf(kPrimaryFbSlotFree) },
            { kSymIOFramebufferSetProperties,      parentDiskOf(kPrimaryFbSlotSetProperties) },
            { kSymIOFramebufferStart,              parentDiskOf(kPrimaryFbSlotStart) },
            { kSymIOFramebufferStop,               parentDiskOf(kPrimaryFbSlotStop) },
            { kSymIOFramebufferMessage,            parentDiskOf(kPrimaryFbSlotMessage) },
            { kSymIOFramebufferDoI2CRequest,       parentDiskOf(kPrimaryFbSlotDoI2CRequest) },
            { kSymIOFramebufferSetGammaTable5,     parentDiskOf(kPrimaryFbSlotSetGammaTable5) },
            { kSymIOFramebufferIsConsoleDevice,    parentDiskOf(kPrimaryFbSlotIsConsoleDevice) },
            { kSymIOFramebufferGetVRAMRange,       parentDiskOf(kPrimaryFbSlotGetVRAMRange) },
            { kSymIOFramebufferEnableController,   parentDiskOf(kPrimaryFbSlotEnableController) },
            { kSymIOFramebufferSetDisplayMode,     parentDiskOf(kPrimaryFbSlotSetDisplayMode) },
            { kSymIOFramebufferGetStartupMode,     parentDiskOf(kPrimaryFbSlotGetStartupMode) },
            { kSymIOFramebufferSetCLUT,            parentDiskOf(kPrimaryFbSlotSetCLUTWithEntries) },
            { kSymIOFramebufferSetGammaTable4,     parentDiskOf(kPrimaryFbSlotSetGammaTable4) },
            { kSymIOFramebufferSetAttribute,       parentDiskOf(kPrimaryFbSlotSetAttribute) },
            { kSymIOFramebufferGetAttribute,       parentDiskOf(kPrimaryFbSlotGetAttribute) },
            { kSymIOFramebufferGetTimingInfo,      parentDiskOf(kPrimaryFbSlotGetTimingInfo) },
            { kSymIOFramebufferValidateTiming,     parentDiskOf(kPrimaryFbSlotValidateTiming) },
            { kSymIOFramebufferSetDetailedTimings, parentDiskOf(kPrimaryFbSlotSetDetailedTimings) },
            { kSymIOFramebufferGetConnectionCount, parentDiskOf(kPrimaryFbSlotGetConnectionCount) },
            { kSymIOFramebufferSetAttrForConn,     parentDiskOf(kPrimaryFbSlotSetAttrForConn) },
            { kSymIOFramebufferGetAttrForConn,     parentDiskOf(kPrimaryFbSlotGetAttrForConn) },
            { kSymIOFramebufferSetCursorImage,     parentDiskOf(kPrimaryFbSlotSetCursorImage) },
            { kSymIOFramebufferSetCursorState,     parentDiskOf(kPrimaryFbSlotSetCursorState) },
            { kSymIOFramebufferHasDDCConnect,      parentDiskOf(kPrimaryFbSlotHasDDCConnect) },
            { kSymIOFramebufferGetDDCBlock,        parentDiskOf(kPrimaryFbSlotGetDDCBlock) },
            { kSymIOFramebufferRegisterInterrupt,  parentDiskOf(kPrimaryFbSlotRegisterInterrupt) },
            { kSymIOFramebufferUnregisterInterrupt,parentDiskOf(kPrimaryFbSlotUnregisterInterrupt) },
            { kSymIOFramebufferSetInterruptState,  parentDiskOf(kPrimaryFbSlotSetInterruptState) },
        };
        const SyntheticSubimage realKcImg = build_subimage(
            gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, realKcSyms);
        PrimaryFbResolvedLayout realLay {};
        const LateBindStatus realSt = resolve_ioframebuffer_layout(
            realKcImg.nlist.data(), static_cast<uint32_t>(realKcImg.nlist.size() / 16u),
            realKcImg.strtab.data(), static_cast<uint32_t>(realKcImg.strtab.size()),
            kSlide, parentVt.data(), 464u, kPureAddr, realLay, baseSvcVt.data());
        check("41-slot resolver handles inherited IOService::probe and setProperties=96",
              realSt == LateBindStatus::kOk && realLay.fromDynamicResolver
              && realLay.slots.setProperties == 96u
              && realLay.slots.probe == 183u
              && realLay.slots.start == 184u
              && realLay.slots.stop == 185u
              && realLay.slots.doI2CRequest == 271u
              && realLay.slots.setInterruptState == 348u
              && !realLay.hasConvertCursorSlot);

        // Explicit convertCursorImage symbol resolution: resolves exact slot when present,
        // fails closed (hasConvertCursorSlot=false) when absent instead of guessing setCursorImage - 1.
        {
            auto curSyms = realKcSyms;
            curSyms.push_back({ kSymIOFramebufferConvertCursor, parentDiskOf(333u) });
            const SyntheticSubimage curImg = build_subimage(
                gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, curSyms);
            PrimaryFbResolvedLayout curLay {};
            const LateBindStatus curSt = resolve_ioframebuffer_layout(
                curImg.nlist.data(), static_cast<uint32_t>(curImg.nlist.size() / 16u),
                curImg.strtab.data(), static_cast<uint32_t>(curImg.strtab.size()),
                kSlide, parentVt.data(), 464u, kPureAddr, curLay, baseSvcVt.data());
            check("dynamic resolver resolves convertCursorImage explicitly by symbol",
                  curSt == LateBindStatus::kOk && curLay.hasConvertCursorSlot && curLay.convertCursorSlot == 333u);

            // Verified-build fallback also populates verified convertCursorSlot (333).
            PrimaryFbResolvedLayout fbVer {};
            check("verified-build fallback populates convertCursorSlot=333",
                  resolve_ioframebuffer_layout(nullptr, 0u, nullptr, 0u, kSlide, parentVt.data(), 464u, kPureAddr, fbVer) == LateBindStatus::kOk
                  && fbVer.hasConvertCursorSlot && fbVer.convertCursorSlot == kPrimaryFbSlotConvertCursor);
        }

        // Optional DDC symbol tier: renaming/dropping any DDC symbol disables DDC cleanly
        // without failing core IOFramebuffer resolution.
        {
            const char *ddcNames[18] = {
                kSymIOI2CInterfaceMeta, kSymIOI2CInterfaceVtable, kSymIOI2CInterfaceC2, kSymIOI2CInterfaceD2,
                kSymIOI2CInterfaceRegisterI2C, kSymIODisplayParamHandlerMeta, kSymIODisplayParamHandlerVtable,
                kSymIODisplayParamHandlerC2, kSymIODisplayParamHandlerD2, kSymIODisplayAddParameter,
                kSymIODisplaySetParameter, kSymIODisplayParametersKey, kSymIODisplayBrightnessKey,
                kSymIODisplayContrastKey, kSymIODisplaySpeakerVolumeKey, kSymIODisplayAudioMuteKey,
                kSymIODisplayParametersCommitKey, kSymIODisplayCapabilityStringKey,
            };
            std::vector<std::pair<const char *, uint64_t>> fullDdc;
            for (uint32_t i = 0u; i < 18u; ++i) {
                fullDdc.push_back({ ddcNames[i], kGfxVm + 0x5000ULL + i * 0x40ULL });
            }
            const SyntheticSubimage ddcFullImg = build_subimage(gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, fullDdc);
            OptionalDdcSymbols ddcOut {};
            check("resolve_optional_ddc_symbols succeeds when all 18 DDC symbols exist",
                  resolve_optional_ddc_symbols(ddcFullImg.nlist.data(), 18u, ddcFullImg.strtab.data(),
                                               static_cast<uint32_t>(ddcFullImg.strtab.size()), ddcOut)
                  && ddcOut.complete
                  && ddcOut.i2cMeta == kGfxVm + 0x5000ULL
                  && ddcOut.displayKeys[6] == kGfxVm + 0x5000ULL + 17u * 0x40ULL);

            fullDdc.pop_back(); // simulate a macOS point update renaming _gIODisplayCapabilityStringKey
            const SyntheticSubimage ddcMissingImg = build_subimage(gfxUuid, kGfxVm, 0x40000ULL, 0x2000u, 0x3000u, fullDdc);
            OptionalDdcSymbols ddcMiss {};
            check("optional DDC symbol miss fails only DDC tier (ddcOut.complete=false)",
                  !resolve_optional_ddc_symbols(ddcMissingImg.nlist.data(), 17u, ddcMissingImg.strtab.data(),
                                                static_cast<uint32_t>(ddcMissingImg.strtab.size()), ddcMiss)
                  && !ddcMiss.complete);
        }

        const PrimaryFbSlotMap &s = realLay.slots;
        const uint16_t all41Slots[kPrimaryFbOverrideCount] = {
            s.d1, s.d0, s.getMetaClass, s.free, s.setProperties, s.probe, s.start, s.stop,
            s.message, s.doI2CRequest, s.setGammaTable5, s.isConsoleDevice,
            s.getApertureRange, s.getVRAMRange, s.enableController, s.getPixelFormats,
            s.getDisplayModeCount, s.getDisplayModes, s.getInfoForMode, s.getPixelFmtsForMode,
            s.getPixelInfo, s.getCurrentMode, s.setDisplayMode, s.getStartupMode,
            s.setCLUTWithEntries, s.setGammaTable4, s.setAttribute, s.getAttribute,
            s.getTimingInfo, s.validateTiming, s.setDetailedTimings, s.getConnectionCount,
            s.setAttrForConn, s.getAttrForConn, s.setCursorImage, s.setCursorState,
            s.hasDDCConnect, s.getDDCBlock, s.registerInterrupt, s.unregisterInterrupt,
            s.setInterruptState,
        };
        SlotPatch patches41[kPrimaryFbOverrideCount] {};
        for (uint32_t i = 0u; i < kPrimaryFbOverrideCount; ++i) {
            patches41[i] = { all41Slots[i], kOwnLo + 0x100u + i * 0x20u };
        }
        std::vector<uintptr_t> leaf41(350u + kVtableHeaderPtrs + 1u, 0u);
        uint32_t fail41 = 0u;
        check("synthesize_vtable applies all 41 distinct AMDGarnetPrimaryFramebuffer overrides cleanly",
              synthesize_vtable(leaf41.data(), leaf41.size(), parentVt.data(), 350u,
                                patches41, kPrimaryFbOverrideCount, kOwnLo, kOwnHi, &fail41, kPureAddr) == LateBindStatus::kOk);

        // IOI2CInterface layout resolution (sole pure-virtual startIO slot)
        constexpr uint32_t kI2cSlots = 268u;
        std::vector<uintptr_t> i2cVt(kI2cSlots + kVtableHeaderPtrs + 1u, 0u);
        for (uint32_t i = 0u; i < kI2cSlots; ++i) {
            i2cVt[kVtableHeaderPtrs + i] = static_cast<uintptr_t>(kGfxVm + kSlide + 0x8000ULL + i * 16ULL);
        }
        i2cVt[kVtableHeaderPtrs + 266u] = kPureAddr;
        i2cVt[kVtableHeaderPtrs + kI2cSlots] = 0u;

        IOI2CResolvedLayout i2cLay {};
        check("resolve_ioi2cinterface_layout discovers startIO pure slot",
              resolve_ioi2cinterface_layout(i2cVt.data(), 144u, kPureAddr, 185u, i2cLay) == LateBindStatus::kOk
              && i2cLay.nslots == kI2cSlots && i2cLay.startIO == 266u && i2cLay.stop == 185u);

        const SlotPatch i2cPatches[5] = {
            { i2cLay.d1,           kOwnLo + 0x900u },
            { i2cLay.d0,           kOwnLo + 0x920u },
            { i2cLay.getMetaClass, kOwnLo + 0x940u },
            { i2cLay.stop,         kOwnLo + 0x960u },
            { i2cLay.startIO,      kOwnLo + 0x980u },
        };
        std::vector<uintptr_t> i2cLeaf(kI2cSlots + kVtableHeaderPtrs + 1u, 0u);
        check("synthesize_vtable patches all 5 GarnetI2CInterface slots cleanly",
              synthesize_vtable(i2cLeaf.data(), i2cLeaf.size(), i2cVt.data(), kI2cSlots,
                                i2cPatches, 5u, kOwnLo, kOwnHi, nullptr, kPureAddr) == LateBindStatus::kOk);

        i2cVt[kVtableHeaderPtrs + 267u] = kPureAddr;
        check("planted negative: IOI2CInterface with 2 pure slots fails closed",
              resolve_ioi2cinterface_layout(i2cVt.data(), 144u, kPureAddr, 185u, i2cLay) == LateBindStatus::kVtablePureMismatch);

        // 11. IODisplayParameterHandler symbols, 280-slot dynamic layout, synthesis, and negative controls
        {
            const uint64_t kDiskParamBase = kGfxVm + 0x10000ULL;
            const SyntheticSubimage paramImg = build_subimage(
                gfxUuid, kGfxVm, 0x30000ULL, 0x2000u, 0x3000u,
                {
                    { kSymIODisplayParamHandlerMeta,    kDiskParamBase + 0x0000ULL },
                    { kSymIODisplayParamHandlerVtable,  kDiskParamBase + 0x0040ULL },
                    { kSymIODisplayParamHandlerC2,      kDiskParamBase + 0x0100ULL },
                    { kSymIODisplayParamHandlerD2,      kDiskParamBase + 0x0120ULL },
                    { kSymIODisplayAddParameter,        kDiskParamBase + 0x0200ULL },
                    { kSymIODisplaySetParameter,        kDiskParamBase + 0x0280ULL },
                    { kSymIODisplayParametersKey,       kDiskParamBase + 0x1000ULL },
                    { kSymIODisplayBrightnessKey,       kDiskParamBase + 0x1008ULL },
                    { kSymIODisplayContrastKey,         kDiskParamBase + 0x1010ULL },
                    { kSymIODisplaySpeakerVolumeKey,    kDiskParamBase + 0x1018ULL },
                    { kSymIODisplayAudioMuteKey,        kDiskParamBase + 0x1020ULL },
                    { kSymIODisplayParametersCommitKey, kDiskParamBase + 0x1028ULL },
                    { kSymIODisplayCapabilityStringKey, kDiskParamBase + 0x1030ULL },
                });
            SymbolQuery paramSyms[13] = {
                { kSymIODisplayParamHandlerMeta,    0ULL, false },
                { kSymIODisplayParamHandlerVtable,  0ULL, false },
                { kSymIODisplayParamHandlerC2,      0ULL, false },
                { kSymIODisplayParamHandlerD2,      0ULL, false },
                { kSymIODisplayAddParameter,        0ULL, false },
                { kSymIODisplaySetParameter,        0ULL, false },
                { kSymIODisplayParametersKey,       0ULL, false },
                { kSymIODisplayBrightnessKey,       0ULL, false },
                { kSymIODisplayContrastKey,         0ULL, false },
                { kSymIODisplaySpeakerVolumeKey,    0ULL, false },
                { kSymIODisplayAudioMuteKey,        0ULL, false },
                { kSymIODisplayParametersCommitKey, 0ULL, false },
                { kSymIODisplayCapabilityStringKey, 0ULL, false },
            };
            check("resolve_symtab_queries resolves all 13 IODisplayParameterHandler and IODisplay symbols",
                  resolve_symtab_queries(paramImg.nlist.data(),
                                         static_cast<uint32_t>(paramImg.nlist.size() / 16u),
                                         paramImg.strtab.data(),
                                         static_cast<uint32_t>(paramImg.strtab.size()),
                                         paramSyms, 13u) == LateBindStatus::kOk
                  && paramSyms[0].diskAddr == kDiskParamBase
                  && paramSyms[4].diskAddr == kDiskParamBase + 0x0200ULL
                  && paramSyms[12].diskAddr == kDiskParamBase + 0x1030ULL);

            constexpr uint32_t kParamSlots = 280u;
            std::vector<uintptr_t> paramVt(kParamSlots + kVtableHeaderPtrs + 1u, 0u);
            for (uint32_t i = 0u; i < kParamSlots; ++i) {
                paramVt[kVtableHeaderPtrs + i] = static_cast<uintptr_t>(kGfxVm + kSlide + 0x9000ULL + i * 16ULL);
            }
            for (uint32_t s = 266u; s <= 269u; ++s) {
                paramVt[kVtableHeaderPtrs + s] = kPureAddr;
            }
            paramVt[kVtableHeaderPtrs + kParamSlots] = 0u;

            IODisplayParamHandlerResolvedLayout pLay {};
            check("resolve_iodisplay_param_handler_layout discovers all 4 contiguous pure slots (266..269)",
                  resolve_iodisplay_param_handler_layout(paramVt.data(), 136u, kPureAddr, 185u, pLay) == LateBindStatus::kOk
                  && pLay.classSize == 136u
                  && pLay.nslots == kParamSlots
                  && pLay.d1 == 0u && pLay.d0 == 1u && pLay.getMetaClass == 7u && pLay.stop == 185u
                  && pLay.setDisplay == 266u
                  && pLay.doIntegerSet == 267u
                  && pLay.doDataSet == 268u
                  && pLay.doUpdate == 269u);

            const VtableSlotCheck paramPureChecks[kIODisplayParamHandlerPureCount] = {
                { pLay.setDisplay,   0ULL, true },
                { pLay.doIntegerSet, 0ULL, true },
                { pLay.doDataSet,    0ULL, true },
                { pLay.doUpdate,     0ULL, true },
            };
            const ParentClassSpec paramSpec = {
                "GarnetDisplayParameterHandler", "IODisplayParameterHandler",
                pLay.classSize, pLay.nslots,
            };
            check("verify_parent_vtable passes for 136-byte / 280-slot IODisplayParameterHandler",
                  verify_parent_vtable(paramVt.data(), 136u, paramSpec,
                                       paramPureChecks, kIODisplayParamHandlerPureCount, kPureAddr).status == LateBindStatus::kOk);

            const SlotPatch paramPatches[kIODisplayParamHandlerOverrideCount] = {
                { pLay.d1,           kOwnLo + 0xA00u },
                { pLay.d0,           kOwnLo + 0xA20u },
                { pLay.getMetaClass, kOwnLo + 0xA40u },
                { pLay.stop,         kOwnLo + 0xA60u },
                { pLay.setDisplay,   kOwnLo + 0xA80u },
                { pLay.doIntegerSet, kOwnLo + 0xAA0u },
                { pLay.doDataSet,    kOwnLo + 0xAC0u },
                { pLay.doUpdate,     kOwnLo + 0xAE0u },
            };
            std::vector<uintptr_t> paramLeaf(kParamSlots + kVtableHeaderPtrs + 1u, 0u);
            check("synthesize_vtable patches all 8 GarnetDisplayParameterHandler slots with 0 pure slots left",
                  synthesize_vtable(paramLeaf.data(), paramLeaf.size(), paramVt.data(), kParamSlots,
                                    paramPatches, kIODisplayParamHandlerOverrideCount,
                                    kOwnLo, kOwnHi, nullptr, kPureAddr) == LateBindStatus::kOk
                  && paramLeaf[kVtableHeaderPtrs + pLay.setDisplay] == kOwnLo + 0xA80u
                  && paramLeaf[kVtableHeaderPtrs + pLay.doUpdate] == kOwnLo + 0xAE0u
                  && paramLeaf[kVtableHeaderPtrs + 270u] == paramVt[kVtableHeaderPtrs + 270u]);

            uint32_t paramFailSlot = 0u;
            check("planted negative: missing doUpdate patch leaves pure slot and fails closed",
                  synthesize_vtable(paramLeaf.data(), paramLeaf.size(), paramVt.data(), kParamSlots,
                                    paramPatches, kIODisplayParamHandlerOverrideCount - 1u,
                                    kOwnLo, kOwnHi, &paramFailSlot, kPureAddr) == LateBindStatus::kSynthPureRemaining
                  && paramFailSlot == pLay.doUpdate);

            // Shifted build (+4 IOService slots -> 284 slots, stop=189, pure 270..273)
            constexpr uint32_t kShiftedParamSlots = 284u;
            std::vector<uintptr_t> shiftedParamVt(kShiftedParamSlots + kVtableHeaderPtrs + 1u, 0u);
            for (uint32_t i = 0u; i < kShiftedParamSlots; ++i) {
                shiftedParamVt[kVtableHeaderPtrs + i] = static_cast<uintptr_t>(kGfxVm + kSlide + 0xC000ULL + i * 16ULL);
            }
            for (uint32_t s = 270u; s <= 273u; ++s) {
                shiftedParamVt[kVtableHeaderPtrs + s] = kPureAddr;
            }
            IODisplayParamHandlerResolvedLayout shiftedLay {};
            check("resolve_iodisplay_param_handler_layout handles shifted vtable (284 slots, 270..273)",
                  resolve_iodisplay_param_handler_layout(shiftedParamVt.data(), 144u, kPureAddr, 189u, shiftedLay) == LateBindStatus::kOk
                  && shiftedLay.stop == 189u
                  && shiftedLay.setDisplay == 270u
                  && shiftedLay.doIntegerSet == 271u
                  && shiftedLay.doDataSet == 272u
                  && shiftedLay.doUpdate == 273u);

            // Negative controls: non-contiguous pure slots, 5 pure slots, bad class size, colliding stop slot
            {
                auto gapVt = paramVt;
                gapVt[kVtableHeaderPtrs + 269u] = static_cast<uintptr_t>(kGfxVm + kSlide + 0x9990ULL);
                gapVt[kVtableHeaderPtrs + 270u] = kPureAddr;
                check("planted negative: non-contiguous IODisplayParameterHandler pure slots fail closed",
                      resolve_iodisplay_param_handler_layout(gapVt.data(), 136u, kPureAddr, 185u, pLay) == LateBindStatus::kVtablePureMismatch);
            }
            {
                auto extraPureVt = paramVt;
                extraPureVt[kVtableHeaderPtrs + 270u] = kPureAddr;
                check("planted negative: 5 pure slots in IODisplayParameterHandler fails closed",
                      resolve_iodisplay_param_handler_layout(extraPureVt.data(), 136u, kPureAddr, 185u, pLay) == LateBindStatus::kVtablePureMismatch);
            }
            check("planted negative: undersized IODisplayParameterHandler class fails closed",
                  resolve_iodisplay_param_handler_layout(paramVt.data(), 128u, kPureAddr, 185u, pLay) == LateBindStatus::kClassSizeMismatch);
            check("planted negative: stop slot colliding with pure block fails closed",
                  resolve_iodisplay_param_handler_layout(paramVt.data(), 136u, kPureAddr, 266u, pLay) == LateBindStatus::kVtableSlotMismatch);
            check("validate_late_instance_layout passes for 136-byte IODisplayParameterHandler + extra",
                  validate_late_instance_layout(136u, 144u, 152u) == LateBindStatus::kOk);
        }

        // Zero-based SystemKernelExtensions.kc VM offsets (macOS 26 kmutil MH_FILESET format)
        constexpr uint64_t kZeroBaseGfxVm = 0x14CE4000ULL;
        constexpr uint64_t kZeroBaseAccVm = 0x14B65000ULL;
        constexpr uint64_t kZeroBaseSlide = 0xFFFFFF7F80000000ULL;
        const std::vector<uint8_t> zbFs = build_fileset_header({
            { kIOAccel2BundleID,   kZeroBaseAccVm, 0x14B65000ULL },
            { kIOGraphicsBundleID, kZeroBaseGfxVm, 0x14CE4000ULL },
        });
        FilesetEntrySlice zbGfx {}, zbAcc {};
        uint64_t zbSlide = 0ULL;
        check("zero-based KC VM offsets parse and compute dual-anchor slide cleanly",
              parse_fileset_entry(zbFs.data(), zbFs.size(), 0x20000000ULL, kIOGraphicsBundleID, zbGfx) == LateBindStatus::kOk
              && parse_fileset_entry(zbFs.data(), zbFs.size(), 0x20000000ULL, kIOAccel2BundleID, zbAcc) == LateBindStatus::kOk
              && verify_dual_anchor_slide(kZeroBaseGfxVm + 0x3F040ULL + kZeroBaseSlide, kZeroBaseGfxVm + 0x3F040ULL,
                                          kZeroBaseAccVm + 0x815F0ULL + kZeroBaseSlide, kZeroBaseAccVm + 0x815F0ULL,
                                          zbSlide) == LateBindStatus::kOk
              && zbSlide == kZeroBaseSlide
              && !is_valid_syskc_disk_addr(0ULL));

        // 11. Per-PCI BootFbHoldTracker: multi-GPU isolation, armed override, overflow fail-open
        {
            BootFbHoldTracker tr {};
            constexpr uint64_t kGpu0 = 0x100000100ULL;
            constexpr uint64_t kGpu1 = 0x100000200ULL;
            check("BootFbHoldTracker starts unreleased for both GPUs",
                  !tr.is_released(kGpu0, false) && !tr.is_released(kGpu1, false));
            check("releasing secondary GPU1 leaves primary GPU0 hold active",
                  tr.release_pci(kGpu1)
                  && tr.is_released(kGpu1, false)
                  && !tr.is_released(kGpu0, false));
            check("duplicate GPU1 release is idempotent",
                  tr.release_pci(kGpu1) && tr.releasedCount == 1u);
            check("armed=true releases all GPUs regardless of per-PCI table",
                  tr.is_released(kGpu0, true) && !tr.is_released(kGpu0, false));
            tr.release_global();
            check("global release yields hold for all PCI devices",
                  tr.is_released(kGpu0, false) && tr.is_released(0x999ULL, false));

            tr.reset();
            for (uint32_t i = 0u; i < kMaxBootFbHoldSlots; ++i) {
                (void)tr.release_pci(0x2000ULL + i);
            }
            check("table at exact capacity still keeps untracked GPU held",
                  !tr.globalReleased && !tr.is_released(0x9999ULL, false));
            (void)tr.release_pci(0x3000ULL);
            check("overflow fails open to VESA recovery",
                  tr.globalReleased && tr.is_released(0x9999ULL, false));
        }

        // 12. GarnetBootFramebufferHold self-watchdog deadline & truth table
        {
            static_assert(kBootFbHoldDeadlineMs > kDeferredTimeoutMs,
                          "BootFbHold self-watchdog must exceed deferred latebind timeout");
            check("BootFbHold deadline strictly exceeds deferred latebind timeout",
                  kBootFbHoldDeadlineMs == kDeferredTimeoutMs + 15000u);
            check("hold_watchdog_decide releases to IONDRV when unpublished, unreleased, and active",
                  hold_watchdog_decide(false, false, false) == HoldWatchdogAction::kReleaseToIondrv);
            check("hold_watchdog_decide keeps when personality already published",
                  hold_watchdog_decide(true, false, false) == HoldWatchdogAction::kKeep
                  && hold_watchdog_decide(true, true, false) == HoldWatchdogAction::kKeep
                  && hold_watchdog_decide(true, false, true) == HoldWatchdogAction::kKeep
                  && hold_watchdog_decide(true, true, true) == HoldWatchdogAction::kKeep);
            check("hold_watchdog_decide keeps when hold already released",
                  hold_watchdog_decide(false, true, false) == HoldWatchdogAction::kKeep
                  && hold_watchdog_decide(false, true, true) == HoldWatchdogAction::kKeep);
            check("hold_watchdog_decide keeps when driver is stopping",
                  hold_watchdog_decide(false, false, true) == HoldWatchdogAction::kKeep);
        }

        // 13. Build UUID format validation
        {
            check("build_uuid_well_formed accepts valid 32-char lowercase hex UUID",
                  build_uuid_well_formed("0123456789abcdef0123456789abcdef", true));
            check("build_uuid_well_formed accepts all-zero dev default unless rejectAllZero=true",
                  build_uuid_well_formed("00000000000000000000000000000000", false)
                  && !build_uuid_well_formed("00000000000000000000000000000000", true));
            check("build_uuid_well_formed rejects null, uppercase, short, long, and non-hex",
                  !build_uuid_well_formed(nullptr)
                  && !build_uuid_well_formed("")
                  && !build_uuid_well_formed("0123456789ABCDEF0123456789abcdef")
                  && !build_uuid_well_formed("0123456789abcdef0123456789abcde")
                  && !build_uuid_well_formed("0123456789abcdef0123456789abcdef0")
                  && !build_uuid_well_formed("01234567-89ab-cdef-0123-456789abcdef")
                  && !build_uuid_well_formed("0123456789abcdef0123456789abcdeg"));
        }
    }

    test_kext_lock();

    printf("syskc_latebind_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}
