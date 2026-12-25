#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
"""Three-piece fail-closed Zero-SPIR-V / Zero-Vulkan / Zero-m2v CI gate.

Replaces superficial nm/otool checks with three independent proofs for pure-native
GarnetMetal artifacts and Meson target graphs (stdlib-only Python 3):

  Piece 1 (--link-map <path>):
      Parses Darwin ld64 (-Wl,-map) and GNU ld / LLVM lld (-Wl,-Map) link maps.
      Fails closed if the map is missing, empty, unparseable, has zero objects,
      or links any forbidden object/archive/dylib/symbol (src/compiler/spirv,
      libvtn, spirv_to_nir, src/amd/vulkan, radv, libvulkan_radeon,
      metal2vulkan, libgarnet_m2vrt, libgarnetxlate).

  Piece 2 (--scan-bundle <dir> / --scan-path <path>):
      Recursively scans every file (refusing symlinks fail-closed), checking:
        - Raw bytes for SPIR-V magic (0x07230203 LE and 0x03022307 BE) across
          Mach-O/ELF binaries, .o objects, static archives, GMNIRB1 bundles,
          and Resources/**.
        - Forbidden bundled filenames (*.spv, libvulkan_radeon*, libgarnet_m2vrt*,
          libgarnetxlate*, libvtn*).
        - Mach-O (32/64/fat), ELF (32/64 LE/BE), and ar archive load commands,
          DT_NEEDED/LC_LOAD_DYLIB entries, symbol tables, printable strings,
          plus opportunistic nm/otool cross-checks for forbidden runtime
          symbols/dylibs (libvulkan_radeon, libgarnet_m2vrt, libgarnetxlate,
          spirv_to_nir, vtn_).

  Piece 3 (--meson-build-dir <dir> + --target-prefix / --target):
      Audits Meson intro-targets.json, intro-dependencies.json and static links
      in meson-private/build.dat. Verifies targets exist and have no direct or transitive
      sources, link/compile arguments, or dependencies referencing idep_vtn,
      libvtn, spirv, vulkan_radeon, radv, garnet_m2vrt, metal2vulkan, or
      garnetxlate.
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass, field
import json
import os
from pathlib import Path
import pickletools
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
from typing import Any


# ---------------------------------------------------------------------------
# Constants & forbidden pattern tables
# ---------------------------------------------------------------------------

# Compute raw 4-byte SPIR-V magic patterns dynamically.
_SPIRV_MAGIC_WORD = 0x07230203
SPIRV_MAGIC_LE = struct.pack("<I", _SPIRV_MAGIC_WORD)  # 03 02 23 07
SPIRV_MAGIC_BE = struct.pack(">I", _SPIRV_MAGIC_WORD)  # 07 23 02 03 (0x03022307 LE)

# Mach-O magics
MH_MAGIC = 0xFEEDFACE
MH_CIGAM = 0xCEFAEDFE
MH_MAGIC_64 = 0xFEEDFACF
MH_CIGAM_64 = 0xCFFAEDFE
FAT_MAGIC = 0xCAFEBABE
FAT_CIGAM = 0xBEBAFECA
FAT_MAGIC_64 = 0xCAFEBABF
FAT_CIGAM_64 = 0xBFBAFECA

# Mach-O load commands
LC_SYMTAB = 0x02
LC_LOAD_DYLIB = 0x0C
LC_ID_DYLIB = 0x0D
LC_RPATH = 0x8000001C
LC_LOAD_WEAK_DYLIB = 0x80000018
LC_REEXPORT_DYLIB = 0x8000001F
LC_LAZY_LOAD_DYLIB = 0x20
LC_LOAD_UPWARD_DYLIB = 0x80000023

MACHO_DYLIB_CMDS = frozenset(
    {
        LC_LOAD_DYLIB,
        LC_ID_DYLIB,
        LC_LOAD_WEAK_DYLIB,
        LC_REEXPORT_DYLIB,
        LC_LAZY_LOAD_DYLIB,
        LC_LOAD_UPWARD_DYLIB,
    }
)

N_STAB = 0xE0

# ELF constants
ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
ELFCLASS64 = 2
ELFDATA2LSB = 1
ELFDATA2MSB = 2
SHT_SYMTAB = 2
SHT_STRTAB = 3
SHT_DYNAMIC = 6
SHT_DYNSYM = 11
DT_NULL = 0
DT_NEEDED = 1
DT_SONAME = 14
DT_RPATH = 15
DT_RUNPATH = 29
ELF_DYNAMIC_STR_TAGS = frozenset({DT_NEEDED, DT_SONAME, DT_RPATH, DT_RUNPATH})

AR_MAGIC = b"!<arch>\n"

RUNTIME_LIBRARIES = (
    ("libLLVM", re.compile(r"(?:lib|-l)LLVM", re.I)),
    ("libvulkan", re.compile(r"(?:lib|-l)vulkan(?:[.\-]|$)", re.I)),
)

# The OpenGL front end hands shaders over in a private form only macOS's own GPU compiler can
# turn into AIR. Exactly this path may appear as a string; nothing may link or bundle LLVM.
SYSTEM_COMPILER_STRINGS = frozenset({
    "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/%u/Libraries/libLLVM.dylib",
})

# Piece 1: forbidden link-map object/archive/dylib path patterns
LINK_MAP_FORBIDDEN_PATH_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    *RUNTIME_LIBRARIES,
    ("src/compiler/spirv", re.compile(r"src[/\\]compiler[/\\]spirv", re.I)),
    ("libvtn", re.compile(r"libvtn", re.I)),
    ("spirv_to_nir", re.compile(r"spirv_to_nir", re.I)),
    ("src/amd/vulkan", re.compile(r"src[/\\]amd[/\\]vulkan", re.I)),
    ("radv", re.compile(r"radv", re.I)),
    ("libvulkan_radeon", re.compile(r"libvulkan_radeon", re.I)),
    ("metal2vulkan", re.compile(r"metal2vulkan", re.I)),
    ("libgarnet_m2vrt", re.compile(r"libgarnet_m2vrt", re.I)),
    ("libgarnetxlate", re.compile(r"libgarnetxlate", re.I)),
)

# Piece 1 & 2: forbidden symbol patterns (applied to symbol names)
FORBIDDEN_SYMBOL_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("libvulkan_radeon", re.compile(r"libvulkan_radeon", re.I)),
    ("libgarnet_m2vrt", re.compile(r"libgarnet_m2vrt", re.I)),
    ("libgarnetxlate", re.compile(r"libgarnetxlate", re.I)),
    ("spirv_to_nir", re.compile(r"spirv_to_nir", re.I)),
    ("vtn_", re.compile(r"(?:^|[^A-Za-z0-9_]|(?<=\d))_?vtn_", re.I)),
    ("radv_", re.compile(r"(?:^|[^A-Za-z0-9_]|(?<=\d))_?radv_", re.I)),
    ("gm2vrt_", re.compile(r"(?:^|[^A-Za-z0-9_]|(?<=\d))_?gm2vrt_", re.I)),
    ("garnetx_", re.compile(r"(?:^|[^A-Za-z0-9_]|(?<=\d))_?garnetx_", re.I)),
)

# Piece 2: forbidden dylib/library reference patterns (load commands, DT_NEEDED, filenames)
FORBIDDEN_DYLIB_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    *RUNTIME_LIBRARIES,
    ("libvulkan_radeon", re.compile(r"libvulkan_radeon", re.I)),
    ("libgarnet_m2vrt", re.compile(r"libgarnet_m2vrt", re.I)),
    ("libgarnetxlate", re.compile(r"libgarnetxlate", re.I)),
    ("libvtn", re.compile(r"libvtn", re.I)),
    ("metal2vulkan", re.compile(r"metal2vulkan", re.I)),
    ("spirv_to_nir", re.compile(r"spirv_to_nir", re.I)),
)

# Exact bundle-relative path exempted only when --allow-video-radv is passed for
# co-packaged video RADV (libgarnetvt / VideoToolbox / MediaExtension).
ALLOWED_VIDEO_RADV_RELPATH = "Contents/Resources/libvulkan_radeon.dylib"

# Piece 2: forbidden embedded string patterns inside Mach-O/ELF binaries
FORBIDDEN_STRING_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    *RUNTIME_LIBRARIES,
    ("libvulkan_radeon", re.compile(r"libvulkan_radeon", re.I)),
    ("libgarnet_m2vrt", re.compile(r"libgarnet_m2vrt", re.I)),
    ("libgarnetxlate", re.compile(r"libgarnetxlate", re.I)),
    ("libvtn", re.compile(r"libvtn(?:\.|[^A-Za-z0-9_]|$)", re.I)),
    ("spirv_to_nir", re.compile(r"spirv_to_nir", re.I)),
    ("vtn_", re.compile(r"(?:^|[^A-Za-z0-9_])_?vtn_[A-Za-z0-9_]+")),
)

# Piece 3: forbidden Meson graph patterns
MESON_FORBIDDEN_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    *RUNTIME_LIBRARIES,
    ("idep_vtn", re.compile(r"idep_vtn", re.I)),
    ("libvtn", re.compile(r"(?:lib|-l)vtn", re.I)),
    ("spirv", re.compile(r"spirv", re.I)),
    ("vulkan_radeon", re.compile(r"vulkan_radeon", re.I)),
    ("radv", re.compile(r"radv", re.I)),
    ("garnet_m2vrt", re.compile(r"garnet_m2vrt", re.I)),
    ("metal2vulkan", re.compile(r"metal2vulkan", re.I)),
    ("garnetxlate", re.compile(r"garnetxlate", re.I)),
)

PRINTABLE_ASCII_RE = re.compile(rb"[\x20-\x7e]{5,}")


# ---------------------------------------------------------------------------
# Result structures
# ---------------------------------------------------------------------------


@dataclass
class Finding:
    piece: str
    rule: str
    location: str
    detail: str


@dataclass
class PieceReport:
    piece: str
    ok: bool
    stats: dict[str, Any] = field(default_factory=dict)
    findings: list[Finding] = field(default_factory=list)


def _match_patterns(
    text: str, patterns: tuple[tuple[str, re.Pattern[str]], ...]
) -> list[str]:
    hits: list[str] = []
    for label, regex in patterns:
        if regex.search(text):
            hits.append(label)
    return hits


# ---------------------------------------------------------------------------
# Piece 1: Link-Map Audit (Darwin ld64 + GNU ld + LLVM lld)
# ---------------------------------------------------------------------------

LD64_OBJ_RE = re.compile(r"^\[\s*(\d+)\]\s+(.+?)\s*$")
LD64_SYM_RE = re.compile(r"^0x[0-9A-Fa-f]+\s+0x[0-9A-Fa-f]+\s+\[\s*\d+\]\s+(.+?)\s*$")
GNU_LOAD_RE = re.compile(r"^\s*LOAD\s+(.+?)\s*$")
GNU_ARCHIVE_RE = re.compile(r"^([^\s()]+(?:\([^)]+\))?)\s*$")
GNU_SECTION_OBJ_RE = re.compile(
    r"^\s*(?:\S+\s+)?0x[0-9A-Fa-f]+\s+0x[0-9A-Fa-f]+\s+(.+?)\s*$"
)
GNU_SYM_LINE_RE = re.compile(r"^\s+0x[0-9A-Fa-f]+\s+([A-Za-z_.$@?][A-Za-z0-9_.$@?:<>]*)\s*$")
LLD_HEADER_RE = re.compile(r"^\s*(?:VMA\s+LMA|Address)\s+Size\s+Align\s+Out\s+In\s+Symbol\s*$")
LLD_ROW_RE = re.compile(
    r"^\s*[0-9A-Fa-f]+\s+(?:[0-9A-Fa-f]+\s+)?[0-9A-Fa-f]+\s+\d+\s+(.*)$"
)


def _extract_lld_input_or_symbol(rest: str) -> tuple[str | None, str | None]:
    """Parse the trailing Out/In/Symbol columns from an lld map row."""
    # lld indents Out at col 0, In at 8 spaces, Symbol at 16 spaces (relative to Out).
    stripped = rest.strip()
    if not stripped:
        return None, None
    # Input section references look like `/path/to/foo.o:(.text)` or
    # `/path/to/libfoo.a(bar.o):(.text.baz)` or `<internal>:(.got)`.
    if ":(" in stripped:
        in_path = stripped.split(":(", 1)[0].strip()
        return in_path, None
    # If leading indentation is deep and no ":(" -> symbol name (when not a section like `.text`).
    leading_ws = len(rest) - len(rest.lstrip(" "))
    if leading_ws >= 8 and not stripped.startswith(".") and not stripped.startswith("<"):
        return None, stripped
    return None, None


def audit_link_map(map_path: Path) -> PieceReport:
    """Audit a single Darwin ld64 or GNU ld / LLVM lld link map."""
    findings: list[Finding] = []
    loc = str(map_path)

    if not map_path.exists():
        findings.append(Finding("link-map", "missing-file", loc, "link map does not exist"))
        return PieceReport("link-map", False, {"path": loc}, findings)
    if not map_path.is_file():
        findings.append(Finding("link-map", "not-regular-file", loc, "link map is not a regular file"))
        return PieceReport("link-map", False, {"path": loc}, findings)

    try:
        raw = map_path.read_bytes()
    except OSError as exc:
        findings.append(Finding("link-map", "read-error", loc, f"cannot read link map: {exc}"))
        return PieceReport("link-map", False, {"path": loc}, findings)

    if not raw.strip():
        findings.append(Finding("link-map", "empty-map", loc, "link map file is empty"))
        return PieceReport("link-map", False, {"path": loc}, findings)

    text = raw.decode("utf-8", errors="replace")
    lines = text.splitlines()

    fmt: str | None = None
    objects: list[tuple[int, str]] = []
    symbols: list[tuple[int, str]] = []

    # Detect format
    has_ld64_objects = any(line.strip() == "# Object files:" for line in lines)
    has_lld_header = any(LLD_HEADER_RE.match(line) for line in lines[:20])
    has_gnu_markers = any(
        line.startswith("Archive member included")
        or line.startswith("Linker script and memory map")
        or line.startswith("Memory Configuration")
        or line.startswith("Allocating common symbols")
        or bool(GNU_LOAD_RE.match(line))
        for line in lines
    )

    if has_ld64_objects:
        fmt = "darwin-ld64"
        section = ""
        for lineno, line in enumerate(lines, 1):
            s = line.strip()
            if s.startswith("# "):
                if s in (
                    "# Object files:",
                    "# Sections:",
                    "# Symbols:",
                    "# Dead Stripped Symbols:",
                ):
                    section = s
                continue
            if section == "# Object files:":
                m = LD64_OBJ_RE.match(s)
                if m:
                    entry = m.group(2).strip()
                    if entry.lower() == "linker synthesized":
                        continue
                    objects.append((lineno, entry))
            elif section == "# Symbols:":
                m = LD64_SYM_RE.match(s)
                if m:
                    symbols.append((lineno, m.group(1).strip()))
    elif has_lld_header:
        fmt = "llvm-lld"
        seen_header = False
        for lineno, line in enumerate(lines, 1):
            if not seen_header:
                if LLD_HEADER_RE.match(line):
                    seen_header = True
                continue
            m = LLD_ROW_RE.match(line)
            if not m:
                continue
            in_obj, sym = _extract_lld_input_or_symbol(m.group(1))
            if in_obj and not in_obj.startswith("<"):
                objects.append((lineno, in_obj))
            if sym:
                symbols.append((lineno, sym))
    elif has_gnu_markers:
        fmt = "gnu-ld"
        section = ""
        for lineno, line in enumerate(lines, 1):
            if line.startswith("Archive member included"):
                section = "archive"
                continue
            if line.startswith("Allocating common symbols"):
                section = "common"
                continue
            if line.startswith("Discarded input sections"):
                section = "discarded"
                continue
            if line.startswith("Memory Configuration"):
                section = "memory"
                continue
            if line.startswith("Linker script and memory map"):
                section = "map"
                continue
            if line.startswith("Cross Reference Table"):
                section = "xref"
                continue

            if section == "archive":
                if not line or line[0].isspace():
                    continue
                m = GNU_ARCHIVE_RE.match(line)
                if m:
                    cand = m.group(1)
                    if "(" in cand or "/" in cand or cand.endswith((".o", ".a", ".so", ".dylib")):
                        objects.append((lineno, cand))
            elif section == "map":
                m_load = GNU_LOAD_RE.match(line)
                if m_load:
                    objects.append((lineno, m_load.group(1)))
                    continue
                m_obj = GNU_SECTION_OBJ_RE.match(line)
                if m_obj:
                    cand = m_obj.group(1).strip()
                    if (
                        cand
                        and not cand.startswith("0x")
                        and not cand.startswith("load address")
                        and not cand.startswith("*fill*")
                        and ("/" in cand or "(" in cand or cand.endswith((".o", ".a", ".so", ".dylib")))
                    ):
                        objects.append((lineno, cand))
                    continue
                m_sym = GNU_SYM_LINE_RE.match(line)
                if m_sym:
                    sym = m_sym.group(1)
                    if sym not in (".", "PROVIDE", "ASSERT", "ALIGN"):
                        symbols.append((lineno, sym))

    if fmt is None:
        findings.append(
            Finding(
                "link-map",
                "unparseable-map",
                loc,
                "unrecognized link-map format (expected Darwin ld64, GNU ld, or LLVM lld map)",
            )
        )
        return PieceReport("link-map", False, {"path": loc, "format": "unknown"}, findings)

    if not objects:
        findings.append(
            Finding(
                "link-map",
                "empty-object-list",
                loc,
                f"parsed {fmt} link map contains 0 linked object/archive entries",
            )
        )
        return PieceReport(
            "link-map",
            False,
            {"path": loc, "format": fmt, "objects": 0, "symbols": len(symbols)},
            findings,
        )

    seen_obj_hits: set[tuple[str, str]] = set()
    for lineno, entry in objects:
        for rule in _match_patterns(entry, LINK_MAP_FORBIDDEN_PATH_PATTERNS):
            key = (rule, entry)
            if key in seen_obj_hits:
                continue
            seen_obj_hits.add(key)
            findings.append(
                Finding(
                    "link-map",
                    f"forbidden-object:{rule}",
                    f"{loc}:{lineno}",
                    f"linked input references forbidden source '{rule}': {entry}",
                )
            )

    seen_sym_hits: set[tuple[str, str]] = set()
    for lineno, sym in symbols:
        norm = sym.lstrip("_")
        # Darwin ld64 emits __TEXT,__cstring entries inside '# Symbols:' as
        # 'literal string: ...'. Keep all string/dylib/symbol checks active,
        # distinguishing only Mesa ac_darwin's uppercase RADV_DARWIN_* env-var
        # literal names from actual radv_* symbols.
        if fmt == "darwin-ld64" and norm.startswith("literal string: "):
            lit_body = norm[len("literal string: ") :]
            if lit_body in SYSTEM_COMPILER_STRINGS:
                continue
            for rule in _match_patterns(lit_body, FORBIDDEN_STRING_PATTERNS):
                key = (rule, sym)
                if key in seen_sym_hits:
                    continue
                seen_sym_hits.add(key)
                findings.append(
                    Finding(
                        "link-map",
                        f"forbidden-string:{rule}",
                        f"{loc}:{lineno}",
                        f"linked literal string matches forbidden pattern '{rule}': {sym}",
                    )
                )
            for rule in _match_patterns(lit_body, FORBIDDEN_DYLIB_PATTERNS):
                key = (rule, sym)
                if key in seen_sym_hits:
                    continue
                seen_sym_hits.add(key)
                findings.append(
                    Finding(
                        "link-map",
                        f"forbidden-string:{rule}",
                        f"{loc}:{lineno}",
                        f"linked literal string matches forbidden dylib pattern '{rule}': {sym}",
                    )
                )
            lit_sym_check = re.sub(r"\bRADV_DARWIN_[A-Z0-9_]+\b", "", lit_body)
            for rule in _match_patterns(lit_sym_check, FORBIDDEN_SYMBOL_PATTERNS):
                key = (rule, sym)
                if key in seen_sym_hits:
                    continue
                seen_sym_hits.add(key)
                findings.append(
                    Finding(
                        "link-map",
                        f"forbidden-symbol:{rule}",
                        f"{loc}:{lineno}",
                        f"linked literal string matches forbidden symbol pattern '{rule}': {sym}",
                    )
                )
            continue
        for rule in _match_patterns(norm, FORBIDDEN_SYMBOL_PATTERNS):
            key = (rule, sym)
            if key in seen_sym_hits:
                continue
            seen_sym_hits.add(key)
            findings.append(
                Finding(
                    "link-map",
                    f"forbidden-symbol:{rule}",
                    f"{loc}:{lineno}",
                    f"linked symbol matches forbidden pattern '{rule}': {sym}",
                )
            )

    return PieceReport(
        "link-map",
        len(findings) == 0,
        {
            "path": loc,
            "format": fmt,
            "objects": len(objects),
            "symbols": len(symbols),
        },
        findings,
    )


# ---------------------------------------------------------------------------
# Piece 2: Full Binary & Resource Byte + Symbol Scan (Mach-O, ELF, ar, raw)
# ---------------------------------------------------------------------------


def _scan_raw_spirv_magic(path: Path) -> list[tuple[str, int]]:
    """Scan an entire file for 4-byte LE and BE SPIR-V magic words."""
    hits: list[tuple[str, int]] = []
    chunk_size = 1024 * 1024
    offset = 0
    carry = b""
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(chunk_size)
            if not chunk:
                break
            buf = carry + chunk
            base_off = offset - len(carry)
            for label, needle in (
                ("SPIRV_MAGIC_LE(0x07230203)", SPIRV_MAGIC_LE),
                ("SPIRV_MAGIC_BE(0x03022307)", SPIRV_MAGIC_BE),
            ):
                pos = 0
                while True:
                    idx = buf.find(needle, pos)
                    if idx < 0:
                        break
                    abs_off = base_off + idx
                    # Avoid duplicate reporting across carry boundary
                    if not hits or hits[-1] != (label, abs_off):
                        hits.append((label, abs_off))
                        if len(hits) >= 16:
                            return hits
                    pos = idx + 1
            carry = buf[-3:] if len(buf) >= 3 else buf
            offset += len(chunk)
    return hits


def _read_cstr(buf: bytes, offset: int, limit: int | None = None) -> str:
    end_limit = len(buf) if limit is None else min(len(buf), limit)
    if offset < 0 or offset >= end_limit:
        return ""
    nul = buf.find(b"\x00", offset, end_limit)
    end = end_limit if nul < 0 else nul
    return buf[offset:end].decode("utf-8", errors="replace")


def _parse_macho_slice(
    data: bytes,
    slice_offset: int,
    slice_size: int,
    loc: str,
    dylibs: list[str],
    symbols: list[str],
    errors: list[str],
) -> bool:
    """Parse a single Mach-O 32/64 slice for load commands and LC_SYMTAB."""
    end = slice_offset + slice_size
    if slice_offset < 0 or slice_size < 28 or end > len(data):
        errors.append(f"{loc}: truncated Mach-O slice")
        return False

    magic = struct.unpack_from(">I", data, slice_offset)[0]
    if magic == MH_MAGIC_64:
        endian, is64 = ">", True
    elif magic == MH_CIGAM_64:
        endian, is64 = "<", True
    elif magic == MH_MAGIC:
        endian, is64 = ">", False
    elif magic == MH_CIGAM:
        endian, is64 = "<", False
    else:
        return False

    hdr_size = 32 if is64 else 28
    if slice_size < hdr_size:
        errors.append(f"{loc}: truncated Mach-O header")
        return False

    if is64:
        _, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack_from(
            f"{endian}IIIIIIII", data, slice_offset
        )
    else:
        _, _, _, _, ncmds, sizeofcmds, _ = struct.unpack_from(
            f"{endian}IIIIIII", data, slice_offset
        )

    cmd_off = slice_offset + hdr_size
    cmd_end = cmd_off + sizeofcmds
    if cmd_end > end:
        errors.append(f"{loc}: Mach-O load commands extend past slice bounds")
        return False

    for _ in range(ncmds):
        if cmd_off + 8 > cmd_end:
            errors.append(f"{loc}: truncated Mach-O load command header")
            return False
        cmd, cmdsize = struct.unpack_from(f"{endian}II", data, cmd_off)
        if cmdsize < 8 or cmd_off + cmdsize > cmd_end:
            errors.append(f"{loc}: invalid Mach-O load command size {cmdsize}")
            return False

        if cmd in MACHO_DYLIB_CMDS and cmdsize >= 24:
            str_off = struct.unpack_from(f"{endian}I", data, cmd_off + 8)[0]
            if str_off < cmdsize:
                name = _read_cstr(data, cmd_off + str_off, cmd_off + cmdsize)
                if name:
                    dylibs.append(name)
        elif cmd == LC_RPATH and cmdsize >= 12:
            str_off = struct.unpack_from(f"{endian}I", data, cmd_off + 8)[0]
            if str_off < cmdsize:
                rpath = _read_cstr(data, cmd_off + str_off, cmd_off + cmdsize)
                if rpath:
                    dylibs.append(rpath)
        elif cmd == LC_SYMTAB and cmdsize >= 24:
            symoff, nsyms, stroff, strsize = struct.unpack_from(
                f"{endian}IIII", data, cmd_off + 8
            )
            nlist_sz = 16 if is64 else 12
            sym_abs = slice_offset + symoff
            str_abs = slice_offset + stroff
            str_end = str_abs + strsize
            if (
                sym_abs + nsyms * nlist_sz > end
                or str_end > end
            ):
                errors.append(f"{loc}: Mach-O LC_SYMTAB out of bounds")
                return False
            for i in range(nsyms):
                ent_off = sym_abs + i * nlist_sz
                n_strx, n_type = struct.unpack_from(f"{endian}IB", data, ent_off)
                if (n_type & N_STAB) != 0:
                    continue
                if 0 < n_strx < strsize:
                    sym = _read_cstr(data, str_abs + n_strx, str_end)
                    if sym:
                        symbols.append(sym)

        cmd_off += cmdsize

    return True


def _parse_macho_binary(
    data: bytes, loc: str, dylibs: list[str], symbols: list[str], errors: list[str]
) -> bool:
    """Parse thin or fat Mach-O binary."""
    if len(data) < 8:
        return False
    magic_be = struct.unpack_from(">I", data, 0)[0]

    if magic_be in (FAT_MAGIC, FAT_MAGIC_64):
        nfat = struct.unpack_from(">I", data, 4)[0]
        is_fat64 = magic_be == FAT_MAGIC_64
        ent_sz = 32 if is_fat64 else 20
        # Guard against Java .class files (0xCAFEBABE with minor/major version > 64)
        if nfat == 0 or nfat > 32 or 8 + nfat * ent_sz > len(data):
            return False
        parsed_any = False
        for i in range(nfat):
            off = 8 + i * ent_sz
            if is_fat64:
                _, _, sl_off, sl_sz, _, _ = struct.unpack_from(">IIQQII", data, off)
            else:
                _, _, sl_off, sl_sz, _ = struct.unpack_from(">IIIII", data, off)
            if sl_off + sl_sz > len(data):
                errors.append(f"{loc}: fat Mach-O slice {i} out of bounds")
                return True
            if _parse_macho_slice(
                data, sl_off, sl_sz, f"{loc}[slice {i}]", dylibs, symbols, errors
            ):
                parsed_any = True
        return parsed_any

    if magic_be in (MH_MAGIC, MH_CIGAM, MH_MAGIC_64, MH_CIGAM_64):
        return _parse_macho_slice(data, 0, len(data), loc, dylibs, symbols, errors)

    return False


def _parse_elf_binary(
    data: bytes, loc: str, dylibs: list[str], symbols: list[str], errors: list[str]
) -> bool:
    """Parse ELF 32/64 (LE/BE) for DT_NEEDED/SONAME/RPATH and symtab/dynsym."""
    if len(data) < 52 or data[:4] != ELF_MAGIC:
        return False
    ei_class = data[4]
    ei_data = data[5]
    if ei_class not in (ELFCLASS32, ELFCLASS64) or ei_data not in (ELFDATA2LSB, ELFDATA2MSB):
        errors.append(f"{loc}: unsupported ELF class/endian ({ei_class}/{ei_data})")
        return True

    endian = "<" if ei_data == ELFDATA2LSB else ">"
    is64 = ei_class == ELFCLASS64
    if is64:
        if len(data) < 64:
            errors.append(f"{loc}: truncated ELF64 header")
            return True
        e_shoff = struct.unpack_from(f"{endian}Q", data, 40)[0]
        e_shentsize, e_shnum = struct.unpack_from(f"{endian}HH", data, 58)
    else:
        e_shoff = struct.unpack_from(f"{endian}I", data, 32)[0]
        e_shentsize, e_shnum = struct.unpack_from(f"{endian}HH", data, 46)

    if e_shoff == 0 or e_shnum == 0:
        return True
    if e_shentsize < (64 if is64 else 40) or e_shoff + e_shnum * e_shentsize > len(data):
        errors.append(f"{loc}: ELF section header table out of bounds")
        return True

    sections: list[tuple[int, int, int, int, int]] = []
    for i in range(e_shnum):
        sh_off = e_shoff + i * e_shentsize
        if is64:
            _, sh_type, _, _, s_off, s_size, sh_link, _, _, sh_entsize = struct.unpack_from(
                f"{endian}IIQQQQIIQQ", data, sh_off
            )
        else:
            _, sh_type, _, _, s_off, s_size, sh_link, _, _, sh_entsize = struct.unpack_from(
                f"{endian}IIIIIIIIII", data, sh_off
            )
        sections.append((sh_type, s_off, s_size, sh_link, sh_entsize))

    for sh_type, s_off, s_size, sh_link, sh_entsize in sections:
        if s_off + s_size > len(data):
            continue
        if sh_type in (SHT_SYMTAB, SHT_DYNSYM):
            if sh_link >= len(sections):
                continue
            _, str_off, str_size, _, _ = sections[sh_link]
            str_end = min(len(data), str_off + str_size)
            entsz = sh_entsize or (24 if is64 else 16)
            if entsz < (24 if is64 else 16):
                continue
            count = s_size // entsz
            for idx in range(count):
                st_name = struct.unpack_from(f"{endian}I", data, s_off + idx * entsz)[0]
                if 0 < st_name < str_size:
                    sym = _read_cstr(data, str_off + st_name, str_end)
                    if sym:
                        symbols.append(sym)
        elif sh_type == SHT_DYNAMIC:
            if sh_link >= len(sections):
                continue
            _, str_off, str_size, _, _ = sections[sh_link]
            str_end = min(len(data), str_off + str_size)
            entsz = sh_entsize or (16 if is64 else 8)
            if entsz < (16 if is64 else 8):
                continue
            count = s_size // entsz
            for idx in range(count):
                off = s_off + idx * entsz
                if is64:
                    d_tag, d_val = struct.unpack_from(f"{endian}qQ", data, off)
                else:
                    d_tag, d_val = struct.unpack_from(f"{endian}iI", data, off)
                if d_tag == DT_NULL:
                    break
                if d_tag in ELF_DYNAMIC_STR_TAGS and d_val < str_size:
                    val = _read_cstr(data, str_off + d_val, str_end)
                    if val:
                        dylibs.append(val)

    return True


def _parse_ar_archive(
    data: bytes,
    loc: str,
    dylibs: list[str],
    symbols: list[str],
    member_names: list[str],
    errors: list[str],
) -> bool:
    """Parse BSD/GNU ar static archive and inspect embedded Mach-O/ELF members."""
    if not data.startswith(AR_MAGIC):
        return False
    pos = len(AR_MAGIC)
    gnu_longnames = b""
    while pos + 60 <= len(data):
        hdr = data[pos : pos + 60]
        if hdr[58:60] != b"`\n":
            break
        raw_name = hdr[0:16].decode("utf-8", errors="replace").rstrip(" ")
        size_str = hdr[48:58].decode("ascii", errors="replace").strip()
        try:
            mem_size = int(size_str)
        except ValueError:
            break
        mem_start = pos + 60
        mem_end = mem_start + mem_size
        if mem_end > len(data):
            break
        mem_data = data[mem_start:mem_end]
        pos = mem_end + (mem_size & 1)

        if raw_name == "//":
            gnu_longnames = mem_data
            continue
        if raw_name in ("/", "/SYM64/", "__.SYMDEF", "__.SYMDEF SORTED"):
            continue

        mem_name = raw_name
        if raw_name.startswith("#1/"):
            try:
                name_len = int(raw_name[3:])
                mem_name = mem_data[:name_len].rstrip(b"\x00").decode("utf-8", errors="replace")
                mem_data = mem_data[name_len:]
            except ValueError:
                pass
        elif raw_name.startswith("/") and raw_name[1:].isdigit() and gnu_longnames:
            off = int(raw_name[1:])
            end_nl = gnu_longnames.find(b"\n", off)
            raw_ln = gnu_longnames[off : (len(gnu_longnames) if end_nl < 0 else end_nl)]
            mem_name = raw_ln.decode("utf-8", errors="replace").rstrip("/")
        else:
            mem_name = raw_name.rstrip("/")

        if mem_name:
            member_names.append(mem_name)

        mem_loc = f"{loc}({mem_name})"
        if not _parse_macho_binary(mem_data, mem_loc, dylibs, symbols, errors):
            _parse_elf_binary(mem_data, mem_loc, dylibs, symbols, errors)

    return True


def _run_optional_external_tools(
    path: Path, is_macho: bool, is_elf: bool, dylibs: list[str], symbols: list[str]
) -> None:
    """Opportunistically cross-check with host otool/nm when installed."""
    if is_macho and shutil.which("otool"):
        proc = subprocess.run(
            ["otool", "-L", str(path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode == 0:
            for line in proc.stdout.splitlines()[1:]:
                s = line.strip()
                if s and not s.endswith(":"):
                    dylibs.append(s.split()[0])

    if (is_macho or is_elf) and shutil.which("nm"):
        proc = subprocess.run(
            ["nm", "-g", str(path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode == 0:
            for line in proc.stdout.splitlines():
                parts = line.strip().split()
                if parts:
                    symbols.append(parts[-1])


def _inspect_single_file(
    file_path: Path,
    rel_label: str,
    *,
    is_bundle: bool,
    use_external_tools: bool,
    findings: list[Finding],
    stats: dict[str, int],
) -> None:
    stats["files_scanned"] += 1

    # 1. Forbidden filenames (especially inside bundles)
    name_lower = file_path.name.lower()
    if name_lower.endswith(".spv"):
        findings.append(
            Finding(
                "scan",
                "forbidden-file:spv",
                rel_label,
                f"forbidden SPIR-V shader file present: {file_path.name}",
            )
        )
    for rule in _match_patterns(file_path.name, FORBIDDEN_DYLIB_PATTERNS):
        findings.append(
            Finding(
                "scan",
                f"forbidden-file:{rule}",
                rel_label,
                f"forbidden runtime artifact filename matches '{rule}': {file_path.name}",
            )
        )

    # 2. Raw byte scan for SPIR-V magic (LE + BE)
    try:
        magic_hits = _scan_raw_spirv_magic(file_path)
    except OSError as exc:
        findings.append(Finding("scan", "read-error", rel_label, f"cannot read file: {exc}"))
        return

    for label, off in magic_hits:
        findings.append(
            Finding(
                "scan",
                f"spirv-magic:{label}",
                f"{rel_label}@0x{off:x}",
                f"raw {label} bytes found at offset 0x{off:x}",
            )
        )

    # 3. Inspect Mach-O, ELF, or static archive headers/load-commands/symbols/strings
    try:
        head = file_path.open("rb").read(8)
    except OSError:
        return
    if len(head) < 4:
        return

    magic_be = struct.unpack_from(">I", head, 0)[0]
    looks_macho = magic_be in (
        MH_MAGIC,
        MH_CIGAM,
        MH_MAGIC_64,
        MH_CIGAM_64,
        FAT_MAGIC,
        FAT_CIGAM,
        FAT_MAGIC_64,
        FAT_CIGAM_64,
    )
    looks_elf = head[:4] == ELF_MAGIC
    looks_ar = head == AR_MAGIC

    if not (looks_macho or looks_elf or looks_ar):
        return

    try:
        data = file_path.read_bytes()
    except OSError as exc:
        findings.append(Finding("scan", "read-error", rel_label, f"cannot read binary: {exc}"))
        return

    dylibs: list[str] = []
    symbols: list[str] = []
    member_names: list[str] = []
    parse_errors: list[str] = []

    is_macho = False
    is_elf = False
    is_ar = False

    if looks_macho:
        is_macho = _parse_macho_binary(data, rel_label, dylibs, symbols, parse_errors)
    elif looks_elf:
        is_elf = _parse_elf_binary(data, rel_label, dylibs, symbols, parse_errors)
    elif looks_ar:
        is_ar = _parse_ar_archive(data, rel_label, dylibs, symbols, member_names, parse_errors)

    if not (is_macho or is_elf or is_ar) and not parse_errors:
        return

    stats["binaries_scanned"] += 1

    for err in parse_errors:
        findings.append(Finding("scan", "malformed-binary", rel_label, err))

    if use_external_tools and (is_macho or is_elf):
        _run_optional_external_tools(file_path, is_macho, is_elf, dylibs, symbols)

    # Check archive member names
    seen_mem: set[tuple[str, str]] = set()
    for mem in member_names:
        for rule in _match_patterns(mem, LINK_MAP_FORBIDDEN_PATH_PATTERNS):
            key = (rule, mem)
            if key not in seen_mem:
                seen_mem.add(key)
                findings.append(
                    Finding(
                        "scan",
                        f"forbidden-archive-member:{rule}",
                        f"{rel_label}({mem})",
                        f"archive member references forbidden source '{rule}': {mem}",
                    )
                )

    # Check linked dylibs / DT_NEEDED / RPATH
    seen_dylib: set[tuple[str, str]] = set()
    for d in dylibs:
        for rule in _match_patterns(d, FORBIDDEN_DYLIB_PATTERNS):
            key = (rule, d)
            if key not in seen_dylib:
                seen_dylib.add(key)
                findings.append(
                    Finding(
                        "scan",
                        f"forbidden-dylib:{rule}",
                        rel_label,
                        f"binary references forbidden dylib '{rule}': {d}",
                    )
                )

    # Check symbol tables
    seen_sym: set[tuple[str, str]] = set()
    for sym in symbols:
        norm = sym.lstrip("_")
        for rule in _match_patterns(norm, FORBIDDEN_SYMBOL_PATTERNS):
            key = (rule, sym)
            if key not in seen_sym:
                seen_sym.add(key)
                findings.append(
                    Finding(
                        "scan",
                        f"forbidden-symbol:{rule}",
                        rel_label,
                        f"binary symbol matches forbidden runtime symbol '{rule}': {sym}",
                    )
                )

    # Check printable ASCII strings embedded in binary (catches dlopen/dlsym literals)
    seen_str: set[tuple[str, str]] = set()
    for m in PRINTABLE_ASCII_RE.finditer(data):
        s = m.group(0).decode("ascii", errors="ignore")
        if s in SYSTEM_COMPILER_STRINGS:
            continue
        for rule in _match_patterns(s, FORBIDDEN_STRING_PATTERNS):
            key = (rule, s[:80])
            if key not in seen_str:
                seen_str.add(key)
                findings.append(
                    Finding(
                        "scan",
                        f"forbidden-string:{rule}",
                        f"{rel_label}@0x{m.start():x}",
                        f"binary embeds forbidden runtime string '{rule}': {s[:120]!r}",
                    )
                )


def audit_scan_target(
    target: Path,
    *,
    is_bundle: bool,
    use_external_tools: bool,
    allow_video_radv: bool = False,
) -> PieceReport:
    """Audit a bundle directory or individual file/directory path."""
    findings: list[Finding] = []
    stats: dict[str, int] = {"files_scanned": 0, "binaries_scanned": 0}
    loc = str(target)

    # Fail-closed symlink check on target itself (lstat without following final component).
    if os.path.islink(target):
        findings.append(
            Finding("scan", "forbidden-symlink", loc, "refused symlink target (fail-closed)")
        )
        return PieceReport("scan", False, {"target": loc, **stats}, findings)

    if not target.exists():
        findings.append(Finding("scan", "missing-path", loc, "scan target does not exist"))
        return PieceReport("scan", False, {"target": loc, **stats}, findings)

    if is_bundle and not target.is_dir():
        findings.append(
            Finding("scan", "not-directory", loc, "--scan-bundle target must be a directory")
        )
        return PieceReport("scan", False, {"target": loc, **stats}, findings)

    if target.is_file():
        _inspect_single_file(
            target,
            loc,
            is_bundle=False,
            use_external_tools=use_external_tools,
            findings=findings,
            stats=stats,
        )
        return PieceReport("scan", len(findings) == 0, {"target": loc, **stats}, findings)

    # Recursive walk without following symlinks; reject ANY symlink or special file.
    for root, dirs, files in os.walk(target, topdown=True, followlinks=False):
        root_p = Path(root)
        dirs.sort()
        files.sort()

        kept_dirs: list[str] = []
        for d in dirs:
            dp = root_p / d
            rel = dp.relative_to(target).as_posix()
            if os.path.islink(dp):
                findings.append(
                    Finding(
                        "scan",
                        "forbidden-symlink",
                        f"{loc}/{rel}",
                        f"refused symlink directory inside scanned tree: {rel}",
                    )
                )
            else:
                kept_dirs.append(d)
        dirs[:] = kept_dirs

        for fn in files:
            fp = root_p / fn
            rel = fp.relative_to(target).as_posix()
            if os.path.islink(fp):
                findings.append(
                    Finding(
                        "scan",
                        "forbidden-symlink",
                        f"{loc}/{rel}",
                        f"refused symlink file inside scanned tree: {rel}",
                    )
                )
                continue
            try:
                st = os.lstat(fp)
            except OSError as exc:
                findings.append(
                    Finding("scan", "stat-error", f"{loc}/{rel}", f"cannot lstat file: {exc}")
                )
                continue
            if not stat.S_ISREG(st.st_mode):
                findings.append(
                    Finding(
                        "scan",
                        "forbidden-nonregular",
                        f"{loc}/{rel}",
                        f"refused non-regular file inside scanned tree: {rel}",
                    )
                )
                continue
            if is_bundle and allow_video_radv and rel == ALLOWED_VIDEO_RADV_RELPATH:
                stats["files_scanned"] += 1
                stats["video_radv_allowed"] = stats.get("video_radv_allowed", 0) + 1
                continue
            _inspect_single_file(
                fp,
                f"{loc}/{rel}",
                is_bundle=is_bundle,
                use_external_tools=use_external_tools,
                findings=findings,
                stats=stats,
            )

    if stats["files_scanned"] == 0 and not findings:
        findings.append(
            Finding("scan", "empty-directory", loc, "scanned directory contains 0 regular files")
        )

    return PieceReport(
        "scan",
        len(findings) == 0,
        {"target": loc, "is_bundle": is_bundle, **stats},
        findings,
    )


# ---------------------------------------------------------------------------
# Piece 3: Meson Dependency Graph Audit
# ---------------------------------------------------------------------------


def _normalize_path_key(raw: str, build_dir: Path) -> set[str]:
    keys: set[str] = set()
    norm = raw.replace("\\", "/")
    keys.add(norm)
    try:
        p = Path(raw)
        if p.is_absolute():
            keys.add(p.as_posix())
            try:
                keys.add(p.relative_to(build_dir).as_posix())
            except ValueError:
                pass
        else:
            keys.add((build_dir / p).as_posix())
    except OSError:
        pass
    return keys


def _extract_string_list(obj: Any) -> list[str]:
    if isinstance(obj, str):
        return [obj]
    if isinstance(obj, list):
        out: list[str] = []
        for item in obj:
            if isinstance(item, str):
                out.append(item)
            elif isinstance(item, dict):
                for k in ("id", "name", "filename"):
                    v = item.get(k)
                    if isinstance(v, str):
                        out.append(v)
                    elif isinstance(v, list):
                        out.extend(x for x in v if isinstance(x, str))
        return out
    return []


def _configured_targets(path: Path) -> dict[str, dict[str, Any]]:
    """Read Meson's static link graph without executing its pickled build state."""
    # Introspection omits static link_with/link_whole edges. Keep only strings,
    # containers and object state. Never resolve globals or invoke constructors.
    stack: list[Any] = []
    marks: list[int] = []
    memo: list[Any] = []
    data = path.read_bytes()
    for opcode, arg, pos in pickletools.genops(data):
        op = opcode.name
        if op in ("PROTO", "FRAME"):
            continue
        if op == "MARK":
            marks.append(len(stack))
        elif op == "MEMOIZE":
            memo.append(stack[-1])
        elif op in ("BINGET", "LONG_BINGET"):
            stack.append(memo[arg])
        elif op == "EMPTY_DICT":
            stack.append({})
        elif op in ("EMPTY_LIST", "EMPTY_SET", "EMPTY_TUPLE"):
            stack.append([])
        elif op in ("SETITEM", "SETITEMS", "APPEND", "APPENDS", "ADDITEMS",
                    "TUPLE", "TUPLE1", "TUPLE2", "TUPLE3", "FROZENSET"):
            size = {"SETITEM": 2, "APPEND": 1, "TUPLE1": 1, "TUPLE2": 2, "TUPLE3": 3}.get(op)
            start = marks.pop() if size is None else len(stack) - size
            items = stack[start:]
            del stack[start:]
            if op.startswith("SETITEM"):
                for i in range(0, len(items), 2):
                    if isinstance(items[i], str):
                        stack[-1][items[i]] = items[i + 1]
            elif op.startswith("TUPLE") or op == "FROZENSET":
                stack.append(items)
            else:
                stack[-1].extend(items)
        elif op in ("STACK_GLOBAL", "NEWOBJ", "REDUCE", "NEWOBJ_EX"):
            count = 3 if op == "NEWOBJ_EX" else 2
            stack[-count:] = [{}]
        elif op == "BUILD":
            state = stack.pop()
            for fields in state if isinstance(state, list) else [state]:
                if isinstance(fields, dict):
                    stack[-1].update(fields)
        elif op in ("SHORT_BINUNICODE", "BINUNICODE", "BINUNICODE8"):
            stack.append(arg)
        elif op in ("NONE", "NEWFALSE", "NEWTRUE", "BININT", "BININT1", "BININT2",
                    "LONG1", "LONG4", "BINFLOAT", "SHORT_BINBYTES", "BINBYTES", "BINBYTES8"):
            stack.append(None)
        elif op == "STOP" and len(stack) == 1 and not marks and pos + 1 == len(data):
            return stack[0]["targets"]
        else:
            raise ValueError(f"unsupported Meson build data at {pos} ({op})")
    raise ValueError("incomplete Meson build data")


