#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Unit tests for tools/ci/verify-kext-kpi.py."""

from __future__ import annotations

import json
from pathlib import Path
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
VERIFIER = REPO_ROOT / "tools/ci/verify-kext-kpi.py"

MH_MAGIC = 0xFEEDFACE
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF

CPU_TYPE_I386 = 0x00000007
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C

MH_OBJECT = 0x1
MH_EXECUTE = 0x2
MH_DYLIB = 0x6
MH_KEXT_BUNDLE = 0xB

LC_SYMTAB = 0x02
LC_DYSYMTAB = 0x0B
LC_SEGMENT_64 = 0x19

VM_PROT_READ = 0x1
VM_PROT_WRITE = 0x2
VM_PROT_EXECUTE = 0x4

S_ZEROFILL = 0x1
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

N_UNDF = 0x00
N_SECT = 0x0E
N_EXT = 0x01
N_PEXT = 0x10


def pack_reloc(
    address: int,
    symbolnum: int,
    *,
    pcrel: int = 0,
    length: int = 3,
    extern: int = 0,
    rtype: int = 0,
) -> bytes:
    r_info = (
        (symbolnum & 0x00FFFFFF)
        | ((pcrel & 1) << 24)
        | ((length & 3) << 25)
        | ((extern & 1) << 27)
        | ((rtype & 0xF) << 28)
    )
    return struct.pack("<iI", address, r_info)


def pack_kmod_info(name: str = "org.garnet.synth", version: str = "0.3.0") -> bytes:
    buf = bytearray(192)
    struct.pack_into("<Qii", buf, 0, 0, 1, 0)
    nb = name.encode("ascii")[:63]
    vb = version.encode("ascii")[:63]
    buf[16 : 16 + len(nb)] = nb
    buf[80 : 80 + len(vb)] = vb
    return bytes(buf)


