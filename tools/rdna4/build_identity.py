#!/usr/bin/env python3
"""Fail-closed identity checks for the standalone Garnet build inputs."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile


FP_SCHEMA = "garnet-layout-fingerprint-v1"
VARIANTS_SCHEMA = "garnet-accel-variants-v2"
ACCEL_METAL_ABI = 4
RELEASE_TARGETS = {
    "navi44": "1002:7590",
    "navi48": "1002:7550,1002:7551",
    "rdna4": "1002:7590,1002:7550,1002:7551",
}
RELEASE_FIRMWARE_LICENSE = "LICENSE.amdgpu"
RELEASE_VULKAN_LIB = (
    "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib"
)
LEGACY_RELEASE_VULKAN_LIB = (
    "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
)
PURE_NATIVE_FORBIDDEN_METAL_MEMBERS = (
    "libvulkan_radeon.dylib",
    "libgarnet_m2vrt.dylib",
    "libgarnetxlate.dylib",
)


GARNET_KEXT = "Garnet.kext"
GARNET_ID = "org.garnet.driver"
GARNET_EXECUTABLE = "Garnet"
HDAU_KEXT = "GarnetHDAU.kext"
HDAU_ID = "org.garnet.hdau"
HDAU_EXECUTABLE = "GarnetHDAU"
ACCEL_KEXT = "GarnetAccel.kext"
ACCEL_ID = "org.garnet.accel"
ACCEL_EXECUTABLE = "GarnetAccel"
PCIBARCOMPAT_KEXT = "GarnetPCIBarCompat.kext"
PCIBARCOMPAT_ID = "org.garnet.pcibarcompat"
PCIBARCOMPAT_EXECUTABLE = "GarnetPCIBarCompat"
SMC_KEXT = "SMCGarnetGPU.kext"
SMC_ID = "org.garnet.smc"
SMC_EXECUTABLE = "SMCGarnetGPU"
DISPLAY_AUDIO_BUNDLE = "GarnetDisplayAudio.driver"
DISPLAY_AUDIO_ID = "org.garnet.GarnetDisplayAudio"
DISPLAY_AUDIO_EXECUTABLE = "GarnetDisplayAudio"
OPENCL_DYLIB_TARGET = "/usr/local/lib/libgarnetopencl.dylib"
AFMF_DYLIB_TARGET = "/usr/local/lib/libgarnet_afmf_layer.dylib"
BOOTKC_FORBIDDEN_LIBS = (
    "com.apple.iokit.IOGraphicsFamily",
    "com.apple.iokit.IOAcceleratorFamily2",
    "as.vit9696.Lilu",
)
ANCHOR_INJECTOR_KEXT = "GarnetAnchorInjector.kext"
ANCHOR_INJECTOR_ID = "org.garnet.anchor-injector"
ANCHOR_ID = "org.garnet.code-signing"
AMFIANCHOR_KEXT = "AMFIAnchor.kext"
AMFIANCHOR_ID = "org.b00t0x.AMFIAnchor"
AMFIANCHOR_EXECUTABLE = "AMFIAnchor"
VADRIVER_BUNDLE = "GarnetVADriver.bundle"
VADRIVER_ID = "org.garnet.GarnetVADriver"
VADRIVER_EXECUTABLE = "GarnetVADriver"
VADRIVER_REL = "optional/GarnetVADriver.bundle"
ZINK_GL_BUNDLE = "GarnetZinkGLDriver.bundle"
ZINK_GL_ID = "org.garnet.GarnetZinkGLDriver"
ZINK_GL_EXECUTABLE = "GarnetZinkGLDriver"
FORBIDDEN_VADRIVER_DYLIBS = (
    "libvulkan_radeon.dylib",
    "libgarnet_m2vrt.dylib",
    "libgarnetxlate.dylib",
)
RECOVER_EFI_REL = "optional/GarnetRecover.efi"
DELIVERY_FORMAT = "garnet-delivery-v1"
LEGACY_IDENTITY_TOKENS = (
    b"as.vit9696.Lilu",
    b"RDNA4FB",
    b"RDNA4Bringup",
    b"RDNA4Accel",
    b"RDNA4Metal",
    b"Navi48",
)
IGNORED_INPUT_ROOTS = (
    "src/garnet/firmware",
    "src/garnet-metal/spvcache",
)


class IdentityError(Exception):
    """A build input or output does not match its required identity."""


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def digest_names(names):
    return sha256_bytes(
        "".join("{}\n".format(name) for name in sorted(names)).encode("utf-8")
    )


def valid_exclude_name(value):
    if not value or value.startswith("/") or "\\" in value:
        return False
    return all(part not in ("", ".", "..") for part in value.split("/"))


def path_is_excluded(relative, excludes):
    parts = relative.split("/")
    if ".git" in parts:
        return True
    return any(
        relative == excluded
        or relative.startswith(excluded + "/")
        or excluded in parts
        for excluded in excludes
    )


def directory_identity(root, excludes):
    entries = []
    file_count = 0
    symlink_count = 0
    for directory, dirnames, filenames in os.walk(root, followlinks=False):
        relative_directory = os.path.relpath(directory, root)
        if relative_directory == ".":
            relative_directory = ""

        kept_directories = []
        for name in sorted(dirnames):
            relative = "/".join(part for part in (relative_directory, name) if part)
            full = os.path.join(directory, name)
            if path_is_excluded(relative, excludes):
                continue
            if os.path.islink(full):
                target = os.readlink(full)
                entries.append(
                    (
                        os.fsencode(relative),
                        b"L  "
                        + sha256_bytes(os.fsencode(target)).encode("ascii")
                        + b"  ./"
                        + os.fsencode(relative)
                        + b"\n",
                    )
                )
                symlink_count += 1
            else:
                kept_directories.append(name)
        dirnames[:] = kept_directories

        for name in sorted(filenames):
            relative = "/".join(part for part in (relative_directory, name) if part)
            if path_is_excluded(relative, excludes):
                continue
            full = os.path.join(directory, name)
            metadata = os.lstat(full)
            if stat.S_ISLNK(metadata.st_mode):
                target = os.readlink(full)
                entries.append(
                    (
                        os.fsencode(relative),
                        b"L  "
                        + sha256_bytes(os.fsencode(target)).encode("ascii")
                        + b"  ./"
                        + os.fsencode(relative)
                        + b"\n",
                    )
                )
                symlink_count += 1
            elif stat.S_ISREG(metadata.st_mode):
                digest = sha256_file(Path(os.fsdecode(os.fsencode(full))))
                entries.append(
                    (
                        os.fsencode(relative),
                        digest.encode("ascii")
                        + b"  ./"
                        + os.fsencode(relative)
                        + b"\n",
                    )
                )
                file_count += 1
            else:
                raise IdentityError(
                    "unsupported input type: {}".format(os.path.join(root, relative))
                )
    canonical = b"".join(entry for _, entry in sorted(entries))
    return sha256_bytes(canonical), file_count, symlink_count


def read_key_values(path):
    values = {}
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise IdentityError("cannot read {}: {}".format(path, error)) from error
    for number, raw in enumerate(lines, 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise IdentityError("{}:{}: expected KEY=VALUE".format(path, number))
        key, value = line.split("=", 1)
        if not re.fullmatch(r"[A-Z][A-Z0-9_]*", key):
            raise IdentityError("{}:{}: invalid key {!r}".format(path, number, key))
        if key in values:
            raise IdentityError("{}:{}: duplicate key {}".format(path, number, key))
        values[key] = value
    return values


def read_identity_values(path, stop_before_section=None):
    values = {}
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise IdentityError("cannot read {}: {}".format(path, error)) from error
    for number, raw in enumerate(lines, 1):
        if stop_before_section and raw.strip() == stop_before_section:
            break
        if not raw or raw.startswith("#"):
            continue
        if "=" not in raw:
            raise IdentityError("{}:{}: expected KEY=VALUE".format(path, number))
        key, value = raw.split("=", 1)
        if not key or key in values:
            raise IdentityError(
                "{}:{}: missing or duplicate key {!r}".format(path, number, key)
            )
        values[key] = value
    return values


def run_git(args, cwd, env=None, check=True):
    command = ["git"] + args
    try:
        result = subprocess.run(
            command,
            cwd=str(cwd),
            env=env,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError as error:
        raise IdentityError("cannot run git: {}".format(error)) from error
    if check and result.returncode != 0:
        detail = result.stderr.strip() or result.stdout.strip()
        raise IdentityError(
            "{} failed in {}: {}".format(" ".join(command), cwd, detail)
        )
    return result


def run_git_bytes(args, cwd):
    command = ["git"] + args
    try:
        result = subprocess.run(
            command,
            cwd=str(cwd),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except OSError as error:
        raise IdentityError("cannot run git: {}".format(error)) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", "replace").strip()
        raise IdentityError(
            "{} failed in {}: {}".format(" ".join(command), cwd, detail)
        )
    return result.stdout


def git_output(args, cwd, env=None):
    return run_git(args, cwd, env=env).stdout.strip()


def valid_exclude_path(value):
    if not value or value in (".", ".."):
        return False
    if value.startswith("/") or "\\" in value:
        return False
    return all(part not in ("", ".", "..") for part in value.split("/"))


def generated_source_excludes(source):
    excludes = set()
    for path in source.iterdir():
        if path.is_dir() and re.fullmatch(r"[Bb]uild(?:[-.].*)?", path.name):
            excludes.add(path.name)
        elif path.is_file() and (path.name.endswith(".log") or path.name == ".DS_Store"):
            excludes.add(path.name)
    return excludes


def stage_tree(source, excludes, env=None):
    args = ["add", "-f", "-A", "--", "."]
    for path in excludes:
        if not valid_exclude_path(path):
            raise IdentityError("invalid source exclusion {!r}".format(path))
        args.extend(
            [":(exclude){}".format(path), ":(exclude){}/**".format(path)]
        )
    git_output(args, source, env=env)
    return git_output(["write-tree"], source, env=env)


def tree_for_worktree(source, temporary, excludes):
    index = temporary / "source-index"
    env = os.environ.copy()
    env["GIT_INDEX_FILE"] = str(index)
    git_output(["read-tree", "HEAD"], source, env=env)
    return stage_tree(source, excludes, env=env)


def check_submodule(source, path, expected):
    directory = source / path
    if not directory.is_dir():
        raise IdentityError("missing submodule: {}".format(directory))
    top = Path(git_output(["rev-parse", "--show-toplevel"], directory)).resolve()
    if top != directory.resolve():
        raise IdentityError("submodule path is not its own repository: {}".format(directory))
    actual = git_output(["rev-parse", "HEAD"], directory)
    if actual != expected:
        raise IdentityError(
            "submodule {} is at {}, expected {}".format(path, actual, expected)
        )
    dirty = git_output(
        ["status", "--porcelain", "--untracked-files=normal"], directory
    )
    if dirty:
        raise IdentityError("submodule {} is dirty:\n{}".format(path, dirty))
    return actual, git_output(["rev-parse", "HEAD^{tree}"], directory)


def verify_standalone_kext(kext_path, expected_bundle, expected_id, expected_exec, prefix):
    kext = Path(kext_path).resolve()
    if kext.name != expected_bundle:
        raise IdentityError(
            "{} bundle must be {}, got {}".format(prefix, expected_bundle, kext.name)
        )
    plist = kext / "Contents/Info.plist"
    try:
        data = plist.read_bytes()
        info = plistlib.loads(data)
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != expected_id:
        raise IdentityError(
            "wrong CFBundleIdentifier: {!r}".format(info.get("CFBundleIdentifier"))
        )
    executable = info.get("CFBundleExecutable")
    if executable != expected_exec:
        raise IdentityError(
            "wrong CFBundleExecutable: {!r}".format(executable)
        )
    binary = kext / "Contents/MacOS" / executable
    if not binary.is_file():
        raise IdentityError("missing {} executable: {}".format(prefix, binary))
    libraries = info.get("OSBundleLibraries")
    if isinstance(libraries, dict) and "as.vit9696.Lilu" in libraries:
        raise IdentityError(
            "{} bundle must not declare as.vit9696.Lilu".format(prefix)
        )
    binary_data = binary.read_bytes()
    for label, blob in (("Info.plist", data), ("executable", binary_data)):
        for token in LEGACY_IDENTITY_TOKENS:
            if token in blob:
                raise IdentityError(
                    "legacy {} identity remains in {} {}".format(
                        token.decode("ascii"), prefix, label
                    )
                )
    version = info.get("CFBundleVersion")
    if not version:
        raise IdentityError("{} bundle has no CFBundleVersion".format(prefix))
    if expected_id == ACCEL_ID:
        verify_accel_personality(info)
    output = {
        "{}.bundle".format(prefix): kext.name,
        "{}.identifier".format(prefix): info["CFBundleIdentifier"],
        "{}.executable".format(prefix): executable,
        "{}.version".format(prefix): str(version),
        "{}.standalone".format(prefix): "true",
        "{}.legacy_identity".format(prefix): "absent",
        "{}.info_plist_sha256".format(prefix): sha256_bytes(data),
        "{}.executable_sha256".format(prefix): sha256_bytes(binary_data),
    }
    for key, value in output.items():
        print("{}={}".format(key, value))


def verify_accel_personality(info):
    pers = info.get("IOKitPersonalities")
    if not isinstance(pers, dict):
        raise IdentityError("accel Info.plist missing IOKitPersonalities")
    if info.get("GarnetBootKCLateBind") is True:
        if pers:
            raise IdentityError(
                "BootKC GarnetAccel.kext must not declare static IOKitPersonalities (got {!r})".format(
                    sorted(pers.keys())
                )
            )
        return
    ga = pers.get("GarnetAccelerator")
    if not isinstance(ga, dict):
        raise IdentityError("accel Info.plist missing GarnetAccelerator personality")
    if ga.get("IOProviderClass") != "IOPCIDevice":
        raise IdentityError(
            "GarnetAccelerator IOProviderClass must be IOPCIDevice, got {!r}".format(
                ga.get("IOProviderClass")
            )
        )
    pm = ga.get("IOPropertyMatch")
    if not isinstance(pm, dict) or pm.get("Garnet,AccelLink") is not True:
        raise IdentityError(
            "GarnetAccelerator IOPropertyMatch must require Garnet,AccelLink=true"
        )


def _check_variant_metal_abi(entry, context):
    abi = entry.get("metalAbi")
    if isinstance(abi, bool) or abi != ACCEL_METAL_ABI:
        raise IdentityError(
            "{} requires metalAbi == {}, got {!r}".format(context, ACCEL_METAL_ABI, abi)
        )


def command_garnet(args):
    verify_standalone_kext(
        args.kext, GARNET_KEXT, GARNET_ID, GARNET_EXECUTABLE, "garnet"
    )


def command_accel(args):
    verify_standalone_kext(
        args.kext, ACCEL_KEXT, ACCEL_ID, ACCEL_EXECUTABLE, "accel"
    )


def command_pcibarcompat(args):
    verify_standalone_kext(
        args.kext,
        PCIBARCOMPAT_KEXT,
        PCIBARCOMPAT_ID,
        PCIBARCOMPAT_EXECUTABLE,
        "pcibarcompat",
    )


def verify_amfianchor_kext(kext_path):
    kext = Path(kext_path).resolve()
    if kext.name != AMFIANCHOR_KEXT:
        raise IdentityError(
            "amfianchor bundle must be {}, got {}".format(AMFIANCHOR_KEXT, kext.name)
        )
    plist = kext / "Contents/Info.plist"
    try:
        data = plist.read_bytes()
        info = plistlib.loads(data)
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != AMFIANCHOR_ID:
        raise IdentityError("wrong AMFIAnchor CFBundleIdentifier: {!r}".format(info.get("CFBundleIdentifier")))
    executable = info.get("CFBundleExecutable")
    if executable != AMFIANCHOR_EXECUTABLE:
        raise IdentityError("wrong AMFIAnchor CFBundleExecutable: {!r}".format(executable))
    binary = kext / "Contents/MacOS" / executable
    if not binary.is_file():
        raise IdentityError("missing AMFIAnchor executable: {}".format(binary))
    version = info.get("CFBundleVersion")
    if not version:
        raise IdentityError("AMFIAnchor bundle has no CFBundleVersion")
    output = {
        "amfianchor.bundle": kext.name,
        "amfianchor.identifier": info["CFBundleIdentifier"],
        "amfianchor.executable": executable,
        "amfianchor.version": str(version),
        "amfianchor.info_plist_sha256": sha256_bytes(data),
        "amfianchor.executable_sha256": sha256_bytes(binary.read_bytes()),
    }
    return output


def command_amfianchor(args):
    for key, value in verify_amfianchor_kext(args.kext).items():
        print("{}={}".format(key, value))


def verify_vadriver_bundle(bundle_path):
    raw_path = Path(bundle_path)
    if raw_path.is_symlink() or not raw_path.is_dir():
        raise IdentityError("vadriver bundle missing or symlink: {}".format(bundle_path))
    bundle = raw_path.resolve()
    if bundle.name != VADRIVER_BUNDLE:
        raise IdentityError(
            "vadriver bundle must be {}, got {}".format(VADRIVER_BUNDLE, bundle.name)
        )
    for root_dir, dirnames, filenames in os.walk(bundle, followlinks=False):
        for name in dirnames + filenames:
            item = Path(root_dir) / name
            if item.is_symlink():
                raise IdentityError("vadriver bundle must not contain symlinks: {}".format(item))
            if name in FORBIDDEN_VADRIVER_DYLIBS:
                raise IdentityError(
                    "GarnetVADriver.bundle must load shared {} instead of bundling duplicate {}".format(
                        RELEASE_VULKAN_LIB, item.relative_to(bundle).as_posix()
                    )
                )
    plist = bundle / "Contents/Info.plist"
    try:
        data = plist.read_bytes()
        info = plistlib.loads(data)
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != VADRIVER_ID:
        raise IdentityError(
            "wrong GarnetVADriver CFBundleIdentifier: {!r}".format(info.get("CFBundleIdentifier"))
        )
    executable = info.get("CFBundleExecutable")
    if executable != VADRIVER_EXECUTABLE:
        raise IdentityError(
            "wrong GarnetVADriver CFBundleExecutable: {!r}".format(executable)
        )
    binary = bundle / "Contents/MacOS" / executable
    if not binary.is_file():
        raise IdentityError("missing GarnetVADriver executable: {}".format(binary))
    binary_data = binary.read_bytes()
    for label, blob in (("Info.plist", data), ("executable", binary_data)):
        for token in LEGACY_IDENTITY_TOKENS:
            if token in blob:
                raise IdentityError(
                    "legacy {} identity remains in vadriver {}".format(
                        token.decode("ascii"), label
                    )
                )
    version = info.get("CFBundleVersion")
    if not version:
        raise IdentityError("GarnetVADriver bundle has no CFBundleVersion")
    return {
        "vadriver.bundle": bundle.name,
        "vadriver.identifier": info["CFBundleIdentifier"],
        "vadriver.executable": executable,
        "vadriver.version": str(version),
        "vadriver.shared_radv": "true",
        "vadriver.legacy_identity": "absent",
        "vadriver.info_plist_sha256": sha256_bytes(data),
        "vadriver.executable_sha256": sha256_bytes(binary_data),
    }


def command_vadriver(args):
    for key, value in verify_vadriver_bundle(args.bundle).items():
        print("{}={}".format(key, value))


def verify_pe32plus_efi(efi_path):
    data = efi_path.read_bytes()
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise IdentityError("invalid EFI binary (missing MZ header): {}".format(efi_path))
    pe_off = int.from_bytes(data[0x3C:0x40], "little")
    if pe_off + 0x70 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise IdentityError("invalid EFI binary (missing PE header): {}".format(efi_path))
    machine = int.from_bytes(data[pe_off + 4 : pe_off + 6], "little")
    opt_off = pe_off + 24
    magic = int.from_bytes(data[opt_off : opt_off + 2], "little")
    subsystem = int.from_bytes(data[opt_off + 68 : opt_off + 70], "little")
    if machine != 0x8664 or magic != 0x020B or subsystem != 10:
        raise IdentityError(
            "EFI binary {} must be x86_64 PE32+ EFI application (machine=0x{:x}, magic=0x{:x}, subsystem={})".format(
                efi_path, machine, magic, subsystem
            )
        )


def command_input(args):
    if not re.fullmatch(r"[A-Z][A-Z0-9_]*", args.label):
        raise IdentityError("input label must be uppercase KEY: {!r}".format(args.label))
    path = Path(args.path).resolve()
    excludes = []
    for value in args.exclude:
        if not valid_exclude_name(value):
            raise IdentityError("invalid input exclusion {!r}".format(value))
        excludes.append(value)
    if path.is_file():
        metadata = path.stat()
        output = {
            "path": str(path),
            "kind": "file",
            "sha256": sha256_file(path),
            "size_bytes": str(metadata.st_size),
            "file_count": "1",
            "symlink_count": "0",
        }
    elif path.is_dir():
        digest, file_count, symlink_count = directory_identity(path, excludes)
        output = {
            "path": str(path),
            "kind": "directory",
            "sha256": digest,
            "file_count": str(file_count),
            "symlink_count": str(symlink_count),
        }
        git_marker = path / ".git"
        if git_marker.exists():
            parent = Path(git_output(["rev-parse", "--show-toplevel"], path)).resolve()
            if parent != path:
                raise IdentityError(
                    "input is below but not the root of a Git checkout: {}".format(path)
                )
            output["git_head"] = git_output(["rev-parse", "HEAD"], path)
            output["git_tree"] = git_output(["rev-parse", "HEAD^{tree}"], path)
            output["git_dirty"] = (
                "yes"
                if git_output(
                    ["status", "--porcelain", "--untracked-files=normal"], path
                )
                else "no"
            )
    else:
        raise IdentityError("input is not a file or directory: {}".format(path))
    for key, value in output.items():
        print("{}.{}={}".format(args.label, key, value))


def _append_manifest_kext(
    values, expected_ids, standalone_keys, sha_keys, prefix, out_prefix, expected_id, identity
):
    values["{}_BUNDLE_ID".format(out_prefix)] = identity.get("{}.identifier".format(prefix), "")
    values["{}_VERSION".format(out_prefix)] = identity.get("{}.version".format(prefix), "")
    values["{}_EXECUTABLE_SHA256".format(out_prefix)] = identity.get(
        "{}.executable_sha256".format(prefix), ""
    )
    values["{}_INFO_SHA256".format(out_prefix)] = identity.get(
        "{}.info_plist_sha256".format(prefix), ""
    )
    values["{}_STANDALONE".format(out_prefix)] = identity.get("{}.standalone".format(prefix), "")
    expected_ids["{}_BUNDLE_ID".format(out_prefix)] = expected_id
    standalone_keys.append("{}_STANDALONE".format(out_prefix))
    sha_keys.extend(
        ["{}_EXECUTABLE_SHA256".format(out_prefix), "{}_INFO_SHA256".format(out_prefix)]
    )


def _expected_release_pci_ids(silicon):
    pci_ids = RELEASE_TARGETS.get(silicon)
    if pci_ids is None:
        supported = ", ".join(sorted(RELEASE_TARGETS))
        raise IdentityError(
            "Release TARGET_SILICON must be one of ({}), got {!r}".format(
                supported, silicon
            )
        )
    return pci_ids


def command_manifest(args):
    garnet = read_identity_values(Path(args.garnet_identity).resolve())
    accel = read_identity_values(Path(args.accel_identity).resolve())
    values = {"FORMAT": DELIVERY_FORMAT}
    expected_ids = {}
    standalone_keys = []
    sha_keys = []
    _append_manifest_kext(
        values, expected_ids, standalone_keys, sha_keys, "garnet", "GARNET", GARNET_ID, garnet
    )
    _append_manifest_kext(
        values, expected_ids, standalone_keys, sha_keys, "accel", "ACCEL", ACCEL_ID, accel
    )
    if args.pcibarcompat_identity is not None:
        if not args.pcibarcompat_identity:
            raise IdentityError("delivery manifest pcibarcompat identity path is empty")
        pcibar = read_identity_values(Path(args.pcibarcompat_identity).resolve())
        _append_manifest_kext(
            values,
            expected_ids,
            standalone_keys,
            sha_keys,
            "pcibarcompat",
            "PCIBARCOMPAT",
            PCIBARCOMPAT_ID,
            pcibar,
        )
    if args.release_mode == "1":
        if args.pcibarcompat_identity is None:
            raise IdentityError("Release manifest requires --pcibarcompat-identity")
        expected_pci_ids = _expected_release_pci_ids(args.target_silicon)
        if args.target_pci_ids != expected_pci_ids:
            raise IdentityError(
                "Release TARGET_PCI_IDS for {} must be {}, got {!r}".format(
                    args.target_silicon, expected_pci_ids, args.target_pci_ids
                )
            )
        if not args.default_layout_id or not re.fullmatch(
            r"[0-9a-f]{64}", args.default_layout_id
        ):
            raise IdentityError(
                "Release DEFAULT_LAYOUT_ID must be 64-char hex SHA256, got {!r}".format(
                    args.default_layout_id
                )
            )
        if args.amd_firmware_license != RELEASE_FIRMWARE_LICENSE:
            raise IdentityError(
                "Release AMD_FIRMWARE_LICENSE must be {}, got {!r}".format(
                    RELEASE_FIRMWARE_LICENSE, args.amd_firmware_license
                )
            )
        values["RELEASE_MODE"] = "1"
        values["TARGET_SILICON"] = args.target_silicon
        values["TARGET_PCI_IDS"] = args.target_pci_ids
        values["DEFAULT_LAYOUT_ID"] = args.default_layout_id
        values["AMD_FIRMWARE_LICENSE"] = args.amd_firmware_license
        if args.default_accel_variant_path:
            values["DEFAULT_ACCEL_VARIANT_PATH"] = args.default_accel_variant_path
    elif args.release_mode not in (None, "0"):
        raise IdentityError("invalid --release-mode: {!r}".format(args.release_mode))
    if args.trust_anchor_identity is not None:
        if not args.trust_anchor_identity:
            raise IdentityError("delivery manifest trust-anchor identity path is empty")
        anchor = read_identity_values(Path(args.trust_anchor_identity).resolve())
        values["TRUST_ANCHOR_ENABLED"] = "1"
        values["TRUST_ANCHOR_BUNDLE_ID"] = anchor.get("anchor.bundle_id", "")
        values["TRUST_ANCHOR_ID"] = anchor.get("anchor.id", "")
        values["TRUST_ANCHOR_SKID"] = anchor.get("anchor.skid", "")
        values["TRUST_ANCHOR_INFO_SHA256"] = anchor.get("anchor.info_plist_sha256", "")
        expected_ids["TRUST_ANCHOR_BUNDLE_ID"] = ANCHOR_INJECTOR_ID
        expected_ids["TRUST_ANCHOR_ID"] = ANCHOR_ID
        sha_keys.append("TRUST_ANCHOR_INFO_SHA256")
        if not re.fullmatch(r"[0-9a-f]{40}", values["TRUST_ANCHOR_SKID"]):
            raise IdentityError("delivery manifest TRUST_ANCHOR_SKID must be 40-char lowercase hex")
        if args.amfianchor_bundled not in ("0", "1"):
            raise IdentityError("invalid --amfianchor-bundled: {!r}".format(args.amfianchor_bundled))
        values["AMFIANCHOR_BUNDLED"] = args.amfianchor_bundled
    else:
        values["TRUST_ANCHOR_ENABLED"] = "0"
        values["AMFIANCHOR_BUNDLED"] = "0"
    if args.vadriver_identity is not None:
        if not args.vadriver_identity:
            raise IdentityError("delivery manifest vadriver identity path is empty")
        va = read_identity_values(Path(args.vadriver_identity).resolve())
        values["VA_GVA_BUNDLED"] = "1"
        values["VA_GVA_BUNDLE_ID"] = va.get("vadriver.identifier", "")
        values["VA_GVA_VERSION"] = va.get("vadriver.version", "")
        values["VA_GVA_EXECUTABLE_SHA256"] = va.get("vadriver.executable_sha256", "")
        values["VA_GVA_INFO_SHA256"] = va.get("vadriver.info_plist_sha256", "")
        expected_ids["VA_GVA_BUNDLE_ID"] = VADRIVER_ID
        sha_keys.extend(["VA_GVA_EXECUTABLE_SHA256", "VA_GVA_INFO_SHA256"])
        if va.get("vadriver.shared_radv") != "true":
            raise IdentityError("delivery manifest requires shared RADV for GarnetVADriver.bundle")
    else:
        values["VA_GVA_BUNDLED"] = "0"
    for key, value in values.items():
        if not value:
            raise IdentityError("delivery manifest is missing {}".format(key))
        if "\n" in value or "\r" in value:
            raise IdentityError("delivery manifest value contains a line break: {}".format(key))
    for key, expected_id in expected_ids.items():
        if values[key] != expected_id:
            raise IdentityError("delivery manifest {} is {}".format(key, values[key]))
    for key in standalone_keys:
        if values[key] != "true":
            raise IdentityError("delivery manifest requires standalone kext builds")
    for key in sha_keys:
        if not re.fullmatch(r"[0-9a-f]{64}", values[key]):
            raise IdentityError("delivery manifest {} is not a SHA256".format(key))
    for key, value in values.items():
        print("{}={}".format(key, value))


def _safe_rel_path(payload, rel):
    if not rel or rel.startswith("/") or "\\" in rel or ".." in rel.split("/"):
        raise IdentityError("unsafe relative path in release payload: {!r}".format(rel))
    target = (payload / rel).resolve()
    try:
        target.relative_to(payload)
    except ValueError as error:
        raise IdentityError("path escapes payload root: {!r}".format(rel)) from error
    return target


def _verify_fingerprint_doc(fp_path, expected_layout_id=None):
    try:
        fp_raw = fp_path.read_text(encoding="utf-8")
        fp = json.loads(fp_raw)
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise IdentityError("invalid layout fingerprint {}: {}".format(fp_path, error)) from error
    if fp.get("schema") != FP_SCHEMA:
        raise IdentityError("unexpected fingerprint schema in {}: {!r}".format(fp_path, fp.get("schema")))
    if fp.get("arch") != "x86_64":
        raise IdentityError("unexpected fingerprint arch: {!r}".format(fp.get("arch")))
    expect_classes = fp.get("expectClasses")
    expect_slots = fp.get("expectSlots")
    if (
        expect_classes not in (13, 14, 15)
        or isinstance(expect_classes, bool)
        or not isinstance(expect_slots, int)
        or isinstance(expect_slots, bool)
        or expect_slots <= 0
    ):
        raise IdentityError("unexpected fingerprint expectations in {}".format(fp_path))
    lid = fp.get("layoutId")
    if not isinstance(lid, str) or not re.fullmatch(r"[0-9a-f]{64}", lid):
        raise IdentityError("invalid layoutId in {}".format(fp_path))
    if fp.get("shortId") != lid[:16]:
        raise IdentityError("mismatched shortId in {}".format(fp_path))
    if expected_layout_id and lid != expected_layout_id:
        raise IdentityError(
            "layoutId mismatch in {}: got {}, want {}".format(fp_path, lid, expected_layout_id)
        )
    classes = fp.get("classes")
    if not isinstance(classes, list) or len(classes) != expect_classes:
        raise IdentityError(
            "fingerprint classes must hold {} entries in {}".format(expect_classes, fp_path)
        )
    slot_sum = 0
    for cls in classes:
        if not isinstance(cls, dict):
            raise IdentityError("fingerprint class entry must be an object in {}".format(fp_path))
        nslots = cls.get("nslots")
        if not isinstance(nslots, int) or isinstance(nslots, bool) or nslots <= 0:
            raise IdentityError(
                "fingerprint class {} has invalid nslots in {}".format(
                    cls.get("parent", "?"), fp_path
                )
            )
        slot_sum += nslots
    if slot_sum != expect_slots:
        raise IdentityError(
            "fingerprint expectSlots {} disagrees with sum(nslots) {} in {}".format(
                expect_slots, slot_sum, fp_path
            )
        )
    canonical_core = {
        "schema": FP_SCHEMA,
        "arch": "x86_64",
        "expectClasses": expect_classes,
        "expectSlots": expect_slots,
        "classes": classes,
    }
    canonical = json.dumps(
        canonical_core, sort_keys=True, separators=(",", ":"), ensure_ascii=True
    ).encode("utf-8")
    actual_lid = sha256_bytes(canonical)
    if actual_lid != lid:
        raise IdentityError(
            "layoutId integrity mismatch in {}: declared {}, computed {}".format(
                fp_path, lid, actual_lid
            )
        )
    for bad in ("/Users/", "/home/", "__TEXT", "AppleParavirtGPU.kext", "mach_header"):
        if bad in fp_raw:
            raise IdentityError("forbidden path or binary token {!r} in {}".format(bad, fp_path))
    return fp


def verify_bootkc_latebind_kext(kext_path, expected_bundle, expected_id, expected_exec, prefix):
    verify_standalone_kext(kext_path, expected_bundle, expected_id, expected_exec, prefix)
    plist = Path(kext_path).resolve() / "Contents/Info.plist"
    info = plistlib.loads(plist.read_bytes())
    if info.get("GarnetBootKCLateBind") is not True:
        raise IdentityError(
            "BootKC {} missing GarnetBootKCLateBind=true".format(expected_bundle)
        )
    libs = info.get("OSBundleLibraries")
    if isinstance(libs, dict):
        for forbidden in BOOTKC_FORBIDDEN_LIBS:
            if forbidden in libs:
                raise IdentityError(
                    "BootKC {} declares forbidden library {}".format(expected_bundle, forbidden)
                )


def verify_smc_kext(kext_path):
    raw_path = Path(kext_path)
    if raw_path.is_symlink() or not raw_path.is_dir():
        raise IdentityError("SMCGarnetGPU kext missing or symlink: {}".format(kext_path))
    kext = raw_path.resolve()
    if kext.name != SMC_KEXT:
        raise IdentityError("SMC kext must be {}, got {}".format(SMC_KEXT, kext.name))
    plist = kext / "Contents/Info.plist"
    try:
        data = plist.read_bytes()
        info = plistlib.loads(data)
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != SMC_ID:
        raise IdentityError(
            "wrong SMCGarnetGPU CFBundleIdentifier: {!r}".format(info.get("CFBundleIdentifier"))
        )
    if info.get("CFBundleExecutable") != SMC_EXECUTABLE:
        raise IdentityError(
            "wrong SMCGarnetGPU CFBundleExecutable: {!r}".format(info.get("CFBundleExecutable"))
        )
    binary = kext / "Contents/MacOS" / SMC_EXECUTABLE
    if not binary.is_file() or binary.stat().st_size == 0:
        raise IdentityError("missing or empty SMCGarnetGPU executable: {}".format(binary))
    libs = info.get("OSBundleLibraries")
    if not isinstance(libs, dict) or not libs:
        raise IdentityError("SMCGarnetGPU Info.plist missing OSBundleLibraries")
    if "as.vit9696.Lilu" not in libs or "as.vit9696.VirtualSMC" not in libs:
        raise IdentityError("SMCGarnetGPU must declare as.vit9696.Lilu and as.vit9696.VirtualSMC")
    for lib_key in libs:
        if lib_key.startswith("org.garnet."):
            raise IdentityError("SMCGarnetGPU must not declare forbidden dependency {}".format(lib_key))
        if lib_key not in ("as.vit9696.Lilu", "as.vit9696.VirtualSMC") and not lib_key.startswith("com.apple.kpi."):
            raise IdentityError("SMCGarnetGPU declares non-whitelisted dependency {}".format(lib_key))
    if not info.get("CFBundleVersion"):
        raise IdentityError("SMCGarnetGPU bundle has no CFBundleVersion")
    binary_data = binary.read_bytes()
    for label, blob in (("Info.plist", data), ("executable", binary_data)):
        for token in LEGACY_IDENTITY_TOKENS:
            if token == b"as.vit9696.Lilu":
                continue
            if token in blob:
                raise IdentityError(
                    "legacy {} identity remains in SMCGarnetGPU {}".format(token.decode("ascii"), label)
                )


def verify_display_audio_driver(bundle_path):
    raw_path = Path(bundle_path)
    if raw_path.is_symlink() or not raw_path.is_dir():
        raise IdentityError("GarnetDisplayAudio.driver missing or symlink: {}".format(bundle_path))
    bundle = raw_path.resolve()
    if bundle.name != DISPLAY_AUDIO_BUNDLE:
        raise IdentityError("display audio bundle must be {}, got {}".format(DISPLAY_AUDIO_BUNDLE, bundle.name))
    plist = bundle / "Contents/Info.plist"
    try:
        info = plistlib.loads(plist.read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != DISPLAY_AUDIO_ID:
        raise IdentityError(
            "wrong GarnetDisplayAudio CFBundleIdentifier: {!r}".format(info.get("CFBundleIdentifier"))
        )
    if info.get("CFBundleExecutable") != DISPLAY_AUDIO_EXECUTABLE:
        raise IdentityError(
            "wrong GarnetDisplayAudio CFBundleExecutable: {!r}".format(info.get("CFBundleExecutable"))
        )
    binary = bundle / "Contents/MacOS" / DISPLAY_AUDIO_EXECUTABLE
    if not binary.is_file() or binary.stat().st_size == 0:
        raise IdentityError("missing or empty GarnetDisplayAudio executable: {}".format(binary))


def verify_firmware_manifest(fw_dir):
    manifest = fw_dir / "manifest.sha256"
    if not manifest.is_file():
        raise IdentityError("missing firmware/manifest.sha256")
    entries = 0
    seen = set()
    for line_no, raw in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
        if not raw.strip():
            continue
        m = re.fullmatch(r"([0-9a-f]{64})  ([^/\\]+\.bin)", raw)
        if not m:
            raise IdentityError("firmware/manifest.sha256 line {} malformed: {!r}".format(line_no, raw))
        expected_hash, blob = m.group(1), m.group(2)
        if blob in seen:
            raise IdentityError("duplicate firmware/manifest.sha256 entry: {}".format(blob))
        seen.add(blob)
        blob_path = fw_dir / blob
        if not blob_path.is_file() or blob_path.stat().st_size == 0:
            raise IdentityError("missing or empty firmware blob listed in manifest.sha256: {}".format(blob))
        actual_hash = sha256_file(blob_path)
        if actual_hash != expected_hash:
            raise IdentityError(
                "firmware blob {} SHA256 mismatch: expected {}, got {}".format(blob, expected_hash, actual_hash)
            )
        entries += 1
    if entries == 0:
        raise IdentityError("firmware/manifest.sha256 contains no firmware entries")


def verify_opencl_payload(opencl_dir, needs_compiler=False):
    if not opencl_dir.is_dir():
        raise IdentityError("missing optional/opencl directory")
    dylib = opencl_dir / "libgarnetopencl.dylib"
    icd = opencl_dir / "garnet.icd"
    if not dylib.is_file() or dylib.stat().st_size == 0:
        raise IdentityError("missing or empty optional/opencl/libgarnetopencl.dylib")
    if not icd.is_file():
        raise IdentityError("missing optional/opencl/garnet.icd")
    target = icd.read_text(encoding="utf-8").strip()
    if target != OPENCL_DYLIB_TARGET:
        raise IdentityError(
            "unexpected optional/opencl/garnet.icd content: {!r} (expected {!r})".format(target, OPENCL_DYLIB_TARGET)
        )
    clspv = opencl_dir / "clspv"
    if (needs_compiler or clspv.exists()) and (not clspv.is_file() or clspv.stat().st_size == 0):
        raise IdentityError("missing or empty optional/opencl/clspv")


def verify_afmf_payload(afmf_dir):
    if not afmf_dir.is_dir():
        raise IdentityError("missing optional/afmf directory")
    dylib = afmf_dir / "libgarnet_afmf_layer.dylib"
    manifest = afmf_dir / "garnet_afmf_layer.json"
    if not dylib.is_file() or dylib.stat().st_size == 0:
        raise IdentityError("missing or empty optional/afmf/libgarnet_afmf_layer.dylib")
    if not manifest.is_file():
        raise IdentityError("missing optional/afmf/garnet_afmf_layer.json")
    try:
        doc = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise IdentityError("invalid optional/afmf/garnet_afmf_layer.json: {}".format(error)) from error
    layer = doc.get("layer") if isinstance(doc, dict) else None
    if (
        not isinstance(layer, dict)
        or layer.get("library_path") != AFMF_DYLIB_TARGET
        or layer.get("name") != "VK_LAYER_GARNET_afmf"
        or layer.get("disable_environment") != {"GARNET_AFMF": "0"}
    ):
        raise IdentityError("invalid optional/afmf/garnet_afmf_layer.json schema")


def verify_zink_gl_payload(gl_dir):
    if not gl_dir.is_dir():
        raise IdentityError("missing optional/gl directory")
    for lib_name in ("libEGL.1.dylib", "libGLESv2.2.dylib", "libGLzink.dylib", "libglfw.3.dylib"):
        p = gl_dir / lib_name
        if not p.is_file() or p.stat().st_size == 0:
            raise IdentityError("missing or empty optional/gl/{}".format(lib_name))
    galliums = [p for p in sorted(gl_dir.iterdir()) if p.is_file() and p.name.startswith("libgallium-") and p.name.endswith(".dylib")]
    if len(galliums) != 1 or galliums[0].stat().st_size == 0:
        raise IdentityError("optional/gl must contain exactly 1 non-empty libgallium-*.dylib, found {}".format(len(galliums)))
    win64_dir = gl_dir / "win64"
    if win64_dir.exists():
        if not win64_dir.is_dir():
            raise IdentityError("optional/gl/win64 must be a directory")
        manifest = win64_dir / "MANIFEST.sha256"
        if not manifest.is_file():
            raise IdentityError("missing optional/gl/win64/MANIFEST.sha256")
        for dll in ("opengl32.dll", "libgallium_wgl.dll"):
            p = win64_dir / dll
            if not p.is_file() or p.stat().st_size == 0:
                raise IdentityError("missing or empty optional/gl/win64/{}".format(dll))
        for line_no, raw in enumerate(manifest.read_text(encoding="utf-8").splitlines(), 1):
            if not raw.strip():
                continue
            m = re.fullmatch(r"([0-9a-f]{64})  (\./)?([^/\\]+)", raw)
            if not m:
                raise IdentityError("optional/gl/win64/MANIFEST.sha256 line {} malformed: {!r}".format(line_no, raw))
            expected_hash, fname = m.group(1), m.group(3)
            target = win64_dir / fname
            if not target.is_file() or sha256_file(target) != expected_hash:
                raise IdentityError("optional/gl/win64/{} failed MANIFEST.sha256 check".format(fname))
    return galliums[0].name


def verify_zink_gl_bundle(bundle_path, expected_gallium=None):
    raw_path = Path(bundle_path)
    if raw_path.is_symlink() or not raw_path.is_dir():
        raise IdentityError("{} missing or symlink: {}".format(ZINK_GL_BUNDLE, bundle_path))
    bundle = raw_path.resolve()
    if bundle.name != ZINK_GL_BUNDLE:
        raise IdentityError("Zink GL bundle must be {}, got {}".format(ZINK_GL_BUNDLE, bundle.name))
    plist = bundle / "Contents/Info.plist"
    try:
        info = plistlib.loads(plist.read_bytes())
    except (OSError, plistlib.InvalidFileException) as error:
        raise IdentityError("cannot read {}: {}".format(plist, error)) from error
    if info.get("CFBundleIdentifier") != ZINK_GL_ID:
        raise IdentityError(
            "wrong {} CFBundleIdentifier: {!r}".format(ZINK_GL_BUNDLE, info.get("CFBundleIdentifier"))
        )
    if info.get("CFBundleExecutable") != ZINK_GL_EXECUTABLE:
        raise IdentityError(
            "wrong {} CFBundleExecutable: {!r}".format(ZINK_GL_BUNDLE, info.get("CFBundleExecutable"))
        )
    binary = bundle / "Contents/MacOS" / ZINK_GL_EXECUTABLE
    if not binary.is_file() or binary.stat().st_size == 0:
        raise IdentityError("missing or empty {} executable: {}".format(ZINK_GL_BUNDLE, binary))
    for root_dir, dirnames, filenames in os.walk(bundle, followlinks=False):
        for name in dirnames + filenames:
            p = Path(root_dir) / name
            if p.is_symlink():
                raise IdentityError("{} must not contain symlinks: {}".format(ZINK_GL_BUNDLE, p))
            if name in FORBIDDEN_VADRIVER_DYLIBS:
                raise IdentityError(
                    "{} must load shared /Library/Vulkan/lib instead of bundling duplicate {}".format(
                        ZINK_GL_BUNDLE, name
                    )
                )
    res_dir = bundle / "Contents/Resources"
    if not res_dir.is_dir():
        raise IdentityError("{} missing Contents/Resources directory".format(ZINK_GL_BUNDLE))
    for lib_name in ("libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib"):
        p = res_dir / lib_name
        if not p.is_file() or p.stat().st_size == 0:
            raise IdentityError("{} missing or empty Contents/Resources/{}".format(ZINK_GL_BUNDLE, lib_name))
    galliums = [
        p
        for p in sorted(res_dir.iterdir())
        if p.is_file() and p.name.startswith("libgallium-") and p.name.endswith(".dylib")
    ]
    if len(galliums) != 1 or galliums[0].stat().st_size == 0:
        raise IdentityError(
            "{} Contents/Resources must contain exactly 1 non-empty libgallium-*.dylib, found {}".format(
                ZINK_GL_BUNDLE, len(galliums)
            )
        )
    if expected_gallium is not None and galliums[0].name != expected_gallium:
        raise IdentityError(
            "{} libgallium mismatch: got {}, expected {}".format(
                ZINK_GL_BUNDLE, galliums[0].name, expected_gallium
            )
        )


def verify_vulkan_loader_payload(vk_dir):
    loader = vk_dir / "libvulkan.1.dylib"
    bridge = vk_dir / "garnet-mvk-bridge" / "libMoltenVK.dylib"
    if not loader.is_file() or loader.stat().st_size == 0:
        raise IdentityError("missing or empty optional/vulkan/libvulkan.1.dylib")
    if not bridge.is_file() or bridge.stat().st_size == 0:
        raise IdentityError("missing or empty optional/vulkan/garnet-mvk-bridge/libMoltenVK.dylib")


def _refuse_development_metal_bundle(bundle_tar):
    # Development builds of GarnetMetal keep lock-order checks that abort() the
    # host process; their message survives in the (uncompressed) bundle tar.
    if b"GARNET LOCK ORDER VIOLATION" not in bundle_tar.read_bytes():
        return
    message = "{} holds a development build (no RDNA4_RELEASE=1)".format(bundle_tar.name)
    if os.environ.get("GARNET_ALLOW_DEV_BUNDLE") != "1":
        raise IdentityError(message + "; rebuild it, or set GARNET_ALLOW_DEV_BUNDLE=1 to accept it")
    print("WARNING: " + message + " (GARNET_ALLOW_DEV_BUNDLE=1)", file=sys.stderr)


def _verify_metal_bundle_tar(bundle_tar, metal_backend):
    _refuse_development_metal_bundle(bundle_tar)
    if not tarfile.is_tarfile(bundle_tar):
        return
    with tarfile.open(bundle_tar, "r:*") as tf:
        names = [m.name.lstrip("./") for m in tf.getmembers()]
    if "GarnetMetal.bundle/Contents/MacOS/GarnetMetal" not in names:
        raise IdentityError("{} missing GarnetMetal.bundle/Contents/MacOS/GarnetMetal".format(bundle_tar.name))
    for name in names:
        base = Path(name).name
        if base == "libgarnetxlate.dylib":
            raise IdentityError("{} contains forbidden retired libgarnetxlate.dylib".format(bundle_tar.name))
        if metal_backend != "m2v":
            if base in PURE_NATIVE_FORBIDDEN_METAL_MEMBERS:
                raise IdentityError(
                    "pure-native {} must not bundle {}".format(bundle_tar.name, base)
                )
            if "/Contents/Resources/spvcache" in name or name.endswith("/spvcache"):
                raise IdentityError(
                    "pure-native {} must not bundle legacy spvcache: {}".format(bundle_tar.name, name)
                )


def command_verify_release_payload(args):
    payload = Path(args.payload).resolve()
    if not payload.is_dir():
        raise IdentityError("release payload is not a directory: {}".format(payload))

    actual_files = set()
    for root_dir, dirnames, filenames in os.walk(payload, followlinks=False):
        for name in dirnames + filenames:
            p = Path(root_dir) / name
            if p.is_symlink():
                raise IdentityError("release payload must not contain symlinks: {}".format(p))
        for name in filenames:
            p = Path(root_dir) / name
            if not stat.S_ISREG(p.lstat().st_mode):
                raise IdentityError("non-regular file in release payload: {}".format(p))
            actual_files.add(p.relative_to(payload).as_posix())

    sha_path = payload / "SHA256SUMS"
    manifest_path = payload / "MANIFEST.txt"
    if not sha_path.is_file():
        raise IdentityError("missing SHA256SUMS in release payload")
    if not manifest_path.is_file():
        raise IdentityError("missing MANIFEST.txt in release payload")

    recorded = {}
    for line_no, raw in enumerate(sha_path.read_text(encoding="utf-8").splitlines(), 1):
        if not raw:
            continue
        m = re.fullmatch(r"([0-9a-f]{64})  \./(.+)", raw)
        if not m:
            raise IdentityError("SHA256SUMS line {} malformed: {!r}".format(line_no, raw))
        digest, rel = m.group(1), m.group(2)
        if rel == "SHA256SUMS":
            raise IdentityError("SHA256SUMS must not list itself")
        if rel in recorded:
            raise IdentityError("duplicate SHA256SUMS entry: {}".format(rel))
        target = _safe_rel_path(payload, rel)
        if not target.is_file():
            raise IdentityError("SHA256SUMS references missing file: {}".format(rel))
        actual_digest = sha256_file(target)
        if actual_digest != digest:
            raise IdentityError("SHA256 mismatch for {}: expected {}, got {}".format(rel, digest, actual_digest))
        recorded[rel] = digest

    expected_covered = actual_files - {"SHA256SUMS"}
    missing_from_sums = expected_covered - set(recorded.keys())
    if missing_from_sums:
        raise IdentityError(
            "files missing from SHA256SUMS: {}".format(", ".join(sorted(missing_from_sums)[:5]))
        )

    manifest_kv = read_identity_values(manifest_path, stop_before_section="# Payload files")
    target_silicon = manifest_kv.get("TARGET_SILICON", "")
    expected_pci_ids = _expected_release_pci_ids(target_silicon)
    for k, want in (
        ("FORMAT", DELIVERY_FORMAT),
        ("RELEASE_MODE", "1"),
        ("TARGET_SILICON", target_silicon),
        ("TARGET_PCI_IDS", expected_pci_ids),
        ("CHIPS", "navi48 navi44" if target_silicon == "rdna4" else target_silicon),
        ("AMD_FIRMWARE_LICENSE", RELEASE_FIRMWARE_LICENSE),
        ("GARNET_BUNDLE_ID", GARNET_ID),
        ("ACCEL_BUNDLE_ID", ACCEL_ID),
        ("PCIBARCOMPAT_BUNDLE_ID", PCIBARCOMPAT_ID),
    ):
        if manifest_kv.get(k) != want:
            raise IdentityError(
                "MANIFEST.txt {} mismatch: got {!r}, want {!r}".format(k, manifest_kv.get(k), want)
            )
    default_lid = manifest_kv.get("DEFAULT_LAYOUT_ID", "")
    if not re.fullmatch(r"[0-9a-f]{64}", default_lid):
        raise IdentityError("invalid DEFAULT_LAYOUT_ID in MANIFEST.txt: {!r}".format(default_lid))

    required_files = (
        "GarnetMetal.bundle.tar",
        "native-bundle-check",
        "mtlprobe-direct",
        "garnettest",
        "install-native.sh",
        "uninstall-native.sh",
        "deploy-common.sh",
        "recover-uninstall.sh",
        "collect-installed.sh",
        "com.garnet.recovery.plist",
        "LICENSE.amdgpu",
        "default-app-denylist.txt",
        "layout-fingerprint.json",
        "variants/index.json",
        "optional/vulkan/radeon_icd.x86_64.json",
        "optional/vulkan/libvulkan_radeon.dylib",
        "optional/vulkan/radv-app.sh",
        "LOCAL-SOURCE-MANIFEST.txt",
    )
    for rel in required_files:
        p = payload / rel
        if not p.is_file() or p.stat().st_size == 0 and rel not in ("default-app-denylist.txt",):
            raise IdentityError("missing or empty required release file: {}".format(rel))
    metal_backend = manifest_kv.get("METAL_BACKEND", "native")
    if metal_backend not in ("native", "m2v"):
        raise IdentityError("unexpected MANIFEST.txt METAL_BACKEND: {!r}".format(metal_backend))
    _verify_metal_bundle_tar(payload / "GarnetMetal.bundle.tar", metal_backend)
    if (payload / "GarnetAccel.kext").exists():
        raise IdentityError("Release payload must place GarnetAccel.kext under variants/<shortId>/ only")

    icd = json.loads((payload / "optional/vulkan/radeon_icd.x86_64.json").read_text(encoding="utf-8"))
    if icd.get("file_format_version") not in ("1.0.0", "1.0.1"):
        raise IdentityError("unexpected Vulkan ICD file_format_version")
    if icd.get("ICD", {}).get("library_path") != RELEASE_VULKAN_LIB:
        raise IdentityError("unexpected Vulkan ICD library_path: {!r}".format(icd.get("ICD", {}).get("library_path")))

    verify_standalone_kext(payload / GARNET_KEXT, GARNET_KEXT, GARNET_ID, GARNET_EXECUTABLE, "garnet")
    hdau_required = manifest_kv.get("BUILD_HDAU", "1") != "0"
    hdau_path = payload / HDAU_KEXT
    if hdau_required or hdau_path.exists():
        if not hdau_path.is_dir():
            raise IdentityError("missing required release kext: {}".format(HDAU_KEXT))
        verify_standalone_kext(hdau_path, HDAU_KEXT, HDAU_ID, HDAU_EXECUTABLE, "hdau")
    verify_standalone_kext(
        payload / "optional" / PCIBARCOMPAT_KEXT,
        PCIBARCOMPAT_KEXT,
        PCIBARCOMPAT_ID,
        PCIBARCOMPAT_EXECUTABLE,
        "pcibarcompat",
    )
    _verify_fingerprint_doc(payload / "layout-fingerprint.json", expected_layout_id=default_lid)

    bootkc_dir = payload / "optional" / "bootkc"
    if bootkc_dir.exists():
        if not bootkc_dir.is_dir():
            raise IdentityError("optional/bootkc must be a directory")
        verify_bootkc_latebind_kext(
            bootkc_dir / GARNET_KEXT, GARNET_KEXT, GARNET_ID, GARNET_EXECUTABLE, "bootkc_garnet"
        )
        if hdau_required or (bootkc_dir / HDAU_KEXT).exists():
            if not (bootkc_dir / HDAU_KEXT).is_dir():
                raise IdentityError("optional/bootkc missing required {}".format(HDAU_KEXT))
            verify_bootkc_latebind_kext(
                bootkc_dir / HDAU_KEXT, HDAU_KEXT, HDAU_ID, HDAU_EXECUTABLE, "bootkc_hdau"
            )
        verify_bootkc_latebind_kext(
            bootkc_dir / ACCEL_KEXT, ACCEL_KEXT, ACCEL_ID, ACCEL_EXECUTABLE, "bootkc_accel"
        )
        bootkc_garnet_info = plistlib.loads(
            (bootkc_dir / GARNET_KEXT / "Contents/Info.plist").read_bytes()
        )
        if bootkc_garnet_info.get("GarnetExternalFirmware") is True:
            verify_firmware_manifest(payload / "firmware")
        elif (payload / "firmware").exists():
            raise IdentityError(
                "BootKC Garnet.kext embeds firmware (GarnetExternalFirmware!=true); refusing mixed payload/firmware/ directory"
            )
    elif (payload / "firmware").exists():
        verify_firmware_manifest(payload / "firmware")

    smc_kext = payload / "optional" / SMC_KEXT
    if manifest_kv.get("BUILD_SMC") == "1" or smc_kext.exists():
        verify_smc_kext(smc_kext)

    opencl_dir = payload / "optional" / "opencl"
    if manifest_kv.get("BUILD_OPENCL") == "1" or opencl_dir.exists():
        verify_opencl_payload(opencl_dir, manifest_kv.get("BUILD_CLSPV") == "1")

    afmf_dir = payload / "optional" / "afmf"
    if afmf_dir.exists():
        verify_afmf_payload(afmf_dir)

    gl_dir = payload / "optional" / "gl"
    zink_bundle = payload / "optional" / ZINK_GL_BUNDLE
    if manifest_kv.get("BUILD_ZINK_GL") == "1" or gl_dir.exists():
        gl_gallium = verify_zink_gl_payload(gl_dir)
        verify_zink_gl_bundle(zink_bundle, expected_gallium=gl_gallium)
    elif zink_bundle.exists():
        verify_zink_gl_bundle(zink_bundle)

    display_audio = payload / "optional" / DISPLAY_AUDIO_BUNDLE
    if display_audio.exists():
        verify_display_audio_driver(display_audio)

    vk_dir = payload / "optional" / "vulkan"
    if (
        manifest_kv.get("BUILD_VULKAN_LOADER") == "1"
        or (vk_dir / "libvulkan.1.dylib").exists()
        or (vk_dir / "garnet-mvk-bridge").exists()
    ):
        verify_vulkan_loader_payload(vk_dir)

    garnetctl_bin = payload / "garnetctl"
    if garnetctl_bin.exists():
        if not garnetctl_bin.is_file() or garnetctl_bin.stat().st_size == 0:
            raise IdentityError("payload garnetctl must be a non-empty regular file")
        if (garnetctl_bin.stat().st_mode & 0o111) == 0:
            raise IdentityError("payload garnetctl must be executable")

    idx = json.loads((payload / "variants/index.json").read_text(encoding="utf-8"))
    if idx.get("schema") != VARIANTS_SCHEMA:
        raise IdentityError("unexpected variants/index.json schema: {!r}".format(idx.get("schema")))
    if idx.get("defaultVariant") != default_lid:
        raise IdentityError("variants/index.json defaultVariant disagrees with MANIFEST DEFAULT_LAYOUT_ID")
    variants = idx.get("variants")
    if not isinstance(variants, list) or not variants:
        raise IdentityError("variants/index.json variants list is empty")
    seen_default = False
    seen_lids = set()
    seen_sids = set()
    for entry in variants:
        lid = entry.get("layoutId", "")
        sid = entry.get("shortId", "")
        if not re.fullmatch(r"[0-9a-f]{64}", lid) or sid != lid[:16]:
            raise IdentityError("invalid variant entry: {!r}".format(entry))
        _check_variant_metal_abi(entry, "variants/index.json entry {}".format(sid))
        if lid in seen_lids or sid in seen_sids:
            raise IdentityError("duplicate variant entry in variants/index.json: {}".format(lid))
        seen_lids.add(lid)
        seen_sids.add(sid)
        if lid == default_lid:
            seen_default = True
        accel_p = _safe_rel_path(payload, entry.get("accelBundleRelPath", ""))
        fp_p = _safe_rel_path(payload, entry.get("fingerprintRelPath", ""))
        verify_standalone_kext(accel_p, ACCEL_KEXT, ACCEL_ID, ACCEL_EXECUTABLE, "accel")
        _verify_fingerprint_doc(fp_p, expected_layout_id=lid)
    if not seen_default:
        raise IdentityError("defaultVariant {} not listed in variants/index.json".format(default_lid))

    recover_efi = payload / RECOVER_EFI_REL
    if recover_efi.exists():
        verify_pe32plus_efi(recover_efi)
        if manifest_kv.get("TRUST_ANCHOR_ENABLED", "0") == "1":
            recover_efi_sig = payload / (RECOVER_EFI_REL + ".p7s")
            if (
                recover_efi_sig.is_symlink()
                or not recover_efi_sig.is_file()
                or recover_efi_sig.stat().st_size == 0
            ):
                raise IdentityError(
                    "TRUST_ANCHOR_ENABLED=1 with {} requires non-empty regular file {}.p7s".format(
                        RECOVER_EFI_REL, RECOVER_EFI_REL
                    )
                )

    trust_enabled = manifest_kv.get("TRUST_ANCHOR_ENABLED", "0")
    anchor_kext = payload / "optional" / ANCHOR_INJECTOR_KEXT
    amfianchor_kext = payload / "optional" / AMFIANCHOR_KEXT
    env_allow_unbundled = os.environ.get("GARNET_ALLOW_UNBUNDLED_AMFIANCHOR", "0")
    if env_allow_unbundled not in ("0", "1", ""):
        raise IdentityError(
            "invalid GARNET_ALLOW_UNBUNDLED_AMFIANCHOR value: {!r}".format(env_allow_unbundled)
        )
    allow_unbundled_amfianchor = bool(getattr(args, "allow_unbundled_amfianchor", False)) or (
        env_allow_unbundled == "1"
    )
    amfianchor_bundled_out = "0"
    if trust_enabled == "1":
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        import make_anchor_injector  # noqa: E402

        try:
            anchor_kv = make_anchor_injector.verify_injector_bundle(
                anchor_kext,
                expected_bundle_id=ANCHOR_INJECTOR_ID,
                expected_anchor_id=ANCHOR_ID,
            )
        except make_anchor_injector.AnchorError as err:
            raise IdentityError("trust-anchor injector verification failed: {}".format(err)) from err
        if manifest_kv.get("TRUST_ANCHOR_ID") != ANCHOR_ID:
            raise IdentityError("MANIFEST.txt TRUST_ANCHOR_ID mismatch")
        if manifest_kv.get("TRUST_ANCHOR_SKID") != anchor_kv["anchor.skid"]:
            raise IdentityError("MANIFEST.txt TRUST_ANCHOR_SKID disagrees with GarnetAnchorInjector.kext")
        amfianchor_flag = manifest_kv.get("AMFIANCHOR_BUNDLED")
        if amfianchor_flag == "1":
            verify_amfianchor_kext(amfianchor_kext)
            amfianchor_bundled_out = "1"
        elif amfianchor_flag in ("0", None):
            if amfianchor_kext.exists():
                raise IdentityError(
                    "AMFIAnchor.kext present while AMFIANCHOR_BUNDLED={!r}".format(amfianchor_flag)
                )
            if not allow_unbundled_amfianchor:
                raise IdentityError(
                    "Release payload with TRUST_ANCHOR_ENABLED=1 requires AMFIANCHOR_BUNDLED=1 and optional/AMFIAnchor.kext "
                    "(pass --allow-unbundled-amfianchor or set GARNET_ALLOW_UNBUNDLED_AMFIANCHOR=1 for explicit dev/CI opt-out)"
                )
        else:
            raise IdentityError("invalid AMFIANCHOR_BUNDLED value: {!r}".format(amfianchor_flag))
    elif trust_enabled == "0":
        if anchor_kext.exists():
            raise IdentityError("GarnetAnchorInjector.kext present while TRUST_ANCHOR_ENABLED=0")
        if amfianchor_kext.exists():
            raise IdentityError("AMFIAnchor.kext present while TRUST_ANCHOR_ENABLED=0")
    else:
        raise IdentityError("invalid TRUST_ANCHOR_ENABLED value: {!r}".format(trust_enabled))

    va_flag = manifest_kv.get("VA_GVA_BUNDLED")
    va_bundle = payload / VADRIVER_REL
    if va_flag == "1":
        if not va_bundle.is_dir():
            raise IdentityError("VA_GVA_BUNDLED=1 requires {}".format(VADRIVER_REL))
        va_kv = verify_vadriver_bundle(va_bundle)
        if manifest_kv.get("VA_GVA_BUNDLE_ID") != VADRIVER_ID:
            raise IdentityError("MANIFEST.txt VA_GVA_BUNDLE_ID mismatch")
        if (
            "VA_GVA_EXECUTABLE_SHA256" in manifest_kv
            and manifest_kv["VA_GVA_EXECUTABLE_SHA256"] != va_kv["vadriver.executable_sha256"]
        ):
            raise IdentityError("MANIFEST.txt VA_GVA_EXECUTABLE_SHA256 disagrees with GarnetVADriver.bundle")
        if (
            "VA_GVA_INFO_SHA256" in manifest_kv
            and manifest_kv["VA_GVA_INFO_SHA256"] != va_kv["vadriver.info_plist_sha256"]
        ):
            raise IdentityError("MANIFEST.txt VA_GVA_INFO_SHA256 disagrees with GarnetVADriver.bundle")
        va_bundled_out = "1"
    elif va_flag == "0":
        if va_bundle.exists():
            raise IdentityError("GarnetVADriver.bundle present while VA_GVA_BUNDLED=0")
        va_bundled_out = "0"
    elif va_flag is None:
        if va_bundle.exists():
            verify_vadriver_bundle(va_bundle)
            va_bundled_out = "1"
        else:
            va_bundled_out = "0"
    else:
        raise IdentityError("invalid VA_GVA_BUNDLED value: {!r}".format(va_flag))

    print("release_payload.verified=true")
    print("release_payload.file_count={}".format(len(recorded)))
    print("release_payload.variant_count={}".format(len(variants)))
    print("release_payload.default_layout_id={}".format(default_lid))
    print("release_payload.trust_anchor_enabled={}".format(trust_enabled))
    print("release_payload.amfianchor_bundled={}".format(amfianchor_bundled_out))
    print("release_payload.va_gva_bundled={}".format(va_bundled_out))


def command_merge_variants(args):
    extra_dir = Path(args.extra_dir).resolve()
    payload = Path(args.payload).resolve()
    extra_variants_root = extra_dir / "variants"
    if extra_variants_root.is_symlink() or not extra_variants_root.is_dir():
        raise IdentityError(
            "extra variants directory missing variants/ subdirectory: {}".format(extra_dir)
        )
    for root_dir, dirnames, filenames in os.walk(extra_variants_root, followlinks=False):
        for name in dirnames + filenames:
            p = Path(root_dir) / name
            if p.is_symlink():
                raise IdentityError("extra variants directory must not contain symlinks: {}".format(p))

    payload_variants_root = payload / "variants"
    payload_index_path = payload_variants_root / "index.json"
    try:
        idx = json.loads(payload_index_path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        raise IdentityError("cannot read {}: {}".format(payload_index_path, error)) from error
    if idx.get("schema") != VARIANTS_SCHEMA:
        raise IdentityError("unexpected payload variants/index.json schema: {!r}".format(idx.get("schema")))
    default_lid = idx.get("defaultVariant", "")
    if not re.fullmatch(r"[0-9a-f]{64}", default_lid):
        raise IdentityError("invalid defaultVariant in {}".format(payload_index_path))

    variants_by_lid = {}
    short_to_lid = {}
    for item in idx.get("variants", []):
        lid = item.get("layoutId", "")
        sid = item.get("shortId", "")
        if not re.fullmatch(r"[0-9a-f]{64}", lid) or sid != lid[:16]:
            raise IdentityError("invalid payload variant entry: {!r}".format(item))
        _check_variant_metal_abi(item, "payload variant entry {}".format(sid))
        variants_by_lid[lid] = dict(item)
        short_to_lid[sid] = lid
    if default_lid not in variants_by_lid:
        raise IdentityError("payload defaultVariant {} missing from variants list".format(default_lid))

    extra_builds_by_lid = {}
    extra_index_path = extra_variants_root / "index.json"
    if extra_index_path.exists():
        if not extra_index_path.is_file():
            raise IdentityError("extra variants/index.json is not a regular file")
        try:
            extra_idx = json.loads(extra_index_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
            raise IdentityError("invalid {}: {}".format(extra_index_path, error)) from error
        if extra_idx.get("schema") != VARIANTS_SCHEMA:
            raise IdentityError("unexpected extra variants/index.json schema: {!r}".format(extra_idx.get("schema")))
        for item in extra_idx.get("variants", []):
            _check_variant_metal_abi(item, "extra variants/index.json entry {}".format(item.get("shortId", "")))
            lid = item.get("layoutId")
            builds = item.get("verifiedBuilds", [])
            if isinstance(lid, str) and isinstance(builds, list):
                extra_builds_by_lid[lid] = [b for b in builds if isinstance(b, str) and b]

    variant_dirs = []
    for child in sorted(extra_variants_root.iterdir()):
        if child.name == "index.json" and child.is_file():
            continue
        if not child.is_dir() or not re.fullmatch(r"[0-9a-f]{16}", child.name):
            raise IdentityError("unexpected entry in extra variants/: {}".format(child.name))
        variant_dirs.append(child)
    if not variant_dirs:
        raise IdentityError("no variant directories found under {}".format(extra_variants_root))

    added = 0
    merged_existing = 0
    for vdir in variant_dirs:
        children = {p.name for p in vdir.iterdir()}
        expected_children = {ACCEL_KEXT, "layout-fingerprint.json"}
        if children != expected_children:
            raise IdentityError(
                "extra variant {} must contain exactly {}, got {}".format(
                    vdir.name, sorted(expected_children), sorted(children)
                )
            )
        fp_path = vdir / "layout-fingerprint.json"
        kext_path = vdir / ACCEL_KEXT
        if not fp_path.is_file() or not kext_path.is_dir():
            raise IdentityError("invalid extra variant bundle layout under {}".format(vdir))
        fp = _verify_fingerprint_doc(fp_path)
        lid = fp["layoutId"]
        sid = fp["shortId"]
        if sid != vdir.name:
            raise IdentityError(
                "extra variant directory {} does not match fingerprint shortId {}".format(vdir.name, sid)
            )
        verify_standalone_kext(kext_path, ACCEL_KEXT, ACCEL_ID, ACCEL_EXECUTABLE, "accel")
        extra_builds = extra_builds_by_lid.get(lid, [])

        if lid in variants_by_lid:
            existing_builds = set(variants_by_lid[lid].get("verifiedBuilds", []))
            existing_builds.update(extra_builds)
            variants_by_lid[lid]["verifiedBuilds"] = sorted(existing_builds)
            merged_existing += 1
            continue

        if sid in short_to_lid:
            raise IdentityError(
                "extra variant shortId collision for {} ({} vs {})".format(sid, lid, short_to_lid[sid])
            )
        dest_dir = payload_variants_root / sid
        if dest_dir.exists():
            raise IdentityError("destination variant directory already exists: {}".format(dest_dir))
        dest_dir.mkdir(parents=True, exist_ok=False)
        shutil.copytree(kext_path, dest_dir / ACCEL_KEXT, symlinks=False)
        shutil.copy2(fp_path, dest_dir / "layout-fingerprint.json")
        variants_by_lid[lid] = {
            "layoutId": lid,
            "shortId": sid,
            "metalAbi": ACCEL_METAL_ABI,
            "accelBundleRelPath": "variants/{}/{}".format(sid, ACCEL_KEXT),
            "fingerprintRelPath": "variants/{}/layout-fingerprint.json".format(sid),
            "verifiedBuilds": sorted(set(extra_builds)),
        }
        short_to_lid[sid] = lid
        added += 1

    updated = {
        "schema": VARIANTS_SCHEMA,
        "defaultVariant": default_lid,
        "variants": [variants_by_lid[k] for k in sorted(variants_by_lid.keys())],
    }
    tmp_index = payload_index_path.with_name(".index.json.tmp.{}".format(os.getpid()))
    tmp_index.write_text(json.dumps(updated, indent=2, ensure_ascii=True) + "\n", encoding="utf-8")
    os.replace(tmp_index, payload_index_path)
    print("merged_variants.added={}".format(added))
    print("merged_variants.merged_existing={}".format(merged_existing))
    print("merged_variants.total={}".format(len(updated["variants"])))


def local_source_entry(repo, relative):
    path = os.path.join(os.fsencode(repo), relative)
    try:
        metadata = os.lstat(path)
    except FileNotFoundError:
        return "M", "000000", "-"
    except OSError as error:
        raise IdentityError(
            "cannot stat local source {}: {}".format(os.fsdecode(relative), error)
        ) from error
    if stat.S_ISLNK(metadata.st_mode):
        try:
            target = os.readlink(path)
        except OSError as error:
            raise IdentityError(
                "cannot read symlink {}: {}".format(os.fsdecode(relative), error)
            ) from error
        return "L", "120000", sha256_bytes(target)
    if stat.S_ISREG(metadata.st_mode):
        mode = "100755" if metadata.st_mode & 0o111 else "100644"
        try:
            return "F", mode, sha256_file(Path(os.fsdecode(path)))
        except OSError as error:
            raise IdentityError(
                "cannot hash local source {}: {}".format(os.fsdecode(relative), error)
            ) from error
    raise IdentityError(
        "unsupported local source type: {}".format(os.fsdecode(relative))
    )


def command_local_source(args):
    repo = Path(args.repo).resolve()
    if not repo.is_dir():
        raise IdentityError("repository is not a directory: {}".format(repo))
    top = Path(git_output(["rev-parse", "--show-toplevel"], repo)).resolve()
    if top != repo:
        raise IdentityError("local source is not the repository root: {}".format(repo))

    tracked = {
        path
        for path in run_git_bytes(
            ["ls-files", "-z", "--cached"], repo
        ).split(b"\0")
        if path
    }
    untracked = {
        path
        for path in run_git_bytes(
            ["ls-files", "-z", "--others", "--exclude-standard"], repo
        ).split(b"\0")
        if path
    }
    ignored_inputs = set()
    for relative_root in IGNORED_INPUT_ROOTS:
        root = repo / relative_root
        if not root.is_dir():
            continue
        for path in root.rglob("*"):
            if path.is_file() or path.is_symlink():
                ignored_inputs.add(os.fsencode(str(path.relative_to(repo))))
    ignored_inputs -= tracked
    ignored_inputs -= untracked
    output = Path(args.output).resolve()
    try:
        output_relative = os.fsencode(str(output.relative_to(repo)))
    except ValueError:
        output_relative = None
    if output_relative is not None:
        tracked.discard(output_relative)
        untracked.discard(output_relative)
        ignored_inputs.discard(output_relative)

    entries = []
    deps_lock_sha256 = None
    for relative in sorted(tracked | untracked | ignored_inputs):
        entry_type, mode, digest = local_source_entry(repo, relative)
        path_text = os.fsdecode(relative)
        line = "{}\t{}\t{}\t{}\n".format(
            entry_type, mode, digest, json.dumps(path_text, ensure_ascii=True)
        )
        entries.append(line)
        if path_text == "deps/deps.lock" and entry_type == "F":
            deps_lock_sha256 = digest

    if deps_lock_sha256 is None:
        raise IdentityError("missing regular dependency lockfile: deps/deps.lock")
    canonical = "".join(entries)
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(
        "# RDNA4 local source snapshot v1\n"
        "# scope=git-tracked+untracked-nonignored+declared-ignored-inputs; "
        "generated build outputs excluded\n"
        "# fields=type<TAB>mode<TAB>sha256<TAB>path-json\n"
        + canonical,
        encoding="utf-8",
    )
    values = {
        "local_source.scope": "git-tracked+untracked-nonignored+declared-ignored-inputs",
        "local_source.digest": sha256_bytes(canonical.encode("utf-8")),
        "local_source.file_count": str(len(entries)),
        "local_source.tracked_count": str(len(tracked)),
        "local_source.untracked_count": str(len(untracked)),
        "local_source.ignored_input_count": str(len(ignored_inputs)),
        "local_source.deps_lock_sha256": deps_lock_sha256,
        "local_source.sidecar": output.name,
    }
    for key, value in values.items():
        print("{}={}".format(key, value))


def command_garnet_abi(args):
    if not (0 <= args.uc <= 0xFFFFFFFF):
        raise IdentityError(f"invalid --uc value: {args.uc}")
    if not (0 <= args.native_major <= 0xFFFF):
        raise IdentityError(f"invalid --native-major value: {args.native_major}")
    if not (0 <= args.native_min_minor <= 0xFFFF):
        raise IdentityError(f"invalid --native-min-minor value: {args.native_min_minor}")
    uuid_str = args.build_uuid
    if not re.fullmatch(r"[0-9a-f]{32}", uuid_str):
        raise IdentityError(f"--build-uuid must be 32 lowercase hex characters: {uuid_str!r}")
    payload = struct.pack(
        "<4sHHIHH16s",
        b"GRNA",
        1,
        0,
        args.uc,
        args.native_major,
        args.native_min_minor,
        bytes.fromhex(uuid_str),
    )
    if len(payload) != 32:
        raise IdentityError(f"internal error: packed garnet-abi length {len(payload)} != 32")
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(payload)
    os.chmod(out_path, 0o644)
    verify = out_path.read_bytes()
    if len(verify) != 32 or verify[:4] != b"GRNA":
        raise IdentityError(f"garnet-abi verification failed for {out_path}")
    print(f"garnet_abi.path={out_path}")
    print(f"garnet_abi.size={len(verify)}")
    print(f"garnet_abi.sha256={hashlib.sha256(verify).hexdigest()}")


def build_parser():
    parser = argparse.ArgumentParser(
        description="Verify standalone Garnet build outputs and local source inputs."
    )
    subparsers = parser.add_subparsers(dest="command")
    subparsers.required = True

    garnet = subparsers.add_parser("garnet")
    garnet.add_argument("kext")
    garnet.set_defaults(func=command_garnet)

    accel = subparsers.add_parser("accel")
    accel.add_argument("kext")
    accel.set_defaults(func=command_accel)

    pcibarcompat = subparsers.add_parser("pcibarcompat")
    pcibarcompat.add_argument("kext")
    pcibarcompat.set_defaults(func=command_pcibarcompat)

    amfianchor = subparsers.add_parser("amfianchor")
    amfianchor.add_argument("kext")
    amfianchor.set_defaults(func=command_amfianchor)

    vadriver = subparsers.add_parser("vadriver")
    vadriver.add_argument("bundle")
    vadriver.set_defaults(func=command_vadriver)

    input_identity = subparsers.add_parser("input")
    input_identity.add_argument("label")
    input_identity.add_argument("path")
    input_identity.add_argument("--exclude", action="append", default=[])
    input_identity.set_defaults(func=command_input)

    manifest = subparsers.add_parser("manifest")
    manifest.add_argument("--garnet-identity", required=True)
    manifest.add_argument("--accel-identity", required=True)
    manifest.add_argument("--pcibarcompat-identity")
    manifest.add_argument("--trust-anchor-identity")
    manifest.add_argument("--amfianchor-bundled", default="0")
    manifest.add_argument("--vadriver-identity")
    manifest.add_argument("--release-mode", default="0")
    manifest.add_argument("--target-silicon", default="")
    manifest.add_argument("--target-pci-ids", default="")
    manifest.add_argument("--default-layout-id", default="")
    manifest.add_argument("--amd-firmware-license", default="")
    manifest.add_argument("--default-accel-variant-path", default="")
    manifest.set_defaults(func=command_manifest)

    verify_rel = subparsers.add_parser("verify-release-payload")
    verify_rel.add_argument("payload")
    verify_rel.add_argument(
        "--allow-unbundled-amfianchor",
        action="store_true",
        default=False,
        help="Allow TRUST_ANCHOR_ENABLED=1 release payload without bundled AMFIAnchor.kext (dev/CI opt-out).",
    )
    verify_rel.set_defaults(func=command_verify_release_payload)

    merge_var = subparsers.add_parser("merge-variants")
    merge_var.add_argument("--extra-dir", required=True)
    merge_var.add_argument("--payload", required=True)
    merge_var.set_defaults(func=command_merge_variants)

    local_source = subparsers.add_parser("local-source")
    local_source.add_argument("--repo", required=True)
    local_source.add_argument("--output", required=True)
    local_source.set_defaults(func=command_local_source)

    garnet_abi = subparsers.add_parser("garnet-abi")
    garnet_abi.add_argument("--uc", type=int, required=True)
    garnet_abi.add_argument("--native-major", type=int, required=True)
    garnet_abi.add_argument("--native-min-minor", type=int, required=True)
    garnet_abi.add_argument("--build-uuid", required=True)
    garnet_abi.add_argument("--out", required=True)
    garnet_abi.set_defaults(func=command_garnet_abi)
    return parser


def main():
    args = build_parser().parse_args()
    try:
        args.func(args)
    except IdentityError as error:
        print("build_identity.py: {}".format(error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
