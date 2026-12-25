#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Comprehensive unit tests for tools/ci/verify-native-zero-spv.py."""

from __future__ import annotations

import json
import os
from pathlib import Path
import pickle
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
SCRIPT = REPO_ROOT / "tools/ci/verify-native-zero-spv.py"

SPIRV_MAGIC_LE = struct.pack("<I", 0x07230203)
SPIRV_MAGIC_BE = struct.pack(">I", 0x07230203)


def run_gate(*args: str) -> tuple[int, dict]:
    proc = subprocess.run(
        [sys.executable, str(SCRIPT), "--json", "--no-external-tools", *args],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.stdout.strip(), f"expected JSON stdout, got rc={proc.returncode}, stderr={proc.stderr!r}"
    return proc.returncode, json.loads(proc.stdout)


def all_rules(report: dict) -> list[str]:
    out: list[str] = []
    for piece in report.get("pieces", []):
        for finding in piece.get("findings", []):
            out.append(finding["rule"])
    return out


# ---------------------------------------------------------------------------
# Synthetic Mach-O, Fat Mach-O, ELF64, and ar builders (stdlib-only)
# ---------------------------------------------------------------------------


def build_macho64(
    *,
    dylibs: list[str] | None = None,
    symbols: list[str] | None = None,
    extra_payload: bytes = b"",
) -> bytes:
    """Build a valid minimal little-endian x86_64 Mach-O binary."""
    dylibs = dylibs or []
    symbols = symbols or []

    load_cmds = bytearray()
    ncmds = 0

    for path in dylibs:
        raw_path = path.encode("utf-8") + b"\x00"
        str_off = 24
        cmdsize = (str_off + len(raw_path) + 7) & ~7
        # LC_LOAD_DYLIB (0x0C): cmd, cmdsize, name_offset, timestamp, cur_ver, compat_ver
        cmd_bytes = struct.pack("<IIIIII", 0x0C, cmdsize, str_off, 2, 0x00010000, 0x00010000)
        cmd_bytes += raw_path + b"\x00" * (cmdsize - str_off - len(raw_path))
        load_cmds += cmd_bytes
        ncmds += 1

    # Reserve space for LC_SYMTAB (24 bytes)
    symtab_cmd_placeholder_off = len(load_cmds)
    load_cmds += b"\x00" * 24
    ncmds += 1

    header_size = 32
    payload_off = header_size + len(load_cmds)
    payload_padded = extra_payload + b"\x00" * ((8 - (len(extra_payload) % 8)) % 8)

    symoff = payload_off + len(payload_padded)
    strtab = bytearray(b"\x00")
    nlists = bytearray()
    for sym in symbols:
        strx = len(strtab)
        strtab += sym.encode("utf-8") + b"\x00"
        # nlist_64: n_strx(I), n_type(B=0x0F N_SECT|N_EXT), n_sect(B=1), n_desc(H=0), n_value(Q=0x1000)
        nlists += struct.pack("<IBBHQ", strx, 0x0F, 1, 0, 0x1000)

    stroff = symoff + len(nlists)
    symtab_cmd = struct.pack("<IIIIII", 0x02, 24, symoff, len(symbols), stroff, len(strtab))
    load_cmds[symtab_cmd_placeholder_off : symtab_cmd_placeholder_off + 24] = symtab_cmd

    # mach_header_64: magic(FEEDFACF), cputype(x86_64), cpusubtype(3), filetype(MH_BUNDLE=8)
    hdr = struct.pack(
        "<IIIIIIII",
        0xFEEDFACF,
        0x01000007,
        3,
        8,
        ncmds,
        len(load_cmds),
        0,
        0,
    )
    return bytes(hdr + load_cmds + payload_padded + nlists + strtab)


def build_fat_macho(slices: list[bytes]) -> bytes:
    """Wrap one or more Mach-O slices in a FAT_MAGIC universal binary."""
    hdr = bytearray(struct.pack(">II", 0xCAFEBABE, len(slices)))
    data_off = (8 + 20 * len(slices) + 4095) & ~4095
    body = bytearray(b"\x00" * (data_off - (8 + 20 * len(slices))))
    for sl in slices:
        sl_off = data_off + len(body) - (data_off - (8 + 20 * len(slices)))
        # Recompute exact offset from start of file:
        file_off = 8 + 20 * len(slices) + len(body)
        hdr += struct.pack(">IIIII", 0x01000007, 3, file_off, len(sl), 12)
        body += sl
        pad = (4096 - (len(sl) % 4096)) % 4096
        body += b"\x00" * pad
    return bytes(hdr + body)


def build_elf64(
    *,
    needed: list[str] | None = None,
    symbols: list[str] | None = None,
    extra_payload: bytes = b"",
) -> bytes:
    """Build a valid minimal little-endian 64-bit ELF with .dynstr/.dynamic/.dynsym."""
    needed = needed or []
    symbols = symbols or []

    dynstr = bytearray(b"\x00")
    dyn_entries = bytearray()
    for lib in needed:
        off = len(dynstr)
        dynstr += lib.encode("utf-8") + b"\x00"
        dyn_entries += struct.pack("<qQ", 1, off)  # DT_NEEDED
    dyn_entries += struct.pack("<qQ", 0, 0)  # DT_NULL

    symtab = bytearray(struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0))  # STN_UNDEF
    for sym in symbols:
        off = len(dynstr)
        dynstr += sym.encode("utf-8") + b"\x00"
        symtab += struct.pack("<IBBHQQ", off, 0x12, 0, 1, 0x1000, 0x10)

    # Layout: 64-byte header | extra_payload | dynstr | dynamic | dynsym | shdrs (4 sections)
    p0 = 64
    p_dynstr = p0 + len(extra_payload)
    p_dynamic = p_dynstr + len(dynstr)
    p_dynsym = p_dynamic + len(dyn_entries)
    e_shoff = p_dynsym + len(symtab)

    e_ident = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    ehdr = e_ident + struct.pack(
        "<HHIQQQIHHHHHH",
        3,  # ET_DYN
        62,  # EM_X86_64
        1,  # EV_CURRENT
        0,
        0,
        e_shoff,
        0,
        64,
        0,
        0,
        64,
        4,  # 4 section headers: NULL, dynstr, dynamic, dynsym
        0,
    )

    sh_null = struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    sh_dynstr = struct.pack("<IIQQQQIIQQ", 0, 3, 0, 0, p_dynstr, len(dynstr), 0, 0, 1, 0)
    sh_dynamic = struct.pack("<IIQQQQIIQQ", 0, 6, 0, 0, p_dynamic, len(dyn_entries), 1, 0, 8, 16)
    sh_dynsym = struct.pack("<IIQQQQIIQQ", 0, 11, 0, 0, p_dynsym, len(symtab), 1, 1, 8, 24)

    return bytes(ehdr + extra_payload + dynstr + dyn_entries + symtab + sh_null + sh_dynstr + sh_dynamic + sh_dynsym)


