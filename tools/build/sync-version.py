#!/usr/bin/env python3
"""Unified version SSOT validator and generator for Garnet (garnet-version-v1).

Reads VERSION.json at the repository root, validates schema invariants,
Apple CFBundleVersion compliance, deps/deps.lock pin integrity, and live C ABI
header macros, derives a deterministic 128-bit GARNET_BUILD_UUID, and optionally
generates C/Swift version artifacts and updates bundle Info.plist files.
"""

from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import subprocess
import sys
from typing import Any


SCHEMA_VERSION = "garnet-version-v1"
VALID_CHANNELS = ("stable", "rc", "beta", "cutting-edge")
SEMVER_RE = re.compile(r"^\d+\.\d+\.\d+$")
PRERELEASE_RE = re.compile(r"^[0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*$")
APPLE_KEXT_VERS_RE = re.compile(
    r"^\d+\.\d+\.\d+(?:[dab](?:[1-9]\d?|1\d\d|2[0-4]\d|25[0-5]))?$"
)
APPLE_BUNDLE_VERS_RE = re.compile(
    r"^(?:\d+|\d+\.\d+\.\d+(?:[dab](?:[1-9]\d?|1\d\d|2[0-4]\d|25[0-5]))?)$"
)
SHA40_RE = re.compile(r"^[0-9a-f]{40}$")
DATE8_RE = re.compile(r"^\d{8}$")
DARWIN_VER_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")

BUNDLE_PLISTS: tuple[tuple[str, str], ...] = (
    ("src/garnet/Info.plist", "kext"),
    ("src/garnet-accel/Info.plist", "kext"),
    ("src/garnet-hdau/Info.plist", "kext"),
    ("src/garnet-smc/Info.plist", "kext"),
    ("src/garnet-pci-compat/Info.plist", "kext"),
    ("src/garnet-metal/Info.plist", "bundle"),
    ("src/garnet-display-audio/Info.plist", "bundle"),
    ("src/garnet-va-gva/Info.plist", "bundle"),
    ("src/garnet-media-ext/Info.plist", "appex"),
    ("src/garnet-app/Resources/Info.plist", "app"),
)

REQUIRED_DEPS_SHAS = (
    "MESA_COMMIT",
    "M2V_COMMIT",
    "VULKAN_LOADER_COMMIT",
    "GLFW_COMMIT",
)


class VersionError(Exception):
    """Raised when VERSION.json or repository version state is invalid."""


def _is_nonneg_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val >= 0


def _is_pos_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool) and val >= 1


def _parse_darwin_tuple(value: Any, field: str) -> tuple[int, int, int]:
    if not isinstance(value, str):
        raise VersionError(f"{field} must be a string 'X.Y.Z'")
    m = DARWIN_VER_RE.fullmatch(value)
    if not m:
        raise VersionError(f"{field} must match 'X.Y.Z', got {value!r}")
    return int(m.group(1)), int(m.group(2)), int(m.group(3))