def build_synthetic_kext(
    *,
    magic: int = MH_MAGIC_64,
    cputype: int = CPU_TYPE_X86_64,
    filetype: int = MH_KEXT_BUNDLE,
    include_data_section: bool = True,
    include_symtab: bool = True,
    include_dysymtab: bool = True,
    include_kmod_info: bool = True,
    include_kmod_entry: bool = True,
    kmod_info_sect: int | None = None,
    kmod_info_ntype: int = N_SECT | N_EXT,
    start_sect: int = 1,
    text_align: int = 4,
    text_addr_override: int | None = None,
    locrels: list[bytes] | None = None,
    extrels: list[bytes] | None = None,
    text_sect_relocs: list[bytes] | None = None,
    override_nlocrel: int | None = None,
    override_locreloff: int | None = None,
    override_nextrel: int | None = None,
    override_extreloff: int | None = None,
    override_sizeofcmds: int | None = None,
    truncate_to: int | None = None,
    kernel_import: str = "_IOLog",
) -> bytes:
    """Construct a valid minimal 64-bit x86_64 MH_KEXT_BUNDLE with controlled faults.

    Layout:
      __TEXT     vm=[0x0000, 0x1000) file=[0x0000, 0x1000) R-X
        sect 1: __TEXT,__text  vm=[0x0400, 0x0500) align=2^4
        sect 2: __TEXT,__const vm=[0x0500, 0x0540) align=2^4
      __DATA     vm=[0x1000, 0x2000) file=[0x1000, 0x1400) RW-
        sect 3: __DATA,__const vm=[0x1000, 0x1040) align=2^3
        sect 4: __DATA,__data  vm=[0x1040, 0x1200) align=2^4 (optional)
        sect 5: __DATA,__bss   vm=[0x1400, 0x1440) zerofill
      __LINKEDIT vm=[0x2000, 0x3000) file=[0x1400, end)    R--
    """
    text_addr = 0x400 if text_addr_override is None else text_addr_override
    text_size = 0x100
    text_off = 0x400
    tconst_addr = 0x500
    tconst_size = 0x40
    tconst_off = 0x500

    dconst_addr = 0x1000
    dconst_size = 0x40
    dconst_off = 0x1000
    ddata_addr = 0x1040
    ddata_size = 0x1C0
    ddata_off = 0x1040
    dbss_addr = 0x1400
    dbss_size = 0x40

    data_sect_ordinal = 4 if include_data_section else 3

    # Build symbol + string tables
    strtab = bytearray(b"\x00")

    def add_str(name: str) -> int:
        off = len(strtab)
        strtab.extend(name.encode("utf-8") + b"\x00")
        return off

    nlists: list[tuple[int, int, int, int, int]] = []
    # Local / defined text symbol for diagnostic resolution
    nlists.append((add_str("_garnet_test_fn"), N_SECT, 1, 0, text_addr))
    if include_kmod_entry:
        nlists.append((add_str("__start"), N_SECT | N_PEXT, start_sect, 0, text_addr + 0x40 if start_sect == 1 else ddata_addr + 0x100))
        nlists.append((add_str("__stop"), N_SECT | N_PEXT, 1, 0, text_addr + 0x60))
        nlists.append((add_str("__realmain"), N_SECT | N_PEXT, data_sect_ordinal, 0, ddata_addr + 0xE0))
        nlists.append((add_str("__antimain"), N_SECT | N_PEXT, data_sect_ordinal, 0, ddata_addr + 0xE8))
    n_local = len(nlists)

    if include_kmod_info:
        ks = data_sect_ordinal if kmod_info_sect is None else kmod_info_sect
        kval = ddata_addr if ks == data_sect_ordinal else text_addr
        nlists.append((add_str("_kmod_info"), kmod_info_ntype, ks, 0, kval))
    n_extdef = len(nlists) - n_local

    # External KPI import (index = undef_idx)
    undef_idx = len(nlists)
    nlists.append((add_str(kernel_import), N_UNDF | N_EXT, 0, 0, 0))
    n_undef = 1

    if locrels is None:
        locrels = [
            pack_reloc(dconst_addr, 1, pcrel=0, length=3, extern=0, rtype=0),
            pack_reloc(ddata_addr + 0xC0 if include_data_section else dconst_addr + 8, 1, pcrel=0, length=3, extern=0, rtype=0),
        ]
    if extrels is None:
        extrels = [
            pack_reloc(text_addr + 0x10, undef_idx, pcrel=1, length=2, extern=1, rtype=2),
        ]

    # Assemble __LINKEDIT content at file offset 0x1400
    linkedit_off = 0x1400
    cur = linkedit_off

    locrel_bytes = b"".join(locrels)
    locreloff = cur if locrel_bytes else 0
    cur += len(locrel_bytes)

    extrel_bytes = b"".join(extrels)
    extreloff = cur if extrel_bytes else 0
    cur += len(extrel_bytes)

    sect_reloc_bytes = b"".join(text_sect_relocs or [])
    text_reloff = cur if sect_reloc_bytes else 0
    cur += len(sect_reloc_bytes)

    symtab_bytes = b"".join(
        struct.pack("<IBBHQ", strx, nt, ns, nd, nv) for strx, nt, ns, nd, nv in nlists
    )
    symoff = cur
    cur += len(symtab_bytes)

    stroff = cur
    cur += len(strtab)

    linkedit_blob = locrel_bytes + extrel_bytes + sect_reloc_bytes + symtab_bytes + bytes(strtab)
    linkedit_filesize = len(linkedit_blob)
    linkedit_vmsize = max(0x1000, (linkedit_filesize + 0xFFF) & ~0xFFF)

    def pack_section(
        sectname: str,
        segname: str,
        addr: int,
        size: int,
        off: int,
        align: int,
        reloff: int,
        nreloc: int,
        flags: int,
    ) -> bytes:
        return struct.pack(
            "<16s16s2Q8I",
            sectname.encode("ascii").ljust(16, b"\x00"),
            segname.encode("ascii").ljust(16, b"\x00"),
            addr,
            size,
            off,
            align,
            reloff,
            nreloc,
            flags,
            0,
            0,
            0,
        )

    def pack_segment(
        segname: str,
        vmaddr: int,
        vmsize: int,
        fileoff: int,
        filesize: int,
        maxprot: int,
        initprot: int,
        sects: list[bytes],
    ) -> bytes:
        cmdsize = 72 + len(sects) * 80
        hdr = struct.pack(
            "<II16s4Q4I",
            LC_SEGMENT_64,
            cmdsize,
            segname.encode("ascii").ljust(16, b"\x00"),
            vmaddr,
            vmsize,
            fileoff,
            filesize,
            maxprot,
            initprot,
            len(sects),
            0,
        )
        return hdr + b"".join(sects)

    text_sects = [
        pack_section(
            "__text",
            "__TEXT",
            text_addr,
            text_size,
            text_off,
            text_align,
            text_reloff,
            len(text_sect_relocs or []),
            S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        ),
        pack_section(
            "__const",
            "__TEXT",
            tconst_addr,
            tconst_size,
            tconst_off,
            4,
            0,
            0,
            0,
        ),
    ]
    data_sects = [
        pack_section("__const", "__DATA", dconst_addr, dconst_size, dconst_off, 3, 0, 0, 0),
    ]
    if include_data_section:
        data_sects.append(
            pack_section("__data", "__DATA", ddata_addr, ddata_size, ddata_off, 4, 0, 0, 0)
        )
    data_sects.append(
        pack_section("__bss", "__DATA", dbss_addr, dbss_size, 0, 3, 0, 0, S_ZEROFILL)
    )

    cmds: list[bytes] = [
        pack_segment(
            "__TEXT",
            0x0000,
            0x1000,
            0x0000,
            0x1000,
            VM_PROT_READ | VM_PROT_EXECUTE,
            VM_PROT_READ | VM_PROT_EXECUTE,
            text_sects,
        ),
        pack_segment(
            "__DATA",
            0x1000,
            0x1000,
            0x1000,
            0x0400,
            VM_PROT_READ | VM_PROT_WRITE,
            VM_PROT_READ | VM_PROT_WRITE,
            data_sects,
        ),
        pack_segment(
            "__LINKEDIT",
            0x2000,
            linkedit_vmsize,
            linkedit_off,
            linkedit_filesize,
            VM_PROT_READ,
            VM_PROT_READ,
            [],
        ),
    ]

    if include_symtab:
        cmds.append(
            struct.pack("<6I", LC_SYMTAB, 24, symoff, len(nlists), stroff, len(strtab))
        )
    if include_dysymtab:
        eff_locreloff = locreloff if override_locreloff is None else override_locreloff
        eff_nlocrel = len(locrels) if override_nlocrel is None else override_nlocrel
        eff_extreloff = extreloff if override_extreloff is None else override_extreloff
        eff_nextrel = len(extrels) if override_nextrel is None else override_nextrel
        cmds.append(
            struct.pack(
                "<20I",
                LC_DYSYMTAB,
                80,
                0,
                n_local,
                n_local,
                n_extdef,
                n_local + n_extdef,
                n_undef,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                0,
                eff_extreloff,
                eff_nextrel,
                eff_locreloff,
                eff_nlocrel,
            )
        )

    cmd_blob = b"".join(cmds)
    sizeofcmds = len(cmd_blob) if override_sizeofcmds is None else override_sizeofcmds
    header = struct.pack("<8I", magic, cputype, 3, filetype, len(cmds), sizeofcmds, 0x85, 0)

    total_size = linkedit_off + linkedit_filesize
    image = bytearray(total_size)
    image[0 : len(header)] = header
    image[32 : 32 + len(cmd_blob)] = cmd_blob

    # Fill __text with NOPs and __data with valid kmod_info_t
    image[text_off : text_off + text_size] = b"\x90" * text_size
    if include_data_section:
        ki = pack_kmod_info()
        image[ddata_off : ddata_off + len(ki)] = ki
    image[linkedit_off : linkedit_off + linkedit_filesize] = linkedit_blob

    if truncate_to is not None:
        return bytes(image[:truncate_to])
    return bytes(image)