def _static_link_inputs(target: dict[str, Any], record: dict[str, Any]) -> tuple[set[str], list[str]]:
    outputs = {Path(fn).name for fn in _extract_string_list(target.get("filename"))}
    if (record["id"] != target["id"] or record["name"] != target["name"]
            or record["filename"] not in outputs):
        raise ValueError("archive does not match introspection")
    if not all(isinstance(record[k], list) for k in ("link_targets", "link_whole_targets")):
        raise ValueError("invalid static link lists")
    links = record["link_targets"] + record["link_whole_targets"]
    links.extend(obj["target"] for obj in record.get("objects", [])
                 if isinstance(obj, dict) and "target" in obj)
    args = [arg for dep in [record, *record.get("external_deps", [])]
            for arg in _extract_string_list(dep.get("link_args"))]
    return {link["id"] for link in links}, args


def audit_meson_graph(
    build_dir: Path, target_prefixes: list[str], target_names: list[str],
    archives: list[str] | None = None,
) -> PieceReport:
    """Audit the configured link graph and introspection data transitively."""
    findings: list[Finding] = []
    loc = str(build_dir)
    info_dir = build_dir / "meson-info"
    targets_path = info_dir / "intro-targets.json"
    deps_path = info_dir / "intro-dependencies.json"

    if not targets_path.is_file():
        findings.append(
            Finding(
                "meson-graph",
                "missing-intro-targets",
                str(targets_path),
                "missing meson-info/intro-targets.json",
            )
        )
        return PieceReport("meson-graph", False, {"build_dir": loc}, findings)

    try:
        targets_data = json.loads(targets_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        findings.append(
            Finding(
                "meson-graph",
                "invalid-intro-targets",
                str(targets_path),
                f"cannot parse intro-targets.json: {exc}",
            )
        )
        return PieceReport("meson-graph", False, {"build_dir": loc}, findings)

    if not isinstance(targets_data, list):
        findings.append(
            Finding(
                "meson-graph",
                "invalid-intro-targets",
                str(targets_path),
                "intro-targets.json root must be a JSON array",
            )
        )
        return PieceReport("meson-graph", False, {"build_dir": loc}, findings)

    deps_data: list[dict[str, Any]] = []
    if archives or deps_path.exists():
        try:
            raw_deps = json.loads(deps_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
            findings.append(
                Finding(
                    "meson-graph",
                    "invalid-intro-dependencies",
                    str(deps_path),
                    f"cannot parse intro-dependencies.json: {exc}",
                )
            )
            return PieceReport("meson-graph", False, {"build_dir": loc}, findings)
        if not isinstance(raw_deps, list):
            findings.append(
                Finding(
                    "meson-graph",
                    "invalid-intro-dependencies",
                    str(deps_path),
                    "intro-dependencies.json root must be a JSON array",
                )
            )
            return PieceReport("meson-graph", False, {"build_dir": loc}, findings)
        deps_data = [d for d in raw_deps if isinstance(d, dict)]

    # Index targets by id, name, and output filename paths.
    by_id: dict[str, dict[str, Any]] = {}
    by_name: dict[str, list[dict[str, Any]]] = {}
    by_file: dict[str, list[dict[str, Any]]] = {}
    build_dir_resolved = build_dir.resolve() if build_dir.exists() else build_dir

    for t in targets_data:
        if not isinstance(t, dict):
            continue
        tid = str(t.get("id") or t.get("name") or "")
        tname = str(t.get("name") or "")
        if tid:
            by_id[tid] = t
        if tname:
            by_name.setdefault(tname, []).append(t)
        for fn in _extract_string_list(t.get("filename")):
            for key in _normalize_path_key(fn, build_dir_resolved):
                by_file.setdefault(key, []).append(t)

    # Index intro-dependencies.json by name and normalized link args.
    deps_by_name: dict[str, list[dict[str, Any]]] = {}
    deps_by_link_arg: dict[str, list[dict[str, Any]]] = {}
    for dep in deps_data:
        dname = str(dep.get("name") or "")
        if dname:
            deps_by_name.setdefault(dname, []).append(dep)
        for arg in _extract_string_list(dep.get("link_args")):
            if arg.startswith("-l") or "/" in arg or arg.endswith((".a", ".so", ".dylib")):
                deps_by_link_arg.setdefault(arg, []).append(dep)

    # Select requested root targets (fail-closed if any requested name/prefix matches 0).
    root_targets: list[dict[str, Any]] = []
    seen_root_ids: set[str] = set()

    def _add_root(t: dict[str, Any]) -> None:
        tid = str(t.get("id") or t.get("name") or "")
        if tid not in seen_root_ids:
            seen_root_ids.add(tid)
            root_targets.append(t)

    for archive in archives or []:
        matches = [t for t in by_file.get(str(Path(archive).absolute()), [])
                   if t.get("type") == "static library"]
        if len(matches) != 1:
            findings.append(Finding("meson-graph", "missing-archive", archive,
                                    f"expected one static library target, found {len(matches)}"))
        else:
            _add_root(matches[0])

    for exact in target_names:
        matched = by_name.get(exact, [])
        if not matched:
            findings.append(
                Finding(
                    "meson-graph",
                    "missing-target",
                    str(targets_path),
                    f"requested Meson target '{exact}' not found in intro-targets.json",
                )
            )
        for t in matched:
            _add_root(t)

    for prefix in target_prefixes:
        matched = [
            t for t in targets_data
            if isinstance(t, dict) and str(t.get("name") or "").startswith(prefix)
        ]
        if not matched:
            findings.append(
                Finding(
                    "meson-graph",
                    "missing-target-prefix",
                    str(targets_path),
                    f"no Meson targets matched --target-prefix '{prefix}'",
                )
            )
        for t in matched:
            _add_root(t)

    if not root_targets:
        return PieceReport(
            "meson-graph",
            False,
            {"build_dir": loc, "root_targets": 0, "visited_targets": 0},
            findings,
        )

    # BFS across target + transitive dependency graph.
    queue: list[dict[str, Any]] = list(root_targets)
    visited_ids: set[str] = {str(t.get("id") or t.get("name") or "") for t in root_targets}
    visited_deps: set[int] = set()
    seen_hits: set[tuple[str, str, str]] = set()
    configured: dict[str, dict[str, Any]] | None = None
    static_links = 0

    def _check_value(target_label: str, field_name: str, value: str) -> None:
        for rule in _match_patterns(value, MESON_FORBIDDEN_PATTERNS):
            key = (target_label, rule, value)
            if key not in seen_hits:
                seen_hits.add(key)
                findings.append(
                    Finding(
                        "meson-graph",
                        f"forbidden-dep:{rule}",
                        f"{target_label}:{field_name}",
                        f"Meson target/dependency references forbidden token '{rule}': {value}",
                    )
                )

    def _enqueue_target_ref(ref: str) -> None:
        cand_targets: list[dict[str, Any]] = []
        if ref in by_id:
            cand_targets.append(by_id[ref])
        if ref in by_name:
            cand_targets.extend(by_name[ref])
        for key in _normalize_path_key(ref, build_dir_resolved):
            if key in by_file:
                cand_targets.extend(by_file[key])
        # Also handle -lfoo -> libfoo.{a,so,dylib} or target named foo
        if ref.startswith("-l") and len(ref) > 2:
            lib_base = ref[2:]
            if lib_base in by_name:
                cand_targets.extend(by_name[lib_base])
        for ct in cand_targets:
            ctid = str(ct.get("id") or ct.get("name") or "")
            if ctid and ctid not in visited_ids:
                visited_ids.add(ctid)
                queue.append(ct)

    def _enqueue_dependencies(ref: str) -> None:
        for dep in deps_by_name.get(ref, []) + deps_by_link_arg.get(ref, []):
            if id(dep) not in visited_deps:
                visited_deps.add(id(dep))
                queue.append(dep)

    while queue:
        t = queue.pop(0)
        tname = str(t.get("name") or t.get("id") or "<unnamed>")
        if id(t) in visited_deps:
            tname = f"dep:{tname}"
        _check_value(tname, "name", tname)

        if t.get("type") == "static library" and (configured is None or configured):
            data_path = build_dir / "meson-private/build.dat"
            try:
                if configured is None:
                    configured = _configured_targets(data_path)
                links, args = _static_link_inputs(t, configured[t["id"]])
                for ref in sorted(links):
                    if ref not in by_id:
                        raise ValueError(f"unresolved static link {ref}")
                    _enqueue_target_ref(ref)
                static_links += len(links)
                for arg in args:
                    _check_value(tname, "link_args", arg)
                    _enqueue_target_ref(arg)
                    _enqueue_dependencies(arg)
            except (OSError, ValueError, KeyError, IndexError, TypeError, AttributeError, OverflowError) as exc:
                findings.append(Finding("meson-graph", "invalid-build-data", str(data_path),
                                        f"cannot resolve static links for {tname}: {exc}"))
                if configured is None:
                    configured = {}

        for field in ("filename", "extra_files", "compile_args", "include_directories", "meson_variables"):
            for value in _extract_string_list(t.get(field)):
                _check_value(tname, field, value)

        for field in ("dependencies", "depends", "target_dependencies", "link_with",
                      "link_whole", "link_args", "sources"):
            for ref in _extract_string_list(t.get(field)):
                _check_value(tname, field, ref)
                _enqueue_target_ref(ref)
                _enqueue_dependencies(ref)

        # target_sources blocks (sources, generated_sources, parameters, linker)
        for blk in t.get("target_sources", []) or []:
            if not isinstance(blk, dict):
                continue
            for src in _extract_string_list(blk.get("sources")):
                _check_value(tname, "source", src)
                _enqueue_target_ref(src)
            for gsrc in _extract_string_list(blk.get("generated_sources")):
                _check_value(tname, "generated_source", gsrc)
                _enqueue_target_ref(gsrc)
            for param in _extract_string_list(blk.get("parameters")):
                _check_value(tname, "param", param)
                _enqueue_target_ref(param)
                _enqueue_dependencies(param)
            for lkr in _extract_string_list(blk.get("linker")):
                _check_value(tname, "linker", lkr)

    return PieceReport(
        "meson-graph",
        len(findings) == 0,
        {
            "build_dir": loc,
            "root_targets": sorted(str(t.get("name") or "") for t in root_targets),
            "visited_targets": len(visited_ids),
            "visited_dependencies": len(visited_deps),
            "static_links": static_links,
        },
        findings,
    )


# ---------------------------------------------------------------------------
# Built-in quick self-test (--self-test)
# ---------------------------------------------------------------------------


def _run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="garnet-zero-spv-selftest-") as td:
        root = Path(td)

        # 1. Clean + poisoned link maps
        clean_map = root / "clean.map"
        clean_map.write_text(
            "# Path: /tmp/GarnetMetal\n"
            "# Arch: x86_64\n"
            "# Object files:\n"
            "[  0] linker synthesized\n"
            "[  1] obj/gm_native_mem.o\n"
            "[  2] mesa/src/compiler/nir/libnir.a(nir.c.o)\n"
            "# Symbols:\n"
            "0x00001000 0x00000020 [  1] _gm_native_mem_init\n",
            encoding="utf-8",
        )
        assert audit_link_map(clean_map).ok, "self-test clean ld64 map failed"

        bad_map = root / "bad.map"
        bad_map.write_text(
            "# Object files:\n"
            "[  1] mesa/src/compiler/spirv/libvtn.a(spirv_to_nir.c.o)\n",
            encoding="utf-8",
        )
        assert not audit_link_map(bad_map).ok, "self-test poisoned ld64 map unexpectedly passed"

        # 2. Clean + poisoned bundle
        bundle = root / "Clean.bundle"
        (bundle / "Contents/Resources").mkdir(parents=True)
        (bundle / "Contents/Resources/meta.gmnirb1").write_bytes(b"GMNIRB1\x00clean-payload")
        assert audit_scan_target(bundle, is_bundle=True, use_external_tools=False).ok, (
            "self-test clean bundle failed"
        )

        poison_bundle = root / "Bad.bundle"
        (poison_bundle / "Contents/Resources").mkdir(parents=True)
        (poison_bundle / "Contents/Resources/blob.bin").write_bytes(b"hdr" + SPIRV_MAGIC_LE + b"tail")
        assert not audit_scan_target(
            poison_bundle, is_bundle=True, use_external_tools=False
        ).ok, "self-test SPIR-V magic bundle unexpectedly passed"

        # 3. Clean + poisoned Meson graph
        bdir = root / "meson-build"
        (bdir / "meson-info").mkdir(parents=True)
        (bdir / "meson-info/intro-targets.json").write_text(
            json.dumps(
                [
                    {
                        "id": "garnet-native-ok@exe",
                        "name": "garnet-native-ok",
                        "filename": [str(bdir / "garnet-native-ok")],
                        "target_sources": [
                            {
                                "sources": ["src/garnet-metal/native/gm_native_mem.cpp"],
                                "parameters": ["-O2"],
                            }
                        ],
                    }
                ]
            ),
            encoding="utf-8",
        )
        assert audit_meson_graph(bdir, ["garnet-native-"], []).ok, (
            "self-test clean Meson graph failed"
        )

        (bdir / "meson-info/intro-targets.json").write_text(
            json.dumps(
                [
                    {
                        "id": "garnet-native-bad@exe",
                        "name": "garnet-native-bad",
                        "filename": [str(bdir / "garnet-native-bad")],
                        "target_sources": [
                            {
                                "sources": ["src/garnet-metal/native/gm_native_mem.cpp"],
                                "parameters": ["src/compiler/spirv/libvtn.a"],
                            }
                        ],
                    }
                ]
            ),
            encoding="utf-8",
        )
        assert not audit_meson_graph(bdir, ["garnet-native-"], []).ok, (
            "self-test poisoned Meson graph unexpectedly passed"
        )

    print("verify-native-zero-spv.py: SELF-TEST PASS (3/3 pieces verified)")
    return 0


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Three-piece fail-closed Zero-SPIR-V / Zero-Vulkan / Zero-m2v CI gate."
    )
    parser.add_argument(
        "--link-map",
        action="append",
        type=Path,
        default=[],
        help="Piece 1: Darwin ld64 or GNU ld/lld link-map file to audit (repeatable)",
    )
    parser.add_argument(
        "--scan-bundle",
        action="append",
        type=Path,
        default=[],
        help="Piece 2: bundle directory to recursively byte+symbol scan (repeatable)",
    )
    parser.add_argument(
        "--allow-video-radv",
        action="store_true",
        help=(
            "Piece 2 (--scan-bundle only): allow the exact regular non-symlink file "
            "Contents/Resources/libvulkan_radeon.dylib for co-packaged video RADV; "
            "GarnetMetal and all other files remain strictly zero-SPIR-V/Vulkan/m2v"
        ),
    )
    parser.add_argument(
        "--scan-path",
        action="append",
        type=Path,
        default=[],
        help="Piece 2: file or directory to byte+symbol scan (repeatable)",
    )
    parser.add_argument(
        "--meson-build-dir",
        type=Path,
        default=None,
        help="Piece 3: Meson build directory containing meson-info/intro-targets.json",
    )
    parser.add_argument(
        "--target-prefix",
        action="append",
        default=[],
        help="Piece 3: Meson target name prefix to audit (repeatable)",
    )
    parser.add_argument(
        "--target",
        action="append",
        default=[],
        help="Piece 3: exact Meson target name to audit (repeatable)",
    )
    parser.add_argument(
        "--target-archive", action="append", default=[],
        help="Piece 3: linked static archive path to resolve in the Meson graph (repeatable)",
    )
    parser.add_argument(
        "--no-external-tools",
        action="store_true",
        help="Disable opportunistic host nm/otool cross-checks (stdlib parsers still run)",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON report to stdout",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run built-in self-test across all three gate pieces",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)

    if args.self_test:
        return _run_self_test()

    has_piece1 = bool(args.link_map)
    has_piece2 = bool(args.scan_bundle or args.scan_path)
    has_piece3 = args.meson_build_dir is not None

    if not (has_piece1 or has_piece2 or has_piece3):
        parser.error(
            "at least one audit piece is required (--link-map, --scan-bundle, "
            "--scan-path, --meson-build-dir, or --self-test)"
        )
    if has_piece3 and not (args.target_prefix or args.target or args.target_archive):
        parser.error("--meson-build-dir requires at least one --target-prefix, --target or --target-archive")
    if (args.target_prefix or args.target or args.target_archive) and not has_piece3:
        parser.error("--target-prefix / --target / --target-archive require --meson-build-dir")
    if args.allow_video_radv and not args.scan_bundle:
        parser.error("--allow-video-radv requires --scan-bundle")

    reports: list[PieceReport] = []
    use_ext = not args.no_external_tools

    for lm in args.link_map:
        reports.append(audit_link_map(lm))

    for bdir in args.scan_bundle:
        reports.append(
            audit_scan_target(
                bdir,
                is_bundle=True,
                use_external_tools=use_ext,
                allow_video_radv=args.allow_video_radv,
            )
        )

    for spath in args.scan_path:
        reports.append(audit_scan_target(spath, is_bundle=False, use_external_tools=use_ext))

    if args.meson_build_dir is not None:
        reports.append(
            audit_meson_graph(args.meson_build_dir, list(args.target_prefix), list(args.target), args.target_archive)
        )

    ok = all(r.ok for r in reports)
    total_findings = sum(len(r.findings) for r in reports)
    payload = {
        "ok": ok,
        "findings_count": total_findings,
        "pieces": [
            {
                "piece": r.piece,
                "ok": r.ok,
                "stats": r.stats,
                "findings": [asdict(f) for f in r.findings],
            }
            for r in reports
        ],
    }

    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        for r in reports:
            status = "PASS" if r.ok else "FAIL"
            print(f"[{status}] {r.piece}: {json.dumps(r.stats, sort_keys=True)}")
            for f in r.findings:
                print(
                    f"  FAIL ({f.rule}) {f.location}: {f.detail}",
                    file=sys.stderr,
                )
        if ok:
            print(f"verify-native-zero-spv.py: PASS ({len(reports)} audit piece(s), 0 violations)")
        else:
            print(
                f"verify-native-zero-spv.py: FAIL ({total_findings} violation(s))",
                file=sys.stderr,
            )

    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