def validate_version_data(data: Any) -> dict[str, Any]:
    if not isinstance(data, dict):
        raise VersionError("VERSION.json root must be a JSON object")
    if data.get("schema") != SCHEMA_VERSION:
        raise VersionError(
            f"schema must be {SCHEMA_VERSION!r}, got {data.get('schema')!r}"
        )

    semver = data.get("semver")
    if not isinstance(semver, dict):
        raise VersionError("semver must be an object with major, minor, patch")
    for part in ("major", "minor", "patch"):
        if not _is_nonneg_int(semver.get(part)):
            raise VersionError(f"semver.{part} must be a non-negative integer")

    channel = data.get("channel")
    if channel not in VALID_CHANNELS:
        raise VersionError(
            f"channel must be one of {VALID_CHANNELS}, got {channel!r}"
        )

    prerelease = data.get("prerelease")
    if not isinstance(prerelease, str):
        raise VersionError("prerelease must be a string")
    if channel == "stable":
        if prerelease != "":
            raise VersionError(
                f"stable channel requires empty prerelease, got {prerelease!r}"
            )
    else:
        if not prerelease or not PRERELEASE_RE.fullmatch(prerelease):
            raise VersionError(
                f"{channel} channel requires valid SemVer prerelease, got {prerelease!r}"
            )

    bundle_build = data.get("bundle_build")
    if not _is_pos_int(bundle_build):
        raise VersionError("bundle_build must be a positive integer")

    abi = data.get("abi")
    if not isinstance(abi, dict):
        raise VersionError("abi must be an object")
    native_grnt = abi.get("native_grnt")
    if not isinstance(native_grnt, str) or not re.fullmatch(r"\d+\.\d+", native_grnt):
        raise VersionError(f"abi.native_grnt must match 'X.Y', got {native_grnt!r}")
    if "xlate_v4" in abi:
        raise VersionError("abi.xlate_v4 is retired; use abi.m2vrt_abi")
    for key in ("metal_ops", "display_ops", "m2vrt_abi", "fx_plugin"):
        if not _is_pos_int(abi.get(key)):
            raise VersionError(f"abi.{key} must be a positive integer")
    if "core_hw_ops" in abi and not _is_pos_int(abi["core_hw_ops"]):
        raise VersionError("abi.core_hw_ops must be a positive integer when present")

    min_k = _parse_darwin_tuple(data.get("min_darwin_kernel"), "min_darwin_kernel")
    max_k = _parse_darwin_tuple(data.get("max_darwin_kernel"), "max_darwin_kernel")
    if min_k > max_k:
        raise VersionError(
            f"min_darwin_kernel ({data['min_darwin_kernel']}) > max_darwin_kernel ({data['max_darwin_kernel']})"
        )

    return data


def load_version_file(path: Path) -> dict[str, Any]:
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise VersionError(f"cannot load {path}: {exc}") from exc
    return validate_version_data(raw)


def format_short_version(ver: dict[str, Any]) -> str:
    sv = ver["semver"]
    return f"{sv['major']}.{sv['minor']}.{sv['patch']}"


def format_apple_kext_version(ver: dict[str, Any]) -> str:
    """Return an Apple OSKext VERS_parse_string-compliant version string."""
    short = format_short_version(ver)
    channel = ver["channel"]
    pre = ver["prerelease"]
    build_num = ver["bundle_build"]

    if channel == "stable":
        out = short
    elif channel == "rc":
        m = re.fullmatch(r"rc\.(\d+)", pre)
        if not m:
            raise VersionError(f"rc channel prerelease must match 'rc.N', got {pre!r}")
        stage = int(m.group(1))
        if not (1 <= stage <= 255):
            raise VersionError(f"rc stage number must be 1..255, got {stage}")
        out = f"{short}b{stage}"
    elif channel == "beta":
        m = re.fullmatch(r"(?:beta\.|b)(\d+)", pre)
        if not m:
            raise VersionError(f"beta channel prerelease must match 'bN' or 'beta.N', got {pre!r}")
        stage = int(m.group(1))
        if not (1 <= stage <= 255):
            raise VersionError(f"beta stage number must be 1..255, got {stage}")
        out = f"{short}b{stage}"
    else:
        m_alpha = re.fullmatch(r"alpha\.(\d+)", pre)
        m_beta = re.fullmatch(r"beta\.(\d+)", pre)
        if m_alpha and 1 <= int(m_alpha.group(1)) <= 255:
            out = f"{short}a{int(m_alpha.group(1))}"
        elif m_beta and 1 <= int(m_beta.group(1)) <= 255:
            out = f"{short}b{int(m_beta.group(1))}"
        else:
            stage = ((build_num - 1) % 255) + 1
            out = f"{short}d{stage}"

    if not APPLE_KEXT_VERS_RE.fullmatch(out):
        raise VersionError(f"computed non-Apple kext version: {out!r}")
    return out