def run_verifier(*args: str) -> tuple[int, str, str]:
    proc = subprocess.run(
        [sys.executable, str(VERIFIER), *args],
        capture_output=True,
        text=True,
        check=False,
    )
    return proc.returncode, proc.stdout, proc.stderr


class VerifyKextKpiTests(unittest.TestCase):
    def _write_bin(self, td: str, name: str, payload: bytes) -> Path:
        p = Path(td) / name
        p.write_bytes(payload)
        return p

    def test_valid_mh_kext_bundle_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bin_path = self._write_bin(td, "ValidKext", build_synthetic_kext())
            rc, out, err = run_verifier("--allow-local-text-relocs=0", "--require-kmod-entry", "--json", str(bin_path))
            self.assertEqual(rc, 0, f"stderr={err} stdout={out}")
            data = json.loads(out)
            self.assertTrue(data["ok"])
            self.assertEqual(data["checked"], 1)
            self.assertEqual(data["passed"], 1)
            self.assertEqual(data["failed"], 0)
            res = data["results"][0]
            self.assertTrue(res["ok"])
            self.assertEqual(res["local_text_relocs"], 0)
            self.assertEqual(res["nlocrel"], 2)
            self.assertEqual(res["nextrel"], 1)
            self.assertEqual(res["kmod_name"], "org.garnet.synth")
            self.assertEqual(res["kmod_version"], "0.3.0")

    def test_import_reserved_for_apple_kexts_fails_closed(self) -> None:
        def kernel_with(private: list[str], public: list[str]) -> bytes:
            sets = plistlib.dumps({"SymbolsSets": [
                {"CFBundleIdentifier": "com.apple.kpi.private", "Symbols": [{"SymbolName": s} for s in private]},
                {"CFBundleIdentifier": "com.apple.kpi.mach", "Symbols": [{"SymbolName": s} for s in public]},
            ]})
            seg = struct.pack("<II16sQQQQiiII", 0x19, 72 + 80, b"__LINKINFO", 0, 0, 0, 0, 0, 0, 1, 0)
            seg += struct.pack("<16s16sQQIIIIIIII", b"__symbolsets", b"__LINKINFO", 0, len(sets), 32 + len(seg) + 80,
                               0, 0, 0, 0, 0, 0, 0)
            return struct.pack("<8I", MH_MAGIC_64, CPU_TYPE_X86_64, 3, 2, 1, len(seg), 0, 0) + seg + sets

        with tempfile.TemporaryDirectory() as td:
            kernel = self._write_bin(td, "kernel", kernel_with(["_only_apple", "_both"], ["_both", "_IOLog"]))
            broken = self._write_bin(td, "broken", b"no kernel at all, but long enough to be read")
            absent = Path(td) / "absent"
            for symbol, kernel_path, want in (
                ("_IOLog", kernel, 0),
                ("_both", kernel, 0),
                ("_only_apple", kernel, 1),
                ("_thread_call_cancel_wait", absent, 1),
                ("_only_apple", absent, 0),
                ("_IOLog", broken, 1),
            ):
                kext = self._write_bin(td, "Kext", build_synthetic_kext(kernel_import=symbol))
                rc, out, err = run_verifier("--kernel", str(kernel_path), str(kext))
                self.assertEqual(rc, want, f"{symbol} {kernel_path.name}: {out}{err}")
                if want == 1 and kernel_path is not broken:
                    self.assertIn(symbol, err)

    def test_disallowed_local_reloc_in_text_fails_closed(self) -> None:
        bad_locrels = [
            pack_reloc(0x1000, 1, pcrel=0, length=3, extern=0, rtype=0),
            # Local relocation landing inside __TEXT,__text at 0x420 (_garnet_test_fn+0x20)
            pack_reloc(0x420, 3, pcrel=0, length=3, extern=0, rtype=0),
        ]
        with tempfile.TemporaryDirectory() as td:
            bin_path = self._write_bin(td, "BadTextReloc", build_synthetic_kext(locrels=bad_locrels))
            rc, out, err = run_verifier(str(bin_path))
            self.assertEqual(rc, 1)
            self.assertIn("disallowed local relocation in executable section __TEXT,__text", err)
            self.assertIn("va=0x420", err)
            self.assertIn("_garnet_test_fn+0x20", err)
            self.assertIn("X86_64_RELOC_UNSIGNED", err)

            # Relaxing with --allow-local-text-relocs=1 turns it into a warning, not an error.
            rc_allow, out_allow, err_allow = run_verifier(
                "--allow-local-text-relocs=1", "--json", str(bin_path)
            )
            self.assertEqual(rc_allow, 0, err_allow)
            rep = json.loads(out_allow)["results"][0]
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["local_text_relocs"], 1)
            self.assertEqual(len(rep["warnings"]), 1)

    def test_disallowed_local_reloc_in_readonly_text_const_and_section_relocs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            # Local reloc in __TEXT,__const (non-writable segment) fails even with --allow-local-text-relocs=1
            ro_locrels = [pack_reloc(0x510, 1, pcrel=0, length=3, extern=0, rtype=0)]
            ro_path = self._write_bin(td, "BadRoTextConst", build_synthetic_kext(locrels=ro_locrels))
            rc, _, err = run_verifier("--allow-local-text-relocs=1", str(ro_path))
            self.assertEqual(rc, 1)
            self.assertIn("non-writable section __TEXT,__const", err)

            # Per-section local relocation in __TEXT,__text also fails closed.
            sect_rel = [pack_reloc(0x18, 3, pcrel=0, length=3, extern=0, rtype=0)]
            srel_path = self._write_bin(td, "BadSectReloc", build_synthetic_kext(text_sect_relocs=sect_rel))
            rc2, _, err2 = run_verifier(str(srel_path))
            self.assertEqual(rc2, 1)
            self.assertIn("sectrel(__TEXT,__text)", err2)
            self.assertIn("va=0x418", err2)

    def test_oob_reloc_tables_and_truncated_macho_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cases = [
                ("empty", b"", "truncated Mach-O header"),
                ("tiny", b"\xcf\xfa\xed\xfe" + b"\x00" * 12, "truncated Mach-O header"),
                (
                    "trunc-cmds",
                    build_synthetic_kext(override_sizeofcmds=0x50000),
                    "load commands exceed file size",
                ),
                (
                    "trunc-linkedit",
                    build_synthetic_kext(truncate_to=0x1404),
                    "exceeds file size",
                ),
                (
                    "oob-nlocrel",
                    build_synthetic_kext(override_nlocrel=9999),
                    "local relocation table",
                ),
                (
                    "oob-locreloff",
                    build_synthetic_kext(override_locreloff=0x999999),
                    "local relocation table",
                ),
                (
                    "oob-nextrel",
                    build_synthetic_kext(override_nextrel=9999),
                    "external relocation table",
                ),
                (
                    "oob-extreloff",
                    build_synthetic_kext(override_extreloff=0x999999),
                    "external relocation table",
                ),
            ]
            for label, payload, expected in cases:
                with self.subTest(case=label):
                    p = self._write_bin(td, f"{label}.bin", payload)
                    rc, _, err = run_verifier(str(p))
                    self.assertEqual(rc, 1, f"{label} unexpectedly passed")
                    self.assertIn(expected, err)

    def test_wrong_magic_arch_and_filetype_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fat_hdr = struct.pack(">II", FAT_MAGIC, 1) + b"\x00" * 40
            fat64_hdr = struct.pack(">II", FAT_MAGIC_64, 1) + b"\x00" * 40
            elf_hdr = b"\x7fELF" + b"\x00" * 60
            cases = [
                ("fat", fat_hdr, "universal/fat"),
                ("fat64", fat64_hdr, "universal/fat"),
                ("elf", elf_hdr, "invalid Mach-O magic"),
                ("mh32", build_synthetic_kext(magic=MH_MAGIC), "32-bit Mach-O"),
                ("cigam64", build_synthetic_kext(magic=MH_CIGAM_64), "big-endian 64-bit"),
                ("arm64", build_synthetic_kext(cputype=CPU_TYPE_ARM64), "unsupported CPU type arm64"),
                ("i386", build_synthetic_kext(cputype=CPU_TYPE_I386), "unsupported CPU type i386"),
                ("mh-execute", build_synthetic_kext(filetype=MH_EXECUTE), "MH_EXECUTE"),
                ("mh-dylib", build_synthetic_kext(filetype=MH_DYLIB), "MH_DYLIB"),
                ("mh-object", build_synthetic_kext(filetype=MH_OBJECT), "MH_OBJECT"),
            ]
            for label, payload, expected in cases:
                with self.subTest(case=label):
                    p = self._write_bin(td, f"{label}.bin", payload)
                    rc, _, err = run_verifier(str(p))
                    self.assertEqual(rc, 1, f"{label} unexpectedly passed")
                    self.assertIn(expected, err)

    def test_reloc_entry_semantic_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cases = [
                (
                    "scattered-addr",
                    build_synthetic_kext(locrels=[pack_reloc(-1, 1, extern=0, rtype=0)]),
                    "negative/scattered",
                ),
                (
                    "locrel-extern-bit",
                    build_synthetic_kext(locrels=[pack_reloc(0x1000, 1, extern=1, rtype=0)]),
                    "r_extern=1",
                ),
                (
                    "extrel-non-extern",
                    build_synthetic_kext(extrels=[pack_reloc(0x410, 0, extern=0, rtype=2)]),
                    "r_extern=0",
                ),
                (
                    "locrel-zerofill",
                    build_synthetic_kext(locrels=[pack_reloc(0x1400, 1, extern=0, rtype=0)]),
                    "zerofill section __DATA,__bss",
                ),
                (
                    "locrel-unmapped",
                    build_synthetic_kext(locrels=[pack_reloc(0x1F00, 1, extern=0, rtype=0)]),
                    "outside any section",
                ),
                (
                    "unknown-rtype",
                    build_synthetic_kext(locrels=[pack_reloc(0x1000, 1, extern=0, rtype=15)]),
                    "unknown x86_64 relocation type 15",
                ),
                (
                    "extrel-sym-oob",
                    build_synthetic_kext(extrels=[pack_reloc(0x410, 999, pcrel=1, length=2, extern=1, rtype=2)]),
                    "symbol index 999 out of bounds",
                ),
            ]
            for label, payload, expected in cases:
                with self.subTest(case=label):
                    p = self._write_bin(td, f"{label}.bin", payload)
                    rc, _, err = run_verifier(str(p))
                    self.assertEqual(rc, 1, f"{label} unexpectedly passed")
                    self.assertIn(expected, err)

    def test_section_alignment_and_kmod_abi_checks(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cases = [
                (
                    "misaligned-text",
                    build_synthetic_kext(text_align=4, text_addr_override=0x402),
                    "not aligned to 2^4",
                ),
                (
                    "missing-data-sect",
                    build_synthetic_kext(include_data_section=False),
                    "missing __DATA,__data",
                ),
                (
                    "missing-kmod-info",
                    build_synthetic_kext(include_kmod_info=False),
                    "missing defined _kmod_info",
                ),
                (
                    "kmod-info-wrong-sect",
                    build_synthetic_kext(kmod_info_sect=1),
                    "_kmod_info must reside in __DATA,__data",
                ),
                (
                    "kmod-info-not-ext",
                    build_synthetic_kext(kmod_info_ntype=N_SECT),
                    "_kmod_info must be external",
                ),
                (
                    "start-in-data",
                    build_synthetic_kext(start_sect=4),
                    "__start must reside in an executable text section",
                ),
                (
                    "missing-dysymtab",
                    build_synthetic_kext(include_dysymtab=False),
                    "missing LC_DYSYMTAB",
                ),
                (
                    "missing-symtab",
                    build_synthetic_kext(include_symtab=False),
                    "missing LC_SYMTAB",
                ),
            ]
            for label, payload, expected in cases:
                with self.subTest(case=label):
                    p = self._write_bin(td, f"{label}.bin", payload)
                    rc, _, err = run_verifier(str(p))
                    self.assertEqual(rc, 1, f"{label} unexpectedly passed")
                    self.assertIn(expected, err)

            # Missing kmod entry symbols allowed without flag, rejected with --require-kmod-entry.
            no_entry = self._write_bin(td, "no_entry.bin", build_synthetic_kext(include_kmod_entry=False))
            rc_opt, _, err_opt = run_verifier(str(no_entry))
            self.assertEqual(rc_opt, 0, err_opt)
            rc_req, _, err_req = run_verifier("--require-kmod-entry", str(no_entry))
            self.assertEqual(rc_req, 1)
            self.assertIn("missing required kmod entry symbol __start", err_req)

    def test_batch_json_and_kext_bundle_resolution(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Valid .kext bundle
            bundle = root / "Demo.kext"
            (bundle / "Contents" / "MacOS").mkdir(parents=True)
            (bundle / "Contents" / "Info.plist").write_bytes(
                plistlib.dumps({"CFBundleExecutable": "Demo", "CFBundleIdentifier": "org.garnet.demo"})
            )
            (bundle / "Contents" / "MacOS" / "Demo").write_bytes(build_synthetic_kext())

            # Second valid raw binary
            good_bin = self._write_bin(td, "GoodRaw", build_synthetic_kext())

            # Failing raw binary
            bad_bin = self._write_bin(
                td,
                "BadRaw",
                build_synthetic_kext(
                    locrels=[pack_reloc(0x410, 3, pcrel=0, length=3, extern=0, rtype=0)]
                ),
            )

            # Batch all-pass
            rc_ok, out_ok, err_ok = run_verifier("--json", str(bundle), str(good_bin))
            self.assertEqual(rc_ok, 0, err_ok)
            rep_ok = json.loads(out_ok)
            self.assertTrue(rep_ok["ok"])
            self.assertEqual(rep_ok["checked"], 2)
            self.assertEqual(rep_ok["passed"], 2)
            self.assertEqual(rep_ok["failed"], 0)

            # Batch mixed pass + fail
            rc_mix, out_mix, _ = run_verifier("--json", str(bundle), str(bad_bin), str(root / "Missing"))
            self.assertEqual(rc_mix, 1)
            rep_mix = json.loads(out_mix)
            self.assertFalse(rep_mix["ok"])
            self.assertEqual(rep_mix["checked"], 3)
            self.assertEqual(rep_mix["passed"], 1)
            self.assertEqual(rep_mix["failed"], 2)

            # Symlink executable inside bundle fails closed
            sym_bundle = root / "Sym.kext"
            (sym_bundle / "Contents" / "MacOS").mkdir(parents=True)
            (sym_bundle / "Contents" / "Info.plist").write_bytes(
                plistlib.dumps({"CFBundleExecutable": "Sym"})
            )
            (sym_bundle / "Contents" / "MacOS" / "Sym").symlink_to(good_bin)
            rc_sym, _, err_sym = run_verifier(str(sym_bundle))
            self.assertEqual(rc_sym, 1)
            self.assertIn("regular non-symlink", err_sym)


if __name__ == "__main__":
    unittest.main(verbosity=2)
