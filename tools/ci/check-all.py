#!/usr/bin/env python3
"""Unified offline CI verification entrypoint for Garnet.

Validates VERSION.json schema and ABI parity, public repository hygiene,
shared/ and 4-kext include boundaries, Objective-C objc_direct contracts,
optional external Mesa/metal2vulkan ABI parity, and GitHub YAML files.
Stdlib-only Python 3 (PyYAML is used opportunistically when installed).
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from typing import Any


REPO_ROOT = Path(__file__).resolve().parents[2]

SCHEMA_VERSION = "garnet-version-v1"
VALID_CHANNELS = ("stable", "rc", "beta", "cutting-edge")
PRERELEASE_RE = re.compile(r"^[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*$")
DARWIN_VER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")

# Hygiene patterns avoid embedding banned literal tokens in this file itself.
HOME_PATH_RE = re.compile(r"(?:/home|/Users)/([A-Za-z0-9._-]+)/")
ALLOWED_HOME_USERS = frozenset({"Shared", "runner"})
HOMEBREW_PREFIX_RE = re.compile(r"/[o]pt/homebrew")
RFC1918_RE = re.compile(
    r"(?<![0-9.])("
    r"10\.(?:\d{1,3}\.){2}\d{1,3}|"
    r"172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3}|"
    r"192\.168\.\d{1,3}\.\d{1,3}"
    r")(?![0-9.])"
)
UUID_RE = re.compile(
    r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b"
)
# Well-known Apple/UEFI/Garnet protocol GUIDs and documented Apple binary LC_UUIDs.
ALLOWED_PUBLIC_UUIDS = frozenset(
    {
        "00000000-0000-0000-0000-000000000000",  # Nil UUID
        "7C436110-AB2A-4BBB-A880-FE41995C9F82",  # Apple NVRAM Boot GUID
        "94B73556-2197-4702-82A8-3E1337DAFBFB",  # Apple SecureBootPolicy NVRAM GUID
        "8BE4DF61-93CA-11D2-AA0D-00E098032B8C",  # UEFI Global Variable GUID (Lilu SDK)
        "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14",  # Apple Vendor Variable GUID (Lilu SDK)
        "8D63D4FE-BD3C-4AAD-881D-86FD974BC1DF",  # Apple Wireless/Boot Variable GUID (Lilu SDK)
        "9EBA2D25-BBE3-4AC2-A2C6-C87F44A1278C",  # Apple FeatureFlags/Firmware Variable GUID (Lilu SDK)
        "4D1FDA02-38C7-4A6A-9CC6-4BCCA8B30102",  # OpenCore Vendor NVRAM GUID (Lilu SDK)
        "E09B9297-7928-4440-9AAB-D1F8536FBF0A",  # OpenCore Read-Only Variable GUID (Lilu SDK)
        "F0B9AF8F-2222-4840-8A37-ECF7CC8C12E1",  # Acidanthera/Lilu NVRAM GUID (Lilu SDK)
        "C12A7328-F81F-11D2-BA4B-00A0C93EC93B",  # UEFI GPT ESP type GUID
        "6E727447-6172-4E65-9452-65636F766572",  # Garnet Vendor NVRAM GUID
        "443ABAB8-E7B3-491A-B985-BEB9187030DB",  # CoreAudio AudioServerPlugIn type UUID
        "8C6F4D2A-3B7E-4A91-9D5E-1F8B7C4E6A21",  # GarnetDisplayAudio factory UUID
        "227771C6-ADC2-30C7-8408-263F723CF81C",  # Apple IOPCIFamily LC_UUID
        "516DA0CE-E122-3DB8-8A17-05AF12EB86EB",  # Apple QuartzCore LC_UUID
    }
)
LEGACY_ENV_RE = re.compile(r"\bC6[4]_[A-Za-z0-9_]+\b")
LOCAL_SPEC_REF_RE = re.compile(r"(?<![A-Za-z0-9_])open[s]pec/")
LOCAL_LOGS_REF_RE = re.compile(r"(?<![A-Za-z0-9_])logs/[A-Za-z0-9._-]+")

OPS_HEADER_PAIRS: tuple[tuple[str, str], ...] = (
    ("src/garnet/src/GarnetDisplayOps.h", "src/garnet-accel/src/GarnetDisplayOps.h"),
    ("src/garnet/src/GarnetMetalOps.h", "src/garnet-accel/src/GarnetMetalOps.h"),
    ("src/garnet/src/GarnetBootArgs.h", "src/garnet-accel/src/GarnetBootArgs.h"),
    ("src/garnet/src/GarnetPciIds.h", "src/garnet-accel/src/GarnetPciIds.h"),
    ("src/garnet/src/GarnetUserspaceABI.h", "src/garnet-accel/src/GarnetUserspaceABI.h"),
    ("src/garnet/src/GarnetKextLock.h", "src/garnet-accel/src/GarnetKextLock.h"),
)

BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.S)
LINE_COMMENT_RE = re.compile(r"//[^\n]*")
INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*(include|import)[ \t]*([<"])([^>"]+)[>"]')

CODE_EXTS = frozenset({".h", ".hpp", ".hh", ".c", ".cc", ".cpp", ".inc", ".m", ".mm"})
FORBIDDEN_SHARED_PREFIXES = frozenset(
    {
        "iokit",
        "metal",
        "vulkan",
        "foundation",
        "appkit",
        "cocoa",
        "corefoundation",
        "libkern",
        "mach",
        "pexpert",
    }
)
FOUR_KEXT_DIRS = ("kernel/core", "kernel/display", "kernel/accel", "kernel/pci-compat")
LEGACY_KEXT_DIRS = ("src/garnet/src", "src/garnet-accel/src", "src/garnet-pci-compat/src")


@dataclass
class CheckResult:
    name: str
    status: str  # "pass" | "fail" | "skip"
    detail: str


def _is_nonneg_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val >= 0


def _is_pos_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val >= 1


def _first_existing(repo_root: Path, candidates: tuple[str, ...]) -> Path | None:
    for rel in candidates:
        p = repo_root / rel
        if p.exists():
            return p
    return None


def _is_test_path(rel: str) -> bool:
    wrapped = f"/{rel}"
    return (
        "/tests/" in wrapped
        or "/Tests/" in wrapped
        or "/hosttest/" in wrapped
        or "/test-shims/" in wrapped
    )


def _strip_comments_preserve_lines(text: str) -> str:
    def _repl(m: re.Match[str]) -> str:
        return "\n" * m.group(0).count("\n")

    return LINE_COMMENT_RE.sub("", BLOCK_COMMENT_RE.sub(_repl, text))


def _valid_ipv4(ip: str) -> bool:
    parts = ip.split(".")
    return len(parts) == 4 and all(0 <= int(p) <= 255 for p in parts)


def _is_under(path: Path, ancestor: Path) -> bool:
    try:
        path.relative_to(ancestor)
        return True
    except ValueError:
        return False


def _run_cmd(
    name: str,
    label: str,
    cmd: list[str],
    cwd: Path,
    quiet: bool,
    env: dict[str, str] | None = None,
) -> CheckResult:
    if not quiet:
        print(f"\n==> {label}")
    try:
        proc = subprocess.run(
            cmd,
            cwd=str(cwd),
            env=env,
            capture_output=True,
            text=True,
            check=False,
        )
    except OSError as exc:
        msg = f"cannot execute {cmd[0]}: {exc}"
        if not quiet:
            print(msg, file=sys.stderr)
        return CheckResult(name=name, status="fail", detail=msg)

    if not quiet:
        if proc.stdout:
            sys.stdout.write(proc.stdout)
        if proc.stderr:
            sys.stderr.write(proc.stderr)

    combined = "\n".join(
        line.strip()
        for block in (proc.stdout, proc.stderr)
        for line in block.splitlines()
        if line.strip()
    )
    tail = combined.splitlines()[-1] if combined else f"exit {proc.returncode}"
    if proc.returncode != 0:
        return CheckResult(
            name=name,
            status="fail",
            detail=f"exit {proc.returncode}: {tail}",
        )
    return CheckResult(name=name, status="pass", detail=tail)


def iter_tracked_files(repo_root: Path) -> list[str]:
    """Return relative POSIX paths of tracked files (or all regular files if non-git)."""
    if (repo_root / ".git").exists():
        proc = subprocess.run(
            ["git", "-C", str(repo_root), "ls-files", "-z"],
            capture_output=True,
            check=False,
        )
        if proc.returncode == 0:
            files = [
                raw.decode("utf-8", errors="surrogateescape")
                for raw in proc.stdout.split(b"\0")
                if raw
            ]
            return sorted(rel for rel in files if (repo_root / rel).is_file())

    out: list[str] = []
    for p in repo_root.rglob("*"):
        if not p.is_file():
            continue
        rel = p.relative_to(repo_root).as_posix()
        parts = rel.split("/")
        if ".git" in parts or "__pycache__" in parts:
            continue
        out.append(rel)
    return sorted(out)


def _read_c_uint_macro(path: Path, macro: str) -> int | None:
    text = path.read_text(encoding="utf-8", errors="replace")
    m = re.search(rf"^[ \t]*#define[ \t]+{re.escape(macro)}[ \t]+(\d+)u?\b", text, re.M)
    return int(m.group(1)) if m else None


def validate_version_direct(repo_root: Path) -> CheckResult:
    """Fallback stdlib VERSION.json schema and ABI header validation."""
    ver_path = repo_root / "VERSION.json"
    if not ver_path.is_file():
        return CheckResult("version-ssot", "fail", "missing VERSION.json")

    try:
        data = json.loads(ver_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        return CheckResult("version-ssot", "fail", f"invalid VERSION.json: {exc}")

    errors: list[str] = []
    if not isinstance(data, dict):
        return CheckResult("version-ssot", "fail", "VERSION.json root must be an object")
    if data.get("schema") != SCHEMA_VERSION:
        errors.append(f"schema must be {SCHEMA_VERSION!r}, got {data.get('schema')!r}")

    semver = data.get("semver")
    if not isinstance(semver, dict) or not all(
        _is_nonneg_int(semver.get(k)) for k in ("major", "minor", "patch")
    ):
        errors.append("semver must contain non-negative integers major, minor, patch")

    channel = data.get("channel")
    prerelease = data.get("prerelease")
    if channel not in VALID_CHANNELS:
        errors.append(f"channel must be one of {VALID_CHANNELS}, got {channel!r}")
    elif not isinstance(prerelease, str):
        errors.append("prerelease must be a string")
    elif channel == "stable" and prerelease != "":
        errors.append(f"stable channel requires empty prerelease, got {prerelease!r}")
    elif channel != "stable" and (not prerelease or not PRERELEASE_RE.fullmatch(prerelease)):
        errors.append(f"{channel} channel requires valid prerelease, got {prerelease!r}")

    if not _is_pos_int(data.get("bundle_build")):
        errors.append("bundle_build must be a positive integer")

    abi = data.get("abi")
    if not isinstance(abi, dict):
        errors.append("abi must be an object")
    else:
        native_grnt = abi.get("native_grnt")
        if not isinstance(native_grnt, str) or not re.fullmatch(r"\d+\.\d+", native_grnt):
            errors.append(f"abi.native_grnt must match 'X.Y', got {native_grnt!r}")
        if "xlate_v4" in abi:
            errors.append("abi.xlate_v4 is retired; use abi.m2vrt_abi")
        for key in ("metal_ops", "display_ops", "m2vrt_abi", "fx_plugin"):
            if not _is_pos_int(abi.get(key)):
                errors.append(f"abi.{key} must be a positive integer")
        if "core_hw_ops" in abi and not _is_pos_int(abi["core_hw_ops"]):
            errors.append("abi.core_hw_ops must be a positive integer when present")

    min_m = DARWIN_VER_RE.fullmatch(str(data.get("min_darwin_kernel", "")))
    max_m = DARWIN_VER_RE.fullmatch(str(data.get("max_darwin_kernel", "")))
    if not min_m or not max_m:
        errors.append("min_darwin_kernel and max_darwin_kernel must match 'X.Y.Z'")
    else:
        min_t = tuple(int(g) for g in min_m.groups())
        max_t = tuple(int(g) for g in max_m.groups())
        if min_t > max_t:
            errors.append(
                f"min_darwin_kernel ({data['min_darwin_kernel']}) > max_darwin_kernel ({data['max_darwin_kernel']})"
            )

    if not errors and isinstance(abi, dict):
        native_hdr = _first_existing(
            repo_root,
            ("shared/abi/garnet_native_abi.h", "src/garnet/src/GarnetNativeABI.h"),
        )
        if native_hdr:
            maj = _read_c_uint_macro(native_hdr, "GARNET_NATIVE_ABI_VERSION")
            minor = _read_c_uint_macro(native_hdr, "GARNET_NATIVE_ABI_MINOR")
            if maj is None or minor is None:
                errors.append(f"{native_hdr.relative_to(repo_root)}: missing GARNET_NATIVE_ABI_* macros")
            elif f"{maj}.{minor}" != abi["native_grnt"]:
                errors.append(
                    f"abi.native_grnt mismatch: VERSION.json={abi['native_grnt']} vs {maj}.{minor}"
                )

        header_checks = (
            ("metal_ops", ("shared/abi/garnet_metal_ops.h", "src/garnet/src/GarnetMetalOps.h"), "GARNET_METAL_ABI"),
            ("display_ops", ("shared/abi/garnet_display_ops.h", "src/garnet/src/GarnetDisplayOps.h"), "GARNET_DISP_ABI"),
            ("m2vrt_abi", ("userspace/metal/garnet_m2vrt.h", "src/garnet-metal/garnet_m2vrt.h"), "GM2VRT_ABI_VERSION"),
            ("fx_plugin", ("sdk/include/garnet_plugin_v1.h",), "GARNET_PLUGIN_ABI_V1"),
        )
        for key, paths, macro in header_checks:
            hdr = _first_existing(repo_root, paths)
            if hdr:
                actual = _read_c_uint_macro(hdr, macro)
                if actual != abi[key]:
                    errors.append(
                        f"abi.{key} mismatch: VERSION.json={abi[key]} vs {hdr.relative_to(repo_root)} ({macro})={actual}"
                    )

    if errors:
        return CheckResult("version-ssot", "fail", "; ".join(errors))

    ver_str = f"{semver['major']}.{semver['minor']}.{semver['patch']}"
    disp = f"{ver_str}-{prerelease}" if prerelease else ver_str
    return CheckResult(
        "version-ssot",
        "pass",
        f"VERSION.json valid ({disp}, channel={channel}, build={data['bundle_build']})",
    )


def check_version_ssot(repo_root: Path, strict_bundles: bool, quiet: bool) -> list[CheckResult]:
    results: list[CheckResult] = []
    sync_script = _first_existing(
        repo_root,
        ("tools/ci/sync-version.py", "tools/build/sync-version.py"),
    )
    if sync_script is not None:
        cmd = [sys.executable, str(sync_script), "--repo-root", str(repo_root), "--check"]
        if strict_bundles:
            cmd.append("--strict-bundles")
        results.append(
            _run_cmd("version-ssot", "Version SSOT & ABI header check", cmd, repo_root, quiet)
        )
        test_script = _first_existing(
            repo_root,
            ("tools/ci/tests/test-sync-version.py", "tools/build/tests/test-sync-version.py"),
        )
        if test_script is not None:
            results.append(
                _run_cmd(
                    "version-ssot-tests",
                    "Version SSOT unit tests",
                    [sys.executable, str(test_script)],
                    repo_root,
                    quiet,
                )
            )
    else:
        res = validate_version_direct(repo_root)
        if not quiet:
            print("\n==> Version SSOT direct check (VERSION.json)")
            stream = sys.stdout if res.status == "pass" else sys.stderr
            print(f"version-ssot: {res.status.upper()}: {res.detail}", file=stream)
        results.append(res)
    return results


def check_public_hygiene_python(repo_root: Path) -> CheckResult:
    """Stdlib public repository hygiene and shared ops-header byte-parity scan."""
    violations: list[str] = []
    tracked = iter_tracked_files(repo_root)

    for rel in tracked:
        if rel.endswith(".patch"):
            continue
        path = repo_root / rel
        try:
            raw = path.read_bytes()
        except OSError as exc:
            violations.append(f"{rel}: cannot read ({exc})")
            continue
        if b"\x00" in raw[:8192]:
            continue
        text = raw.decode("utf-8", errors="replace")
        is_test = _is_test_path(rel)
        is_hygiene_sh = rel == "tools/ci/check-public-hygiene.sh"
        is_vendored_amd = (
            rel.startswith("src/garnet/src/dcn/dml21/")
            or rel.startswith("src/garnet/src/amd/include/")
            or rel.startswith("kernel/display/dml21/")
        )

        for lineno, line in enumerate(text.splitlines(), 1):
            if LEGACY_ENV_RE.search(line):
                violations.append(f"{rel}:{lineno}: legacy env var reference")
            if LOCAL_SPEC_REF_RE.search(line):
                violations.append(f"{rel}:{lineno}: dead local spec directory reference")
            if (
                rel != ".gitignore"
                and not is_test
                and LOCAL_LOGS_REF_RE.search(line)
                and "$REPO_ROOT/logs/" not in line
                and "${REPO_ROOT}/logs/" not in line
            ):
                violations.append(f"{rel}:{lineno}: dead local logs/ reference")

            if is_test or is_hygiene_sh:
                continue

            for m in HOME_PATH_RE.finditer(line):
                if m.group(1) not in ALLOWED_HOME_USERS:
                    violations.append(f"{rel}:{lineno}: private host path ({m.group(0)})")

            if (
                not rel.endswith(".md")
                and rel not in ("tools/rdna4/radv-app.sh", "tools/garnet/radv-app.sh")
                and HOMEBREW_PREFIX_RE.search(line)
            ):
                violations.append(f"{rel}:{lineno}: hardcoded Homebrew prefix")

            if not is_vendored_amd:
                for m in RFC1918_RE.finditer(line):
                    if _valid_ipv4(m.group(1)):
                        violations.append(f"{rel}:{lineno}: private LAN IP ({m.group(1)})")

            for m in UUID_RE.finditer(line):
                if m.group(0).upper() not in ALLOWED_PUBLIC_UUIDS:
                    violations.append(f"{rel}:{lineno}: private/unrecognized UUID ({m.group(0)})")

    ops_checked = 0
    for left_rel, right_rel in OPS_HEADER_PAIRS:
        left = repo_root / left_rel
        right = repo_root / right_rel
        if left.is_file() and right.is_file():
            ops_checked += 1
            if left.read_bytes() != right.read_bytes():
                violations.append(f"ops-header drift: {left_rel} != {right_rel}")
        elif left.is_file() and right.parent.is_dir():
            violations.append(f"missing twin ops header: {right_rel}")
        elif right.is_file() and left.parent.is_dir():
            violations.append(f"missing twin ops header: {left_rel}")

    if violations:
        preview = "; ".join(violations[:10])
        if len(violations) > 10:
            preview += f" (+{len(violations) - 10} more)"
        return CheckResult("public-hygiene", "fail", preview)

    return CheckResult(
        "public-hygiene",
        "pass",
        f"{len(tracked)} tracked files clean, {ops_checked} ops-header pair(s) byte-identical",
    )


def check_include_boundaries(repo_root: Path) -> CheckResult:
    """Enforce shared/, kernel pure-header, 4-kext, and userspace/ include boundaries."""
    violations: list[str] = []
    scanned = 0

    def _scan_files(base: Path, *, only_pure: bool = False) -> list[Path]:
        if not base.is_dir():
            return []
        files: list[Path] = []
        for p in sorted(base.rglob("*")):
            if not p.is_file() or p.suffix not in CODE_EXTS:
                continue
            rel = p.relative_to(repo_root).as_posix()
            if _is_test_path(rel):
                continue
            if only_pure and not (p.name.endswith("_pure.h") or rel.startswith("src/garnet/v030/")):
                continue
            files.append(p)
        return files

    def _iter_includes(path: Path) -> list[tuple[int, str, str, str]]:
        cleaned = _strip_comments_preserve_lines(path.read_text(encoding="utf-8", errors="replace"))
        out: list[tuple[int, str, str, str]] = []
        for lineno, line in enumerate(cleaned.splitlines(), 1):
            m = INCLUDE_RE.match(line)
            if m:
                out.append((lineno, m.group(1), m.group(2), m.group(3).strip()))
        return out

    def _is_forbidden_framework(target: str) -> bool:
        head = target.lstrip("/").split("/", 1)[0].lower()
        return head in FORBIDDEN_SHARED_PREFIXES

    # 1. shared/ purity: no IOKit/Metal/Vulkan/Foundation/kernel/userspace includes.
    shared_dir = repo_root / "shared"
    for path in _scan_files(shared_dir):
        scanned += 1
        rel = path.relative_to(repo_root).as_posix()
        for lineno, directive, delim, target in _iter_includes(path):
            if directive == "import":
                violations.append(f"{rel}:{lineno}: Objective-C #import forbidden in shared/")
                continue
            if _is_forbidden_framework(target):
                violations.append(f"{rel}:{lineno}: forbidden framework include '{target}' in shared/")
                continue
            norm = target.replace("\\", "/").lstrip("/")
            if norm.startswith(("kernel/", "userspace/", "src/", "apps/")):
                violations.append(
                    f"{rel}:{lineno}: shared/ header includes outside shared/: '{target}'"
                )
                continue
            if delim == '"':
                resolved = (path.parent / target).resolve()
                if not _is_under(resolved, shared_dir.resolve()) and _is_under(resolved, repo_root):
                    violations.append(
                        f"{rel}:{lineno}: shared/ header includes outside shared/: '{target}'"
                    )

    # 2. Kernel pure headers (*_pure.h and src/garnet/v030/*.h): zero framework/IOKit headers.
    pure_roots = (
        repo_root / "src/garnet",
        repo_root / "src/garnet-accel",
        repo_root / "src/garnet-hdau",
        repo_root / "src/garnet-smc",
        repo_root / "src/garnet-pci-compat",
        repo_root / "src/garnet-recover-efi",
        repo_root / "kernel",
    )
    for root in pure_roots:
        for path in _scan_files(root, only_pure=True):
            scanned += 1
            rel = path.relative_to(repo_root).as_posix()
            for lineno, directive, _, target in _iter_includes(path):
                if directive == "import" or _is_forbidden_framework(target):
                    violations.append(
                        f"{rel}:{lineno}: forbidden framework include '{target}' in pure header"
                    )

    # 3. 4-Kext zero cross-internal-header boundary (both kernel/* and pre-reorg src/* layouts).
    for group in (FOUR_KEXT_DIRS, LEGACY_KEXT_DIRS):
        present = {rel_dir: (repo_root / rel_dir).resolve() for rel_dir in group if (repo_root / rel_dir).is_dir()}
        if len(present) < 2:
            continue
        for own_rel, own_dir in present.items():
            siblings = {k: v for k, v in present.items() if k != own_rel}
            for path in _scan_files(own_dir):
                scanned += 1
                rel = path.relative_to(repo_root).as_posix()
                for lineno, _, delim, target in _iter_includes(path):
                    norm = target.replace("\\", "/")
                    for sib_rel, sib_dir in siblings.items():
                        sib_prefixes = [sib_rel.rstrip("/") + "/"]
                        if sib_rel.startswith("src/"):
                            sib_prefixes.append(sib_rel[4:].rstrip("/") + "/")
                        if any(norm.startswith(p) or f"/{p}" in norm for p in sib_prefixes):
                            violations.append(
                                f"{rel}:{lineno}: cross-kext include '{target}' into {sib_rel}/"
                            )
                            break
                        if delim == '"':
                            resolved = (path.parent / target).resolve()
                            if _is_under(resolved, sib_dir):
                                violations.append(
                                    f"{rel}:{lineno}: cross-kext include '{target}' resolves into {sib_rel}/"
                                )
                                break

    # 4. Reorganized userspace/ isolation from kernel/ internals and ObjC from metal/core.
    userspace_dir = repo_root / "userspace"
    kernel_dir = repo_root / "kernel"
    metal_core_dir = repo_root / "userspace/metal/core"
    metal_objc_dir = repo_root / "userspace/metal/objc"
    for path in _scan_files(userspace_dir):
        scanned += 1
        rel = path.relative_to(repo_root).as_posix()
        in_metal_core = metal_core_dir.is_dir() and _is_under(path.resolve(), metal_core_dir.resolve())
        for lineno, directive, delim, target in _iter_includes(path):
            norm = target.replace("\\", "/")
            if any(norm.startswith(f"{kd}/") or f"/{kd}/" in norm for kd in FOUR_KEXT_DIRS):
                violations.append(f"{rel}:{lineno}: userspace/ includes kernel header '{target}'")
            elif delim == '"' and kernel_dir.is_dir():
                if _is_under((path.parent / target).resolve(), kernel_dir.resolve()):
                    violations.append(f"{rel}:{lineno}: userspace/ resolves into kernel/: '{target}'")
            if in_metal_core:
                head = norm.lstrip("/").split("/", 1)[0].lower()
                if directive == "import" or head in ("metal", "foundation", "appkit", "cocoa"):
                    violations.append(
                        f"{rel}:{lineno}: ObjC/Apple framework '{target}' forbidden in userspace/metal/core/"
                    )
                elif delim == '"' and metal_objc_dir.is_dir():
                    if _is_under((path.parent / target).resolve(), metal_objc_dir.resolve()):
                        violations.append(
                            f"{rel}:{lineno}: userspace/metal/core/ includes userspace/metal/objc/: '{target}'"
                        )

    if violations:
        preview = "; ".join(violations[:10])
        if len(violations) > 10:
            preview += f" (+{len(violations) - 10} more)"
        return CheckResult("include-boundaries", "fail", preview)

    return CheckResult(
        "include-boundaries",
        "pass",
        f"{scanned} files verified across shared/pure/4-kext boundaries",
    )


def validate_yaml_files(repo_root: Path) -> CheckResult:
    github_dir = repo_root / ".github"
    if not github_dir.is_dir():
        return CheckResult("github-yaml", "skip", ".github directory not found")

    yaml_files = sorted(
        p for p in github_dir.rglob("*")
        if p.is_file() and p.suffix in {".yml", ".yaml"}
    )
    if not yaml_files:
        return CheckResult("github-yaml", "fail", "no .github/**/*.yml files found")

    try:
        import yaml  # type: ignore
    except ImportError:
        yaml = None

    errors: list[str] = []
    for path in yaml_files:
        rel = path.relative_to(repo_root).as_posix()
        text = path.read_text(encoding="utf-8")
        if not text.strip():
            errors.append(f"{rel}: empty YAML file")
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            if "\t" in line[: len(line) - len(line.lstrip(" \t"))]:
                errors.append(f"{rel}:{lineno}: tab character in YAML indentation")

        if yaml is not None:
            try:
                doc = yaml.safe_load(text)
            except Exception as exc:  # pragma: no cover - PyYAML optional
                errors.append(f"{rel}: YAML parse error: {exc}")
                continue
            if not isinstance(doc, dict):
                errors.append(f"{rel}: top-level YAML document must be a mapping")
            elif rel.startswith(".github/workflows/"):
                # PyYAML 1.1 parses unquoted `on:` as boolean True.
                has_on = ("on" in doc) or (True in doc)
                if not ("name" in doc and has_on and isinstance(doc.get("jobs"), dict) and doc["jobs"]):
                    errors.append(f"{rel}: workflow missing required name/on/jobs keys")
            elif rel.startswith(".github/ISSUE_TEMPLATE/") and path.name != "config.yml":
                if not all(k in doc for k in ("name", "description", "body")):
                    errors.append(f"{rel}: issue form missing required name/description/body keys")
        else:
            top_keys = {
                line.split(":", 1)[0].strip()
                for line in text.splitlines()
                if line and not line[0].isspace() and not line.lstrip().startswith("#") and ":" in line
            }
            if rel.startswith(".github/workflows/"):
                for req in ("name", "on", "jobs"):
                    if req not in top_keys:
                        errors.append(f"{rel}: workflow missing top-level key '{req}'")
            elif rel.startswith(".github/ISSUE_TEMPLATE/") and path.name != "config.yml":
                for req in ("name", "description", "body"):
                    if req not in top_keys:
                        errors.append(f"{rel}: issue form missing top-level key '{req}'")

    if errors:
        return CheckResult("github-yaml", "fail", "; ".join(errors))

    mode = "PyYAML" if yaml is not None else "stdlib structural"
    return CheckResult("github-yaml", "pass", f"{len(yaml_files)} files verified via {mode}")


def run_all_checks(args: argparse.Namespace) -> tuple[int, dict[str, Any]]:
    repo_root = args.repo.resolve()
    quiet = bool(args.json)
    results: list[CheckResult] = []

    if not repo_root.is_dir():
        err = f"repository path not found: {repo_root}"
        results.append(CheckResult("repo", "fail", err))
        return 1, {"ok": False, "repo": str(repo_root), "checks": [asdict(r) for r in results]}

    # 1. VERSION.json schema + ABI drift check (reuses sync-version.py if present).
    results.extend(check_version_ssot(repo_root, args.strict_bundles, quiet))

    # 2. Public repository hygiene & shared ops-header byte parity.
    if args.skip_hygiene:
        res = CheckResult("public-hygiene", "skip", "skipped via --skip-hygiene")
        if not quiet:
            print(f"\n==> Public repository hygiene scan\nSKIP: {res.detail}")
        results.append(res)
    else:
        py_hygiene = check_public_hygiene_python(repo_root)
        if not quiet:
            print("\n==> Public repository hygiene & ops-header parity scan")
            stream = sys.stdout if py_hygiene.status == "pass" else sys.stderr
            print(f"public-hygiene: {py_hygiene.status.upper()}: {py_hygiene.detail}", file=stream)
        results.append(py_hygiene)

        hygiene_sh = repo_root / "tools/ci/check-public-hygiene.sh"
        if hygiene_sh.is_file():
            results.append(
                _run_cmd(
                    "public-hygiene-script",
                    "Public hygiene shell gate (check-public-hygiene.sh)",
                    ["bash", str(hygiene_sh), str(repo_root)],
                    repo_root,
                    quiet,
                )
            )

    # 3. 4-Kext and shared/ include-boundary verification.
    boundary_res = check_include_boundaries(repo_root)
    if not quiet:
        print("\n==> 4-Kext & shared/ include-boundary check")
        stream = sys.stdout if boundary_res.status == "pass" else sys.stderr
        print(f"include-boundaries: {boundary_res.status.upper()}: {boundary_res.detail}", file=stream)
    results.append(boundary_res)

    # 4. Objective-C objc_direct audit (reuses existing script when present).
    objc_script = _first_existing(
        repo_root,
        ("tools/garnet/check-objc-direct.py", "tools/rdna4/check-objc-direct.py"),
    )
    metal_dir = _first_existing(repo_root, ("userspace/metal", "src/garnet-metal"))
    if objc_script is not None and metal_dir is not None and metal_dir.is_dir():
        results.append(
            _run_cmd(
                "objc-direct",
                f"Objective-C objc_direct audit ({metal_dir.relative_to(repo_root).as_posix()})",
                [sys.executable, str(objc_script), str(metal_dir)],
                repo_root,
                quiet,
            )
        )
        objc_test = _first_existing(
            repo_root,
            ("tools/garnet/tests/check-objc-direct-test.py", "tools/rdna4/tests/check-objc-direct-test.py"),
        )
        if objc_test is not None:
            results.append(
                _run_cmd(
                    "objc-direct-tests",
                    "Objective-C objc_direct unit tests",
                    [sys.executable, str(objc_test)],
                    repo_root,
                    quiet,
                )
            )
    else:
        res = CheckResult("objc-direct", "skip", "check-objc-direct.py or Metal source tree not present")
        if not quiet:
            print(f"\n==> Objective-C objc_direct audit\nSKIP: {res.detail}")
        results.append(res)

    # 5. External Mesa/metal2vulkan ABI parity check (reuses existing script when present + deps set).
    dep_script = _first_existing(
        repo_root,
        ("tools/garnet/check-dep-abi.py", "tools/rdna4/check-dep-abi.py"),
    )
    mesa_dir = args.mesa_dir or (Path(os.environ["GARNET_MESA_SRC"]) if os.getenv("GARNET_MESA_SRC") else None)
    m2v_dir = args.m2v_dir or (Path(os.environ["GARNET_M2V_SRC"]) if os.getenv("GARNET_M2V_SRC") else None)
    if dep_script is not None and mesa_dir and m2v_dir:
        results.append(
            _run_cmd(
                "dep-abi",
                "External Mesa/metal2vulkan ABI parity check",
                [
                    sys.executable,
                    str(dep_script),
                    "--mesa-dir",
                    str(mesa_dir),
                    "--m2v-dir",
                    str(m2v_dir),
                ],
                repo_root,
                quiet,
            )
        )
        dep_test = _first_existing(
            repo_root,
            ("tools/garnet/tests/check-dep-abi-test.py", "tools/rdna4/tests/check-dep-abi-test.py"),
        )
        if dep_test is not None:
            env = os.environ.copy()
            env["GARNET_MESA_SRC"] = str(mesa_dir)
            env["GARNET_M2V_SRC"] = str(m2v_dir)
            results.append(
                _run_cmd(
                    "dep-abi-tests",
                    "External ABI checker self-tests",
                    [sys.executable, str(dep_test)],
                    repo_root,
                    quiet,
                    env=env,
                )
            )
    else:
        reason = (
            "check-dep-abi.py not present"
            if dep_script is None
            else "GARNET_MESA_SRC / GARNET_M2V_SRC not set"
        )
        res = CheckResult("dep-abi", "skip", reason)
        if not quiet:
            print(f"\n==> External Mesa/metal2vulkan ABI parity check\nSKIP: {res.detail}")
        results.append(res)

    # 6. GitHub YAML validation.
    if args.skip_yaml:
        res = CheckResult("github-yaml", "skip", "skipped via --skip-yaml")
        if not quiet:
            print(f"\n==> GitHub YAML syntax check\nSKIP: {res.detail}")
        results.append(res)
    else:
        yaml_res = validate_yaml_files(repo_root)
        if not quiet:
            print("\n==> GitHub YAML syntax check (.github/**/*.yml)")
            stream = sys.stdout if yaml_res.status != "fail" else sys.stderr
            print(f"yaml-check: {yaml_res.status.upper()}: {yaml_res.detail}", file=stream)
        results.append(yaml_res)

    # 7. Mach-O kext KPI verifier unit tests.
    if (kpi_test := _first_existing(repo_root, ("tools/ci/test_verify_kext_kpi.py",))) is not None:
        results.append(
            _run_cmd(
                "kext-kpi-tests",
                "Mach-O kext KPI verifier unit tests",
                [sys.executable, str(kpi_test)],
                repo_root,
                quiet,
            )
        )

    # 8. Pure-native macOS static-link builder self-check.
    if (
        native_metal_builder := _first_existing(
            repo_root, ("tools/rdna4/build-native-metal.sh",)
        )
    ) is not None:
        results.append(
            _run_cmd(
                "native-metal-builder-self-check",
                "Pure-native GarnetMetal builder self-check",
                ["bash", str(native_metal_builder), "--self-check"],
                repo_root,
                quiet,
            )
        )

    failed = [r for r in results if r.status == "fail"]
    ok = len(failed) == 0
    report = {
        "ok": ok,
        "repo": str(repo_root),
        "checks": [asdict(r) for r in results],
    }
    return (0 if ok else 1), report


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--repo",
        type=Path,
        default=REPO_ROOT,
        help="Repository root to verify (default: current Garnet checkout)",
    )
    parser.add_argument(
        "--ci-fast",
        action="store_true",
        help="Run fast offline static, hygiene, boundary, version SSOT, and self-test checks (default)",
    )
    parser.add_argument(
        "--strict-bundles",
        action="store_true",
        help="Require all tracked bundle Info.plists to match VERSION.json exactly",
    )
    parser.add_argument("--mesa-dir", type=Path, default=None)
    parser.add_argument("--m2v-dir", type=Path, default=None)
    parser.add_argument("--skip-hygiene", action="store_true", help="Skip public repository hygiene checks")
    parser.add_argument("--skip-yaml", action="store_true", help="Skip .github YAML checks")
    parser.add_argument("--json", action="store_true", help="Emit machine-readable JSON report to stdout")
    args = parser.parse_args(argv)

    rc, report = run_all_checks(args)
    if args.json:
        print(json.dumps(report, indent=2))
    elif rc != 0:
        failed_names = ", ".join(c["name"] for c in report["checks"] if c["status"] == "fail")
        print(f"\ncheck-all.py: FAIL ({failed_names})", file=sys.stderr)
    else:
        print("\ncheck-all.py: ALL CHECKS PASSED")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