def format_display_version(
    ver: dict[str, Any], ce_stamp: str | None = None, git_sha_short: str | None = None
) -> str:
    short = format_short_version(ver)
    if ce_stamp is not None:
        if ver["channel"] != "cutting-edge":
            raise VersionError("--ce-stamp is only valid on channel='cutting-edge'")
        if not DATE8_RE.fullmatch(ce_stamp):
            raise VersionError(f"--ce-stamp must be YYYYMMDD, got {ce_stamp!r}")
        if not git_sha_short or not re.fullmatch(r"[0-9a-f]{7,40}", git_sha_short):
            raise VersionError(f"invalid git short sha for CE stamp: {git_sha_short!r}")
        return f"{short}-ce.{ce_stamp}.{git_sha_short[:7]}"
    if ver["channel"] == "beta" and re.fullmatch(r"b\d+", ver["prerelease"]):
        return f"{short}{ver['prerelease']}"
    if ver["prerelease"]:
        return f"{short}-{ver['prerelease']}"
    return short


def resolve_git_sha(repo_root: Path, explicit_sha: str | None) -> str:
    if explicit_sha is not None:
        sha = explicit_sha.strip().lower()
        if not SHA40_RE.fullmatch(sha):
            raise VersionError(f"--git-sha must be a 40-char lowercase hex SHA, got {explicit_sha!r}")
        return sha
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=True,
        )
    except (OSError, subprocess.CalledProcessError) as exc:
        raise VersionError(f"cannot determine git HEAD in {repo_root}: {exc}") from exc
    sha = proc.stdout.strip().lower()
    if not SHA40_RE.fullmatch(sha):
        raise VersionError(f"unexpected git rev-parse HEAD output: {sha!r}")
    return sha


def derive_build_uuid(ver: dict[str, Any], deps_lock_bytes: bytes, git_sha: str) -> tuple[str, bytes]:
    """Deterministically derive a 128-bit RFC 4122 UUID from VERSION.json + deps.lock + git SHA."""
    canonical_ver = json.dumps(ver, sort_keys=True, separators=(",", ":")).encode("utf-8")
    digest = hashlib.sha256(
        b"garnet-build-uuid-v1\n"
        + canonical_ver
        + b"\n"
        + deps_lock_bytes
        + b"\n"
        + git_sha.encode("ascii")
    ).digest()
    raw = bytearray(digest[:16])
    raw[6] = (raw[6] & 0x0F) | 0x50  # Version 5 (hash-derived)
    raw[8] = (raw[8] & 0x3F) | 0x80  # RFC 4122 variant
    b = bytes(raw)
    hex_str = b.hex()
    uuid_str = f"{hex_str[0:8]}-{hex_str[8:12]}-{hex_str[12:16]}-{hex_str[16:20]}-{hex_str[20:32]}"
    return uuid_str, b


def check_deps_lock(deps_lock_path: Path) -> bytes:
    if not deps_lock_path.is_file():
        raise VersionError(f"missing deps lockfile: {deps_lock_path}")
    raw_bytes = deps_lock_path.read_bytes()
    kv: dict[str, str] = {}
    for lineno, line in enumerate(raw_bytes.decode("utf-8").splitlines(), 1):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if "=" not in stripped:
            raise VersionError(f"{deps_lock_path}:{lineno}: expected KEY=VALUE")
        key, value = stripped.split("=", 1)
        kv[key.strip()] = value.strip()
    if kv.get("SCHEMA") != "garnet-deps-lock-v1":
        raise VersionError(
            f"{deps_lock_path}: SCHEMA must be 'garnet-deps-lock-v1', got {kv.get('SCHEMA')!r}"
        )
    for key in REQUIRED_DEPS_SHAS:
        val = kv.get(key, "")
        if not SHA40_RE.fullmatch(val):
            raise VersionError(
                f"{deps_lock_path}: {key} must be a 40-char lowercase hex commit SHA, got {val!r}"
            )
    return raw_bytes


def _read_c_uint_macro(path: Path, macro: str) -> int:
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^[ \t]*#define[ \t]+{re.escape(macro)}[ \t]+(\d+)u?\b", text, re.M)
    if not m:
        raise VersionError(f"{path}: missing integer macro {macro}")
    return int(m.group(1))