def build_ar_archive(members: list[tuple[str, bytes]]) -> bytes:
    """Build a valid BSD/GNU ar static archive."""
    out = bytearray(b"!<arch>\n")
    for name, content in members:
        name_bytes = name.encode("utf-8")
        if len(name_bytes) <= 15:
            hdr_name = (name_bytes + b"/").ljust(16, b" ")
            payload = content
        else:
            hdr_name = f"#1/{len(name_bytes)}".encode("ascii").ljust(16, b" ")
            payload = name_bytes + content
        hdr = (
            hdr_name
            + b"0".ljust(12, b" ")
            + b"0".ljust(6, b" ")
            + b"0".ljust(6, b" ")
            + b"100644".ljust(8, b" ")
            + str(len(payload)).encode("ascii").ljust(10, b" ")
            + b"`\n"
        )
        assert len(hdr) == 60
        out += hdr + payload
        if len(payload) & 1:
            out += b"\n"
    return bytes(out)


# ---------------------------------------------------------------------------
# Piece 1 Tests: Link-Map Audit
# ---------------------------------------------------------------------------


class TestPiece1LinkMap(unittest.TestCase):
    def test_valid_darwin_ld64_map_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "garnet-native.map"
            p.write_text(
                "# Path: /tmp/stage/GarnetMetal.bundle/Contents/MacOS/GarnetMetal\n"
                "# Arch: x86_64\n"
                "# Object files:\n"
                "[  0] linker synthesized\n"
                "[  1] /tmp/obj/gm_native_mem.o\n"
                "[  2] /tmp/obj/gm_native_nir_bundle.o\n"
                "[  3] /tmp/mesa/release/src/compiler/nir/libnir.a(nir.c.o)\n"
                "[  4] /tmp/mesa/release/src/amd/compiler/libaco.a(aco_interface.cpp.o)\n"
                "[  5] /tmp/mesa/release/src/amd/common/libamd_common.a(ac_darwin_drm.c.o)\n"
                "[  6] /System/Library/Frameworks/Metal.framework/Metal\n"
                "# Sections:\n"
                "0x00001000\t0x00002000\t__TEXT\t__text\n"
                "# Symbols:\n"
                "0x00001000\t0x00000040\t[  1] _OBJC_CLASS_$_GarnetDevice\n"
                "0x00001040\t0x00000080\t[  3] _nir_shader_create\n",
                encoding="utf-8",
            )
            rc, report = run_gate("--link-map", str(p))
            self.assertEqual(rc, 0, report)
            self.assertTrue(report["ok"])
            self.assertEqual(report["pieces"][0]["stats"]["format"], "darwin-ld64")
            self.assertEqual(report["pieces"][0]["stats"]["objects"], 6)

    def test_valid_gnu_ld_and_lld_maps_pass(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            gnu_map = Path(td) / "gnu.map"
            gnu_map.write_text(
                "Archive member included to satisfy reference by file (symbol)\n\n"
                "/tmp/mesa/src/compiler/nir/libnir.a(nir.c.o)\n"
                "                              obj/gm_native_mem.o (nir_shader_create)\n\n"
                "Memory Configuration\n"
                "Name             Origin             Length             Attributes\n"
                "*default*        0x0000000000000000 0xffffffffffffffff\n\n"
                "Linker script and memory map\n\n"
                "LOAD obj/gm_native_mem.o\n"
                "LOAD /tmp/mesa/src/amd/compiler/libaco.a\n"
                ".text           0x0000000000001000      0x120 obj/gm_native_mem.o\n"
                "                0x0000000000001000                gm_native_mem_init\n",
                encoding="utf-8",
            )
            rc, rep = run_gate("--link-map", str(gnu_map))
            self.assertEqual(rc, 0, rep)
            self.assertEqual(rep["pieces"][0]["stats"]["format"], "gnu-ld")

            lld_map = Path(td) / "lld.map"
            lld_map.write_text(
                "             VMA              LMA     Size Align Out     In      Symbol\n"
                "          201000           201000      200    16 .text\n"
                "          201000           201000      100    16         obj/gm_native_mem.o:(.text)\n"
                "          201000           201000       40     1                 gm_native_mem_init\n"
                "          201100           201100      100    16         mesa/libnir.a(nir.c.o):(.text)\n",
                encoding="utf-8",
            )
            rc, rep = run_gate("--link-map", str(lld_map))
            self.assertEqual(rc, 0, rep)
            self.assertEqual(rep["pieces"][0]["stats"]["format"], "llvm-lld")

    def test_darwin_ld64_literal_string_radv_darwin_env_only(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            base_hdr = (
                "# Path: /tmp/GarnetMetal.bundle/Contents/MacOS/GarnetMetal\n"
                "# Arch: x86_64\n"
                "# Object files:\n"
                "[  0] linker synthesized\n"
                "[  1] obj/gm_native_mem.o\n"
                "[  2] mesa/src/amd/common/libamd_common.a(ac_darwin_drm.c.o)\n"
                "# Symbols:\n"
                "0x00001000\t0x00000040\t[  1] _OBJC_CLASS_$_GarnetDevice\n"
            )

            clean = root / "ld64-radv-darwin-env.map"
            clean.write_text(
                base_hdr
                + "0x00002000\t0x00000011\t[  2] literal string: RADV_DARWIN_MOCK\n"
                + "0x00002020\t0x0000002B\t[  2] literal string: radv-darwin: invalid RADV_DARWIN_CHIP '%s'\\n\n"
                + "0x00002060\t0x00000018\t[  2] literal string: RADV_DARWIN_ALLOW_ADDRCFG\n",
                encoding="utf-8",
            )
            rc, rep = run_gate("--link-map", str(clean))
            self.assertEqual(rc, 0, rep)
            self.assertTrue(rep["ok"])

            bad_cases = [
                ("lit-dylib", "0x00002000\t0x00000017\t[  2] literal string: libvulkan_radeon.dylib\n", "forbidden-string:libvulkan_radeon"),
                ("lit-radv-sym", "0x00002000\t0x00000013\t[  2] literal string: radv_device_create\n", "forbidden-symbol:radv_"),
                ("lit-env-plus-dylib", "0x00002000\t0x0000001D\t[  2] literal string: RADV_DARWIN_libvulkan_radeon\n", "forbidden-string:libvulkan_radeon"),
                ("real-radv-sym", "0x00002000\t0x00000020\t[  2] _radv_darwin_init\n", "forbidden-symbol:radv_"),
            ]
            for name, line, expected_rule in bad_cases:
                with self.subTest(case=name):
                    p = root / f"{name}.map"
                    p.write_text(base_hdr + line, encoding="utf-8")
                    rc, rep = run_gate("--link-map", str(p))
                    self.assertEqual(rc, 1, f"{name} unexpectedly passed: {rep}")
                    self.assertIn(expected_rule, all_rules(rep), rep)

    def test_missing_empty_unparseable_and_zero_object_maps_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            rc, rep = run_gate("--link-map", str(root / "does-not-exist.map"))
            self.assertEqual(rc, 1)
            self.assertIn("missing-file", all_rules(rep))

            empty = root / "empty.map"
            empty.write_text("   \n\t\n", encoding="utf-8")
            rc, rep = run_gate("--link-map", str(empty))
            self.assertEqual(rc, 1)
            self.assertIn("empty-map", all_rules(rep))

            garbage = root / "garbage.map"
            garbage.write_text("hello world not a linker map\n", encoding="utf-8")
            rc, rep = run_gate("--link-map", str(garbage))
            self.assertEqual(rc, 1)
            self.assertIn("unparseable-map", all_rules(rep))

            zero_obj = root / "zero-obj.map"
            zero_obj.write_text(
                "# Path: /tmp/GarnetMetal\n# Object files:\n[  0] linker synthesized\n",
                encoding="utf-8",
            )
            rc, rep = run_gate("--link-map", str(zero_obj))
            self.assertEqual(rc, 1)
            self.assertIn("empty-object-list", all_rules(rep))

    def test_poisoned_darwin_and_gnu_maps_fail_closed(self) -> None:
        poison_entries = [
            ("libvtn-spirv", "/tmp/mesa/src/compiler/spirv/libvtn.a(spirv_to_nir.c.o)"),
            ("radv-device", "/tmp/mesa/src/amd/vulkan/radv_device.c.o"),
            ("libvulkan-radeon", "/tmp/stage/libvulkan_radeon.dylib"),
            ("libgarnet-m2vrt", "/tmp/stage/libgarnet_m2vrt.dylib"),
            ("metal2vulkan", "/tmp/deps/metal2vulkan/target/release/libfoo.a(bar.o)"),
            ("libgarnetxlate", "/tmp/legacy/libgarnetxlate.dylib"),
        ]
        for label, bad_entry in poison_entries:
            with self.subTest(fmt="ld64", case=label), tempfile.TemporaryDirectory() as td:
                p = Path(td) / "poison.map"
                p.write_text(
                    "# Object files:\n"
                    "[  0] linker synthesized\n"
                    "[  1] /tmp/obj/gm_native_mem.o\n"
                    f"[  2] {bad_entry}\n",
                    encoding="utf-8",
                )
                rc, rep = run_gate("--link-map", str(p))
                self.assertEqual(rc, 1, f"ld64 {label} should fail")
                self.assertTrue(
                    any(r.startswith("forbidden-object:") for r in all_rules(rep)),
                    rep,
                )

            with self.subTest(fmt="gnu-ld", case=label), tempfile.TemporaryDirectory() as td:
                p = Path(td) / "poison-gnu.map"
                p.write_text(
                    "Archive member included to satisfy reference by file (symbol)\n\n"
                    f"{bad_entry}\n"
                    "                              obj/gm_native_mem.o (bad_sym)\n\n"
                    "Linker script and memory map\n"
                    "LOAD obj/gm_native_mem.o\n",
                    encoding="utf-8",
                )
                rc, rep = run_gate("--link-map", str(p))
                self.assertEqual(rc, 1, f"gnu-ld {label} should fail")
                self.assertTrue(
                    any(r.startswith("forbidden-object:") for r in all_rules(rep)),
                    rep,
                )

        # Poisoned active symbol in ld64 # Symbols:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "poison-sym.map"
            p.write_text(
                "# Object files:\n"
                "[  1] /tmp/obj/gm_native_mem.o\n"
                "# Symbols:\n"
                "0x00001000 0x00000040 [  1] _spirv_to_nir\n"
                "0x00001040 0x00000020 [  1] _vtn_create_builder\n",
                encoding="utf-8",
            )
            rc, rep = run_gate("--link-map", str(p))
            self.assertEqual(rc, 1)
            rules = all_rules(rep)
            self.assertIn("forbidden-symbol:spirv_to_nir", rules)
            self.assertIn("forbidden-symbol:vtn_", rules)


# ---------------------------------------------------------------------------
# Piece 2 Tests: Full Binary & Resource Byte + Symbol Scan
# ---------------------------------------------------------------------------


class TestPiece2BinaryAndBundleScan(unittest.TestCase):
    def test_runtime_libraries_in_map_and_load_commands(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "artifact"
            for library in ("libLLVM", "libvulkan"):
                with self.subTest(library=library):
                    name = f"@rpath/{library}.dylib"
                    path.write_bytes(build_macho64(dylibs=[name]))
                    self.assertIn(f"forbidden-dylib:{library}", all_rules(run_gate("--scan-path", str(path))[1]))
                    path.write_text(f"# Object files:\n[ 1] {name}\n", encoding="utf-8")
                    self.assertIn(f"forbidden-object:{library}", all_rules(run_gate("--link-map", str(path))[1]))

    def test_only_the_system_compiler_path_may_name_llvm(self) -> None:
        system = "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/%u/Libraries/libLLVM.dylib"
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "input"
            for text, allowed in ((system, True), (system + "x", False), ("@rpath/libLLVM.dylib", False)):
                with self.subTest(text=text):
                    path.write_bytes(build_macho64() + b"\0" + text.encode() + b"\0")
                    rules = all_rules(run_gate("--scan-path", str(path))[1])
                    self.assertEqual("forbidden-string:libLLVM" not in rules, allowed)
            path.write_bytes(build_macho64(dylibs=[system]))
            self.assertIn("forbidden-dylib:libLLVM", all_rules(run_gate("--scan-path", str(path))[1]))

    def test_clean_bundle_macho_elf_ar_and_gmnirb1_pass(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = root / "GarnetMetal.bundle"
            (bundle / "Contents/MacOS").mkdir(parents=True)
            (bundle / "Contents/Resources").mkdir(parents=True)

            macho = build_macho64(
                dylibs=["/System/Library/Frameworks/Metal.framework/Metal", "/usr/lib/libSystem.B.dylib"],
                symbols=["_OBJC_CLASS_$_GarnetDevice", "_gm_native_mem_init", "_nir_shader_create"],
                extra_payload=b"ForbiddenSpirvMagic\x00GMNIRB1-clean\x00",
            )
            (bundle / "Contents/MacOS/GarnetMetal").write_bytes(macho)
            (bundle / "Contents/Resources/garnet_builtin.gmnirb1").write_bytes(b"GMNIRB1\x00clean-nir-blob")
            (bundle / "Contents/Info.plist").write_text("<plist><dict/></plist>\n", encoding="utf-8")

            elf = build_elf64(
                needed=["libm.so.6", "libc.so.6"],
                symbols=["gm_native_compute_dispatch", "aco_compile_shader"],
                extra_payload=b"clean-elf-payload\x00",
            )
            elf_path = root / "gm_native_test.o"
            elf_path.write_bytes(elf)

            ar_path = root / "libclean.a"
            ar_path.write_bytes(build_ar_archive([("gm_native_mem.o", elf)]))

            rc, rep = run_gate(
                "--scan-bundle", str(bundle),
                "--scan-path", str(elf_path),
                "--scan-path", str(ar_path),
            )
            self.assertEqual(rc, 0, rep)
            self.assertTrue(rep["ok"])

    def test_spirv_magic_le_be_and_chunk_boundary_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # LE magic inside GMNIRB1
            b_le = root / "le.bundle"
            (b_le / "Contents/Resources").mkdir(parents=True)
            (b_le / "Contents/Resources/bad.gmnirb1").write_bytes(b"GMNIRB1\x00" + SPIRV_MAGIC_LE + b"\x00\x01")
            rc, rep = run_gate("--scan-bundle", str(b_le))
            self.assertEqual(rc, 1)
            self.assertIn("spirv-magic:SPIRV_MAGIC_LE(0x07230203)", all_rules(rep))

            # BE magic inside resource
            b_be = root / "be.bundle"
            (b_be / "Contents/Resources").mkdir(parents=True)
            (b_be / "Contents/Resources/bad.bin").write_bytes(b"DATA" + SPIRV_MAGIC_BE + b"END")
            rc, rep = run_gate("--scan-bundle", str(b_be))
            self.assertEqual(rc, 1)
            self.assertIn("spirv-magic:SPIRV_MAGIC_BE(0x03022307)", all_rules(rep))

            # LE magic straddling 1 MiB chunk boundary (offset 1048574..1048578)
            boundary_file = root / "boundary.bin"
            boundary_file.write_bytes(b"\x00" * (1024 * 1024 - 2) + SPIRV_MAGIC_LE + b"\x00" * 16)
            rc, rep = run_gate("--scan-path", str(boundary_file))
            self.assertEqual(rc, 1)
            self.assertIn("spirv-magic:SPIRV_MAGIC_LE(0x07230203)", all_rules(rep))

    def test_symlink_inside_bundle_and_direct_symlink_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            outside = root / "outside.txt"
            outside.write_text("clean", encoding="utf-8")

            bundle = root / "Sym.bundle"
            (bundle / "Contents/Resources").mkdir(parents=True)
            (bundle / "Contents/Resources/clean.txt").write_text("ok", encoding="utf-8")
            os.symlink(outside, bundle / "Contents/Resources/link.txt")

            rc, rep = run_gate("--scan-bundle", str(bundle))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-symlink", all_rules(rep))

            # Symlink directory inside bundle
            bundle2 = root / "SymDir.bundle"
            (bundle2 / "Contents").mkdir(parents=True)
            ext_dir = root / "extdir"
            ext_dir.mkdir()
            (ext_dir / "f.txt").write_text("ok", encoding="utf-8")
            os.symlink(ext_dir, bundle2 / "Contents/Resources")

            rc, rep = run_gate("--scan-bundle", str(bundle2))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-symlink", all_rules(rep))

            # Direct symlink passed to --scan-path
            direct_link = root / "direct-link"
            os.symlink(outside, direct_link)
            rc, rep = run_gate("--scan-path", str(direct_link))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-symlink", all_rules(rep))

    def test_poisoned_macho_elf_fat_and_ar_symbols_dylibs_strings_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)

            # Mach-O LC_LOAD_DYLIB -> libvulkan_radeon.dylib
            m_dylib = root / "m_dylib"
            m_dylib.write_bytes(build_macho64(dylibs=["@rpath/libvulkan_radeon.dylib"]))
            rc, rep = run_gate("--scan-path", str(m_dylib))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-dylib:libvulkan_radeon", all_rules(rep))

            # Mach-O LC_SYMTAB -> _spirv_to_nir and _vtn_create_builder
            m_sym = root / "m_sym"
            m_sym.write_bytes(build_macho64(symbols=["_spirv_to_nir", "_vtn_create_builder"]))
            rc, rep = run_gate("--scan-path", str(m_sym))
            self.assertEqual(rc, 1)
            rules = all_rules(rep)
            self.assertIn("forbidden-symbol:spirv_to_nir", rules)
            self.assertIn("forbidden-symbol:vtn_", rules)

            # Mach-O embedded dlopen string -> libgarnet_m2vrt.dylib
            m_str = root / "m_str"
            m_str.write_bytes(build_macho64(extra_payload=b"dlopen:@rpath/libgarnet_m2vrt.dylib\x00"))
            rc, rep = run_gate("--scan-path", str(m_str))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-string:libgarnet_m2vrt", all_rules(rep))

            # Fat Mach-O where slice 0 is clean and slice 1 has _spirv_to_nir
            fat = root / "fat_bad"
            fat.write_bytes(
                build_fat_macho(
                    [
                        build_macho64(symbols=["_gm_native_ok"]),
                        build_macho64(symbols=["_spirv_to_nir"]),
                    ]
                )
            )
            rc, rep = run_gate("--scan-path", str(fat))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-symbol:spirv_to_nir", all_rules(rep))

            # ELF DT_NEEDED -> libgarnetxlate.so and symbol -> vtn_handle_ext
            elf_bad = root / "elf_bad.so"
            elf_bad.write_bytes(
                build_elf64(needed=["libgarnetxlate.so"], symbols=["vtn_handle_ext"])
            )
            rc, rep = run_gate("--scan-path", str(elf_bad))
            self.assertEqual(rc, 1)
            rules = all_rules(rep)
            self.assertIn("forbidden-dylib:libgarnetxlate", rules)
            self.assertIn("forbidden-symbol:vtn_", rules)

            # Static archive containing forbidden object name
            ar_bad = root / "libpoison.a"
            ar_bad.write_bytes(build_ar_archive([("spirv_to_nir.c.o", build_elf64())]))
            rc, rep = run_gate("--scan-path", str(ar_bad))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-archive-member:spirv_to_nir", all_rules(rep))

            # Forbidden bundled filename (.spv and libvulkan_radeon.dylib)
            bundle_bad = root / "BadFiles.bundle"
            (bundle_bad / "Contents/Resources").mkdir(parents=True)
            (bundle_bad / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(b"placeholder")
            (bundle_bad / "Contents/Resources/test.spv").write_bytes(b"placeholder")
            rc, rep = run_gate("--scan-bundle", str(bundle_bad))
            self.assertEqual(rc, 1)
            rules = all_rules(rep)
            self.assertIn("forbidden-file:libvulkan_radeon", rules)
            self.assertIn("forbidden-file:spv", rules)

            # Truncated Mach-O fails closed
            trunc = root / "trunc_macho"
            trunc.write_bytes(struct.pack("<IIIIIIII", 0xFEEDFACF, 0x01000007, 3, 8, 5, 4096, 0, 0))
            rc, rep = run_gate("--scan-path", str(trunc))
            self.assertEqual(rc, 1)
            self.assertIn("malformed-binary", all_rules(rep))

    def test_allow_video_radv_bundle_allowlist(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            radv_bytes = build_macho64(
                dylibs=["@rpath/libvulkan_radeon.dylib"],
                symbols=["_radv_CreateDevice"],
                extra_payload=b"libvulkan_radeon.dylib\x00" + struct.pack("<I", 0x07230203),
            )

            # 1. Exact regular Contents/Resources/libvulkan_radeon.dylib:
            #    fails by default, passes with --allow-video-radv.
            bundle_ok = root / "VideoRadv.bundle"
            (bundle_ok / "Contents/MacOS").mkdir(parents=True)
            (bundle_ok / "Contents/Resources").mkdir(parents=True)
            (bundle_ok / "Contents/MacOS/GarnetMetal").write_bytes(
                build_macho64(symbols=["_OBJC_CLASS_$_GarnetDevice"])
            )
            (bundle_ok / "Contents/Resources/bvh8_gfx12.gmnirb1").write_bytes(b"GMNIRB1\x00clean")
            (bundle_ok / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(radv_bytes)

            rc, rep = run_gate("--scan-bundle", str(bundle_ok))
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-file:libvulkan_radeon", all_rules(rep))

            rc, rep = run_gate("--scan-bundle", str(bundle_ok), "--allow-video-radv")
            self.assertEqual(rc, 0, rep)
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["pieces"][0]["stats"].get("video_radv_allowed"), 1)

            # 2. Symlink at Contents/Resources/libvulkan_radeon.dylib must still fail.
            ext_radv = root / "external_radv.dylib"
            ext_radv.write_bytes(radv_bytes)
            bundle_sym = root / "SymlinkRadv.bundle"
            (bundle_sym / "Contents/MacOS").mkdir(parents=True)
            (bundle_sym / "Contents/Resources").mkdir(parents=True)
            (bundle_sym / "Contents/MacOS/GarnetMetal").write_bytes(
                build_macho64(symbols=["_OBJC_CLASS_$_GarnetDevice"])
            )
            (bundle_sym / "Contents/Resources/libvulkan_radeon.dylib").symlink_to(ext_radv)
            rc, rep = run_gate("--scan-bundle", str(bundle_sym), "--allow-video-radv")
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-symlink", all_rules(rep))

            # 3. Wrong path (e.g. Contents/MacOS/ or nested subdir) must still fail.
            bundle_wrong = root / "WrongPath.bundle"
            (bundle_wrong / "Contents/MacOS").mkdir(parents=True)
            (bundle_wrong / "Contents/Resources/sub").mkdir(parents=True)
            (bundle_wrong / "Contents/MacOS/GarnetMetal").write_bytes(
                build_macho64(symbols=["_OBJC_CLASS_$_GarnetDevice"])
            )
            (bundle_wrong / "Contents/Resources/sub/libvulkan_radeon.dylib").write_bytes(radv_bytes)
            rc, rep = run_gate("--scan-bundle", str(bundle_wrong), "--allow-video-radv")
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-file:libvulkan_radeon", all_rules(rep))

            # 4. GarnetMetal referencing libvulkan_radeon must still fail even with --allow-video-radv.
            bundle_poison = root / "PoisonMetal.bundle"
            (bundle_poison / "Contents/MacOS").mkdir(parents=True)
            (bundle_poison / "Contents/Resources").mkdir(parents=True)
            (bundle_poison / "Contents/MacOS/GarnetMetal").write_bytes(
                build_macho64(
                    dylibs=["@rpath/libvulkan_radeon.dylib"],
                    symbols=["_OBJC_CLASS_$_GarnetDevice"],
                )
            )
            (bundle_poison / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(radv_bytes)
            rc, rep = run_gate("--scan-bundle", str(bundle_poison), "--allow-video-radv")
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-dylib:libvulkan_radeon", all_rules(rep))

            # 5. Other forbidden files (e.g. m2vrt or .spv) in the same bundle still fail.
            bundle_m2v = root / "WithM2v.bundle"
            (bundle_m2v / "Contents/MacOS").mkdir(parents=True)
            (bundle_m2v / "Contents/Resources").mkdir(parents=True)
            (bundle_m2v / "Contents/MacOS/GarnetMetal").write_bytes(
                build_macho64(symbols=["_OBJC_CLASS_$_GarnetDevice"])
            )
            (bundle_m2v / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(radv_bytes)
            (bundle_m2v / "Contents/Resources/libgarnet_m2vrt.dylib").write_bytes(b"m2v")
            rc, rep = run_gate("--scan-bundle", str(bundle_m2v), "--allow-video-radv")
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-file:libgarnet_m2vrt", all_rules(rep))

            # 6. --allow-video-radv without --scan-bundle is rejected by CLI.
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), "--scan-path", str(ext_radv), "--allow-video-radv"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 2)
            self.assertIn("--allow-video-radv requires --scan-bundle", proc.stderr)


# ---------------------------------------------------------------------------
# Piece 3 Tests: Meson Dependency Graph Audit
# ---------------------------------------------------------------------------


class TestPiece3MesonGraph(unittest.TestCase):
    def _write_meson_info(
        self, bdir: Path, targets: list[dict], deps: list[dict] | None = None
    ) -> None:
        info = bdir / "meson-info"
        info.mkdir(parents=True, exist_ok=True)
        (info / "intro-targets.json").write_text(json.dumps(targets), encoding="utf-8")
        if deps is not None:
            (info / "intro-dependencies.json").write_text(json.dumps(deps), encoding="utf-8")

    def test_archive_roots_and_nested_dependency_edges(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bdir = Path(td)
            archive = str(bdir / "libcore.a")
            args = ("--meson-build-dir", td, "--target-archive", archive)
            targets = [
                {"id": "core@sta", "name": "core", "type": "static library",
                 "filename": [archive], "depends": ["helper@sta"]},
                {"id": "helper@sta", "name": "helper", "dependencies": ["outer"]},
                {"id": "other@sta", "name": "other", "dependencies": ["idep_vtn"]},
            ]
            deps = [{"name": "outer", "dependencies": ["inner"]},
                    {"name": "inner", "depends": ["core@sta"]}]
            self._write_meson_info(bdir, targets, deps)
            data = bdir / "meson-private/build.dat"
            data.parent.mkdir()
            for invalid in (None, b"truncated", pickle.dumps({"targets": {}})):
                if invalid is not None:
                    data.write_bytes(invalid)
                self.assertIn("invalid-build-data", all_rules(run_gate(*args)[1]))
            core = dict(targets[0], filename="libcore.a", link_targets=[], link_whole_targets=[])
            data.write_bytes(pickle.dumps({"targets": {"core@sta": core}}))
            rc, report = run_gate(*args)
            self.assertEqual(rc, 0, report)
            stats = report["pieces"][0]["stats"]
            self.assertEqual((stats["visited_targets"], stats["visited_dependencies"]), (2, 2))
            self.assertIn("missing-archive", all_rules(run_gate(*args, "--target-archive",
                                                              str(bdir / "other/libcore.a"))[1]))
            deps[1]["link_args"] = ["-lLLVM-19"]
            self._write_meson_info(bdir, targets, deps)
            self.assertIn("forbidden-dep:libLLVM", all_rules(run_gate(*args)[1]))
            core["link_targets"] = [{"id": "other@sta"}]
            data.write_bytes(pickle.dumps({"targets": {"core@sta": core}}, protocol=4))
            rules = all_rules(run_gate(*args)[1])
            self.assertIn("forbidden-dep:libLLVM", rules)
            self.assertIn("forbidden-dep:idep_vtn", rules)

    @unittest.skipUnless(shutil.which("meson") and shutil.which("ninja"), "requires Meson and Ninja")
    def test_configured_static_library_edges(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td).resolve()
            out = src / "out"
            (src / "meson.build").write_text(
                "project('archive-links', 'c')\n"
                "backend = static_library('vtn', 'backend.c')\n"
                "idep_vtn = declare_dependency(link_with: backend)\n"
                "bridge = static_library('bridge', 'bridge.c', dependencies: idep_vtn)\n"
                "core = static_library('core', 'core.c', link_with: bridge)\n"
                "static_library('whole', 'base.c', link_whole: backend)\n"
                "static_library('extract', 'base.c', objects: backend.extract_all_objects(recursive: true))\n"
                "static_library('external', 'base.c', dependencies: declare_dependency(link_args: ['-lLLVM-19']))\n"
                "base = static_library('base', 'base.c')\n"
                "executable('consumer', 'main.c', link_with: [base, core])\n",
                encoding="utf-8",
            )
            for name, source in {
                "backend": "int backend(void) { return 42; }",
                "bridge": "int backend(void); int bridge(void) { return backend(); }",
                "core": "int bridge(void); int core(void) { return bridge(); }",
                "base": "int base(void) { return 1; }",
                "main": "int core(void), base(void); int main(void) { return core() + base() != 43; }",
            }.items():
                (src / f"{name}.c").write_text(source + "\n", encoding="utf-8")
            subprocess.run(["meson", "setup", str(out), str(src)], check=True)
            subprocess.run(["meson", "compile", "-C", str(out)], check=True)
            subprocess.run([str(out / "consumer")], check=True)
            for name, count, forbidden in (
                ("base", 1, None), ("bridge", 2, "libvtn"), ("core", 3, "libvtn"),
                ("whole", 2, "libvtn"), ("extract", 2, "libvtn"), ("external", 1, "libLLVM"),
            ):
                with self.subTest(archive=name):
                    rc, report = run_gate("--meson-build-dir", str(out),
                                          "--target-archive", str(out / f"lib{name}.a"))
                    self.assertEqual(rc, 1 if forbidden else 0, report)
                    if forbidden:
                        self.assertIn(f"forbidden-dep:{forbidden}", all_rules(report))
                    self.assertEqual(report["pieces"][0]["stats"]["visited_targets"], count)

    def test_clean_garnet_native_graph_ignores_unrelated_legacy_targets(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bdir = Path(td)
            emu_lib = str(bdir / "meson/tests/libgarnet_rdna4_emu_test.a")
            self._write_meson_info(
                bdir,
                targets=[
                    {
                        "id": "garnet_rdna4_emu_test@sta",
                        "name": "garnet_rdna4_emu_test",
                        "filename": [emu_lib],
                        "target_sources": [
                            {"sources": ["tools/emu/rdna4/rdna4_emu_device.c"], "parameters": ["-O1"]}
                        ],
                    },
                    {
                        "id": "garnet-native-compute-test@exe",
                        "name": "garnet-native-compute-test",
                        "filename": [str(bdir / "meson/tests/garnet-native-compute-test")],
                        "target_sources": [
                            {
                                "sources": ["src/garnet-metal/tests/test_native_compute_m05.cpp"],
                                "parameters": ["-O1", emu_lib],
                            }
                        ],
                    },
                    # Unrelated legacy target that uses spirv-as must NOT fail garnet-native-*
                    {
                        "id": "opencl-vec-add-spv@cus",
                        "name": "opencl-vec-add-spv",
                        "filename": [str(bdir / "meson/tests/vec_add_scale.spv")],
                        "target_sources": [{"sources": ["vec_add_scale.spvasm"], "parameters": ["spirv-as"]}],
                    },
                ],
                deps=[
                    {"name": "threads", "compile_args": ["-pthread"], "link_args": ["-pthread"]},
                ],
            )
            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target-prefix", "garnet-native-")
            self.assertEqual(rc, 0, rep)
            self.assertTrue(rep["ok"])
            self.assertEqual(rep["pieces"][0]["stats"]["visited_targets"], 2)

    def test_missing_targets_and_missing_intro_json_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bdir = Path(td)
            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target-prefix", "garnet-native-")
            self.assertEqual(rc, 1)
            self.assertIn("missing-intro-targets", all_rules(rep))

            self._write_meson_info(bdir, targets=[])
            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target-prefix", "garnet-native-")
            self.assertEqual(rc, 1)
            self.assertIn("missing-target-prefix", all_rules(rep))

            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target", "garnet-native-missing")
            self.assertEqual(rc, 1)
            self.assertIn("missing-target", all_rules(rep))

    def test_transitive_libvtn_and_forbidden_dep_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bdir = Path(td)
            mid_lib = str(bdir / "libmid_helper.a")
            vtn_lib = str(bdir / "src/compiler/spirv/libvtn.a")
            self._write_meson_info(
                bdir,
                targets=[
                    {
                        "id": "vtn@sta",
                        "name": "vtn",
                        "filename": [vtn_lib],
                        "target_sources": [
                            {"sources": ["src/compiler/spirv/spirv_to_nir.c"], "parameters": ["-O2"]}
                        ],
                    },
                    {
                        "id": "mid_helper@sta",
                        "name": "mid_helper",
                        "filename": [mid_lib],
                        "target_sources": [
                            {"sources": ["helper.cpp"], "parameters": [vtn_lib]}
                        ],
                    },
                    {
                        "id": "garnet-native-app@exe",
                        "name": "garnet-native-app",
                        "filename": [str(bdir / "garnet-native-app")],
                        "target_sources": [
                            {"sources": ["src/garnet-metal/native/gm_native_mem.cpp"], "parameters": [mid_lib]}
                        ],
                    },
                ],
            )
            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target", "garnet-native-app")
            self.assertEqual(rc, 1)
            rules = all_rules(rep)
            self.assertIn("forbidden-dep:libvtn", rules)
            self.assertIn("forbidden-dep:spirv", rules)

        # Forbidden intro-dependencies.json entry referenced by target
        with tempfile.TemporaryDirectory() as td:
            bdir = Path(td)
            self._write_meson_info(
                bdir,
                targets=[
                    {
                        "id": "garnet-native-rt@exe",
                        "name": "garnet-native-rt",
                        "filename": [str(bdir / "garnet-native-rt")],
                        "dependencies": ["idep_vtn"],
                        "target_sources": [{"sources": ["rt.cpp"], "parameters": []}],
                    }
                ],
                deps=[
                    {"name": "idep_vtn", "compile_args": [], "link_args": ["-lvtn"]},
                ],
            )
            rc, rep = run_gate("--meson-build-dir", str(bdir), "--target", "garnet-native-rt")
            self.assertEqual(rc, 1)
            self.assertIn("forbidden-dep:idep_vtn", all_rules(rep))


# ---------------------------------------------------------------------------
# CLI & Self-Test
# ---------------------------------------------------------------------------


class TestCliAndSelfTest(unittest.TestCase):
    def test_builtin_self_test_passes(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), "--self-test"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertIn("SELF-TEST PASS", proc.stdout)

    def test_no_args_fails_closed(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertNotEqual(proc.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
