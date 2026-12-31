#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Static Mach-O MH_KEXT_BUNDLE KPI and relocation verifier.

Audits linked x86_64 macOS kernel extension binaries without external tools:
- Rejects truncated, universal/fat, non-x86_64, and non-MH_KEXT_BUNDLE files.
- Validates LC_SEGMENT_64 and section_64 file/VM bounds and section alignment.
- Verifies required executable text, __DATA,__data, and _kmod_info ABI metadata.
- Audits LC_SYMTAB and LC_DYSYMTAB relocation tables, failing closed when local
  relocations target __TEXT,__text (or other executable/non-writable sections),
  which breaks macOS BootKC/SystemKC linking.
- Rejects imports that only Apple kexts may link (com.apple.kpi.private), using
  the export list inside the macOS kernel, or a short built-in list elsewhere.
"""

from __future__ import annotations

import argparse
import bisect
from dataclasses import asdict, dataclass, field
import functools
import json
from pathlib import Path
import plistlib
import stat
import struct
import sys
from typing import Any


# Mach-O header magics
MH_MAGIC = 0xFEEDFACE
MH_CIGAM = 0xCEFAEDFE
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
FAT_MAGIC_64 = 0xCAFEBABF
FAT_CIGAM_64 = 0xBFBAFECA

# CPU types
CPU_TYPE_I386 = 0x00000007
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM = 0x0000000C
CPU_TYPE_ARM64 = 0x0100000C

CPU_NAMES: dict[int, str] = {
    CPU_TYPE_I386: "i386",
    CPU_TYPE_X86_64: "x86_64",
    CPU_TYPE_ARM: "arm",
    CPU_TYPE_ARM64: "arm64",
}

# File types
MH_OBJECT = 0x1
MH_EXECUTE = 0x2
MH_DYLIB = 0x6
MH_BUNDLE = 0x8
MH_KEXT_BUNDLE = 0xB
MH_FILESET = 0xC

FILETYPE_NAMES: dict[int, str] = {
    MH_OBJECT: "MH_OBJECT",
    MH_EXECUTE: "MH_EXECUTE",
    0x3: "MH_FVMLIB",
    0x4: "MH_CORE",
    0x5: "MH_PRELOAD",
    MH_DYLIB: "MH_DYLIB",
    0x7: "MH_DYLINKER",
    MH_BUNDLE: "MH_BUNDLE",
    0x9: "MH_DYLIB_STUB",
    0xA: "MH_DSYM",
    MH_KEXT_BUNDLE: "MH_KEXT_BUNDLE",
    MH_FILESET: "MH_FILESET",
}

# Load commands
LC_SYMTAB = 0x02
LC_DYSYMTAB = 0x0B
LC_SEGMENT_64 = 0x19

# VM protection flags
VM_PROT_READ = 0x1
VM_PROT_WRITE = 0x2
VM_PROT_EXECUTE = 0x4

# Section types and attributes
SECTION_TYPE_MASK = 0x000000FF
S_ZEROFILL = 0x1
S_GB_ZEROFILL = 0xC
S_THREAD_LOCAL_ZEROFILL = 0x12
ZEROFILL_SECTION_TYPES = frozenset({S_ZEROFILL, S_GB_ZEROFILL, S_THREAD_LOCAL_ZEROFILL})

S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400
EXEC_SECTION_ATTRS = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS

# Symbol table n_type masks
N_STAB = 0xE0
N_PEXT = 0x10
N_TYPE = 0x0E
N_EXT = 0x01
N_UNDF = 0x00
N_ABS = 0x02
N_SECT = 0x0E

# x86_64 relocation types (mach-o/x86_64/reloc.h)
X86_64_RELOC_NAMES: dict[int, str] = {
    0: "X86_64_RELOC_UNSIGNED",
    1: "X86_64_RELOC_SIGNED",
    2: "X86_64_RELOC_BRANCH",
    3: "X86_64_RELOC_GOT_LOAD",
    4: "X86_64_RELOC_GOT",
    5: "X86_64_RELOC_SUBTRACTOR",
    6: "X86_64_RELOC_SIGNED_1",
    7: "X86_64_RELOC_SIGNED_2",
    8: "X86_64_RELOC_SIGNED_4",
    9: "X86_64_RELOC_TLV",
}

PRIVATE_KPI = "com.apple.kpi.private"
DEFAULT_KERNEL = Path("/System/Library/Kernels/kernel")
# Used where no macOS kernel is at hand. Every entry was imported by a Garnet kext at some point.
KNOWN_PRIVATE_SYMBOLS = frozenset({
    "_thread_call_cancel_wait",
    "_proc_uniqueid",
    "_pmap_find_phys",
    "_kernel_pmap",
    "_proc_best_name",
    "_fg_get_vnode",
    "_mac_file_check_mmap",
})

MAX_VALID_SECTION_ALIGN = 30
KMOD_INFO_MIN_STRUCT_BYTES = 192
KMOD_INFO_VERSION_V1 = 1


@dataclass(frozen=True)
class Segment64:
    name: str
    vmaddr: int
    vmsize: int
    fileoff: int
    filesize: int
    maxprot: int
    initprot: int
    nsects: int
    flags: int


@dataclass(frozen=True)
class Section64:
    ordinal: int  # 1-based global Mach-O section index
    segname: str
    sectname: str
    addr: int
    size: int
    offset: int
    align: int
    reloff: int
    nreloc: int
    flags: int
    parent_seg: Segment64

    @property
    def qualified_name(self) -> str:
        return f"{self.segname},{self.sectname}"

    @property
    def is_zerofill(self) -> bool:
        return (self.flags & SECTION_TYPE_MASK) in ZEROFILL_SECTION_TYPES

    @property
    def is_executable(self) -> bool:
        return (
            self.sectname == "__text"
            or (self.flags & EXEC_SECTION_ATTRS) != 0
        )

    @property
    def is_nonwritable_segment(self) -> bool:
        return (
            self.parent_seg.name in ("__TEXT", "__TEXT_EXEC", "__LINKEDIT")
            or (self.parent_seg.maxprot & VM_PROT_WRITE) == 0
        )


@dataclass(frozen=True)
class Symbol64:
    index: int
    name: str
    ntype: int
    nsect: int
    ndesc: int
    nvalue: int

    @property
    def is_stab(self) -> bool:
        return (self.ntype & N_STAB) != 0

    @property
    def sym_type(self) -> int:
        return self.ntype & N_TYPE

    @property
    def is_ext(self) -> bool:
        return (self.ntype & N_EXT) != 0

    @property
    def is_defined_sect(self) -> bool:
        return (not self.is_stab) and (self.sym_type == N_SECT)


@dataclass(frozen=True)
class RelocEntry:
    index: int
    address: int
    symbolnum: int
    pcrel: bool
    length: int
    extern: bool
    rtype: int

    @property
    def width(self) -> int:
        return 1 << self.length

    @property
    def rtype_name(self) -> str:
        return X86_64_RELOC_NAMES.get(self.rtype, f"UNKNOWN({self.rtype})")


@dataclass
class VerifyReport:
    path: str
    binary: str
    ok: bool
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    segments: int = 0
    sections: int = 0
    nsyms: int = 0
    nlocrel: int = 0
    nextrel: int = 0
    section_relocs: int = 0
    local_text_relocs: int = 0
    kmod_name: str | None = None
    kmod_version: str | None = None


def _decode_cstr16(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("ascii", errors="replace")


def _parse_reloc_at(data: bytes, offset: int, index: int) -> RelocEntry:
    r_addr, r_info = struct.unpack_from("<iI", data, offset)
    return RelocEntry(
        index=index,
        address=r_addr,
        symbolnum=r_info & 0x00FFFFFF,
        pcrel=bool((r_info >> 24) & 1),
        length=(r_info >> 25) & 3,
        extern=bool((r_info >> 27) & 1),
        rtype=(r_info >> 28) & 0xF,
    )


def resolve_target_binary(input_path: Path) -> tuple[Path | None, str | None]:
    """Resolve a Mach-O binary path or a .kext bundle directory fail-closed."""
    try:
        st = input_path.lstat()
    except OSError as exc:
        return None, f"cannot stat target: {exc}"

    if stat.S_ISLNK(st.st_mode):
        return None, "refusing symlink target (pass the concrete Mach-O file or .kext bundle)"

    if stat.S_ISREG(st.st_mode):
        return input_path, None

    if stat.S_ISDIR(st.st_mode):
        if input_path.suffix != ".kext":
            return None, "directory target must be a .kext bundle"
        plist_path = input_path / "Contents" / "Info.plist"
        try:
            pst = plist_path.lstat()
        except OSError as exc:
            return None, f"bundle missing Contents/Info.plist: {exc}"
        if stat.S_ISLNK(pst.st_mode) or not stat.S_ISREG(pst.st_mode):
            return None, "bundle Contents/Info.plist must be a regular non-symlink file"
        try:
            plist = plistlib.loads(plist_path.read_bytes())
        except Exception as exc:
            return None, f"cannot parse Contents/Info.plist: {exc}"
        exec_name = plist.get("CFBundleExecutable")
        if not isinstance(exec_name, str) or not exec_name or "/" in exec_name or "\\" in exec_name or exec_name in (".", ".."):
            return None, f"invalid CFBundleExecutable in Contents/Info.plist: {exec_name!r}"
        exec_path = input_path / "Contents" / "MacOS" / exec_name
        try:
            est = exec_path.lstat()
        except OSError as exc:
            return None, f"bundle executable missing ({exec_path}): {exc}"
        if stat.S_ISLNK(est.st_mode) or not stat.S_ISREG(est.st_mode):
            return None, f"bundle executable must be a regular non-symlink file: {exec_path}"
        return exec_path, None

    return None, "target is neither a regular file nor a .kext bundle directory"


class SymbolResolver:
    """Maps a (section ordinal, VA) pair to the nearest defined non-STAB symbol."""

    def __init__(self, symbols: list[Symbol64]) -> None:
        grouped: dict[int, list[tuple[int, str]]] = {}
        for s in symbols:
            if s.is_defined_sect and s.name and s.nsect > 0:
                grouped.setdefault(s.nsect, []).append((s.nvalue, s.name))
        self._by_sect: dict[int, tuple[list[int], list[str]]] = {}
        for nsect, pairs in grouped.items():
            pairs.sort(key=lambda item: item[0])
            self._by_sect[nsect] = ([p[0] for p in pairs], [p[1] for p in pairs])

    def describe(self, va: int, nsect: int) -> str:
        bucket = self._by_sect.get(nsect)
        if bucket is None:
            return "<unknown>"
        addrs, names = bucket
        idx = bisect.bisect_right(addrs, va) - 1
        if idx < 0:
            return "<unknown>"
        sym_addr = addrs[idx]
        sym_name = names[idx]
        delta = va - sym_addr
        return sym_name if delta == 0 else f"{sym_name}+0x{delta:x}"


def _locate_section(sections: list[Section64], va: int, width: int) -> Section64 | None:
    for sect in sections:
        if sect.size == 0:
            continue
        if sect.addr <= va and va + width <= sect.addr + sect.size:
            return sect
    return None


def _locate_segment(segments: list[Segment64], va: int) -> Segment64 | None:
    for seg in segments:
        if seg.vmsize > 0 and seg.vmaddr <= va < seg.vmaddr + seg.vmsize:
            return seg
    return None


def private_symbols_of_kernel(data: bytes) -> frozenset[str]:
    """Symbols the kernel exports to Apple kexts only (__LINKINFO,__symbolsets)."""
    if len(data) >= 8 and struct.unpack_from(">I", data)[0] == FAT_MAGIC:
        for i in range(struct.unpack_from(">I", data, 4)[0]):
            cputype, _, off, size, _ = struct.unpack_from(">5I", data, 8 + 20 * i)
            if cputype == CPU_TYPE_X86_64:
                data = data[off:off + size]
                break
    if len(data) < 32 or struct.unpack_from("<I", data)[0] != MH_MAGIC_64:
        raise ValueError("not an x86_64 Mach-O kernel")
    off = 32
    for _ in range(struct.unpack_from("<I", data, 16)[0]):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmd == LC_SEGMENT_64:
            for k in range(struct.unpack_from("<I", data, off + 64)[0]):
                sect = off + 72 + 80 * k
                if data[sect:sect + 16].rstrip(b"\0") != b"__symbolsets":
                    continue
                size, fileoff = struct.unpack_from("<QI", data, sect + 40)
                plist = plistlib.loads(data[fileoff:fileoff + size].rstrip(b"\0"))
                public: set[str] = set()
                private: set[str] = set()
                for entry in plist["SymbolsSets"]:
                    names = {s if isinstance(s, str) else s.get("SymbolName", "") for s in entry["Symbols"]}
                    (private if entry["CFBundleIdentifier"] == PRIVATE_KPI else public).update(names)
                if not public or not private:
                    raise ValueError("the kernel's export list is incomplete")
                return frozenset(private - public)
        off += cmdsize
    raise ValueError("no __symbolsets section")


@functools.lru_cache(maxsize=None)
def private_symbols(kernel: Path) -> frozenset[str]:
    """The kernel's own list plus the built-in one; the built-in one alone without a kernel."""
    if not kernel.exists():
        return KNOWN_PRIVATE_SYMBOLS
    return private_symbols_of_kernel(kernel.read_bytes()) | KNOWN_PRIVATE_SYMBOLS