def check_abi_headers(repo_root: Path, abi: dict[str, Any]) -> list[str]:
    errors: list[str] = []

    native_hdr = repo_root / "src/garnet/src/GarnetNativeABI.h"
    if native_hdr.is_file():
        maj = _read_c_uint_macro(native_hdr, "GARNET_NATIVE_ABI_VERSION")
        minor = _read_c_uint_macro(native_hdr, "GARNET_NATIVE_ABI_MINOR")
        actual = f"{maj}.{minor}"
        if actual != abi["native_grnt"]:
            errors.append(
                f"abi.native_grnt mismatch: VERSION.json={abi['native_grnt']} vs {native_hdr.relative_to(repo_root)}={actual}"
            )

    checks = (
        ("metal_ops", repo_root / "src/garnet/src/GarnetMetalOps.h", "GARNET_METAL_ABI"),
        ("display_ops", repo_root / "src/garnet/src/GarnetDisplayOps.h", "GARNET_DISP_ABI"),
        ("m2vrt_abi", repo_root / "src/garnet-metal/garnet_m2vrt.h", "GM2VRT_ABI_VERSION"),
        ("fx_plugin", repo_root / "sdk/include/garnet_plugin_v1.h", "GARNET_PLUGIN_ABI_V1"),
    )
    for key, hdr, macro in checks:
        if hdr.is_file():
            actual = _read_c_uint_macro(hdr, macro)
            if actual != abi[key]:
                errors.append(
                    f"abi.{key} mismatch: VERSION.json={abi[key]} vs {hdr.relative_to(repo_root)} ({macro})={actual}"
                )
    return errors


def check_garnet_kext_internal_parity(repo_root: Path) -> list[str]:
    errors: list[str] = []
    ver_file = repo_root / "src/garnet/VERSION"
    hdr_file = repo_root / "src/garnet/src/garnet_version.h"
    plist_file = repo_root / "src/garnet/Info.plist"
    if not (ver_file.is_file() and hdr_file.is_file() and plist_file.is_file()):
        return errors

    ver_str = ver_file.read_text(encoding="utf-8").strip()
    if not APPLE_KEXT_VERS_RE.fullmatch(ver_str):
        errors.append(f"src/garnet/VERSION violates Apple kext version format: {ver_str!r}")
        return errors
    short_m = re.match(r"^(\d+\.\d+\.\d+)", ver_str)
    assert short_m is not None
    short_str = short_m.group(1)

    hdr_text = hdr_file.read_text(encoding="utf-8")
    m = re.search(r'GARNET_KEXT_VERSION_STR\s+"([^"]+)"', hdr_text)
    if not m or m.group(1) != ver_str:
        errors.append(
            f"src/garnet/src/garnet_version.h ({m.group(1) if m else None}) != src/garnet/VERSION ({ver_str})"
        )
    plist = plistlib.loads(plist_file.read_bytes())
    if plist.get("CFBundleShortVersionString") != short_str or plist.get("CFBundleVersion") != ver_str:
        errors.append(
            f"src/garnet/Info.plist ({plist.get('CFBundleShortVersionString')}/{plist.get('CFBundleVersion')}) "
            f"!= src/garnet/VERSION ({short_str}/{ver_str})"
        )
    return errors


def check_bundles(
    repo_root: Path, meta: dict[str, Any], strict: bool
) -> tuple[list[str], list[str]]:
    errors: list[str] = []
    notes: list[str] = []
    short = meta["semver_str"]
    kext_ver = meta["apple_kext_version"]
    build_str = str(meta["bundle_build"])
    disp = meta["display_version"]
    chan = meta["channel"]

    for rel, kind in BUNDLE_PLISTS:
        path = repo_root / rel
        if not path.is_file():
            if strict:
                errors.append(f"missing bundle Info.plist: {rel}")
            continue
        try:
            plist = plistlib.loads(path.read_bytes())
        except (OSError, plistlib.InvalidFileException) as exc:
            errors.append(f"{rel}: invalid plist: {exc}")
            continue

        cur_short = plist.get("CFBundleShortVersionString")
        cur_ver = plist.get("CFBundleVersion")
        if not isinstance(cur_short, str) or not SEMVER_RE.fullmatch(cur_short):
            errors.append(
                f"{rel}: CFBundleShortVersionString must be 'X.Y.Z', got {cur_short!r}"
            )
        ver_re = APPLE_KEXT_VERS_RE if kind == "kext" else APPLE_BUNDLE_VERS_RE
        if not isinstance(cur_ver, str) or not ver_re.fullmatch(cur_ver):
            errors.append(
                f"{rel}: CFBundleVersion violates Apple numeric format, got {cur_ver!r}"
            )

        want_ver = kext_ver if kind == "kext" else build_str
        mismatches = []
        if cur_short != short:
            mismatches.append(f"CFBundleShortVersionString={cur_short!r} (want {short!r})")
        if cur_ver != want_ver:
            mismatches.append(f"CFBundleVersion={cur_ver!r} (want {want_ver!r})")
        if plist.get("GarnetDisplayVersion") != disp:
            mismatches.append(
                f"GarnetDisplayVersion={plist.get('GarnetDisplayVersion')!r} (want {disp!r})"
            )
        if plist.get("GarnetChannel") != chan:
            mismatches.append(
                f"GarnetChannel={plist.get('GarnetChannel')!r} (want {chan!r})"
            )

        if mismatches:
            msg = f"{rel}: " + ", ".join(mismatches)
            if strict:
                errors.append(msg)
            else:
                notes.append(msg)

    hdr_file = repo_root / "src/garnet/src/garnet_version.h"
    if hdr_file.is_file():
        try:
            hdr_build = _read_c_uint_macro(hdr_file, "GARNET_KEXT_BUILD")
        except VersionError as exc:
            errors.append(str(exc))
        else:
            if hdr_build != meta["bundle_build"]:
                msg = (
                    f"src/garnet/src/garnet_version.h: GARNET_KEXT_BUILD={hdr_build}u "
                    f"!= VERSION.json bundle_build ({meta['bundle_build']}u)"
                )
                if strict:
                    errors.append(msg)
                else:
                    notes.append(msg)

    return errors, notes


def render_c_header(meta: dict[str, Any]) -> str:
    uuid_bytes_c = ", ".join(f"0x{b:02x}u" for b in meta["build_uuid_bytes"])
    return (
        "/* Generated by tools/build/sync-version.py from VERSION.json. Do not edit by hand. */\n"
        "#ifndef GARNET_VERSION_GENERATED_H\n"
        "#define GARNET_VERSION_GENERATED_H\n\n"
        f"#define GARNET_VERSION_MAJOR       {meta['semver']['major']}u\n"
        f"#define GARNET_VERSION_MINOR       {meta['semver']['minor']}u\n"
        f"#define GARNET_VERSION_PATCH       {meta['semver']['patch']}u\n"
        f"#define GARNET_VERSION_STR         \"{meta['semver_str']}\"\n"
        f"#define GARNET_KEXT_VERSION_STR    \"{meta['apple_kext_version']}\"\n"
        f"#define GARNET_DISPLAY_VERSION_STR \"{meta['display_version']}\"\n"
        f"#define GARNET_CHANNEL_STR         \"{meta['channel']}\"\n"
        f"#define GARNET_KEXT_BUILD          {meta['bundle_build']}u\n"
        f"#define GARNET_GIT_SHA_SHORT       \"{meta['git_sha_short']}\"\n"
        f"#define GARNET_BUILD_UUID_STR      \"{meta['build_uuid']}\"\n"
        f"#define GARNET_BUILD_UUID_BYTES    {{ {uuid_bytes_c} }}\n\n"
        "#endif /* GARNET_VERSION_GENERATED_H */\n"
    )


def render_swift_file(meta: dict[str, Any]) -> str:
    return (
        "// Generated by tools/build/sync-version.py from VERSION.json. Do not edit by hand.\n"
        "public enum GarnetBuildVersion {\n"
        f"    public static let major: Int = {meta['semver']['major']}\n"
        f"    public static let minor: Int = {meta['semver']['minor']}\n"
        f"    public static let patch: Int = {meta['semver']['patch']}\n"
        f"    public static let semver: String = \"{meta['semver_str']}\"\n"
        f"    public static let appleKextVersion: String = \"{meta['apple_kext_version']}\"\n"
        f"    public static let displayVersion: String = \"{meta['display_version']}\"\n"
        f"    public static let channel: String = \"{meta['channel']}\"\n"
        f"    public static let bundleBuild: Int = {meta['bundle_build']}\n"
        f"    public static let gitShaShort: String = \"{meta['git_sha_short']}\"\n"
        f"    public static let buildUUID: String = \"{meta['build_uuid']}\"\n"
        "}\n"
    )