def verify_macho_bytes(
    data: bytes,
    *,
    display_path: str,
    binary_path: str | None = None,
    allow_local_text_relocs: int = 0,
    require_kmod_entry: bool = False,
    forbidden_imports: frozenset[str] = KNOWN_PRIVATE_SYMBOLS,
) -> VerifyReport:
    """Validate raw x86_64 MH_KEXT_BUNDLE bytes and return a structured report."""
    report = VerifyReport(
        path=display_path,
        binary=binary_path or display_path,
        ok=False,
    )
    file_size = len(data)
    if file_size < 32:
        report.errors.append(
            f"truncated Mach-O header: expected >= 32 bytes, got {file_size}"
        )
        return report

    magic_le, cputype, _cpusubtype, filetype, ncmds, sizeofcmds, _flags, _reserved = (
        struct.unpack_from("<8I", data, 0)
    )
    magic_be = struct.unpack_from(">I", data, 0)[0]

    if magic_be in (FAT_MAGIC, FAT_MAGIC_64) or magic_le in (FAT_MAGIC, FAT_CIGAM, FAT_MAGIC_64, FAT_CIGAM_64):
        report.errors.append(
            f"universal/fat Mach-O binary (magic 0x{magic_be:08x}) is not supported; "
            "expected thin little-endian x86_64 MH_KEXT_BUNDLE"
        )
        return report

    if magic_le in (MH_MAGIC, MH_CIGAM):
        report.errors.append(
            f"32-bit Mach-O binary (magic 0x{magic_le:08x}) is not supported; "
            f"expected 64-bit MH_MAGIC_64 (0x{MH_MAGIC_64:08x})"
        )
        return report

    if magic_le == MH_CIGAM_64:
        report.errors.append(
            f"big-endian 64-bit Mach-O binary (magic 0x{magic_le:08x}) is not supported; "
            f"expected little-endian MH_MAGIC_64 (0x{MH_MAGIC_64:08x})"
        )
        return report

    if magic_le != MH_MAGIC_64:
        report.errors.append(
            f"invalid Mach-O magic 0x{magic_le:08x} (expected MH_MAGIC_64 0x{MH_MAGIC_64:08x})"
        )
        return report

    if cputype != CPU_TYPE_X86_64:
        got_cpu = CPU_NAMES.get(cputype, f"0x{cputype:08x}")
        report.errors.append(
            f"unsupported CPU type {got_cpu} (0x{cputype:08x}); expected x86_64 (0x{CPU_TYPE_X86_64:08x})"
        )
        return report

    if filetype != MH_KEXT_BUNDLE:
        got_ft = FILETYPE_NAMES.get(filetype, f"0x{filetype:x}")
        report.errors.append(
            f"unexpected Mach-O filetype {got_ft} (0x{filetype:x}); expected MH_KEXT_BUNDLE (0x{MH_KEXT_BUNDLE:x})"
        )
        return report

    cmd_end = 32 + sizeofcmds
    if ncmds == 0:
        report.errors.append("Mach-O header declares 0 load commands")
        return report
    if cmd_end > file_size:
        report.errors.append(
            f"load commands exceed file size: 32 + {sizeofcmds} = {cmd_end} > {file_size}"
        )
        return report

    segments: list[Segment64] = []
    sections: list[Section64] = []
    symtab_raw: tuple[int, int, int, int] | None = None
    dysym_raw: tuple[int, ...] | None = None

    pos = 32
    for cmd_idx in range(ncmds):
        if pos + 8 > cmd_end:
            report.errors.append(
                f"truncated load command #{cmd_idx} header at offset 0x{pos:x} (cmd_end=0x{cmd_end:x})"
            )
            return report
        cmd, cmdsize = struct.unpack_from("<II", data, pos)
        if cmdsize < 8 or (cmdsize % 4) != 0 or pos + cmdsize > cmd_end:
            report.errors.append(
                f"invalid load command #{cmd_idx} (cmd=0x{cmd:x}) size={cmdsize} at offset 0x{pos:x} (cmd_end=0x{cmd_end:x})"
            )
            return report

        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                report.errors.append(
                    f"truncated LC_SEGMENT_64 at offset 0x{pos:x}: cmdsize={cmdsize} < 72"
                )
                return report
            segname = _decode_cstr16(data[pos + 8 : pos + 24])
            vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, sflags = (
                struct.unpack_from("<4Q4I", data, pos + 24)
            )
            needed = 72 + nsects * 80
            if needed > cmdsize:
                report.errors.append(
                    f"LC_SEGMENT_64 {segname!r} at 0x{pos:x} declares {nsects} sections requiring {needed} bytes > cmdsize={cmdsize}"
                )
                return report
            seg = Segment64(
                name=segname,
                vmaddr=vmaddr,
                vmsize=vmsize,
                fileoff=fileoff,
                filesize=filesize,
                maxprot=maxprot,
                initprot=initprot,
                nsects=nsects,
                flags=sflags,
            )
            segments.append(seg)

            if fileoff + filesize > file_size:
                report.errors.append(
                    f"segment {segname} file range [0x{fileoff:x}, 0x{fileoff + filesize:x}) exceeds file size 0x{file_size:x}"
                )
            if filesize > 0 and filesize > vmsize:
                report.errors.append(
                    f"segment {segname} filesize 0x{filesize:x} exceeds vmsize 0x{vmsize:x}"
                )

            spos = pos + 72
            for _ in range(nsects):
                sectname = _decode_cstr16(data[spos : spos + 16])
                s_segname = _decode_cstr16(data[spos + 16 : spos + 32])
                s_addr, s_size, s_off, s_align, s_reloff, s_nreloc, s_flags, _r1, _r2, _r3 = (
                    struct.unpack_from("<2Q8I", data, spos + 32)
                )
                sect = Section64(
                    ordinal=len(sections) + 1,
                    segname=s_segname,
                    sectname=sectname,
                    addr=s_addr,
                    size=s_size,
                    offset=s_off,
                    align=s_align,
                    reloff=s_reloff,
                    nreloc=s_nreloc,
                    flags=s_flags,
                    parent_seg=seg,
                )
                sections.append(sect)

                if s_segname != seg.name:
                    report.errors.append(
                        f"section {sect.qualified_name} declares segname {s_segname!r} != parent segment {seg.name!r}"
                    )

                if s_align > MAX_VALID_SECTION_ALIGN:
                    report.errors.append(
                        f"section {sect.qualified_name} declares invalid alignment 2^{s_align}"
                    )
                else:
                    align_bytes = 1 << s_align
                    if (s_addr % align_bytes) != 0:
                        report.errors.append(
                            f"section {sect.qualified_name} vmaddr 0x{s_addr:x} is not aligned to 2^{s_align} ({align_bytes} bytes)"
                        )

                if s_addr < seg.vmaddr or s_addr + s_size > seg.vmaddr + seg.vmsize:
                    report.errors.append(
                        f"section {sect.qualified_name} VM range [0x{s_addr:x}, 0x{s_addr + s_size:x}) "
                        f"exceeds segment {seg.name} [0x{seg.vmaddr:x}, 0x{seg.vmaddr + seg.vmsize:x})"
                    )

                if not sect.is_zerofill and s_size > 0:
                    if s_off + s_size > file_size:
                        report.errors.append(
                            f"section {sect.qualified_name} file range [0x{s_off:x}, 0x{s_off + s_size:x}) "
                            f"exceeds file size 0x{file_size:x}"
                        )
                    elif s_off < seg.fileoff or s_off + s_size > seg.fileoff + seg.filesize:
                        report.errors.append(
                            f"section {sect.qualified_name} file range [0x{s_off:x}, 0x{s_off + s_size:x}) "
                            f"exceeds segment {seg.name} file range [0x{seg.fileoff:x}, 0x{seg.fileoff + seg.filesize:x})"
                        )
                    elif (s_off - seg.fileoff) != (s_addr - seg.vmaddr):
                        report.errors.append(
                            f"section {sect.qualified_name} file offset delta 0x{s_off - seg.fileoff:x} "
                            f"does not match VM delta 0x{s_addr - seg.vmaddr:x} inside {seg.name}"
                        )

                if s_nreloc > 0:
                    if s_reloff == 0 or s_reloff + s_nreloc * 8 > file_size:
                        report.errors.append(
                            f"section {sect.qualified_name} relocation table "
                            f"(reloff=0x{s_reloff:x}, nreloc={s_nreloc}) exceeds file size 0x{file_size:x}"
                        )

                spos += 80

        elif cmd == LC_SYMTAB:
            if cmdsize < 24:
                report.errors.append(
                    f"truncated LC_SYMTAB at offset 0x{pos:x}: cmdsize={cmdsize} < 24"
                )
                return report
            if symtab_raw is not None:
                report.errors.append("duplicate LC_SYMTAB load command")
            symtab_raw = struct.unpack_from("<4I", data, pos + 8)

        elif cmd == LC_DYSYMTAB:
            if cmdsize < 80:
                report.errors.append(
                    f"truncated LC_DYSYMTAB at offset 0x{pos:x}: cmdsize={cmdsize} < 80"
                )
                return report
            if dysym_raw is not None:
                report.errors.append("duplicate LC_DYSYMTAB load command")
            dysym_raw = struct.unpack_from("<18I", data, pos + 8)

        pos += cmdsize

    report.segments = len(segments)
    report.sections = len(sections)

    if not segments:
        report.errors.append("missing LC_SEGMENT_64 load commands")
        return report

    # Check overlapping segment VM ranges
    vm_segs = sorted((s for s in segments if s.vmsize > 0), key=lambda s: s.vmaddr)
    for prev, curr in zip(vm_segs, vm_segs[1:]):
        if prev.vmaddr + prev.vmsize > curr.vmaddr:
            report.errors.append(
                f"overlapping segment VM ranges: {prev.name} [0x{prev.vmaddr:x}, 0x{prev.vmaddr + prev.vmsize:x}) "
                f"and {curr.name} [0x{curr.vmaddr:x}, 0x{curr.vmaddr + curr.vmsize:x})"
            )

    # Check required kext sections
    text_sections = [
        s for s in sections if s.segname in ("__TEXT", "__TEXT_EXEC") and s.sectname == "__text"
    ]
    data_sections = [s for s in sections if s.segname == "__DATA" and s.sectname == "__data"]
    if not text_sections:
        report.errors.append("missing executable __TEXT,__text section")
    elif all(s.size == 0 for s in text_sections):
        report.errors.append("__TEXT,__text section is empty")
    if not data_sections:
        report.errors.append("missing __DATA,__data section (required for _kmod_info)")

    # Validate LC_SYMTAB
    symbols: list[Symbol64] = []
    if symtab_raw is None:
        report.errors.append("missing LC_SYMTAB load command")
    else:
        symoff, nsyms, stroff, strsize = symtab_raw
        report.nsyms = nsyms
        if symoff > file_size or symoff + nsyms * 16 > file_size:
            report.errors.append(
                f"LC_SYMTAB symbol table (symoff=0x{symoff:x}, nsyms={nsyms}) exceeds file size 0x{file_size:x}"
            )
        if stroff > file_size or stroff + strsize > file_size:
            report.errors.append(
                f"LC_SYMTAB string table (stroff=0x{stroff:x}, strsize=0x{strsize:x}) exceeds file size 0x{file_size:x}"
            )
        if nsyms > 0 and strsize == 0:
            report.errors.append("LC_SYMTAB has symbols but strsize == 0")

        if (
            symoff + nsyms * 16 <= file_size
            and stroff + strsize <= file_size
            and (nsyms == 0 or strsize > 0)
        ):
            strtab = data[stroff : stroff + strsize]
            oob_strx = 0
            for idx in range(nsyms):
                strx, ntype, nsect, ndesc, nvalue = struct.unpack_from(
                    "<IBBHQ", data, symoff + idx * 16
                )
                if strx >= strsize:
                    oob_strx += 1
                    name = ""
                else:
                    nul = strtab.find(b"\x00", strx)
                    raw_name = strtab[strx:] if nul < 0 else strtab[strx:nul]
                    name = raw_name.decode("utf-8", errors="replace")
                symbols.append(Symbol64(idx, name, ntype, nsect, ndesc, nvalue))
                if ntype & N_STAB == 0 and ntype & N_TYPE == N_UNDF and name in forbidden_imports:
                    report.errors.append(
                        f"import {name} is exported to Apple kexts only ({PRIVATE_KPI}); an AuxKC cannot link it"
                    )
            if oob_strx > 0:
                report.errors.append(
                    f"LC_SYMTAB contains {oob_strx} symbol(s) with out-of-bounds n_strx >= 0x{strsize:x}"
                )

    resolver = SymbolResolver(symbols)

    # Validate _kmod_info and optional kmod entry ABI symbols
    non_stab_by_name: dict[str, list[Symbol64]] = {}
    for sym in symbols:
        if not sym.is_stab and sym.name:
            non_stab_by_name.setdefault(sym.name, []).append(sym)

    kmod_syms = [s for s in non_stab_by_name.get("_kmod_info", []) if s.is_defined_sect]
    if not kmod_syms:
        report.errors.append("missing defined _kmod_info symbol in LC_SYMTAB")
    else:
        kmod = kmod_syms[0]
        if not kmod.is_ext:
            report.errors.append(
                f"_kmod_info must be external (N_EXT); got n_type=0x{kmod.ntype:02x}"
            )
        if not (1 <= kmod.nsect <= len(sections)):
            report.errors.append(
                f"_kmod_info has out-of-range section ordinal {kmod.nsect} (sections={len(sections)})"
            )
        else:
            ksect = sections[kmod.nsect - 1]
            if ksect.qualified_name != "__DATA,__data":
                report.errors.append(
                    f"_kmod_info must reside in __DATA,__data; found in {ksect.qualified_name}"
                )
            elif not (ksect.addr <= kmod.nvalue < ksect.addr + ksect.size):
                report.errors.append(
                    f"_kmod_info address 0x{kmod.nvalue:x} lies outside {ksect.qualified_name} "
                    f"[0x{ksect.addr:x}, 0x{ksect.addr + ksect.size:x})"
                )
            elif not ksect.is_zerofill:
                koff = ksect.offset + (kmod.nvalue - ksect.addr)
                if koff + KMOD_INFO_MIN_STRUCT_BYTES <= min(file_size, ksect.offset + ksect.size):
                    _next_ptr, info_ver, _kmod_id = struct.unpack_from("<Qii", data, koff)
                    if info_ver == KMOD_INFO_VERSION_V1:
                        report.kmod_name = data[koff + 16 : koff + 80].split(b"\x00", 1)[0].decode(
                            "ascii", errors="replace"
                        )
                        report.kmod_version = data[koff + 80 : koff + 144].split(b"\x00", 1)[0].decode(
                            "ascii", errors="replace"
                        )

    for text_sym_name in ("__start", "__stop"):
        found = [s for s in non_stab_by_name.get(text_sym_name, []) if s.is_defined_sect]
        if not found:
            if require_kmod_entry:
                report.errors.append(f"missing required kmod entry symbol {text_sym_name}")
            continue
        sym = found[0]
        if not (1 <= sym.nsect <= len(sections)):
            report.errors.append(
                f"{text_sym_name} has invalid section ordinal {sym.nsect}"
            )
        else:
            ssect = sections[sym.nsect - 1]
            if not ssect.is_executable:
                report.errors.append(
                    f"{text_sym_name} must reside in an executable text section; found in {ssect.qualified_name}"
                )

    for data_sym_name in ("__realmain", "__antimain"):
        found = [s for s in non_stab_by_name.get(data_sym_name, []) if s.is_defined_sect]
        if not found:
            if require_kmod_entry:
                report.errors.append(f"missing required kmod entry symbol {data_sym_name}")
            continue
        sym = found[0]
        if not (1 <= sym.nsect <= len(sections)):
            report.errors.append(
                f"{data_sym_name} has invalid section ordinal {sym.nsect}"
            )
        else:
            ssect = sections[sym.nsect - 1]
            if ssect.is_executable or ssect.is_nonwritable_segment:
                report.errors.append(
                    f"{data_sym_name} must reside in a writable data/bss section; found in {ssect.qualified_name}"
                )

    # Validate LC_DYSYMTAB and relocations
    reloc_base = next((s.vmaddr for s in segments if s.name != "__PAGEZERO"), 0)

    def _audit_local_reloc(
        r: RelocEntry,
        va: int,
        origin_label: str,
        owning_sect: Section64 | None,
    ) -> None:
        if r.address < 0:
            report.errors.append(
                f"{origin_label}[{r.index}]: invalid negative/scattered r_address 0x{r.address & 0xFFFFFFFF:08x}"
            )
            return
        if r.extern:
            report.errors.append(
                f"{origin_label}[{r.index}]: local relocation entry unexpectedly has r_extern=1 at va=0x{va:x}"
            )
            return
        if r.rtype not in X86_64_RELOC_NAMES:
            report.errors.append(
                f"{origin_label}[{r.index}]: unknown x86_64 relocation type {r.rtype} at va=0x{va:x}"
            )
            return
        if r.symbolnum > len(sections):
            report.errors.append(
                f"{origin_label}[{r.index}]: invalid target section ordinal {r.symbolnum} "
                f"(max {len(sections)}) at va=0x{va:x}"
            )
            return

        if owning_sect is not None:
            if not (owning_sect.addr <= va and va + r.width <= owning_sect.addr + owning_sect.size):
                report.errors.append(
                    f"{origin_label}[{r.index}]: local relocation va=0x{va:x} (width={r.width}) "
                    f"exceeds owning section {owning_sect.qualified_name} "
                    f"[0x{owning_sect.addr:x}, 0x{owning_sect.addr + owning_sect.size:x})"
                )
                return
            sect = owning_sect
        else:
            sect = _locate_section(sections, va, r.width)
            if sect is None:
                seg = _locate_segment(segments, va)
                seg_desc = seg.name if seg is not None else "<unmapped>"
                report.errors.append(
                    f"{origin_label}[{r.index}]: local relocation va=0x{va:x} (width={r.width}) "
                    f"is outside any section (segment={seg_desc})"
                )
                return
        if sect.is_zerofill:
            report.errors.append(
                f"{origin_label}[{r.index}]: local relocation va=0x{va:x} targets zerofill section {sect.qualified_name}"
            )
            return
        file_off = sect.offset + (va - sect.addr)
        if file_off + r.width > file_size:
            report.errors.append(
                f"{origin_label}[{r.index}]: local relocation va=0x{va:x} file range "
                f"[0x{file_off:x}, 0x{file_off + r.width:x}) exceeds file size 0x{file_size:x}"
            )
            return

        target_sect_desc = (
            "R_ABS"
            if r.symbolnum == 0
            else sections[r.symbolnum - 1].qualified_name
        )
        sym_desc = resolver.describe(va, sect.ordinal)

        if sect.is_executable:
            report.local_text_relocs += 1
            msg = (
                f"disallowed local relocation in executable section {sect.qualified_name} "
                f"at va=0x{va:x} ({sym_desc}, file_off=0x{file_off:x}, "
                f"{origin_label}[{r.index}], type={r.rtype_name}, pcrel={int(r.pcrel)}, "
                f"width={r.width}, target={target_sect_desc})"
            )
            if allow_local_text_relocs == 0:
                report.errors.append(msg)
            else:
                report.warnings.append(msg)
        elif sect.is_nonwritable_segment:
            report.errors.append(
                f"disallowed local relocation in non-writable section {sect.qualified_name} "
                f"at va=0x{va:x} ({sym_desc}, file_off=0x{file_off:x}, "
                f"{origin_label}[{r.index}], type={r.rtype_name}, pcrel={int(r.pcrel)}, "
                f"width={r.width}, target={target_sect_desc})"
            )

    def _audit_external_reloc(
        r: RelocEntry,
        va: int,
        origin_label: str,
        owning_sect: Section64 | None,
    ) -> None:
        if r.address < 0:
            report.errors.append(
                f"{origin_label}[{r.index}]: invalid negative/scattered r_address 0x{r.address & 0xFFFFFFFF:08x}"
            )
            return
        if not r.extern:
            report.errors.append(
                f"{origin_label}[{r.index}]: external relocation entry unexpectedly has r_extern=0 at va=0x{va:x}"
            )
            return
        if r.rtype not in X86_64_RELOC_NAMES:
            report.errors.append(
                f"{origin_label}[{r.index}]: unknown x86_64 relocation type {r.rtype} at va=0x{va:x}"
            )
            return
        if symtab_raw is not None and r.symbolnum >= len(symbols):
            report.errors.append(
                f"{origin_label}[{r.index}]: external relocation symbol index {r.symbolnum} "
                f"out of bounds (nsyms={len(symbols)}) at va=0x{va:x}"
            )
            return

        if owning_sect is not None:
            if not (owning_sect.addr <= va and va + r.width <= owning_sect.addr + owning_sect.size):
                report.errors.append(
                    f"{origin_label}[{r.index}]: external relocation va=0x{va:x} (width={r.width}) "
                    f"exceeds owning section {owning_sect.qualified_name} "
                    f"[0x{owning_sect.addr:x}, 0x{owning_sect.addr + owning_sect.size:x})"
                )
                return
            sect = owning_sect
        else:
            sect = _locate_section(sections, va, r.width)
            if sect is None:
                seg = _locate_segment(segments, va)
                seg_desc = seg.name if seg is not None else "<unmapped>"
                report.errors.append(
                    f"{origin_label}[{r.index}]: external relocation va=0x{va:x} (width={r.width}) "
                    f"is outside any section (segment={seg_desc})"
                )
                return
        if sect.is_zerofill:
            report.errors.append(
                f"{origin_label}[{r.index}]: external relocation va=0x{va:x} targets zerofill section {sect.qualified_name}"
            )
            return
        file_off = sect.offset + (va - sect.addr)
        if file_off + r.width > file_size:
            report.errors.append(
                f"{origin_label}[{r.index}]: external relocation va=0x{va:x} file range "
                f"[0x{file_off:x}, 0x{file_off + r.width:x}) exceeds file size 0x{file_size:x}"
            )

    if dysym_raw is None:
        report.errors.append("missing LC_DYSYMTAB load command")
    else:
        ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym = dysym_raw[0:6]
        extreloff, nextrel, locreloff, nlocrel = dysym_raw[14:18]
        report.nlocrel = nlocrel
        report.nextrel = nextrel

        if symtab_raw is not None:
            nsyms = symtab_raw[1]
            for label, start, count in (
                ("local", ilocalsym, nlocalsym),
                ("extdef", iextdefsym, nextdefsym),
                ("undef", iundefsym, nundefsym),
            ):
                if start + count > nsyms:
                    report.errors.append(
                        f"LC_DYSYMTAB {label} symbol range [{start}, {start + count}) exceeds nsyms={nsyms}"
                    )

        locrel_bounds_ok = True
        if locreloff > file_size or locreloff + nlocrel * 8 > file_size:
            report.errors.append(
                f"LC_DYSYMTAB local relocation table (locreloff=0x{locreloff:x}, nlocrel={nlocrel}, "
                f"bytes={nlocrel * 8}) exceeds file size 0x{file_size:x}"
            )
            locrel_bounds_ok = False
        elif nlocrel > 0 and locreloff == 0:
            report.errors.append(
                f"LC_DYSYMTAB declares nlocrel={nlocrel} with locreloff=0"
            )
            locrel_bounds_ok = False

        extrel_bounds_ok = True
        if extreloff > file_size or extreloff + nextrel * 8 > file_size:
            report.errors.append(
                f"LC_DYSYMTAB external relocation table (extreloff=0x{extreloff:x}, nextrel={nextrel}, "
                f"bytes={nextrel * 8}) exceeds file size 0x{file_size:x}"
            )
            extrel_bounds_ok = False
        elif nextrel > 0 and extreloff == 0:
            report.errors.append(
                f"LC_DYSYMTAB declares nextrel={nextrel} with extreloff=0"
            )
            extrel_bounds_ok = False

        if locrel_bounds_ok:
            for idx in range(nlocrel):
                r = _parse_reloc_at(data, locreloff + idx * 8, idx)
                _audit_local_reloc(r, reloc_base + r.address, "locrel", None)

        if extrel_bounds_ok:
            for idx in range(nextrel):
                r = _parse_reloc_at(data, extreloff + idx * 8, idx)
                _audit_external_reloc(r, reloc_base + r.address, "extrel", None)

    # Also audit per-section relocations if present (prevents bypassing LC_DYSYMTAB).
    for sect in sections:
        if sect.nreloc == 0:
            continue
        report.section_relocs += sect.nreloc
        if sect.reloff == 0 or sect.reloff + sect.nreloc * 8 > file_size:
            continue  # Already recorded as an error during section validation.
        for idx in range(sect.nreloc):
            r = _parse_reloc_at(data, sect.reloff + idx * 8, idx)
            va = sect.addr + r.address
            origin = f"sectrel({sect.qualified_name})"
            if r.extern:
                _audit_external_reloc(r, va, origin, sect)
            else:
                _audit_local_reloc(r, va, origin, sect)

    report.ok = len(report.errors) == 0
    return report