def sync_plists(repo_root: Path, meta: dict[str, Any]) -> list[str]:
    updated: list[str] = []
    short = meta["semver_str"]
    kext_ver = meta["apple_kext_version"]
    build_str = str(meta["bundle_build"])
    disp = meta["display_version"]
    chan = meta["channel"]

    for rel, kind in BUNDLE_PLISTS:
        path = repo_root / rel
        if not path.is_file():
            continue
        plist = plistlib.loads(path.read_bytes())
        plist["CFBundleShortVersionString"] = short
        plist["CFBundleVersion"] = kext_ver if kind == "kext" else build_str
        plist["GarnetDisplayVersion"] = disp
        plist["GarnetChannel"] = chan
        path.write_bytes(plistlib.dumps(plist, fmt=plistlib.FMT_XML, sort_keys=False))
        updated.append(rel)

    ver_file = repo_root / "src/garnet/VERSION"
    if ver_file.is_file():
        ver_file.write_text(kext_ver + "\n", encoding="utf-8")
        updated.append("src/garnet/VERSION")

    hdr_file = repo_root / "src/garnet/src/garnet_version.h"
    if hdr_file.is_file():
        hdr_text = hdr_file.read_text(encoding="utf-8")
        new_text, n_ver = re.subn(
            r'(#define[ \t]+GARNET_KEXT_VERSION_STR[ \t]+)"[^"]*"',
            rf'\1"{kext_ver}"',
            hdr_text,
            count=1,
        )
        new_text, n_build = re.subn(
            r'(#define[ \t]+GARNET_KEXT_BUILD[ \t]+)\d+u\b',
            rf'\g<1>{meta["bundle_build"]}u',
            new_text,
            count=1,
        )
        if n_ver != 1:
            raise VersionError(f"{hdr_file}: missing GARNET_KEXT_VERSION_STR macro")
        if n_build != 1:
            raise VersionError(f"{hdr_file}: missing GARNET_KEXT_BUILD macro")
        if new_text != hdr_text:
            hdr_file.write_text(new_text, encoding="utf-8")
            updated.append("src/garnet/src/garnet_version.h")
    return updated


def compute_metadata(
    repo_root: Path,
    version_path: Path,
    explicit_sha: str | None = None,
    ce_stamp: str | None = None,
) -> dict[str, Any]:
    ver = load_version_file(version_path)
    deps_bytes = check_deps_lock(repo_root / "deps/deps.lock")
    git_sha = resolve_git_sha(repo_root, explicit_sha)
    git_sha_short = git_sha[:7]
    semver_str = format_short_version(ver)
    kext_ver = format_apple_kext_version(ver)
    disp_ver = format_display_version(ver, ce_stamp=ce_stamp, git_sha_short=git_sha_short)
    uuid_str, uuid_bytes = derive_build_uuid(ver, deps_bytes, git_sha)

    return {
        "schema": ver["schema"],
        "semver": ver["semver"],
        "semver_str": semver_str,
        "channel": ver["channel"],
        "prerelease": ver["prerelease"],
        "apple_kext_version": kext_ver,
        "display_version": disp_ver,
        "bundle_build": ver["bundle_build"],
        "abi": ver["abi"],
        "min_darwin_kernel": ver["min_darwin_kernel"],
        "max_darwin_kernel": ver["max_darwin_kernel"],
        "git_sha": git_sha,
        "git_sha_short": git_sha_short,
        "build_uuid": uuid_str,
        "build_uuid_bytes": uuid_bytes,
    }


def main(argv: list[str] | None = None) -> int:
    default_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo-root", type=Path, default=default_root)
    parser.add_argument("--version-file", type=Path, default=None)
    parser.add_argument("--git-sha", default=None)
    parser.add_argument("--ce-stamp", default=None, help="YYYYMMDD stamp for cutting-edge builds")
    parser.add_argument("--check", action="store_true", help="Validate VERSION.json, ABI headers, and plists")
    parser.add_argument("--strict-bundles", action="store_true", help="Fail if bundle Info.plists differ from VERSION.json")
    parser.add_argument("--expect-tag", default=None, help="Verify SemVer tag vX.Y.Z matches stable VERSION.json")
    parser.add_argument("--expect-channel", choices=VALID_CHANNELS, default=None)
    parser.add_argument("--print-json", action="store_true", help="Print resolved metadata as JSON")
    parser.add_argument("--generate", action="store_true", help="Generate version artifacts")
    parser.add_argument("--out-header", type=Path, default=None)
    parser.add_argument("--out-swift", type=Path, default=None)
    parser.add_argument("--sync-plists", action="store_true", help="With --generate, update tracked bundle Info.plist files")
    args = parser.parse_args(argv)

    if not (args.check or args.print_json or args.generate):
        parser.error("specify at least one of --check, --print-json, or --generate")

    repo_root = args.repo_root.resolve()
    version_path = (args.version_file or (repo_root / "VERSION.json")).resolve()

    try:
        meta = compute_metadata(
            repo_root,
            version_path,
            explicit_sha=args.git_sha,
            ce_stamp=args.ce_stamp,
        )
    except VersionError as exc:
        print(f"sync-version.py: FAIL: {exc}", file=sys.stderr)
        return 1

    if args.expect_channel and meta["channel"] != args.expect_channel:
        print(
            f"sync-version.py: FAIL: expected channel {args.expect_channel!r}, got {meta['channel']!r}",
            file=sys.stderr,
        )
        return 1

    if args.expect_tag is not None:
        tag = args.expect_tag.strip()
        if not re.fullmatch(r"v\d+\.\d+\.\d+", tag):
            print(
                f"sync-version.py: FAIL: --expect-tag must be stable SemVer 'vX.Y.Z', got {tag!r}",
                file=sys.stderr,
            )
            return 1
        want_tag = f"v{meta['semver_str']}"
        if meta["channel"] != "stable" or meta["prerelease"] != "":
            print(
                f"sync-version.py: FAIL: stable tag {tag} requires channel='stable' and empty prerelease "
                f"(got channel={meta['channel']!r}, prerelease={meta['prerelease']!r})",
                file=sys.stderr,
            )
            return 1
        if tag != want_tag:
            print(
                f"sync-version.py: FAIL: tag {tag} does not match VERSION.json {want_tag}",
                file=sys.stderr,
            )
            return 1

    status_stream = sys.stderr if args.print_json else sys.stdout

    if args.generate:
        if args.out_header:
            args.out_header.parent.mkdir(parents=True, exist_ok=True)
            args.out_header.write_text(render_c_header(meta), encoding="utf-8")
        if args.out_swift:
            args.out_swift.parent.mkdir(parents=True, exist_ok=True)
            args.out_swift.write_text(render_swift_file(meta), encoding="utf-8")
        if args.sync_plists:
            updated = sync_plists(repo_root, meta)
            print(f"sync-version.py: synced {len(updated)} file(s)", file=status_stream)

    if args.check:
        errors: list[str] = []
        errors.extend(check_abi_headers(repo_root, meta["abi"]))
        errors.extend(check_garnet_kext_internal_parity(repo_root))
        bundle_errors, bundle_notes = check_bundles(
            repo_root, meta, strict=args.strict_bundles
        )
        errors.extend(bundle_errors)
        if errors:
            for err in errors:
                print(f"sync-version.py: FAIL: {err}", file=sys.stderr)
            return 1
        if bundle_notes:
            print(
                f"sync-version.py: NOTE: {len(bundle_notes)} bundle plist(s) pending version alignment "
                "(pass --strict-bundles after version cutover)",
                file=status_stream,
            )
        print(
            f"sync-version.py: PASS ({meta['display_version']}, channel={meta['channel']}, "
            f"kext={meta['apple_kext_version']}, build={meta['bundle_build']}, uuid={meta['build_uuid']})",
            file=status_stream,
        )

    if args.print_json:
        printable = {k: v for k, v in meta.items() if k != "build_uuid_bytes"}
        printable["build_uuid_c_bytes"] = [f"0x{b:02x}" for b in meta["build_uuid_bytes"]]
        print(json.dumps(printable, indent=2, sort_keys=True))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