def verify_path(
    target: Path,
    *,
    allow_local_text_relocs: int = 0,
    require_kmod_entry: bool = False,
    forbidden_imports: frozenset[str] = KNOWN_PRIVATE_SYMBOLS,
) -> VerifyReport:
    """Resolve and verify a Mach-O kext binary or .kext bundle path."""
    resolved, err = resolve_target_binary(target)
    if err is not None or resolved is None:
        return VerifyReport(
            path=str(target),
            binary=str(target),
            ok=False,
            errors=[err or "unable to resolve target"],
        )
    try:
        raw = resolved.read_bytes()
    except OSError as exc:
        return VerifyReport(
            path=str(target),
            binary=str(resolved),
            ok=False,
            errors=[f"cannot read binary: {exc}"],
        )
    return verify_macho_bytes(
        raw,
        display_path=str(target),
        binary_path=str(resolved),
        allow_local_text_relocs=allow_local_text_relocs,
        require_kmod_entry=require_kmod_entry,
        forbidden_imports=forbidden_imports,
    )


def _parse_allow_flag(raw: str) -> int:
    if raw not in ("0", "1"):
        raise argparse.ArgumentTypeError("expected 0 or 1")
    return int(raw)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "targets",
        nargs="+",
        type=Path,
        help="Path(s) to linked x86_64 MH_KEXT_BUNDLE binaries or .kext bundle directories",
    )
    parser.add_argument(
        "--allow-local-text-relocs",
        type=_parse_allow_flag,
        default=0,
        metavar="{0,1}",
        help="0 (default, strict): fail on local relocations in __TEXT,__text; 1: warn only",
    )
    parser.add_argument(
        "--require-kmod-entry",
        action="store_true",
        help="Also require __start, __stop, __realmain, and __antimain kmod entry symbols",
    )
    parser.add_argument(
        "--max-diagnostics",
        type=int,
        default=20,
        help="Maximum error/warning lines printed per binary in text mode (default: 20)",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON report to stdout",
    )
    parser.add_argument(
        "-q",
        "--quiet",
        action="store_true",
        help="Suppress per-file PASS lines in text mode",
    )
    parser.add_argument(
        "--kernel",
        type=Path,
        default=DEFAULT_KERNEL,
        help="macOS kernel whose export list decides which imports are private (default: %(default)s)",
    )
    args = parser.parse_args(argv)
    try:
        forbidden = private_symbols(args.kernel)
    except (OSError, ValueError, KeyError, struct.error, plistlib.InvalidFileException) as exc:
        print(f"verify-kext-kpi: cannot read the export list of {args.kernel}: {exc}", file=sys.stderr)
        return 1

    reports = [
        verify_path(
            target,
            allow_local_text_relocs=args.allow_local_text_relocs,
            require_kmod_entry=args.require_kmod_entry,
            forbidden_imports=forbidden,
        )
        for target in args.targets
    ]
    passed = sum(1 for r in reports if r.ok)
    failed = len(reports) - passed
    all_ok = failed == 0

    if args.json:
        payload: dict[str, Any] = {
            "ok": all_ok,
            "checked": len(reports),
            "passed": passed,
            "failed": failed,
            "allow_local_text_relocs": args.allow_local_text_relocs,
            "results": [asdict(r) for r in reports],
        }
        print(json.dumps(payload, indent=2))
        return 0 if all_ok else 1

    cap = max(1, args.max_diagnostics)
    for rep in reports:
        kmod_tag = (
            f", kmod={rep.kmod_name}@{rep.kmod_version}"
            if rep.kmod_name and rep.kmod_version
            else ""
        )
        if rep.ok:
            if not args.quiet:
                print(
                    f"verify-kext-kpi: PASS {rep.binary} "
                    f"(segs={rep.segments}, sects={rep.sections}, syms={rep.nsyms}, "
                    f"locrel={rep.nlocrel}, extrel={rep.nextrel}, "
                    f"local_text_relocs={rep.local_text_relocs}{kmod_tag})"
                )
            for warn in rep.warnings[:cap]:
                print(f"  WARN: {warn}", file=sys.stderr)
            if len(rep.warnings) > cap:
                print(
                    f"  WARN: ... (+{len(rep.warnings) - cap} more warning(s))",
                    file=sys.stderr,
                )
        else:
            print(
                f"verify-kext-kpi: FAIL {rep.binary} ({len(rep.errors)} error(s))",
                file=sys.stderr,
            )
            for err in rep.errors[:cap]:
                print(f"  ERROR: {err}", file=sys.stderr)
            if len(rep.errors) > cap:
                print(
                    f"  ERROR: ... (+{len(rep.errors) - cap} more error(s))",
                    file=sys.stderr,
                )

    return 0 if all_ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
