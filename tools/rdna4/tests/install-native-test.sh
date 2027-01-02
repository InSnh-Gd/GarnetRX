#!/bin/bash
# Integration coverage for the Garnet delivery scripts, including macOS Bash 3.2.
# Target commands are stubs and all writes stay below one scratch root; no kext is installed/loaded.
set -euo pipefail
if [ "${1:-}" = --help ]; then
    printf 'Usage: bash install-native-test.sh\n'
    printf 'Tests install/uninstall preflight, migration and rollback on scratch roots.\n'
    exit 0
fi
[ "$#" -eq 0 ] || exit 64
source_dir=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$source_dir/../../.." && pwd)
if [ -z "${TMPDIR:-}" ]; then
    TMPDIR="$repo/temp/scratch"
    mkdir -p "$TMPDIR"
    export TMPDIR
fi
work=$(mktemp -d "${TMPDIR%/}/garnet-install-test.XXXXXXXX")
work=$(cd "$work" && pwd -P)
if [ "${RDNA4_KEEP_TEST_WORK:-0}" = 1 ]; then
    printf 'TEST_WORK=%s\n' "$work"
else
    trap 'rm -rf "$work"' EXIT
fi
mkdir "$work/bin"
for name in uname id sw_vers sysctl plutil codesign kmutil launchctl chown sync nm; do
    cp "$source_dir/deploy-stub.sh" "$work/bin/$name"
    chmod 700 "$work/bin/$name"
done
cat > "$work/bin/nvram" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
printf 'nvram %s\n' "$*" >> "$RDNA4_DEPLOY_TEST_TRACE"
state="${RDNA4_DEPLOY_TEST_TRACE}.nvram-state"
init_marker="${state}.init"
if [ ! -f "$init_marker" ]; then
    : > "$state"
    if [ -n "${RDNA4_DEPLOY_TEST_NVRAM_INITIAL:-}" ]; then
        printf '%s\n' "$RDNA4_DEPLOY_TEST_NVRAM_INITIAL" > "$state"
    fi
    : > "$init_marker"
fi
if [ "${1:-}" = "-d" ]; then
    key=${2:-}
    if [ "${RDNA4_DEPLOY_STUB_FAIL:-}" = nvram ]; then
        printf 'nvram: Error deleting variable - %s\n' "$key" >&2
        exit 1
    fi
    grep -Fv "${key}"$'\t' "$state" > "$state.next" || :
    mv "$state.next" "$state"
    exit 0
fi
case "${1:-}" in
    *=*)
        if [ "${RDNA4_DEPLOY_STUB_FAIL:-}" = nvram ]; then
            printf 'nvram: Error setting variable - %s\n' "${1:-}" >&2
            exit 1
        fi
        if [ "${RDNA4_DEPLOY_STUB_FAIL:-}" != nvram-write-noop ]; then
            key=${1%%=*}
            val=${1#*=}
            grep -Fv "${key}"$'\t' "$state" > "$state.next" || :
            printf '%s\t%s\n' "$key" "$val" >> "$state.next"
            mv "$state.next" "$state"
        fi
        exit 0
        ;;
    *)
        key=${1:-}
        if grep -Fm1 "^${key}"$'\t' "$state" >/dev/null 2>&1; then
            :
        fi
        match=$(awk -F'\t' -v k="$key" '$1 == k { print $0; found=1; exit } END { if (!found) exit 1 }' "$state" 2>/dev/null) || {
            printf 'nvram: Error getting variable - %s\n' "$key" >&2
            exit 1
        }
        printf '%s\n' "$match"
        exit 0
        ;;
esac
SH
chmod 700 "$work/bin/nvram"
cp "$source_dir/plistbuddy-stub.py" "$work/bin/PlistBuddy"
chmod 700 "$work/bin/PlistBuddy"
export PATH="$work/bin:$PATH"
export RDNA4_PLISTBUDDY="$work/bin/PlistBuddy"
guid=7C436110-AB2A-4BBB-A880-FE41995C9F82
unset RDNA4_DEPLOY_STUB_FAIL RDNA4_DEPLOY_TEST_VMM RDNA4_DEPLOY_TEST_LOADED_JOBS \
    RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD \
    RDNA4_DEPLOY_TEST_CPU_FEATURES RDNA4_DEPLOY_TEST_CPU_LEAF7 \
    RDNA4_DEPLOY_TEST_CPU_EXT RDNA4_DEPLOY_TEST_HW_OPT_FAIL GARNET_OPT_BASELINE

cat > "$work/check.py" <<'PY'
import fnmatch
import hashlib
import os
from pathlib import Path
import plistlib
import re
import shutil
import sys
import tarfile

mode, base_arg = sys.argv[1], Path(sys.argv[2]).resolve()
root, payload = base_arg / "root", base_arg / "payload"
esp = root / "ESP/EFI/OC"
config_path = esp / "config.plist"
guid = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
support = root / "Library/Application Support/Garnet/native"
backups_root = root / "Library/Application Support/Garnet/backups"
aux = root / "Library/KernelCollections/AuxiliaryKernelExtensions.kc"

garnet = "Garnet.kext"
garnet_id = "org.garnet.driver"
accel = "GarnetAccel.kext"
accel_id = "org.garnet.accel"
metal = "GarnetMetal.bundle"
metal_id = "org.garnet.metal"

old_fb = "RDNA4FB.kext"
old_fb_id = "com.hackintosh.RDNA4FB"
old_bringup = "RDNA4Bringup.kext"
old_bringup_id = "com.rdna4.bringup"
old_accel = "RDNA4Accel.kext"
old_accel_id = "com.rdna4.accelprobe"
lilu_id = "as.vit9696.Lilu"

installed_paths = [
    "Library/Extensions/Garnet.kext",
    "Library/Extensions/GarnetAccel.kext",
    "Library/GPUBundles/GarnetMetal.bundle",
    "Library/Application Support/Garnet/native/native-bundle-check",
    "Library/Application Support/Garnet/native/mtlprobe-direct",
    "Library/Application Support/Garnet/native/garnettest",
    "Library/Application Support/Garnet/native/profile",
]
legacy_paths = [
    "Library/LaunchDaemons/com.garnet.native.plist",
    "Library/LaunchDaemons/com.garnet.native-translate.plist",
    "Library/Application Support/Garnet/native/activate-native.sh",
    "Library/Application Support/Garnet/native/publish-metal",
    "Library/Application Support/Garnet/native/native-translate",
    "Library/LaunchDaemons/com.navi44.native.plist",
    "Library/LaunchDaemons/com.navi44.translate.plist",
    "Library/LaunchDaemons/com.navi48.translate.plist",
    "Library/LaunchDaemons/com.rdna4.translate.plist",
    "Library/LaunchDaemons/com.rdna4.native.plist",
    "Library/LaunchDaemons/com.rdna4.native-translate.plist",
    "Library/Extensions/Navi48Accel.kext",
    "Library/Extensions/Navi48Bringup.kext",
    "Library/GPUBundles/Navi48Metal.bundle",
    "Library/Extensions/RDNA4Accel.kext",
    "Library/Extensions/RDNA4Bringup.kext",
    "Library/Extensions/RDNA4FB.kext",
    "Library/GPUBundles/RDNA4Metal.bundle",
    "usr/local/navi48",
    "usr/local/rdna4",
    "Library/Application Support/Navi44/native",
    "Library/Application Support/RDNA4/native",
]
caches = [
    "private/tmp/n48m",
    "private/tmp/n48m-headless-no",
    "private/var/tmp/n48m-spv",
    "private/tmp/garnet-translate.sock",
    "private/tmp/rdna4m",
]


def dump(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(plistlib.dumps(data))


def load(path):
    return plistlib.loads(path.read_bytes())


def kext(path, identifier, executable, version="0.0.1", libraries=None):
    info = {
        "CFBundleIdentifier": identifier,
        "CFBundleExecutable": executable,
        "CFBundleVersion": version,
    }
    if libraries:
        info["OSBundleLibraries"] = libraries
    dump(path / "Contents/Info.plist", info)
    binary = path / "Contents/MacOS" / executable
    binary.parent.mkdir(parents=True, exist_ok=True)
    binary.write_text(identifier + "-fixture\n")
    return binary


def entry(name, enabled=True):
    executable = Path(name).stem
    return {
        "BundlePath": name,
        "Enabled": enabled,
        "ExecutablePath": "Contents/MacOS/" + executable,
        "PlistPath": "Contents/Info.plist",
    }


def config_entries():
    return load(config_path)["Kernel"]["Add"]


def by_name(entries, name):
    return [item for item in entries if item["BundlePath"] == name]


def aux_ids():
    return {item["CFBundleIdentifier"]: item["_PrelinkBundlePath"]
            for item in load(aux)["_PrelinkInfoDictionary"]}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def assert_mode(path, expected):
    actual = path.stat().st_mode & 0o7777
    assert actual == expected, f"{path.relative_to(root)}: mode {actual:04o}, expected {expected:04o}"


def write_checksums(payload_dir):
    files = sorted(path for path in payload_dir.rglob("*")
                   if path.is_file() and path.name != "SHA256SUMS")
    with (payload_dir / "SHA256SUMS").open("w") as stream:
        for path in files:
            stream.write(f"{sha(path)}  ./{path.relative_to(payload_dir).as_posix()}\n")


def write_manifest(payload_dir, garnet_standalone="true", accel_standalone="true", fmt="garnet-delivery-v1"):
    manifest = payload_dir / "MANIFEST.txt"
    manifest.write_text(
        f"FORMAT={fmt}\n"
        "# generated by the Garnet build delivery script\n"
        f"GARNET_BUNDLE_ID={garnet_id}\n"
        "GARNET_VERSION=0.0.673\n"
        f"GARNET_EXECUTABLE_SHA256={sha(payload_dir / garnet / 'Contents/MacOS/Garnet')}\n"
        f"GARNET_INFO_SHA256={sha(payload_dir / garnet / 'Contents/Info.plist')}\n"
        f"GARNET_STANDALONE={garnet_standalone}\n"
        f"ACCEL_BUNDLE_ID={accel_id}\n"
        "ACCEL_VERSION=0.0.8\n"
        f"ACCEL_EXECUTABLE_SHA256={sha(payload_dir / accel / 'Contents/MacOS/GarnetAccel')}\n"
        f"ACCEL_INFO_SHA256={sha(payload_dir / accel / 'Contents/Info.plist')}\n"
        f"ACCEL_STANDALONE={accel_standalone}\n"
        "UPSTREAM_COMMIT=fixture\n"
    )


def _path_excluded(rel, excludes):
    for item in excludes:
        if rel == item or rel.startswith(item + "/") or fnmatch.fnmatch(rel, item):
            return True
        if "*" in item or "?" in item:
            parts = rel.split("/")
            for i in range(1, len(parts)):
                if fnmatch.fnmatch("/".join(parts[:i]), item):
                    return True
    return False


def snapshot(excludes=(), metadata=False):
    rows = []
    for path in sorted(root.rglob("*")):
        rel = path.relative_to(root).as_posix()
        if _path_excluded(rel, excludes):
            continue
        digest = sha(path) if path.is_file() else "-"
        info = path.lstat()
        row = f"{rel}\t{info.st_mode:o}\t{digest}"
        if metadata:
            row += f"\t{info.st_uid}\t{info.st_gid}\t{info.st_mtime_ns}"
        rows.append(row)
    return "\n".join(rows) + "\n"


def protected_signature():
    rows = []
    for base in (
            esp / "Kexts/Lilu.kext",
            esp / "Kexts/WhateverGreen.kext",
            root / "Library/Extensions/Foreign.kext"):
        if not base.exists():
            continue
        for path in [base, *sorted(base.rglob("*"))]:
            info = path.lstat()
            if path.is_symlink():
                digest = "link:" + os.readlink(path)
            elif path.is_file():
                digest = sha(path)
            else:
                digest = "-"
            rows.append(
                f"{path.relative_to(root).as_posix()}\t{info.st_mode:o}\t"
                f"{info.st_uid}\t{info.st_gid}\t{info.st_mtime_ns}\t{digest}")
    return "\n".join(rows) + "\n"


def fixture():
    for rel in ("private/tmp", "private/var/tmp", "Library/Extensions",
                "Library/LaunchDaemons", "Library/KernelCollections"):
        (root / rel).mkdir(parents=True, exist_ok=True)
    payload.mkdir(parents=True)
    for name in ("install-native.sh", "uninstall-native.sh", "deploy-common.sh"):
        shutil.copy2(Path(sys.argv[3]) / name, payload / name)
    for name in ("native-bundle-check",
                 "mtlprobe-direct", "garnettest"):
        path = payload / name
        path.write_text("#!/bin/sh\nexit 0\n")
        path.chmod(0o755)

    kext(payload / garnet, garnet_id, "Garnet", "0.0.673",
         {"com.apple.iokit.IOPCIFamily": "2.9"})
    kext(payload / accel, accel_id, "GarnetAccel", "0.0.8",
         {"com.apple.iokit.IOAcceleratorFamily2": "400.0"})
    bundle = base_arg / metal
    kext(bundle, metal_id, "GarnetMetal", "43")
    (bundle / "fixture").write_text("metal fixture\n")
    with tarfile.open(payload / (metal + ".tar"), "w") as archive:
        archive.add(bundle, arcname=bundle.name)

    esp.mkdir(parents=True)
    (esp / "OpenCore.efi").write_text("OpenCore fixture\n")
    lilu = esp / "Kexts/Lilu.kext"
    lilu_bin = kext(lilu, lilu_id, "Lilu", "1.7.2")
    kext(esp / "Kexts/WhateverGreen.kext", "as.vit9696.WhateverGreen",
         "WhateverGreen", "1.6.9")
    kext(esp / "Kexts" / old_fb, old_fb_id, "RDNA4FB")
    kext(esp / "Kexts" / old_bringup, old_bringup_id, "RDNA4Bringup")
    kext(esp / "Kexts/Navi48Bringup.kext", "com.navi48.bringup", "Navi48Bringup")

    entries = [
        entry("WhateverGreen.kext"),
        entry("Lilu.kext"),
        entry(garnet, False),
        entry(old_bringup),
        entry(old_fb),
        entry(accel),
        entry(old_accel),
    ]
    dump(config_path, {
        "Kernel": {"Add": entries},
        "NVRAM": {
            "Add": {guid: {
                "boot-args": "-v keepsyms=1 npci=0x2000 navi48bringup=1 navi48-stage=17 navi48-apps-all=1 rdna4-apps-all=1 amfi=0x80",
                "csr-active-config": b"\0\0\0\0",
            }},
            "Delete": {guid: []},
        },
    })

    kext(root / "Library/Extensions" / old_fb, old_fb_id, "RDNA4FB")
    kext(root / "Library/Extensions" / old_bringup, old_bringup_id, "RDNA4Bringup")
    kext(root / "Library/Extensions" / old_accel, old_accel_id, "RDNA4Accel")
    kext(root / "Library/Extensions/Navi48Bringup.kext", "com.navi48.bringup", "Navi48Bringup")
    kext(root / "Library/Extensions/Navi48Accel.kext", "com.navi48.accelprobe", "Navi48Accel")
    kext(root / "Library/GPUBundles/Navi48Metal.bundle", "com.navi48.metal", "Navi48Metal")
    kext(root / "Library/GPUBundles/RDNA4Metal.bundle", "com.rdna4.metal", "RDNA4Metal")
    foreign = root / "Library/Extensions/Foreign.kext"
    kext(foreign, "com.example.foreign", "Foreign")
    aux_residual = esp / "Kexts" / garnet
    dump(aux, {"_PrelinkInfoDictionary": [
        {"CFBundleIdentifier": identifier, "_PrelinkBundlePath": str(path)}
        for identifier, path in (
            ("com.navi48.accelprobe", root / "Library/Extensions/Navi48Accel.kext"),
            (old_fb_id, root / "Library/Extensions" / old_fb),
            (old_bringup_id, root / "Library/Extensions" / old_bringup),
            (old_accel_id, root / "Library/Extensions" / old_accel),
            (garnet_id, aux_residual),
            ("com.example.foreign", foreign),
        )
    ]})

    for rel in legacy_paths:
        path = root / rel
        if path.exists():
            continue
        if rel.endswith(".plist"):
            dump(path, {"Label": path.stem})
        elif rel.endswith(("rdna4test", "activate-native.sh", "publish-metal", "native-translate")):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("old userspace fixture\n")
            path.chmod(0o755)
        else:
            path.mkdir(parents=True)
            (path / "x").write_text("legacy fixture\n")
    for rel in caches:
        (root / rel).mkdir(parents=True)
    (root / "private/tmp/n48m/1").mkdir()
    (root / "private/tmp/n48m/1/a.air").write_text("cache\n")

    for name in ("com.garnet.native.plist", "com.garnet.native-translate.plist"):
        dump(root / "Library/LaunchDaemons" / name, {"Label": Path(name).stem})
    support.mkdir(parents=True, exist_ok=True)
    for name in ("activate-native.sh", "native-bundle-check", "publish-metal",
                 "mtlprobe-direct", "garnettest", "native-translate"):
        path = support / name
        path.write_text("old userspace fixture\n")
        path.chmod(0o755)
    (support / "profile").write_text("native\n")
    (root / "Library/Logs/GarnetTranslate").mkdir(parents=True)
    (root / "Library/Logs/GarnetTranslate/translate.stdout").write_text("old stdout\n")
    (root / "Library/Logs/GarnetTranslate/translate.stderr").write_text("old stderr\n")
    hw_bak = root / "Library/Application Support/RDNA4/hardware-test/backups/20261125T000000Z"
    hw_bak.mkdir(parents=True, exist_ok=True)
    (hw_bak / "sentinel.txt").write_text("preserve-hardware-test-backup\n")

    write_manifest(payload)
    write_checksums(payload)

    shutil.copy2(config_path, base_arg / "config-before.plist")
    shutil.copy2(aux, base_arg / "aux-before.kc")
    (base_arg / "lilu-before.sha").write_text(sha(lilu_bin) + "\n")
    (base_arg / "protected-before").write_text(protected_signature())


if mode == "fixture":
    fixture()
elif mode == "snapshot":
    sys.stdout.write(snapshot(
        metadata=os.environ.get("RDNA4_TEST_SNAPSHOT_METADATA") == "1"))
elif mode == "rollback":
    expected = (base_arg / "before").read_text()
    excludes = [item for item in sys.argv[3:] if item]
    actual = snapshot(excludes)
    if actual != expected:
        import difflib
        sys.stdout.writelines(difflib.unified_diff(
            expected.splitlines(True), actual.splitlines(True),
            fromfile="before", tofile="after"))
        sys.exit(1)
elif mode == "check-plan":
    text = (base_arg / "output").read_text()
    assert "PREFLIGHT PASS profile=native " in text
    boot = next(line[10:] for line in text.splitlines() if line.startswith("BOOT_ARGS="))
    tokens = boot.split()
    assert "amfi=0x80" in tokens, boot
    for forbidden in ("garnet", "navi48", "rdna4"):
        assert not any(token.startswith(forbidden) for token in tokens), (forbidden, boot)
    assert "KERNEL_REMOVE=Garnet.kext" in text
    assert "AUTOMATIC_ACTIVATION=iokit-boot" in text
    assert "CHANGES_TARGET=no" in text
    assert "AUX_KEEP=Garnet.kext GarnetAccel.kext" in text
    assert "AUX_REMOVE=" + garnet_id in text
    assert "AUX_REMOVE=" + old_fb_id in text
    assert "AUX_REMOVE=" + old_bringup_id in text
    assert "LEGACY_REMOVE=" + str(esp / "Kexts" / old_fb) in text
    assert "LEGACY_REMOVE=" + str(esp / "Kexts" / old_bringup) in text
elif mode == "installed":
    installed_manifest = root / "Library/Application Support/Garnet/native/MANIFEST.txt"
    assert installed_manifest.read_bytes() == (payload / "MANIFEST.txt").read_bytes()
    assert_mode(installed_manifest, 0o644)
    lilu_required = sys.argv[3] if len(sys.argv) > 3 else "with-lilu"
    config = load(config_path)
    entries = config["Kernel"]["Add"]
    before = load(base_arg / "config-before.plist")["Kernel"]["Add"]
    whatever = by_name(entries, "WhateverGreen.kext")
    assert len(whatever) == 1 and whatever[0] == by_name(before, "WhateverGreen.kext")[0]
    if lilu_required == "with-lilu":
        lilu = by_name(entries, "Lilu.kext")
        assert len(lilu) == 1 and lilu[0] == by_name(before, "Lilu.kext")[0]
        assert protected_signature() == (base_arg / "protected-before").read_text()
        assert sha(esp / "Kexts/Lilu.kext/Contents/MacOS/Lilu") == \
            (base_arg / "lilu-before.sha").read_text().strip()
    assert not by_name(entries, garnet)
    assert not by_name(entries, old_fb)
    bringup = by_name(entries, old_bringup)
    assert len(bringup) == 1 and bringup[0]["Enabled"] is False
    accel_entries = by_name(entries, accel)
    assert len(accel_entries) == 1 and accel_entries[0]["Enabled"] is False
    old_accel_entries = by_name(entries, old_accel)
    assert len(old_accel_entries) == 1 and old_accel_entries[0]["Enabled"] is False
    tokens = config["NVRAM"]["Add"][guid]["boot-args"].split()
    assert "amfi=0x80" in tokens, tokens
    for forbidden in ("garnet", "navi48", "rdna4"):
        assert not any(token.startswith(forbidden) for token in tokens), (forbidden, tokens)
    assert config["NVRAM"]["Add"][guid]["csr-active-config"] == b"\x03\x00\x00\x00"
    assert {"boot-args", "csr-active-config"} <= set(config["NVRAM"]["Delete"][guid])
    for rel in installed_paths:
        assert (root / rel).exists(), ("missing installed path", rel)
    assert not (root / "Library/LaunchDaemons/com.garnet.native.plist").exists()
    assert not (root / "Library/LaunchDaemons/com.garnet.native-translate.plist").exists()
    assert not (root / "Library/Application Support/Garnet/native/activate-native.sh").exists()
    assert not (root / "Library/Application Support/Garnet/native/publish-metal").exists()
    assert not (root / "Library/Application Support/Garnet/native/native-translate").exists()
    assert not (root / "private/tmp/garnet-translate.sock").exists()
    assert support.stat().st_mode & 0o777 == 0o755
    assert support.parent.stat().st_mode & 0o777 == 0o755, "nobody cannot traverse the support parent"
    assert (root / "Library/Logs/Garnet").stat().st_mode & 0o777 == 0o755
    assert (root / "Library/Logs/GarnetTranslate").stat().st_mode & 0o777 == 0o755
    assert (root / "private/tmp/garnet-xlate").stat().st_mode & 0o1777 == 0o1777
    assert (root / "private/var/tmp/garnet-spv").stat().st_mode & 0o777 == 0o755
    assert (root / "Library/Application Support/RDNA4/hardware-test/backups/20261125T000000Z/sentinel.txt").read_text() == "preserve-hardware-test-backup\n"
    for gone in (esp / "Kexts" / garnet, esp / "Kexts" / old_fb,
                 esp / "Kexts" / old_bringup, esp / "Kexts/Navi48Bringup.kext"):
        assert not gone.exists(), ("should be removed", gone)
    assert (support / "profile").read_text() == "native\n"
    for rel in legacy_paths + caches:
        assert not (root / rel).exists(), ("legacy remains", rel)
    ids = aux_ids()
    assert set(ids) == {garnet_id, accel_id, "com.example.foreign"}, ids
    assert (root / "Library/Extensions/Foreign.kext/Contents/Info.plist").is_file()
    backup, = backups_root.glob("install.*")
    assert (backup / "config-before.plist").read_bytes() == (base_arg / "config-before.plist").read_bytes()
    assert (backup / "AuxiliaryKernelExtensions.kc").read_bytes() == (base_arg / "aux-before.kc").read_bytes()
    assert any(path.name.endswith("-" + old_fb) for path in backup.rglob("*"))
    trace = (base_arg / "trace").read_text()
    assert "launchctl bootout system/com.garnet.native" in trace
    assert "launchctl bootout system/com.garnet.native-translate" in trace
elif mode == "uninstall-plan":
    text = (base_arg / "output").read_text()
    for rel in installed_paths:
        assert "REMOVE=" + str(root / rel) in text, rel
    assert "KERNEL_REMOVE=Garnet.kext" in text
    assert "KERNEL_DISABLE=GarnetAccel.kext" in text
    assert "CHANGES_TARGET=no" in text
elif mode == "uninstalled":
    config = load(config_path)
    entries = config["Kernel"]["Add"]
    assert not by_name(entries, garnet)
    assert not by_name(entries, old_fb)
    assert by_name(entries, "Lilu.kext")
    assert by_name(entries, "WhateverGreen.kext")
    assert by_name(entries, old_bringup)[0]["Enabled"] is False
    assert by_name(entries, accel)[0]["Enabled"] is False
    assert config["NVRAM"]["Add"][guid]["boot-args"].split() == [
        "-v", "keepsyms=1", "npci=0x2000"]
    for rel in installed_paths:
        assert not (root / rel).exists(), ("uninstall left path", rel)
    assert (esp / "Kexts/Lilu.kext").is_dir()
    assert (esp / "Kexts/WhateverGreen.kext").is_dir()
    assert (root / "Library/Extensions/Foreign.kext").is_dir()
    assert set(aux_ids()) == {"com.example.foreign"}
    assert (root / "Library/Application Support/RDNA4/hardware-test/backups/20261125T000000Z/sentinel.txt").read_text() == "preserve-hardware-test-backup\n"
    backup, = backups_root.glob("uninstall.*")
    assert any(path.name.endswith("-" + garnet) for path in backup.rglob("*"))
    assert any(path.name.endswith("-" + accel) for path in backup.rglob("*"))
    assert sha(esp / "Kexts/Lilu.kext/Contents/MacOS/Lilu") == \
        (base_arg / "lilu-before.sha").read_text().strip()
    assert protected_signature() == (base_arg / "protected-before").read_text()
elif mode == "legacy-only":
    config = load(config_path)
    entries = config["Kernel"]["Add"]
    assert not by_name(entries, garnet)
    assert not by_name(entries, old_fb)
    assert config["NVRAM"]["Add"][guid]["boot-args"] == "-v garnet=1 garnet-stage=17 garnet-metal=1"
    for rel in legacy_paths + caches:
        assert not (root / rel).exists(), ("legacy remains", rel)
    backup, = backups_root.glob("uninstall.*")
    assert (backup / "config-before.plist").is_file()
elif mode == "foreign-current":
    component = sys.argv[3]
    targets = {
        "garnet": (esp / "Kexts/Garnet.kext", "Garnet"),
        "residual-garnet": (root / "Library/Extensions/Garnet.kext", "Garnet"),
        "accel": (root / "Library/Extensions/GarnetAccel.kext", "GarnetAccel"),
        "metal": (root / "Library/GPUBundles/GarnetMetal.bundle", "GarnetMetal"),
        "vadriver": (root / "Library/GPUBundles/GarnetVADriver.bundle", "GarnetVADriver"),
        "esp-old-bringup": (esp / "Kexts/RDNA4Bringup.kext", "RDNA4Bringup"),
        "esp-old-fb": (esp / "Kexts/RDNA4FB.kext", "RDNA4FB"),
        "esp-navi48-bringup": (esp / "Kexts/Navi48Bringup.kext", "Navi48Bringup"),
    }
    bundle, executable = targets[component]
    shutil.rmtree(bundle, ignore_errors=True)
    kext(bundle, "com.example.foreign", executable)
elif mode == "add-payload-vadriver":
    ver = sys.argv[3] if len(sys.argv) > 3 else "0.2.1"
    va = payload / "optional/GarnetVADriver.bundle"
    shutil.rmtree(va, ignore_errors=True)
    exe = kext(va, "org.garnet.GarnetVADriver", "GarnetVADriver", ver)
    (va / "Contents/Resources").mkdir(parents=True, exist_ok=True)
    # Seed deliberately loose group/world-writable modes to verify installer hardening to 0755/0644.
    va.chmod(0o777)
    (va / "Contents").chmod(0o777)
    (va / "Contents/MacOS").chmod(0o777)
    (va / "Contents/Resources").chmod(0o777)
    (va / "Contents/Info.plist").chmod(0o666)
    exe.chmod(0o777)
    if len(sys.argv) > 4 and sys.argv[4] == "dup-radv":
        (va / "Contents/Resources/libvulkan_radeon.dylib").write_text("duplicate radv\n")
    write_checksums(payload)
elif mode == "add-payload-audio-opencl":
    exe = kext(payload / "optional/GarnetDisplayAudio.driver", "org.garnet.GarnetDisplayAudio", "GarnetDisplayAudio")
    exe.chmod(0o700)
    ocl = payload / "optional/opencl"
    ocl.mkdir(parents=True)
    (ocl / "libgarnetopencl.dylib").write_text("fixture library\n")
    (ocl / "garnet.icd").write_text("/usr/local/lib/libgarnetopencl.dylib\n")
    (ocl / "clspv").write_text("fixture compiler\n")
    write_checksums(payload)
elif mode == "check-audio-opencl-modes":
    hal = root / "Library/Audio/Plug-Ins/HAL"
    audio = hal / "GarnetDisplayAudio.driver"
    for directory in (hal.parent.parent, hal.parent, hal, audio, audio / "Contents",
                      audio / "Contents/MacOS", root / "usr/local", root / "usr/local/lib",
                      root / "etc/OpenCL", root / "etc/OpenCL/vendors"):
        assert_mode(directory, 0o755)
    assert_mode(audio / "Contents/MacOS/GarnetDisplayAudio", 0o755)
    assert_mode(audio / "Contents/Info.plist", 0o644)
    assert_mode(root / "usr/local/lib/libgarnetopencl.dylib", 0o755)
    assert_mode(root / "etc/OpenCL/vendors/garnet.icd", 0o644)
    compiler = root / "Library/Application Support/Garnet/bin/clspv"
    for path in (compiler.parent.parent, compiler.parent, compiler):
        assert_mode(path, 0o755)
    assert_mode(support / "MANIFEST.txt", 0o644)
elif mode == "check-vadriver-installed":
    va = root / "Library/GPUBundles/GarnetVADriver.bundle"
    exe = va / "Contents/MacOS/GarnetVADriver"
    plist = va / "Contents/Info.plist"
    assert va.is_dir() and not va.is_symlink(), "GarnetVADriver.bundle missing"
    assert exe.is_file() and not exe.is_symlink(), "GarnetVADriver executable missing"
    assert plist.is_file() and not plist.is_symlink(), "GarnetVADriver Info.plist missing"
    assert not (va / "Contents/Resources/libvulkan_radeon.dylib").exists(), "duplicate RADV must not be installed"
    for d in (va, va / "Contents", va / "Contents/MacOS"):
        m = d.lstat().st_mode & 0o777
        assert m == 0o755, (d, oct(m))
    assert (exe.lstat().st_mode & 0o777) == 0o755, oct(exe.lstat().st_mode & 0o777)
    assert (plist.lstat().st_mode & 0o777) == 0o644, oct(plist.lstat().st_mode & 0o777)
    assert (root / "Library/GPUBundles").lstat().st_mode & 0o777 == 0o755
    trace = (base_arg / "trace").read_text()
    assert f"chown -R root:wheel {va}" in trace, trace
    assert re.search(r"^codesign --verify --deep --strict \S+/payload/optional/GarnetVADriver\.bundle$", trace, re.M), trace
elif mode == "check-vadriver-uninstalled":
    va = root / "Library/GPUBundles/GarnetVADriver.bundle"
    assert not va.exists() and not va.is_symlink(), "GarnetVADriver.bundle remained after uninstall"
    backup, = backups_root.glob("uninstall.*")
    assert any(path.name.endswith("-GarnetVADriver.bundle") for path in backup.rglob("*")), "GarnetVADriver.bundle not backed up"
elif mode == "foreign-payload-garnet":
    target = payload / garnet
    shutil.rmtree(target)
    kext(target, "com.example.foreign", "Garnet", "0.0.673")
    write_checksums(payload)
elif mode == "add-lilu-dep":
    bundle_name = sys.argv[3]
    info_path = payload / bundle_name / "Contents/Info.plist"
    info = load(info_path)
    info["OSBundleLibraries"] = {lilu_id: "1.7.2"}
    dump(info_path, info)
    write_manifest(payload)
    write_checksums(payload)
elif mode == "omit-manifest-checksum":
    sums = payload / "SHA256SUMS"
    lines = [line for line in sums.read_text().splitlines(keepends=True)
             if not line.endswith("  ./MANIFEST.txt\n")]
    assert len(lines) == len(sums.read_text().splitlines()) - 1
    sums.write_text("".join(lines))
elif mode == "dev-metal-payload":
    bundle = base_arg / metal
    with (bundle / "Contents/MacOS/GarnetMetal").open("ab") as binary:
        binary.write(b"\0GARNET LOCK ORDER VIOLATION: fixture\0")
    with tarfile.open(payload / (metal + ".tar"), "w") as archive:
        archive.add(bundle, arcname=bundle.name)
    write_checksums(payload)
elif mode == "manifest-not-standalone":
    write_manifest(payload, garnet_standalone="false")
    write_checksums(payload)
elif mode == "drop-lilu-from-esp":
    shutil.rmtree(esp / "Kexts/Lilu.kext")
    cfg = load(config_path)
    cfg["Kernel"]["Add"] = [item for item in cfg["Kernel"]["Add"] if item["BundlePath"] != "Lilu.kext"]
    dump(config_path, cfg)
    shutil.copy2(config_path, base_arg / "config-before.plist")
elif mode == "uncommitted-exit":
    script = payload / (sys.argv[3] + "-native.sh")
    text = script.read_text()
    assert text.count("trap rollback EXIT\n") == 1
    script.write_text(text.replace("trap rollback EXIT\n", "trap rollback EXIT\nexit 0\n"))
    write_checksums(payload)
elif mode == "add-bootkc-payload":
    variant = sys.argv[3] if len(sys.argv) > 3 else "valid"
    bk = payload / "optional/bootkc"
    shutil.rmtree(bk, ignore_errors=True)
    g_libs = {"com.apple.iokit.IOPCIFamily": "2.9"}
    a_libs = {"com.apple.kpi.iokit": "20.0.0"}
    if variant == "link-iographics":
        g_libs["com.apple.iokit.IOGraphicsFamily"] = "1.0"
    elif variant == "link-ioaccel":
        a_libs["com.apple.iokit.IOAcceleratorFamily2"] = "1.0"
    kext(bk / garnet, garnet_id, "Garnet", "0.2.1", g_libs)
    kext(bk / accel, accel_id, "GarnetAccel", "0.2.1", a_libs)
    if variant != "missing-latebind":
        for kb in (bk / garnet, bk / accel):
            p = kb / "Contents/Info.plist"
            info = load(p)
            info["GarnetBootKCLateBind"] = True
            if variant != "missing-uuid":
                if variant == "uuid-mismatch" and kb == bk / accel:
                    info["GarnetBuildUUID"] = "fedcba9876543210fedcba9876543210"
                else:
                    info["GarnetBuildUUID"] = "0123456789abcdef0123456789abcdef"
            if kb == bk / garnet:
                info["GarnetExternalFirmware"] = variant in ("external-fw", "missing-fw")
            dump(p, info)
    kext(payload / "optional/AMFIAnchor.kext", "org.b00t0x.AMFIAnchor", "AMFIAnchor", "0.1.0")
    inj_plist = payload / "optional/GarnetAnchorInjector.kext/Contents/Info.plist"
    dump(inj_plist, {
        "CFBundleIdentifier": "org.garnet.anchor-injector",
        "OSBundleRequired": "Root",
    })
    if variant != "unsigned-userspace":
        with (payload / "MANIFEST.txt").open("a") as stream:
            stream.write("TRUST_ANCHOR_ENABLED=1\nUSERSPACE_SIGNING=amfianchor-ca-rcodesign\n")
    fw = payload / "firmware"
    shutil.rmtree(fw, ignore_errors=True)
    if variant in ("external-fw", "mixed-fw"):
        fw.mkdir(parents=True, exist_ok=True)
        blob = fw / "psp_14_0_2_sos.bin"
        blob.write_bytes(b"firmware-blob-fixture")
        (fw / "manifest.sha256").write_text(f"{sha(blob)}  psp_14_0_2_sos.bin\n")
    cfg = load(config_path)
    cfg["Kernel"]["Add"].insert(0, entry("GarnetPCIBarCompat.kext", True))
    dump(config_path, cfg)
    shutil.copy2(config_path, base_arg / "config-before.plist")
    write_checksums(payload)
elif mode == "check-bootkc-installed":
    config = load(config_path)
    entries = config["Kernel"]["Add"]
    enabled = [item for item in entries if item.get("Enabled") is True]
    enabled_names = [item["BundlePath"] for item in enabled]
    assert enabled_names == [
        "Lilu.kext",
        "AMFIAnchor.kext",
        "GarnetAnchorInjector.kext",
        "WhateverGreen.kext",
        "GarnetPCIBarCompat.kext",
        "Garnet.kext",
        "GarnetAccel.kext",
    ], enabled_names
    g_ent = by_name(enabled, garnet)[0]
    a_ent = by_name(enabled, accel)[0]
    c_ent = by_name(enabled, "GarnetPCIBarCompat.kext")[0]
    i_ent = by_name(enabled, "GarnetAnchorInjector.kext")[0]
    assert g_ent["MinKernel"] == "24.0.0" and g_ent["MaxKernel"] == "25.99.99", g_ent
    assert a_ent["MinKernel"] == "24.0.0" and a_ent["MaxKernel"] == "25.99.99", a_ent
    assert c_ent["MinKernel"] == "24.0.0" and c_ent["MaxKernel"] == "25.99.99", c_ent
    assert i_ent["MinKernel"] == "24.0.0" and i_ent["MaxKernel"] == "25.99.99", i_ent
    assert config["NVRAM"]["Add"][guid]["csr-active-config"] == b"\x00\x00\x00\x00"
    tokens = config["NVRAM"]["Add"][guid]["boot-args"].split()
    assert "amfi=0x80" not in tokens, tokens
    assert {"boot-args", "csr-active-config"} <= set(config["NVRAM"]["Delete"][guid])
    for name in (garnet, accel, "AMFIAnchor.kext", "GarnetAnchorInjector.kext"):
        assert (esp / "Kexts" / name).is_dir(), ("missing EFI bootkc kext", name)
    expect_ext_fw = (len(sys.argv) > 3 and sys.argv[3] == "external-fw")
    fw_dir = root / "Library/Application Support/Garnet/firmware"
    if expect_ext_fw:
        assert (fw_dir.lstat().st_mode & 0o777) == 0o755
        for fname in ("psp_14_0_2_sos.bin", "manifest.sha256"):
            fpath = fw_dir / fname
            assert fpath.is_file() and (fpath.lstat().st_mode & 0o777) == 0o644, fpath
    else:
        assert not fw_dir.exists(), f"unexpected firmware dir for embedded BootKC: {fw_dir}"
    assert (root / "Library/GPUBundles/GarnetMetal.bundle").is_dir()
    assert not (root / "Library/Extensions" / garnet).exists()
    assert not (root / "Library/Extensions" / accel).exists()
    assert aux.read_bytes() == (base_arg / "aux-before.kc").read_bytes(), "AuxKC modified in BootKC mode"
    assert protected_signature() == (base_arg / "protected-before").read_text()
    trace = (base_arg / "trace").read_text()
    assert "kmutil " not in trace, trace
elif mode == "add-vulkan-payload":
    vk_dir = payload / "optional/vulkan"
    bridge_dir = vk_dir / "garnet-mvk-bridge"
    bridge_dir.mkdir(parents=True, exist_ok=True)
    (vk_dir / "radeon_icd.x86_64.json").write_text(
        '{"file_format_version":"1.0.1","ICD":{"library_path":"/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib","api_version":"1.4.305","is_portability_driver":false}}\n'
    )
    (vk_dir / "libvulkan_radeon.dylib").write_bytes(b"standalone-radv-fixture\n")
    (vk_dir / "libvulkan.1.dylib").write_bytes(b"khronos-loader-fixture\n")
    (bridge_dir / "libMoltenVK.dylib").write_bytes(b"reexport-bridge-fixture\n")
    write_checksums(payload)
elif mode == "check-vulkan-installed":
    assert (root / "Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib").is_file()
    vk = root / "Library/GPUBundles/GarnetVulkan.bundle"
    assert load(vk / "Contents/Info.plist")["CFBundleIdentifier"] == "org.garnet.vulkan"
    for path, want in ((vk, 0o755), (vk / "Contents", 0o755), (vk / "Contents/Resources", 0o755),
                       (vk / "Contents/Resources/libvulkan_radeon.dylib", 0o755), (vk / "Contents/Info.plist", 0o644)):
        assert_mode(path, want)
    assert (root / "Library/Vulkan/icd.d/radeon_icd.x86_64.json").is_file()
    assert (root / "Library/Vulkan/lib/libvulkan.1.dylib").is_file()
    assert (root / "Library/Vulkan/garnet-mvk-bridge/libMoltenVK.dylib").is_file()
    agent = root / "Library/LaunchAgents/com.garnet.vulkan-env.plist"
    assert agent.is_file()
    agent_plist = load(agent)
    assert agent_plist["Label"] == "com.garnet.vulkan-env", agent_plist
    assert agent_plist["ProgramArguments"] == [
        "/Library/Application Support/Garnet/native/garnetctl",
        "vulkan",
        "apply-session-env",
    ], agent_plist
    icd_link = root / "usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json"
    assert icd_link.is_symlink() and os.readlink(icd_link) == "/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
    if sys.argv[3] == "all-owned":
        l1 = root / "usr/local/lib/libvulkan.1.dylib"
        l0 = root / "usr/local/lib/libvulkan.dylib"
        assert l1.is_symlink() and os.readlink(l1) == "/Library/Vulkan/lib/libvulkan.1.dylib"
        assert l0.is_symlink() and os.readlink(l0) == "/Library/Vulkan/lib/libvulkan.1.dylib"
elif mode == "check-vulkan-uninstalled":
    if sys.argv[3] == "all-owned":
        assert not (root / "Library/Vulkan/icd.d").exists()
    else:
        assert (root / "Library/Vulkan/icd.d/other_icd.json").is_file()
    for rel in (
        "Library/Application Support/Garnet/vulkan",
        "Library/GPUBundles/GarnetVulkan.bundle",
        "Library/Vulkan/icd.d/radeon_icd.x86_64.json",
        "Library/Vulkan/lib",
        "Library/Vulkan/garnet-mvk-bridge",
        "Library/Vulkan/garnet-cxroot",
        "Library/LaunchAgents/com.garnet.vulkan-env.plist",
        "usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json",
    ):
        p = root / rel
        assert not p.exists() and not p.is_symlink(), ("still present after uninstall", rel)
    if sys.argv[3] == "all-owned":
        for rel in ("usr/local/lib/libvulkan.1.dylib", "usr/local/lib/libvulkan.dylib"):
            p = root / rel
            assert not p.exists() and not p.is_symlink(), ("owned symlink left behind", rel)
    else:
        f1 = root / "usr/local/lib/libvulkan.1.dylib"
        f0 = root / "usr/local/lib/libvulkan.dylib"
        assert f1.is_file() and not f1.is_symlink() and f1.read_bytes() == b"user-lunarg-sdk-loader\n"
        assert f0.is_symlink() and os.readlink(f0) == "/usr/local/Cellar/vulkan-loader/libvulkan.1.dylib"
    trace = (base_arg / "trace").read_text()
    for vvar in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES", "LIBVULKAN_PATH", "GARNET_WSI_PRESENT_MODE"):
        assert f"launchctl unsetenv {vvar}" in trace, (vvar, trace)
elif mode == "strip-nvram-boot-args":
    cfg = load(config_path)
    cfg.get("NVRAM", {}).get("Add", {}).get(guid, {}).pop("boot-args", None)
    dump(config_path, cfg)
    shutil.copy2(config_path, base_arg / "config-before.plist")
elif mode == "add-payload-garnetctl":
    ctl = payload / "garnetctl"
    ctl.write_text("#!/bin/sh\nexit 0\n")
    ctl.chmod(0o755)
    write_checksums(payload)
elif mode == "seed-bootkc-foreign-only-aux":
    # AuxKC and /Library/Extensions contain ONLY foreign kext (no Garnet/retired kext), simulating Full SIP BootKC host.
    for ext_name in (
        garnet, accel,
        "RDNA4Accel.kext", "RDNA4Bringup.kext", "RDNA4FB.kext",
        "Navi48Accel.kext", "Navi48Bringup.kext", "Navi48FB.kext",
    ):
        shutil.rmtree(root / "Library/Extensions" / ext_name, ignore_errors=True)
    foreign = root / "Library/Extensions/Foreign.kext"
    dump(aux, {
        "_PrelinkInfoDictionary": [{
            "CFBundleIdentifier": "com.example.foreign",
            "_PrelinkBundlePath": str(foreign),
        }]
    })
    shutil.copy2(aux, base_arg / "aux-before.kc")
elif mode == "check-bootkc-uninstalled":
    assert not (esp / "Kexts" / garnet).exists()
    assert not (esp / "Kexts" / accel).exists()
    assert not (root / "Library/Application Support/Garnet/firmware").exists()
    assert not (root / "Library/LaunchDaemons/com.garnet.recovery.plist").exists()
    assert not (root / "usr/local/bin/radv-app").exists()
    assert not (support / "garnetctl").exists()
    # Temp symlink must be skipped (not cause failure or dereference target).
    tmp_link = root / "private/tmp/garnet-user-symlink"
    assert tmp_link.is_symlink(), "user tmp symlink should be skipped without aborting"
    # AuxKC must NOT be mutated or rebuilt via kmutil create!
    assert aux.read_bytes() == (base_arg / "aux-before.kc").read_bytes(), "AuxKC mutated during BootKC uninstall"
    trace = (base_arg / "trace").read_text()
    assert "kmutil create" not in trace, trace
    for vvar in ("VK_DRIVER_FILES", "VK_ICD_FILENAMES", "LIBVULKAN_PATH", "GARNET_WSI_PRESENT_MODE"):
        assert f"launchctl asuser 501 /bin/launchctl unsetenv {vvar}" in trace, (vvar, trace)
elif mode == "add-opengl-payload":
    variant = sys.argv[3] if len(sys.argv) > 3 else "valid"
    gl_dir = payload / "optional/gl"
    win64_dir = gl_dir / "win64"
    shutil.rmtree(gl_dir, ignore_errors=True)
    win64_dir.mkdir(parents=True, exist_ok=True)
    gallium_name = "libgallium-27.1.0-devel.dylib" if variant == "alt-gallium-version" else "libgallium-27.0.0-devel.dylib"
    for lib in (
        "libEGL.1.dylib",
        gallium_name,
        "libGLESv2.2.dylib",
        "libGLzink.dylib",
        "libglfw.3.dylib",
    ):
        (gl_dir / lib).write_bytes(f"{lib}-fixture\n".encode())
    test_bin = gl_dir / "garnet-gl-test"
    test_bin.write_text("#!/bin/sh\nexit 0\n")
    test_bin.chmod(0o755)
    gl32 = win64_dir / "opengl32.dll"
    wgl = win64_dir / "libgallium_wgl.dll"
    gl32.write_bytes(b"win64-opengl32-fixture\n")
    wgl.write_bytes(b"win64-libgallium-wgl-fixture\n")
    if variant == "bad-win64-sha":
        (win64_dir / "MANIFEST.sha256").write_text(
            f"{'0' * 64}  opengl32.dll\n{sha(wgl)}  libgallium_wgl.dll\n"
        )
    else:
        (win64_dir / "MANIFEST.sha256").write_text(
            f"{sha(gl32)}  opengl32.dll\n{sha(wgl)}  libgallium_wgl.dll\n"
        )
    write_checksums(payload)
elif mode == "check-opengl-installed":
    gallium_name = sys.argv[3] if len(sys.argv) > 3 else "libgallium-27.0.0-devel.dylib"
    gl_dir = root / "Library/Vulkan/gl"
    for lib in (
        "libEGL.1.dylib",
        gallium_name,
        "libGLESv2.2.dylib",
        "libGLzink.dylib",
        "libglfw.3.dylib",
        "garnet-gl-test",
    ):
        p = gl_dir / lib
        assert p.is_file() and not p.is_symlink(), ("missing gl file", lib)
    gallium_files = sorted(p.name for p in gl_dir.glob("libgallium-*.dylib"))
    assert gallium_files == [gallium_name], ("expected exactly one libgallium-*.dylib", gallium_files, gallium_name)
    assert (gl_dir / "libEGL.dylib").is_symlink() and os.readlink(gl_dir / "libEGL.dylib") == "libEGL.1.dylib"
    assert (gl_dir / "libGLESv2.dylib").is_symlink() and os.readlink(gl_dir / "libGLESv2.dylib") == "libGLESv2.2.dylib"
    assert (gl_dir / "libglfw.dylib").is_symlink() and os.readlink(gl_dir / "libglfw.dylib") == "libglfw.3.dylib"
    for wf in ("opengl32.dll", "libgallium_wgl.dll", "MANIFEST.sha256"):
        assert (gl_dir / "win64" / wf).is_file(), ("missing win64 file", wf)
    agent = root / "Library/LaunchAgents/com.garnet.opengl-env.plist"
    assert agent.is_file()
    agent_plist = load(agent)
    assert agent_plist["Label"] == "com.garnet.opengl-env", agent_plist
    assert agent_plist["ProgramArguments"] == [
        "/Library/Application Support/Garnet/native/garnetctl",
        "opengl",
        "apply-session-env",
    ], agent_plist
    cfg = root / "Library/Application Support/Garnet/opengl-routing.json"
    assert cfg.is_file(), "missing opengl-routing.json"
    import json
    cfg_obj = json.loads(cfg.read_text())
    assert cfg_obj["enabled"] is True and cfg_obj["globalLWJGLEnabled"] is False, cfg_obj
elif mode == "check-opengl-uninstalled":
    for rel in (
        "Library/Vulkan/gl",
        "Library/LaunchAgents/com.garnet.opengl-env.plist",
        "Library/Application Support/Garnet/opengl-routing.json",
    ):
        p = root / rel
        assert not p.exists() and not p.is_symlink(), ("still present after uninstall", rel)
    trace = (base_arg / "trace").read_text()
    assert "launchctl unsetenv GARNET_GL_ZINK" in trace, trace
elif mode == "add-zink-gl-bundle-payload":
    zb = payload / "optional/GarnetZinkGLDriver.bundle"
    shutil.rmtree(zb, ignore_errors=True)
    kext(zb, "org.garnet.GarnetZinkGLDriver", "GarnetZinkGLDriver", version="0.3.0")
    res = zb / "Contents/Resources"
    res.mkdir(parents=True, exist_ok=True)
    for lib in ("libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib", "libgallium-27.0.0.dylib"):
        p = res / lib
        p.write_text(f"stub-{lib}\n")
        p.chmod(0o755)
    write_checksums(payload)
elif mode == "add-afmf-payload":
    import json
    variant = sys.argv[3] if len(sys.argv) > 3 else "valid"
    afmf_dir = payload / "optional/afmf"
    shutil.rmtree(afmf_dir, ignore_errors=True)
    afmf_dir.mkdir(parents=True, exist_ok=True)
    dylib_bytes = b"afmf-layer-v2-fixture\n" if variant == "v2" else b"afmf-layer-fixture\n"
    (afmf_dir / "libgarnet_afmf_layer.dylib").write_bytes(dylib_bytes)
    doc = {
        "file_format_version": "1.2.0",
        "layer": {
            "name": "VK_LAYER_GARNET_afmf",
            "type": "GLOBAL",
            "library_path": "/usr/local/lib/libgarnet_afmf_layer.dylib",
            "api_version": "1.4.304",
            "implementation_version": "1",
            "description": "Garnet optical-flow frame generation layer",
            "functions": {
                "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion",
                "vkGetInstanceProcAddr": "vkGetInstanceProcAddr",
                "vkGetDeviceProcAddr": "vkGetDeviceProcAddr",
            },
            "disable_environment": {"GARNET_AFMF": "0"},
        },
    }
    if variant == "bad-path":
        doc["layer"]["library_path"] = "/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libgarnet_afmf_layer.dylib"
    elif variant == "bad-name":
        doc["layer"]["name"] = "VK_LAYER_OTHER_afmf"
    elif variant == "bad-disable":
        doc["layer"]["disable_environment"] = {"GARNET_AFMF": "0", "OTHER": "1"}
    elif variant == "bad-disable-type":
        doc["layer"]["disable_environment"] = {"GARNET_AFMF": 0}
    if variant == "bad-json":
        (afmf_dir / "garnet_afmf_layer.json").write_text('{"layer": {"name": "VK_LAYER_GARNET_afmf"\n')
    else:
        (afmf_dir / "garnet_afmf_layer.json").write_text(json.dumps(doc, indent=2) + "\n")
    write_checksums(payload)
    if variant == "symlink-payload":
        os.symlink("libgarnet_afmf_layer.dylib", afmf_dir / "extra-link.dylib")
elif mode == "check-afmf-installed":
    lib_dst = root / "usr/local/lib/libgarnet_afmf_layer.dylib"
    json_dst = root / "Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json"
    mirror_dst = root / "usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json"
    assert lib_dst.is_file() and not lib_dst.is_symlink(), "missing AFMF dylib"
    assert json_dst.is_file() and not json_dst.is_symlink(), "missing primary AFMF manifest"
    assert mirror_dst.is_file() and not mirror_dst.is_symlink(), "missing /usr/local AFMF mirror manifest"
    assert lib_dst.read_bytes() == (payload / "optional/afmf/libgarnet_afmf_layer.dylib").read_bytes()
    assert json_dst.read_bytes() == (payload / "optional/afmf/garnet_afmf_layer.json").read_bytes()
    assert mirror_dst.read_bytes() == (payload / "optional/afmf/garnet_afmf_layer.json").read_bytes()
    for d in (
        root / "usr/local",
        root / "usr/local/lib",
        root / "Library/Vulkan",
        root / "Library/Vulkan/implicit_layer.d",
        root / "usr/local/share",
        root / "usr/local/share/vulkan",
        root / "usr/local/share/vulkan/implicit_layer.d",
    ):
        assert_mode(d, 0o755)
    assert_mode(lib_dst, 0o755)
    assert_mode(json_dst, 0o644)
    assert_mode(mirror_dst, 0o644)
    trace = (base_arg / "trace").read_text()
    assert re.search(r"^codesign --verify --strict \S+/payload/optional/afmf/libgarnet_afmf_layer\.dylib$", trace, re.M), trace
    assert f"chown root:wheel {lib_dst}.garnet-next." in trace, trace
    assert f"chown root:wheel {json_dst}.garnet-next." in trace, trace
    assert f"chown root:wheel {mirror_dst}.garnet-next." in trace, trace
elif mode == "check-afmf-uninstalled":
    for rel in (
        "usr/local/lib/libgarnet_afmf_layer.dylib",
        "Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json",
        "usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json",
    ):
        p = root / rel
        assert not p.exists() and not p.is_symlink(), ("AFMF path left after uninstall", rel)
    backup, = backups_root.glob("uninstall.*")
    assert any(path.name.endswith("-libgarnet_afmf_layer.dylib") for path in backup.rglob("*")), "AFMF dylib not backed up"
    assert any(path.name.endswith("-garnet_afmf_layer.json") for path in backup.rglob("*")), "AFMF manifest not backed up"
elif mode == "set-manifest-target":
    silicon, pci_ids, chips = sys.argv[3], sys.argv[4], sys.argv[5]
    manifest = payload / "MANIFEST.txt"
    text = manifest.read_text()
    text += f"TARGET_SILICON={silicon}\nTARGET_PCI_IDS={pci_ids}\nCHIPS={chips}\n"
    manifest.write_text(text)
    fw = payload / "firmware"
    if fw.is_dir():
        blob = fw / "psp_14_0_3_sos.bin"
        blob.write_bytes(b"navi48-firmware-blob-fixture")
        lines = []
        for f in sorted(fw.glob("*.bin")):
            lines.append(f"{sha(f)}  {f.name}\n")
        (fw / "manifest.sha256").write_text("".join(lines))
    write_checksums(payload)
elif mode == "add-hdau-payload":
    ver = sys.argv[3] if len(sys.argv) > 3 else "0.0.673"
    variant = sys.argv[4] if len(sys.argv) > 4 else "valid"
    hdau_libs = {"com.apple.iokit.IOPCIFamily": "2.9", "com.apple.kpi.iokit": "20.0.0"}
    if variant == "lilu-dep":
        hdau_libs[lilu_id] = "1.7.2"
    target = payload / "GarnetHDAU.kext"
    shutil.rmtree(target, ignore_errors=True)
    kext(target, "org.garnet.hdau", "GarnetHDAU", ver, hdau_libs)
    write_checksums(payload)
elif mode == "add-bootkc-hdau-payload":
    ver = sys.argv[3] if len(sys.argv) > 3 else "0.2.1"
    variant = sys.argv[4] if len(sys.argv) > 4 else "valid"
    bk = payload / "optional/bootkc"
    hdau_libs = {"com.apple.iokit.IOPCIFamily": "2.9", "com.apple.kpi.iokit": "20.0.0"}
    if variant == "lilu-dep":
        hdau_libs[lilu_id] = "1.7.2"
    target = bk / "GarnetHDAU.kext"
    shutil.rmtree(target, ignore_errors=True)
    kext(target, "org.garnet.hdau", "GarnetHDAU", ver, hdau_libs)
    if variant != "missing-latebind":
        p = target / "Contents/Info.plist"
        info = load(p)
        info["GarnetBootKCLateBind"] = True
        dump(p, info)
    if variant == "garnet-lilu-dep":
        gp = bk / garnet / "Contents/Info.plist"
        ginfo = load(gp)
        ginfo.setdefault("OSBundleLibraries", {})[lilu_id] = "1.7.2"
        dump(gp, ginfo)
    write_checksums(payload)
elif mode == "add-smc-payload":
    variant = sys.argv[3] if len(sys.argv) > 3 else "valid"
    smc_libs = {
        lilu_id: "1.7.2",
        "as.vit9696.VirtualSMC": "1.3.8",
        "com.apple.kpi.bsd": "20.0",
        "com.apple.kpi.iokit": "20.0",
        "com.apple.kpi.libkern": "20.0",
        "com.apple.kpi.mach": "20.0",
    }
    if variant == "forbidden-garnet-dep":
        smc_libs[garnet_id] = "0.2.6"
    elif variant == "non-whitelisted-lib":
        smc_libs["com.example.other"] = "1.0.0"
    elif variant == "missing-lilu-lib":
        smc_libs.pop(lilu_id)
    elif variant == "missing-vsmc-lib":
        smc_libs.pop("as.vit9696.VirtualSMC")
    target = payload / "optional/SMCGarnetGPU.kext"
    shutil.rmtree(target, ignore_errors=True)
    kext(target, "org.garnet.smc", "SMCGarnetGPU", "0.2.6", smc_libs)
    write_checksums(payload)
elif mode == "add-virtualsmc-to-esp":
    order = sys.argv[3] if len(sys.argv) > 3 else "after-lilu"
    kext(esp / "Kexts/VirtualSMC.kext", "as.vit9696.VirtualSMC", "VirtualSMC", "1.3.8")
    cfg = load(config_path)
    entries = [item for item in cfg["Kernel"]["Add"] if item["BundlePath"] != "VirtualSMC.kext"]
    if order == "before-lilu":
        entries.insert(0, entry("VirtualSMC.kext", True))
    else:
        lilu_idx = next((i for i, item in enumerate(entries) if item["BundlePath"] == "Lilu.kext"), 0)
        entries.insert(lilu_idx + 1, entry("VirtualSMC.kext", True))
    cfg["Kernel"]["Add"] = entries
    dump(config_path, cfg)
    shutil.copy2(config_path, base_arg / "config-before.plist")
elif mode == "check-hdau-smc-auxkc":
    smc_expected = sys.argv[3] if len(sys.argv) > 3 else "enabled"
    assert (root / "Library/Extensions/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU").is_file()
    assert not (root / "Library/Extensions/SMCGarnetGPU.kext").exists()
    assert not (esp / "Kexts/GarnetHDAU.kext").exists()
    assert (esp / "Kexts/SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU").is_file()
    ids = aux_ids()
    assert set(ids) == {garnet_id, "org.garnet.hdau", accel_id, "com.example.foreign"}, ids
    entries = config_entries()
    assert not by_name(entries, "GarnetHDAU.kext"), entries
    smc_entries = by_name(entries, "SMCGarnetGPU.kext")
    assert len(smc_entries) == 1, entries
    if smc_expected == "enabled":
        assert smc_entries[0]["Enabled"] is True, smc_entries[0]
        vsmc_idx = next(i for i, item in enumerate(entries) if item["BundlePath"] == "VirtualSMC.kext")
        smc_idx = next(i for i, item in enumerate(entries) if item["BundlePath"] == "SMCGarnetGPU.kext")
        assert smc_idx == vsmc_idx + 1, (vsmc_idx, smc_idx, [e["BundlePath"] for e in entries])
        assert smc_entries[0]["MinKernel"] == "20.0.0" and smc_entries[0]["MaxKernel"] == "25.99.99", smc_entries[0]
    else:
        assert smc_entries[0]["Enabled"] is False, smc_entries[0]
elif mode == "check-hdau-smc-bootkc":
    assert (esp / "Kexts/GarnetHDAU.kext/Contents/MacOS/GarnetHDAU").is_file()
    assert (esp / "Kexts/SMCGarnetGPU.kext/Contents/MacOS/SMCGarnetGPU").is_file()
    assert not (root / "Library/Extensions/GarnetHDAU.kext").exists()
    assert not (root / "Library/Extensions/SMCGarnetGPU.kext").exists()
    entries = config_entries()
    enabled_names = [item["BundlePath"] for item in entries if item.get("Enabled") is True]
    assert enabled_names == [
        "Lilu.kext",
        "AMFIAnchor.kext",
        "GarnetAnchorInjector.kext",
        "WhateverGreen.kext",
        "VirtualSMC.kext",
        "SMCGarnetGPU.kext",
        "GarnetPCIBarCompat.kext",
        "Garnet.kext",
        "GarnetHDAU.kext",
        "GarnetAccel.kext",
    ], enabled_names
    h_ent = by_name(entries, "GarnetHDAU.kext")[0]
    assert h_ent["MinKernel"] == "24.0.0" and h_ent["MaxKernel"] == "25.99.99", h_ent
elif mode == "check-hdau-smc-uninstalled":
    assert not (root / "Library/Extensions/GarnetHDAU.kext").exists()
    assert not (esp / "Kexts/GarnetHDAU.kext").exists()
    assert not (esp / "Kexts/SMCGarnetGPU.kext").exists()
    entries = config_entries()
    assert not by_name(entries, "GarnetHDAU.kext"), entries
    assert not by_name(entries, "SMCGarnetGPU.kext"), entries
    assert by_name(entries, "Lilu.kext"), entries
    assert (esp / "Kexts/Lilu.kext").is_dir()
    if (esp / "Kexts/VirtualSMC.kext").exists():
        assert by_name(entries, "VirtualSMC.kext"), entries
elif mode == "pad-bootkc-garnet":
    kib = int(sys.argv[3]) if len(sys.argv) > 3 else 2048
    res_dir = payload / "optional/bootkc/Garnet.kext/Contents/Resources"
    res_dir.mkdir(parents=True, exist_ok=True)
    (res_dir / "esp-space-fixture.bin").write_bytes(b"\x5a" * (kib * 1024))
    write_checksums(payload)
else:
    sys.exit("unknown assertion mode: " + mode)
PY

check() { python3 "$work/check.py" "$1" "$base" "${@:2}"; }
fresh() {
    base="$work/$1"
    printf '%s\n' "$base" > "$work/last-base"
    python3 "$work/check.py" fixture "$base" "$source_dir/.."
    export RDNA4_DEPLOY_ROOT=$(cd "$base/root" && pwd -P)
    export RDNA4_DEPLOY_TEST_TRACE="$base/trace"
    : > "$RDNA4_DEPLOY_TEST_TRACE"
    unset RDNA4_DEPLOY_STUB_FAIL RDNA4_DEPLOY_TEST_VMM RDNA4_DEPLOY_TEST_LOADED_JOBS \
    RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD \
    RDNA4_DEPLOY_TEST_CPU_FEATURES RDNA4_DEPLOY_TEST_CPU_LEAF7 \
    RDNA4_DEPLOY_TEST_CPU_EXT RDNA4_DEPLOY_TEST_HW_OPT_FAIL GARNET_OPT_BASELINE \
    GARNET_ESP_FREE_KIB_OVERRIDE
}
before() { check snapshot > "$base/before"; }
before_check() { RDNA4_TEST_SNAPSHOT_METADATA=1 check snapshot > "$base/before"; }
after_check() { RDNA4_TEST_SNAPSHOT_METADATA=1 check snapshot > "$base/after"; }
assert_check_unchanged() {
    after_check
    cmp "$base/before" "$base/after"
}
deploy() {
    local script=$1
    shift
    bash "$base/payload/$script-native.sh" "$@" "$base/root/ESP" > "$base/output" 2>&1
}
expect_failure() {  # needle, command...
    local needle=$1 rc=0
    shift
    "$@" || rc=$?
    [ "$rc" -ne 0 ] || { printf 'command unexpectedly succeeded\n' >&2; return 1; }
    grep -Fq "$needle" "$base/output"
}

case_check() {
    fresh check
    before_check
    deploy install --check
    assert_check_unchanged
    check check-plan
}
case_install() {
    fresh install
    deploy install
    ! grep -Fq 'Installation failed' "$base/output"
    [ -f "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal" ]
    check installed with-lilu
}
case_no_lilu_required() {
    fresh no-lilu-required
    check drop-lilu-from-esp
    before_check
    deploy install --check
    assert_check_unchanged
    deploy install
    check installed without-lilu
}
case_install_uncommitted_exit() {
    fresh install-uncommitted-exit
    check uncommitted-exit install
    before
    expect_failure 'Installation failed (exit 1)' deploy install
    check rollback 'Library/Application Support/Garnet/backups'
}
case_uninstall_uncommitted_exit() {
    fresh uninstall-uncommitted-exit
    deploy install
    check uncommitted-exit uninstall
    before
    expect_failure 'Uninstall failed (exit 1)' deploy uninstall
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
}
case_missing_garnet() {
    fresh missing-garnet
    rm -rf "$base/payload/Garnet.kext"
    before_check
    expect_failure 'Missing payload: Garnet.kext' deploy install --check
    assert_check_unchanged
}
case_lilu_dependency_rejected() {
    fresh lilu-dep-garnet
    check add-lilu-dep Garnet.kext
    before
    expect_failure 'Payload Garnet.kext must not declare a Lilu dependency' \
        deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"

    fresh lilu-dep-accel
    check add-lilu-dep GarnetAccel.kext
    before
    expect_failure 'Payload GarnetAccel.kext must not declare a Lilu dependency' \
        deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
}
case_tampered_payload() {
    fresh tampered
    printf 'tampered\n' >> "$base/payload/native-bundle-check"
    before
    expect_failure 'Payload checksum verification failed' deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
}
case_payload_changed_after_verification() {
    fresh payload-changed
    export RDNA4_DEPLOY_STUB_TAMPER="$base/payload"
    deploy install
    unset RDNA4_DEPLOY_STUB_TAMPER
    grep -Fxq attacker "$base/payload/native-bundle-check"
    [ -f "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal" ]
    ! grep -rlFx attacker "$base/root"
    [ -z "$(find "$base/root/private/tmp" -name 'rdna4-install.*')" ]
}
case_dev_metal_bundle_refused() {
    fresh dev-metal-bundle
    check dev-metal-payload
    before
    expect_failure 'development build' deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
    expect_failure 'development build' deploy install --check
    GARNET_ALLOW_DEV_BUNDLE=1 deploy install
    grep -Fq 'WARNING: installing a development build' "$base/output"
    [ -f "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents/MacOS/GarnetMetal" ]
}
case_vaulted_opencore_refused() {
    fresh vaulted-opencore
    deploy install
    : > "$base/root/ESP/EFI/OC/vault.plist"
    before
    expect_failure 'OpenCore is vaulted' deploy install
    expect_failure 'OpenCore is vaulted' deploy install --check
    expect_failure 'OpenCore is vaulted' deploy uninstall
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
}
case_install_rollback() {
    fresh install-rollback
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    grep -Fq 'ESP, config, boot-args, Aux KC and userspace restored' "$base/output"
}
case_aux_inspect_rollback() {
    fresh aux-inspect-rollback
    before
    export RDNA4_DEPLOY_STUB_FAIL=kmutil-inspect-second
    expect_failure 'Aux KC inspect failed; no existing extension was discarded' \
        deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    grep -Fq 'ESP, config, boot-args, Aux KC and userspace restored' "$base/output"
    [ "$(cat "$base/trace.inspect-count")" = 2 ]
    [ -f "$base/root/Library/Extensions/Foreign.kext/Contents/Info.plist" ]
}
case_loaded_job_rollback() {
    fresh loaded-job-rollback
    export RDNA4_DEPLOY_TEST_LOADED_JOBS='com.garnet.native com.rdna4.native com.navi44.native'
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL RDNA4_DEPLOY_TEST_LOADED_JOBS
    check rollback 'Library/Application Support/Garnet/backups'
    grep -Fq 'launchctl bootout system/com.garnet.native' "$base/trace"
    grep -Fq 'launchctl bootout system/com.rdna4.native' "$base/trace"
    grep -Fq 'launchctl bootout system/com.navi44.native' "$base/trace"
    grep '^launchctl bootstrap ' "$base/trace" > "$base/bootstrap"
    [ "$(wc -l < "$base/bootstrap" | tr -d ' ')" = 3 ]
    grep -Fq 'com.garnet.native.plist' "$base/bootstrap"
    grep -Fq 'com.rdna4.native.plist' "$base/bootstrap"
    grep -Fq 'com.navi44.native.plist' "$base/bootstrap"
    ! grep -F 'com.garnet.native-translate.plist' "$base/bootstrap"
}
case_bad_legacy_identity() {
    fresh bad-legacy-identity
    python3 - "$base/root/Library/Extensions/Navi48Accel.kext/Contents/Info.plist" <<'PY'
import plistlib
import sys
path = sys.argv[1]
with open(path, "rb") as stream:
    info = plistlib.load(stream)
info["CFBundleIdentifier"] = "com.example.not-ours"
with open(path, "wb") as stream:
    plistlib.dump(info, stream)
PY
    before_check
    expect_failure 'legacy Navi48Accel CFBundleIdentifier is com.example.not-ours' \
        deploy install --check
    assert_check_unchanged
}
case_bad_current_component() {
    local component expected
    for component in garnet residual-garnet accel metal \
        esp-old-bringup esp-old-fb esp-navi48-bringup; do
        fresh "bad-current-$component"
        check foreign-current "$component"
        before
        case "$component" in
            garnet) expected='residual ESP Garnet CFBundleIdentifier is com.example.foreign, expected org.garnet.driver';;
            residual-garnet) expected='existing Library Garnet CFBundleIdentifier is com.example.foreign, expected org.garnet.driver';;
            accel) expected='existing Library GarnetAccel CFBundleIdentifier is com.example.foreign, expected org.garnet.accel';;
            metal) expected='existing Library GarnetMetal CFBundleIdentifier is com.example.foreign, expected org.garnet.metal';;
            esp-old-bringup) expected='legacy ESP RDNA4Bringup CFBundleIdentifier is com.example.foreign, expected com.rdna4.bringup';;
            esp-old-fb) expected='legacy ESP RDNA4FB CFBundleIdentifier is com.example.foreign, expected com.hackintosh.RDNA4FB';;
            esp-navi48-bringup) expected='legacy ESP Navi48Bringup CFBundleIdentifier is com.example.foreign, expected com.navi48.bringup';;
        esac
        expect_failure "$expected" deploy install
        check snapshot > "$base/after"
        cmp "$base/before" "$base/after"
    done

    fresh bad-current-uninstall-metal
    deploy install
    check foreign-current metal
    before
    expect_failure \
        'Library GarnetMetal CFBundleIdentifier is com.example.foreign, expected org.garnet.metal' \
        deploy uninstall
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
}
case_manifest_inputs() {
    fresh omitted-manifest-checksum
    check omit-manifest-checksum
    before_check
    expect_failure 'Payload checksum manifest does not cover every payload file' \
        deploy install --check
    assert_check_unchanged

    fresh bad-manifest-standalone
    check manifest-not-standalone
    before_check
    expect_failure 'Manifest does not record standalone Garnet kexts' \
        deploy install --check
    assert_check_unchanged
}
case_bad_payload_identity() {
    fresh foreign-payload-garnet
    check foreign-payload-garnet
    before_check
    expect_failure \
        'payload Garnet.kext CFBundleIdentifier is com.example.foreign, expected org.garnet.driver' \
        deploy install --check
    assert_check_unchanged
}
case_aux_preservation() {
    fresh aux-drop-foreign-install
    before
    export RDNA4_DEPLOY_STUB_FAIL=kmutil-create-drop-foreign
    expect_failure 'Aux KC rebuild did not preserve the requested extension set' \
        deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    [ -f "$base/root/Library/Extensions/Foreign.kext/Contents/Info.plist" ]

    fresh aux-drop-foreign-uninstall
    deploy install
    : > "$base/trace"
    export RDNA4_DEPLOY_TEST_LOADED_JOBS=com.garnet.native-translate
    before
    export RDNA4_DEPLOY_STUB_FAIL=kmutil-create-drop-foreign
    expect_failure 'Aux KC rebuild did not preserve the requested extension set' \
        deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL RDNA4_DEPLOY_TEST_LOADED_JOBS
    ! grep -Fq 'launchctl bootout system/com.garnet.native-translate' "$base/trace"
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
    [ -f "$base/root/Library/Extensions/Foreign.kext/Contents/Info.plist" ]
}
case_uninstall_check() {
    fresh uninstall-check
    deploy install
    check installed with-lilu
    before_check
    deploy uninstall --check
    assert_check_unchanged
    check uninstall-plan
    ! grep -Fq 'OC_REMAINING_KEXTS=' "$base/output"

    python3 - "$base/root/ESP/EFI/OC/config.plist" <<'PY'
import plistlib, sys
p = sys.argv[1]
with open(p, "rb") as f:
    doc = plistlib.load(f)
doc["Kernel"]["Add"].append({"BundlePath": "GarnetPCIBarCompat.kext", "Enabled": True})
doc["Kernel"]["Add"].append({"BundlePath": "AMFIAnchor.kext", "Enabled": True})
with open(p, "wb") as f:
    plistlib.dump(doc, f, fmt=plistlib.FMT_XML)
PY
    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq 'OC_REMAINING_KEXTS=GarnetPCIBarCompat.kext AMFIAnchor.kext' "$base/output"
    grep -Fq 'garnetctl restore-oc --config' "$base/output"
}
case_uninstall() {
    fresh uninstall
    deploy install
    deploy uninstall
    check uninstalled
}
case_uninstall_rollback() {
    fresh uninstall-rollback
    deploy install
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
}
case_uninstall_preboot_failure() {
    fresh uninstall-preboot
    deploy install
    : > "$base/trace"
    export RDNA4_DEPLOY_TEST_LOADED_JOBS=com.garnet.native-translate
    before
    export RDNA4_DEPLOY_STUB_FAIL=kmutil-create
    expect_failure 'Aux KC rebuild failed (9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL RDNA4_DEPLOY_TEST_LOADED_JOBS
    ! grep -Fq 'launchctl bootout system/com.garnet.native-translate' "$base/trace"
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
}
case_vm_refusal() {
    fresh vm-refusal
    before_check
    export RDNA4_DEPLOY_TEST_VMM=1
    expect_failure 'Actual installation in a VM is disabled' deploy install
    unset RDNA4_DEPLOY_TEST_VMM
    assert_check_unchanged
    cmp "$base/config-before.plist" "$base/root/ESP/EFI/OC/config.plist"
}
case_legacy_only() {
    fresh legacy-only
    deploy install
    python3 - "$base/root/ESP/EFI/OC/config.plist" "$guid" <<'PY'
import plistlib
import sys
path, guid = sys.argv[1:]
with open(path, "rb") as stream:
    config = plistlib.load(stream)
config["NVRAM"]["Add"][guid]["boot-args"] = "-v navi48bringup=1 navi48-stage=17 rdna4-metal=1"
with open(path, "wb") as stream:
    plistlib.dump(config, stream)
PY
    deploy uninstall --legacy-only
    check legacy-only
}

case_v010_migration_idempotent() {
    fresh v010-migration
    # Seed legacy v0.1.0 custom app-denylist.txt; remove new Garnet dir to simulate pure v0.1.0 upgrade
    rm -rf "$base/root/Library/Application Support/Garnet"
    printf '# custom v0.1.0\nbundle:com.example.LegacyBlocked\nproc:LegacyTool\n' \
        > "$base/root/Library/Application Support/RDNA4/native/app-denylist.txt"
    deploy install
    [ -f "$base/root/Library/Application Support/Garnet/native/app-denylist.txt" ]
    grep -Fxq 'bundle:com.example.LegacyBlocked' "$base/root/Library/Application Support/Garnet/native/app-denylist.txt"
    grep -Fxq 'proc:LegacyTool' "$base/root/Library/Application Support/Garnet/native/app-denylist.txt"
    [ ! -e "$base/root/Library/Application Support/RDNA4/native" ]
    [ ! -e "$base/root/private/tmp/rdna4m" ]
    grep -qx 'preserve-hardware-test-backup' \
        "$base/root/Library/Application Support/RDNA4/hardware-test/backups/20261125T000000Z/sentinel.txt"
    # Second install must be idempotent and preserve user edits to the new denylist
    printf 'proc:EditedAfterMigration\n' >> "$base/root/Library/Application Support/Garnet/native/app-denylist.txt"
    mkdir -p "$base/root/Library/Application Support/RDNA4/native"
    printf 'proc:ShouldNotOverwrite\n' > "$base/root/Library/Application Support/RDNA4/native/app-denylist.txt"
    deploy install
    grep -Fxq 'proc:EditedAfterMigration' "$base/root/Library/Application Support/Garnet/native/app-denylist.txt"
    ! grep -Fxq 'proc:ShouldNotOverwrite' "$base/root/Library/Application Support/Garnet/native/app-denylist.txt"
    [ ! -e "$base/root/Library/Application Support/RDNA4/native" ]
}
case_controlled_rejected() {
    fresh controlled-rejected
    before_check
    local rc=0
    deploy install --controlled || rc=$?
    [ "$rc" -eq 2 ]
    grep -Fq 'Usage:' "$base/output"
    assert_check_unchanged

    rc=0
    deploy install --check --controlled || rc=$?
    [ "$rc" -eq 2 ]
    grep -Fq 'Usage:' "$base/output"
    assert_check_unchanged
}
case_macos_version_gate() {
    fresh macos-26x-accepted
    before_check
    export RDNA4_DEPLOY_TEST_PRODUCT=26.6.2 RDNA4_DEPLOY_TEST_BUILD=25G83
    deploy install --check
    unset RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD
    assert_check_unchanged
    check check-plan

    fresh macos-26-plain-accepted
    before_check
    export RDNA4_DEPLOY_TEST_PRODUCT=26 RDNA4_DEPLOY_TEST_BUILD=25A100
    deploy install --check
    unset RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD
    assert_check_unchanged
    check check-plan

    fresh macos-260-rejected
    before_check
    export RDNA4_DEPLOY_TEST_PRODUCT=260 RDNA4_DEPLOY_TEST_BUILD=25A100
    expect_failure 'Unsupported macOS version: 260' deploy install --check
    unset RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD
    assert_check_unchanged

    fresh macos-15x-accepted
    before_check
    export RDNA4_DEPLOY_TEST_PRODUCT=15.7.1 RDNA4_DEPLOY_TEST_BUILD=24G100
    deploy install --check
    unset RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD
    assert_check_unchanged

    fresh macos-empty-build-rejected
    before_check
    export RDNA4_DEPLOY_TEST_PRODUCT=26.6.2 RDNA4_DEPLOY_TEST_BUILD=""
    expect_failure 'Expected macOS 15.x or 26.x with build version' deploy install --check
    unset RDNA4_DEPLOY_TEST_PRODUCT RDNA4_DEPLOY_TEST_BUILD
    assert_check_unchanged
}
case_vadriver_install_uninstall() {
    fresh vadriver-install-uninstall
    check add-payload-vadriver 0.2.1
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq "VADRIVER_INSTALL=$base/root/Library/GPUBundles/GarnetVADriver.bundle" "$base/output"
    deploy install
    check installed with-lilu
    check check-vadriver-installed
    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq "REMOVE=$base/root/Library/GPUBundles/GarnetVADriver.bundle" "$base/output"
    deploy uninstall
    check uninstalled
    check check-vadriver-uninstalled
}
case_vadriver_rejections() {
    fresh vadriver-dup-radv
    check add-payload-vadriver 0.2.1 dup-radv
    before_check
    expect_failure 'libvulkan_radeon.dylib' deploy install --check
    assert_check_unchanged

    fresh vadriver-foreign-install
    check add-payload-vadriver 0.2.1
    check foreign-current vadriver
    before
    expect_failure 'existing Library GarnetVADriver CFBundleIdentifier is com.example.foreign, expected org.garnet.GarnetVADriver' \
        deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"

    fresh vadriver-foreign-uninstall
    check add-payload-vadriver 0.2.1
    deploy install
    check foreign-current vadriver
    before
    expect_failure 'Library GarnetVADriver CFBundleIdentifier is com.example.foreign, expected org.garnet.GarnetVADriver' \
        deploy uninstall
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"
}
case_vadriver_rollback() {
    fresh vadriver-install-rollback
    check add-payload-vadriver 0.2.0
    deploy install
    check check-vadriver-installed
    rm -rf "$base/root/Library/Application Support/Garnet/backups"
    check add-payload-vadriver 0.2.1
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'

    fresh vadriver-uninstall-rollback
    check add-payload-vadriver 0.2.1
    deploy install
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
}
case_bootkc_check() {
    fresh bootkc-check
    check add-bootkc-payload valid
    mkdir -p "$base/root/Library/Extensions/Garnet.kext"
    before_check
    deploy install --check --mode bootkc
    assert_check_unchanged
    grep -Fq 'INSTALL_MODE=bootkc' "$base/output"
    grep -Fq 'CSR_ACTIVE_CONFIG=0x00000000' "$base/output"
    grep -Fq 'AUX_REBUILD=skipped-bootkc' "$base/output"
    grep -Fq 'BOOTKC_KERNEL_ADD=Garnet.kext GarnetAccel.kext' "$base/output"
    grep -Fq 'LEGACY_AUXKC_ADVISORY=' "$base/output"
    ! grep -Fq 'kmutil ' "$base/trace"
}
case_bootkc_install_full_sip() {
    fresh bootkc-install
    check add-bootkc-payload valid
    check add-payload-audio-opencl
    deploy install --mode bootkc
    ! grep -Fq 'Installation failed' "$base/output"
    grep -Fq 'mode=bootkc' "$base/output"
    check check-bootkc-installed
    cmp "$base/payload/optional/opencl/libgarnetopencl.dylib" "$base/root/usr/local/lib/libgarnetopencl.dylib"
    cmp "$base/payload/optional/opencl/garnet.icd" "$base/root/etc/OpenCL/vendors/garnet.icd"
    cmp "$base/payload/optional/GarnetDisplayAudio.driver/Contents/MacOS/GarnetDisplayAudio" \
        "$base/root/Library/Audio/Plug-Ins/HAL/GarnetDisplayAudio.driver/Contents/MacOS/GarnetDisplayAudio"
    check check-audio-opencl-modes
    cmp "$base/payload/optional/opencl/clspv" "$base/root/Library/Application Support/Garnet/bin/clspv"
    chmod 700 "$base/root/etc/OpenCL" "$base/root/etc/OpenCL/vendors"
    chmod 777 "$base/root/Library/Application Support/Garnet/bin"
    deploy install --mode bootkc
    check check-audio-opencl-modes
}
case_bootkc_rejections() {
    fresh bootkc-unsigned-userspace
    check add-bootkc-payload unsigned-userspace
    before_check
    expect_failure 'Full SIP BootKC mode requires a CA-signed payload' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-missing-latebind
    check add-bootkc-payload missing-latebind
    before_check
    expect_failure 'lacks GarnetBootKCLateBind=true' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-amfianchor-adhoc
    check add-bootkc-payload valid
    before_check
    RDNA4_DEPLOY_STUB_CODESIGN_MODE=adhoc expect_failure 'Refusing ad-hoc signed AMFIAnchor.kext' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-amfianchor-no-authority
    check add-bootkc-payload valid
    before_check
    RDNA4_DEPLOY_STUB_CODESIGN_MODE=no-authority expect_failure 'missing Authority= signer chain' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-link-iographics
    check add-bootkc-payload link-iographics
    before_check
    expect_failure 'com.apple.iokit.IOGraphicsFamily' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-link-ioaccel
    check add-bootkc-payload link-ioaccel
    before_check
    expect_failure 'com.apple.iokit.IOAcceleratorFamily2' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-missing-fw
    check add-bootkc-payload missing-fw
    before_check
    expect_failure 'requires externalized firmware directory' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-mixed-fw
    check add-bootkc-payload mixed-fw
    before_check
    expect_failure 'refusing stray firmware directory' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-uuid-mismatch
    check add-bootkc-payload uuid-mismatch
    before_check
    expect_failure 'GarnetBuildUUID mismatch' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-missing-uuid
    check add-bootkc-payload missing-uuid
    before_check
    expect_failure 'must declare GarnetBuildUUID' deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-external-fw
    check add-bootkc-payload external-fw
    deploy install --mode bootkc
    check check-bootkc-installed external-fw

    fresh bootkc-invalid-mode
    before_check
    local rc=0
    deploy install --check --mode invalid || rc=$?
    [ "$rc" -eq 2 ]
    assert_check_unchanged
}
case_bootkc_rollback() {
    fresh bootkc-rollback
    check add-bootkc-payload valid
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install --mode bootkc
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
}
case_vulkan_install_and_uninstall() {
    fresh vulkan-install-uninstall
    check add-vulkan-payload
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq 'VULKAN_ICD_INSTALL=' "$base/output"
    grep -Fq 'VULKAN_LOADER_INSTALL=' "$base/output"
    grep -Fq 'VULKAN_BRIDGE_INSTALL=' "$base/output"
    grep -Fq 'VULKAN_AGENT_INSTALL=' "$base/output"

    deploy install
    check check-vulkan-installed all-owned
    # Seed a T4b CX_ROOT mirror directory to verify uninstall cleans it too.
    mkdir -p "$base/root/Library/Vulkan/garnet-cxroot"
    printf 'mirror\n' > "$base/root/Library/Vulkan/garnet-cxroot/marker"

    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq 'STOP_AGENT=com.garnet.vulkan-env' "$base/output"
    grep -Fq 'REMOVE_VULKAN_SYMLINK=' "$base/output"

    : > "$base/trace"
    deploy uninstall
    check check-vulkan-uninstalled all-owned
    [ ! -e "$base/root/Library/Vulkan" ]
}
case_vulkan_preserve_foreign_usr_local() {
    fresh vulkan-preserve-foreign
    check add-vulkan-payload
    mkdir -p "$base/root/usr/local/lib"
    printf 'user-lunarg-sdk-loader\n' > "$base/root/usr/local/lib/libvulkan.1.dylib"
    ln -s /usr/local/Cellar/vulkan-loader/libvulkan.1.dylib "$base/root/usr/local/lib/libvulkan.dylib"

    deploy install
    check check-vulkan-installed foreign-preserved
    printf '{}\n' > "$base/root/Library/Vulkan/icd.d/other_icd.json"
    [ -f "$base/root/usr/local/lib/libvulkan.1.dylib" ] && [ ! -L "$base/root/usr/local/lib/libvulkan.1.dylib" ]
    [ "$(readlink "$base/root/usr/local/lib/libvulkan.dylib")" = /usr/local/Cellar/vulkan-loader/libvulkan.1.dylib ]

    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq 'PRESERVE_FOREIGN_VULKAN=' "$base/output"

    : > "$base/trace"
    deploy uninstall
    check check-vulkan-uninstalled foreign-preserved
}
case_vulkan_rollback() {
    fresh vulkan-install-rollback
    check add-vulkan-payload
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    [ ! -e "$base/root/Library/GPUBundles/GarnetVulkan.bundle" ]
    [ ! -e "$base/root/Library/Vulkan/icd.d/radeon_icd.x86_64.json" ]
    [ ! -L "$base/root/usr/local/share/vulkan/icd.d/radeon_icd.x86_64.json" ]
    [ ! -L "$base/root/usr/local/lib/libvulkan.1.dylib" ]

    fresh vulkan-uninstall-rollback
    check add-vulkan-payload
    deploy install
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
    check check-vulkan-installed all-owned
}
case_opengl_install_and_uninstall() {
    fresh opengl-install-uninstall
    check add-opengl-payload valid
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq "OPENGL_GL_INSTALL=$base/root/Library/Vulkan/gl" "$base/output"
    grep -Fq "OPENGL_AGENT_INSTALL=$base/root/Library/LaunchAgents/com.garnet.opengl-env.plist" "$base/output"
    grep -Fq "OPENGL_WIN64_INSTALL=$base/root/Library/Vulkan/gl/win64" "$base/output"

    deploy install
    check check-opengl-installed

    # Seed a managed CrossOver bottle with backed-up opengl32.dll + libgallium_wgl.dll to verify uninstall restores it.
    local bottle="$base/root/Users/tester/Library/Application Support/CrossOver/Bottles/TestGL"
    mkdir -p "$bottle/drive_c/windows/system32"
    printf '{"version":1,"opengl46Enabled":true}\n' > "$bottle/.garnet-vulkan-state.json"
    printf 'ORIG_OPENGL32\n' > "$bottle/drive_c/windows/system32/opengl32.dll.garnet-orig"
    printf 'ZINK_OPENGL32\n' > "$bottle/drive_c/windows/system32/opengl32.dll"
    printf 'ZINK_WGL\n' > "$bottle/drive_c/windows/system32/libgallium_wgl.dll"

    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq 'STOP_AGENT=com.garnet.opengl-env' "$base/output"
    grep -Fq "REMOVE=$base/root/Library/Vulkan/gl" "$base/output"

    : > "$base/trace"
    deploy uninstall
    check check-opengl-uninstalled
    [ "$(cat "$bottle/drive_c/windows/system32/opengl32.dll")" = ORIG_OPENGL32 ]
    [ ! -e "$bottle/drive_c/windows/system32/opengl32.dll.garnet-orig" ]
    [ ! -e "$bottle/drive_c/windows/system32/libgallium_wgl.dll" ]

    # Verify in-place Mesa version upgrade removes stale libgallium-*.dylib (no duplicate left behind).
    fresh opengl-inplace-gallium-upgrade
    check add-opengl-payload valid
    deploy install
    check check-opengl-installed libgallium-27.0.0-devel.dylib
    check add-opengl-payload alt-gallium-version
    deploy install
    check check-opengl-installed libgallium-27.1.0-devel.dylib
    [ ! -e "$base/root/Library/Vulkan/gl/libgallium-27.0.0-devel.dylib" ]
}
case_opengl_java_tool_options_preservation() {
    fresh opengl-jto-preserve
    check add-opengl-payload valid
    deploy install

    # Wrap launchctl stub locally in this test subshell to emulate getenv/setenv/unsetenv persistence.
    local env_bin="$base/jto-bin"
    local jto_file="$base/jto-value"
    mkdir -p "$env_bin"
    cat > "$env_bin/launchctl" <<WRAP
#!/usr/bin/env bash
set -euo pipefail
printf 'launchctl %s\n' "\$*" >> "\$RDNA4_DEPLOY_TEST_TRACE"
case "\${1:-}" in
    getenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ] && [ -f "$jto_file" ]; then
            cat "$jto_file"
        fi
        exit 0 ;;
    setenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ]; then
            printf '%s\n' "\${3:-}" > "$jto_file"
        fi
        exit 0 ;;
    unsetenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ]; then
            rm -f "$jto_file"
        fi
        exit 0 ;;
    *)
        exec "$work/bin/launchctl" "\$@" ;;
esac
WRAP
    chmod 700 "$env_bin/launchctl"

    # Case A: User JVM flags + Garnet's 4 LWJGL tokens -> uninstall preserves ONLY user JVM flags verbatim!
    local garnet_tokens='-Dorg.lwjgl.opengl.contextAPI=EGL -Dorg.lwjgl.egl.libname=/Library/Vulkan/gl/libEGL.1.dylib -Dorg.lwjgl.opengl.libname=/Library/Vulkan/gl/libGLzink.dylib -Dorg.lwjgl.glfw.libname=/Library/Vulkan/gl/libglfw.3.dylib'
    local user_tokens='-Xmx8G -Duser.greeting="hello world" -Dfile.encoding=UTF-8'
    printf '%s %s\n' "$user_tokens" "$garnet_tokens" > "$jto_file"
    : > "$base/trace"
    PATH="$env_bin:$PATH" deploy uninstall
    [ -f "$jto_file" ]
    [ "$(cat "$jto_file")" = "$user_tokens" ]
    grep -Fq 'launchctl unsetenv GARNET_GL_ZINK' "$base/trace"

    # Case B: ONLY Garnet's 4 LWJGL tokens -> uninstall calls unsetenv JAVA_TOOL_OPTIONS completely!
    fresh opengl-jto-unset
    check add-opengl-payload valid
    deploy install
    env_bin="$base/jto-bin"
    jto_file="$base/jto-value"
    mkdir -p "$env_bin"
    cat > "$env_bin/launchctl" <<WRAP
#!/usr/bin/env bash
set -euo pipefail
printf 'launchctl %s\n' "\$*" >> "\$RDNA4_DEPLOY_TEST_TRACE"
case "\${1:-}" in
    getenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ] && [ -f "$jto_file" ]; then
            cat "$jto_file"
        fi
        exit 0 ;;
    setenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ]; then
            printf '%s\n' "\${3:-}" > "$jto_file"
        fi
        exit 0 ;;
    unsetenv)
        if [ "\${2:-}" = JAVA_TOOL_OPTIONS ]; then
            rm -f "$jto_file"
        fi
        exit 0 ;;
    *)
        exec "$work/bin/launchctl" "\$@" ;;
esac
WRAP
    chmod 700 "$env_bin/launchctl"
    printf '%s\n' "$garnet_tokens" > "$jto_file"
    : > "$base/trace"
    PATH="$env_bin:$PATH" deploy uninstall
    [ ! -e "$jto_file" ]
    grep -Fq 'launchctl unsetenv JAVA_TOOL_OPTIONS' "$base/trace"
}
case_opengl_rejections_and_rollback() {
    fresh opengl-bad-win64-sha
    check add-opengl-payload bad-win64-sha
    before_check
    expect_failure 'optional/gl/win64/MANIFEST.sha256 verification failed' deploy install --check
    assert_check_unchanged

    fresh opengl-install-rollback
    check add-opengl-payload valid
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    [ ! -e "$base/root/Library/Vulkan/gl" ]
    [ ! -e "$base/root/Library/LaunchAgents/com.garnet.opengl-env.plist" ]

    fresh opengl-uninstall-rollback
    check add-opengl-payload valid
    deploy install
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
    check check-opengl-installed
}

case_kmod_abi_gate() {
    fresh kmod-abi-gate
    before_check
    RDNA4_DEPLOY_STUB_FAIL=bad-kmod-realmain-text \
        expect_failure 'failed kmod ABI gate' deploy install --check
    assert_check_unchanged
    RDNA4_DEPLOY_STUB_FAIL=bad-kmod-chkstk \
        expect_failure 'forbidden-import:___chkstk_darwin' deploy install --check
    assert_check_unchanged
}

case_dortania_missing_boot_args_and_garnetctl() {
    fresh dortania-clean-nvram
    check strip-nvram-boot-args
    check add-vulkan-payload
    check add-payload-garnetctl
    deploy install
    [ -x "$base/root/Library/Application Support/Garnet/native/garnetctl" ]
    check check-vulkan-installed all-owned

    fresh app-bundle-garnetctl-fallback
    check strip-nvram-boot-args
    check add-vulkan-payload
    mkdir -p "$base/root/Applications/Garnet.app/Contents/Resources"
    printf '#!/bin/sh\nexit 0\n' > "$base/root/Applications/Garnet.app/Contents/Resources/garnetctl"
    chmod 755 "$base/root/Applications/Garnet.app/Contents/Resources/garnetctl"
    deploy install
    grep -Fq '/Applications/Garnet.app/Contents/Resources/garnetctl' \
        "$base/root/Library/LaunchAgents/com.garnet.vulkan-env.plist"
}

case_bootkc_uninstall_full_sip_and_tmp_symlink() {
    fresh bootkc-uninstall-full-sip
    check add-bootkc-payload valid
    check add-vulkan-payload
    check add-payload-garnetctl
    check seed-bootkc-foreign-only-aux
    deploy install --mode bootkc
    check check-bootkc-installed
    # Seed recovery plist, radv-app wrapper, and a world-writable /private/tmp symlink.
    printf 'recovery\n' > "$base/root/Library/LaunchDaemons/com.garnet.recovery.plist"
    mkdir -p "$base/root/usr/local/bin"
    printf '#!/bin/sh\n' > "$base/root/usr/local/bin/radv-app"
    ln -s /nonexistent/user-target "$base/root/private/tmp/garnet-user-symlink"

    : > "$base/trace"
    SUDO_UID=501 deploy uninstall
    check check-bootkc-uninstalled
}

case_cpu_x86_64_v3_gate() {
    fresh cpu-v3-pass
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq 'PREFLIGHT PASS' "$base/output"
    ! grep -Eq 'hw\.optional\.(lzcnt|movbe|popcnt)' "$base/trace"

    fresh cpu-v3-missing-avx2
    before_check
    RDNA4_DEPLOY_TEST_CPU_LEAF7='SMEP BMI1 BMI2' \
        expect_failure 'missing x86_64_v3 feature(s): AVX2' deploy install --check
    assert_check_unchanged

    fresh cpu-v3-missing-osxsave
    before_check
    RDNA4_DEPLOY_TEST_CPU_FEATURES='FPU VME AVX1.0 FMA F16C MOVBE POPCNT VMX' \
        expect_failure 'missing x86_64_v3 feature(s): OSXSAVE' deploy install --check
    assert_check_unchanged

    fresh cpu-v3-missing-lzcnt
    before_check
    RDNA4_DEPLOY_TEST_CPU_EXT='SYSCALL XD LM' \
        expect_failure 'missing x86_64_v3 feature(s): LZCNT' deploy install --check
    assert_check_unchanged

    fresh cpu-v3-hw-optional-mismatch
    before_check
    RDNA4_DEPLOY_TEST_HW_OPT_FAIL='hw.optional.avx2_0' \
        expect_failure 'hw.optional.avx2_0=0' deploy install --check
    assert_check_unchanged

    fresh cpu-v3-baseline-bypass
    before_check
    GARNET_OPT_BASELINE=1 RDNA4_DEPLOY_TEST_CPU_LEAF7='SMEP BMI1 BMI2' \
        deploy install --check
    assert_check_unchanged
    grep -Fq 'PREFLIGHT PASS' "$base/output"
}

case_auxkc_amfianchor_and_optin_bootargs() {
    fresh auxkc-amfianchor-optin
    check add-bootkc-payload valid
    python3 - "$base" "$guid" <<'PY'
import plistlib, sys
from pathlib import Path
base = Path(sys.argv[1])
guid = sys.argv[2]
cfg_path = base / "root/ESP/EFI/OC/config.plist"
doc = plistlib.loads(cfg_path.read_bytes())
doc["NVRAM"]["Add"][guid]["boot-args"] = "-v keepsyms=1 garnet-pat-wc=1 garnet-s3=1 garnet-vrr=1 navi48-stage=17 amfi=0x80"
cfg_path.write_bytes(plistlib.dumps(doc))
PY
    deploy install --check --mode auxkc
    boot_line=$(grep '^BOOT_ARGS=' "$base/output")
    case " ${boot_line#BOOT_ARGS=} " in
        *" amfi=0x80 "*) echo "FAIL: auxkc with AMFIAnchor injected amfi=0x80: $boot_line" >&2; return 1 ;;
    esac
    case " ${boot_line#BOOT_ARGS=} " in
        *" garnet-pat-wc=1 "*) ;;
        *) echo "FAIL: user opt-in garnet-pat-wc=1 was stripped: $boot_line" >&2; return 1 ;;
    esac
    case " ${boot_line#BOOT_ARGS=} " in
        *" garnet-s3=1 "*) ;;
        *) echo "FAIL: user opt-in garnet-s3=1 was stripped: $boot_line" >&2; return 1 ;;
    esac
    case " ${boot_line#BOOT_ARGS=} " in
        *" garnet-vrr=1 "*) ;;
        *) echo "FAIL: user opt-in garnet-vrr=1 was stripped: $boot_line" >&2; return 1 ;;
    esac
    case " ${boot_line#BOOT_ARGS=} " in
        *" navi48-stage=17 "*) echo "FAIL: legacy navi48-stage=17 not stripped: $boot_line" >&2; return 1 ;;
    esac
    deploy install --check --mode auxkc --reset-boot-args
    boot_reset=$(grep '^BOOT_ARGS=' "$base/output")
    case " ${boot_reset#BOOT_ARGS=} " in
        *" garnet-pat-wc=1 "*|*" amfi=0x80 "*)
            echo "FAIL: --reset-boot-args left garnet-* or amfi=0x80: $boot_reset" >&2; return 1 ;;
    esac
}

case_afmf_install_and_uninstall() {
    fresh afmf-install-uninstall
    check add-afmf-payload valid
    mkdir -p "$base/root/usr/local/share/vulkan"
    chmod 700 "$base/root/usr/local" "$base/root/usr/local/share" "$base/root/usr/local/share/vulkan"
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq "AFMF_LIB_INSTALL=$base/root/usr/local/lib/libgarnet_afmf_layer.dylib" "$base/output"
    grep -Fq "AFMF_MANIFEST_INSTALL=$base/root/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json" "$base/output"

    deploy install
    check installed with-lilu
    check check-afmf-installed

    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq "REMOVE=$base/root/usr/local/lib/libgarnet_afmf_layer.dylib" "$base/output"
    grep -Fq "REMOVE=$base/root/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json" "$base/output"

    deploy uninstall
    check uninstalled
    check check-afmf-uninstalled
}

case_afmf_rejections_and_rollback() {
    local bad_variant
    for bad_variant in bad-path bad-name bad-disable bad-disable-type bad-json; do
        fresh "afmf-$bad_variant"
        check add-afmf-payload "$bad_variant"
        before_check
        expect_failure 'Invalid optional/afmf/garnet_afmf_layer.json manifest' deploy install --check
        assert_check_unchanged
    done

    fresh afmf-symlink-payload
    check add-afmf-payload symlink-payload
    before_check
    expect_failure 'Refusing symbolic link inside optional/afmf payload' deploy install --check
    assert_check_unchanged

    fresh afmf-symlink-target-lib
    check add-afmf-payload valid
    mkdir -p "$base/root/usr/local/lib" "$base/outside"
    printf 'keep\n' > "$base/outside/lib.dylib"
    ln -s "$base/outside/lib.dylib" "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib"
    before_check
    expect_failure 'Refusing symbolic-link AFMF install path' deploy install --check
    assert_check_unchanged
    [ "$(cat "$base/outside/lib.dylib")" = keep ]

    fresh afmf-symlink-usr-local-dir-skips-mirror
    check add-afmf-payload valid
    mkdir -p "$base/root/usr/local/share/vulkan" "$base/outside-dir"
    ln -s "$base/outside-dir" "$base/root/usr/local/share/vulkan/implicit_layer.d"
    deploy install
    grep -Fq 'skipping optional /usr/local/share/vulkan/implicit_layer.d AFMF mirror' "$base/output"
    [ -f "$base/root/Library/Vulkan/implicit_layer.d/garnet_afmf_layer.json" ]
    [ -f "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib" ]
    [ ! -e "$base/outside-dir/garnet_afmf_layer.json" ]

    fresh afmf-symlink-primary-dir-fails
    check add-afmf-payload valid
    mkdir -p "$base/root/Library/Vulkan" "$base/outside-primary-dir"
    ln -s "$base/outside-primary-dir" "$base/root/Library/Vulkan/implicit_layer.d"
    before_check
    expect_failure 'Refusing symbolic-link AFMF install path' deploy install --check
    assert_check_unchanged

    fresh afmf-target-is-directory
    check add-afmf-payload valid
    mkdir -p "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib"
    printf 'keep\n' > "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib/sentinel"
    before_check
    expect_failure 'Refusing non-regular AFMF install target' deploy install --check
    assert_check_unchanged
    before
    expect_failure 'Refusing non-regular AFMF install target' deploy install
    check snapshot > "$base/after"
    cmp "$base/before" "$base/after"

    fresh afmf-parent-is-file
    check add-afmf-payload valid
    mkdir -p "$base/root/usr/local/share"
    printf 'not-a-dir\n' > "$base/root/usr/local/share/vulkan"
    before_check
    expect_failure 'Refusing non-directory AFMF install parent path' deploy install --check
    assert_check_unchanged

    fresh afmf-install-rollback
    check add-afmf-payload valid
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    [ ! -e "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib" ]
    [ ! -e "$base/root/usr/local/share/vulkan/implicit_layer.d/garnet_afmf_layer.json" ]

    fresh afmf-upgrade-and-uninstall-rollback
    check add-afmf-payload valid
    deploy install
    check check-afmf-installed
    rm -rf "$base/root/Library/Application Support/Garnet/backups"
    check add-afmf-payload v2
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Installation failed (exit 9)' deploy install
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups'
    [ "$(cat "$base/root/usr/local/lib/libgarnet_afmf_layer.dylib")" = 'afmf-layer-fixture' ]

    check add-afmf-payload valid
    before
    export RDNA4_DEPLOY_STUB_FAIL=sync
    expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    unset RDNA4_DEPLOY_STUB_FAIL
    check rollback 'Library/Application Support/Garnet/backups/uninstall.*'
    check check-afmf-installed
}
case_post_install_watchdog_nvram_arming() {
    local wd_key='6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog'

    # 1. Test sysroot without GARNET_NVRAM_BIN never calls nvram and logs a non-fatal warning.
    fresh watchdog-sysroot-skip
    unset GARNET_NVRAM_BIN
    deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    grep -Fq 'WARN: skipping one-shot boot watchdog NVRAM arming on test sysroot' "$base/output"
    ! grep -Fq 'nvram ' "$base/trace"

    # 2. --check dry-run never invokes nvram even when GARNET_NVRAM_BIN is provided.
    fresh watchdog-check-no-nvram
    GARNET_NVRAM_BIN="$work/bin/nvram" deploy install --check
    grep -Fq 'PREFLIGHT PASS' "$base/output"
    ! grep -Fq 'nvram ' "$base/trace"

    # 3. AuxKC install arms GarnetBootWatchdog=1 once committed.
    fresh watchdog-arm-auxkc
    GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    grep -Fq "watchdog: armed one-shot post-install watchdog (${wd_key}=1)" "$base/output"
    grep -Fqx "nvram ${wd_key}=1" "$base/trace"

    # 4. BootKC install also arms GarnetBootWatchdog=1 once committed.
    fresh watchdog-arm-bootkc
    check add-bootkc-payload valid
    GARNET_NVRAM_BIN="$work/bin/nvram" deploy install --mode bootkc
    grep -Fq 'mode=bootkc' "$base/output"
    grep -Fqx "nvram ${wd_key}=1" "$base/trace"

    # 5. Unsupported/failing NVRAM write is non-fatal (keeps install committed and emits warning).
    fresh watchdog-nvram-fail-nonfatal
    RDNA4_DEPLOY_STUB_FAIL=nvram GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    grep -Fq "WARN: failed to arm one-shot boot watchdog NVRAM (${wd_key}=1); continuing" "$base/output"
    grep -Fqx "nvram ${wd_key}=1" "$base/trace"

    # 6. Rolled-back install never writes GarnetBootWatchdog=1.
    fresh watchdog-rollback-no-nvram
    before
    RDNA4_DEPLOY_STUB_FAIL=sync GARNET_NVRAM_BIN="$work/bin/nvram" \
        expect_failure 'Installation failed (exit 9)' deploy install
    ! grep -Fq 'nvram ' "$base/trace"

    # 7. Parked watchdog (>= 2) overwritten to 1 succeeds when readback confirms 1.
    fresh watchdog-unpark-ok
    RDNA4_DEPLOY_TEST_NVRAM_INITIAL="$(printf '%s\t2' "$wd_key")" \
        GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    grep -Fq "watchdog: armed one-shot post-install watchdog (${wd_key}=1)" "$base/output"
    ! grep -Fq 'still PARKED' "$base/output"

    # 8. Parked watchdog (>= 2) with failing nvram write surfaces explicit ERROR + watchdog reset hint.
    fresh watchdog-parked-write-fail
    RDNA4_DEPLOY_TEST_NVRAM_INITIAL="$(printf '%s\t2' "$wd_key")" \
        RDNA4_DEPLOY_STUB_FAIL=nvram GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    grep -Fq "ERROR: boot watchdog is still PARKED in NVRAM (${wd_key}=2)" "$base/output"
    grep -Fq 'sudo garnetctl watchdog reset' "$base/output"

    # 9. Parked watchdog (>= 2) with silent write no-op is caught by readback.
    fresh watchdog-parked-readback-fail
    RDNA4_DEPLOY_TEST_NVRAM_INITIAL="$(printf '%s\t2' "$wd_key")" \
        RDNA4_DEPLOY_STUB_FAIL=nvram-write-noop GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    grep -Fq "ERROR: boot watchdog is still PARKED in NVRAM (${wd_key}=2)" "$base/output"
    grep -Fq 'sudo garnetctl watchdog reset' "$base/output"

    # 10. A committed install clears disk strikes left by the previous one.
    fresh watchdog-clears-disk-strikes
    mkdir -p "$base/root/Library/Application Support/Garnet"
    printf '2\n' > "$base/root/Library/Application Support/Garnet/.watchdog-unproven-strikes"
    deploy install
    grep -Fq 'INSTALLED ' "$base/output"
    [ ! -e "$base/root/Library/Application Support/Garnet/.watchdog-unproven-strikes" ]
}

case_uninstall_clears_watchdog_nvram() {
    local wd_key='6E727447-6172-4E65-9452-65636F766572:GarnetBootWatchdog'
    local act_key='6E727447-6172-4E65-9452-65636F766572:GarnetRecoverAction'
    local esp_key='6E727447-6172-4E65-9452-65636F766572:GarnetRecoverEspStatus'

    # 1. --check never invokes nvram even when GARNET_NVRAM_BIN is provided.
    fresh uninstall-wd-check
    deploy install
    : > "$base/trace"
    GARNET_NVRAM_BIN="$work/bin/nvram" deploy uninstall --check
    ! grep -Fq 'nvram ' "$base/trace"

    # 2. Test sysroot without GARNET_NVRAM_BIN never calls nvram.
    fresh uninstall-wd-sysroot-skip
    deploy install
    : > "$base/trace"
    unset GARNET_NVRAM_BIN
    deploy uninstall
    grep -Fq 'UNINSTALLED ' "$base/output"
    ! grep -Fq 'nvram ' "$base/trace"

    # 3. --legacy-only keeps current Garnet install and never deletes watchdog/recovery NVRAM keys.
    fresh uninstall-wd-legacy-only
    deploy install
    : > "$base/trace"
    GARNET_NVRAM_BIN="$work/bin/nvram" deploy uninstall --legacy-only
    grep -Fq 'UNINSTALLED legacy_only=1' "$base/output"
    ! grep -Fq 'nvram ' "$base/trace"

    # 4. Normal uninstall after commit deletes all 3 NVRAM keys.
    fresh uninstall-wd-clear
    deploy install
    : > "$base/trace"
    rm -f "$base/trace.nvram-state" "$base/trace.nvram-state.init"
    RDNA4_DEPLOY_TEST_NVRAM_INITIAL="$(printf '%s\t2\n%s\tuninstall\n%s\tok' "$wd_key" "$act_key" "$esp_key")" \
        GARNET_NVRAM_BIN="$work/bin/nvram" deploy uninstall
    grep -Fq 'UNINSTALLED legacy_only=0' "$base/output"
    grep -Fq 'watchdog: cleared GarnetBootWatchdog and recovery NVRAM keys (best-effort)' "$base/output"
    grep -Fqx "nvram -d ${wd_key}" "$base/trace"
    grep -Fqx "nvram -d ${act_key}" "$base/trace"
    grep -Fqx "nvram -d ${esp_key}" "$base/trace"

    # 5. Rolled-back uninstall never clears NVRAM keys.
    fresh uninstall-wd-rollback
    deploy install
    : > "$base/trace"
    before
    RDNA4_DEPLOY_STUB_FAIL=sync GARNET_NVRAM_BIN="$work/bin/nvram" \
        expect_failure 'Uninstall failed (exit 9)' deploy uninstall
    ! grep -Fq 'nvram ' "$base/trace"
}

case_rdna4_navi48_no_flag_install() {
    # Unified RDNA 4 and Navi 48 payloads (covering RX 9060 XT 8/16 GB, RX 9070 XT 0xC0, RX 9070 0xC3, and RX 9070 GRE 0xC2)
    # install cleanly in both AuxKC and BootKC modes without any experimental flag.
    fresh rdna4-auxkc-no-flag
    check set-manifest-target rdna4 '1002:7590,1002:7550,1002:7551' 'navi48 navi44'
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq 'PREFLIGHT PASS' "$base/output"
    deploy install
    check installed with-lilu
    grep -Fqx 'TARGET_SILICON=rdna4' "$base/root/Library/Application Support/Garnet/native/MANIFEST.txt"
    grep -Fqx 'TARGET_PCI_IDS=1002:7590,1002:7550,1002:7551' "$base/root/Library/Application Support/Garnet/native/MANIFEST.txt"

    fresh navi48-bootkc-no-flag
    check add-bootkc-payload valid
    check set-manifest-target navi48 '1002:7550,1002:7551' 'navi48'
    before_check
    deploy install --check --mode bootkc
    assert_check_unchanged
    grep -Fq 'PREFLIGHT PASS' "$base/output"
    grep -Fq 'FIRMWARE_INSTALL=embedded' "$base/output"
    deploy install --mode bootkc
    check check-bootkc-installed
    grep -Fqx 'TARGET_SILICON=navi48' "$base/root/Library/Application Support/Garnet/native/MANIFEST.txt"
    grep -Fqx 'TARGET_PCI_IDS=1002:7550,1002:7551' "$base/root/Library/Application Support/Garnet/native/MANIFEST.txt"
}

case_bootkc_sip_gpubundles_gate() {
    fresh bootkc-sip-gate
    check add-bootkc-payload valid

    local sip_bin="$base/sip-stubs"
    mkdir -p "$sip_bin"
    cat > "$sip_bin/csrutil" <<'SH'
#!/usr/bin/env bash
printf '%b' "${GARNET_TEST_CSRUTIL_OUT:-}"
SH
    cat > "$sip_bin/ioreg" <<'SH'
#!/usr/bin/env bash
printf '%b' "${GARNET_TEST_IOREG_OUT:-}"
SH
    chmod 700 "$sip_bin/csrutil" "$sip_bin/ioreg"

    # 1. Full SIP (0x00000000) blocks BootKC --check and install cleanly with zero disk writes.
    before_check
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --check --mode bootkc
    assert_check_unchanged

    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'csr-active-config 0x0002 or 0x0003' \
        deploy install --mode bootkc
    assert_check_unchanged

    # 2. Kext-only unlock (0x0001) still has Filesystem Protections enabled -> blocked.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: disabled\n\tFilesystem Protections: enabled\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <01000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --check --mode bootkc
    assert_check_unchanged

    # 3. FS-only unlock (0x0002 via ioreg alone) allows BootKC install.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <02000000>\n' \
        deploy install --mode bootkc
    check check-bootkc-installed

    # 3b. EFI-only BootKC update succeeds under Full SIP (0x00000000) without touching /Library/GPUBundles.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        deploy install --mode bootkc --efi-only
    grep -Fq 'bootkc-efi-only:' "$base/output"

    # 3c. In-place GPUBundle upgrade under Full SIP uses garnetctl install swap-dir when ls -lOd is unrestricted.
    cat > "$sip_bin/ls-unrestricted" <<'SH'
#!/usr/bin/env bash
printf 'drwxr-xr-x  3 root  wheel  - 96 Jan  1 00:00 %s\n' "$2"
SH
    cat > "$sip_bin/ls-restricted" <<'SH'
#!/usr/bin/env bash
printf 'drwxr-xr-x  3 root  wheel  restricted 96 Jan  1 00:00 %s\n' "$2"
SH
    cat > "$sip_bin/garnetctl-swap" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
[ "$1" = install ] && [ "$2" = swap-dir ]
a=$3; b=$4; tmp="${a}.swap-tmp.$$"
mv "$a" "$tmp"
mv "$b" "$a"
mv "$tmp" "$b"
SH
    chmod 700 "$sip_bin/ls-unrestricted" "$sip_bin/ls-restricted" "$sip_bin/garnetctl-swap"

    # Restricted runtime flag still blocks Full-SIP upgrade fail-closed.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-restricted" \
    GARNET_CTL_BIN="$sip_bin/garnetctl-swap" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --mode bootkc

    # Unrestricted runtime flag allows in-place swap-dir upgrade under Full SIP leaving Contents.new rollback source.
    printf 'old-marker\n' > "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents/.old-marker"
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-unrestricted" \
    GARNET_CTL_BIN="$sip_bin/garnetctl-swap" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        deploy install --mode bootkc
    grep -Fq 'inplace-upgrade: swapped' "$base/output"
    [ -f "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents.new/.old-marker" ]
    [ ! -e "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents/.old-marker" ]
    rm -rf "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents.new"

    # 3d. Payload adding GarnetZinkGLDriver.bundle is blocked under Full SIP when bundle does not exist yet.
    check add-zink-gl-bundle-payload
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-unrestricted" \
    GARNET_CTL_BIN="$sip_bin/garnetctl-swap" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --mode bootkc

    # Install GarnetZinkGLDriver.bundle with FS unlock (0x0002), then verify restricted blocks and unrestricted swaps in-place under Full SIP.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <02000000>\n' \
        deploy install --mode bootkc
    [ -f "$base/root/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/MacOS/GarnetZinkGLDriver" ]

    cat > "$sip_bin/ls-zink-restricted" <<'SH'
#!/usr/bin/env bash
case "$2" in
    *GarnetZinkGLDriver.bundle*) printf 'drwxr-xr-x  3 root  wheel  restricted 96 Jan  1 00:00 %s\n' "$2" ;;
    *) printf 'drwxr-xr-x  3 root  wheel  - 96 Jan  1 00:00 %s\n' "$2" ;;
esac
SH
    chmod 700 "$sip_bin/ls-zink-restricted"
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-zink-restricted" \
    GARNET_CTL_BIN="$sip_bin/garnetctl-swap" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --mode bootkc

    printf 'old-zink\n' > "$base/root/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/.old-zink"
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-unrestricted" \
    GARNET_CTL_BIN="$sip_bin/garnetctl-swap" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        deploy install --mode bootkc
    [ -f "$base/root/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents.new/.old-zink" ]
    [ ! -e "$base/root/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents/.old-zink" ]
    rm -rf "$base/root/Library/GPUBundles/GarnetZinkGLDriver.bundle/Contents.new" \
           "$base/root/Library/GPUBundles/GarnetMetal.bundle/Contents.new"

    # 4. Full SIP blocks uninstall when /Library/GPUBundles/GarnetMetal.bundle is present.
    before_check
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy uninstall
    assert_check_unchanged

    # 5. FS-only unlock (0x0002 via csrutil Filesystem Protections: disabled) allows uninstall.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: unknown (Custom Configuration).\n\tKext Signing: enabled\n\tFilesystem Protections: disabled\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <02000000>\n' \
        deploy uninstall
    [ ! -e "$base/root/Library/GPUBundles/GarnetMetal.bundle" ]
    [ ! -e "$base/root/Library/Application Support/Garnet/firmware" ]
    [ ! -e "$base/root/ESP/EFI/OC/Kexts/Garnet.kext" ]
    [ ! -e "$base/root/ESP/EFI/OC/Kexts/GarnetAccel.kext" ]

    # 6. Full SIP allows uninstall when no /Library/GPUBundles targets remain.
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_TEST_CSRUTIL_OUT='System Integrity Protection status: enabled.\n' \
    GARNET_TEST_IOREG_OUT='    "csr-active-config" = <00000000>\n' \
        deploy uninstall
}

case_hdau_smc_auxkc_install_and_uninstall() {
    # 1. Without VirtualSMC in config.plist, SMCGarnetGPU.kext is staged with Enabled=false + notice.
    fresh hdau-smc-auxkc-no-vsmc
    check add-hdau-payload 0.0.673 valid
    check add-smc-payload valid
    before_check
    deploy install --check
    assert_check_unchanged
    grep -Fq 'staged SMCGarnetGPU.kext with Enabled=false' "$base/output"
    deploy install
    check check-hdau-smc-auxkc disabled

    # 2. VirtualSMC ordered before Lilu keeps SMCGarnetGPU.kext disabled.
    fresh hdau-smc-auxkc-bad-vsmc-order
    check add-virtualsmc-to-esp before-lilu
    check add-hdau-payload 0.0.673 valid
    check add-smc-payload valid
    deploy install
    check check-hdau-smc-auxkc disabled

    # 3. With Lilu < VirtualSMC enabled, SMCGarnetGPU.kext is auto-enabled right after VirtualSMC.
    fresh hdau-smc-auxkc-with-vsmc
    check add-virtualsmc-to-esp after-lilu
    check add-hdau-payload 0.0.673 valid
    check add-smc-payload valid
    deploy install
    grep -Fq 'enabled SMCGarnetGPU.kext after VirtualSMC.kext' "$base/output"
    check check-hdau-smc-auxkc enabled

    # 4. Uninstall cleanly removes GarnetHDAU.kext (AuxKC + /L/E) and SMCGarnetGPU.kext (EFI/OC/Kexts + Kernel.Add).
    deploy uninstall
    check check-hdau-smc-uninstalled
    python3 - "$base/root/Library/KernelCollections/AuxiliaryKernelExtensions.kc" <<'PY'
import plistlib, sys
ids = {item["CFBundleIdentifier"] for item in plistlib.loads(open(sys.argv[1], "rb").read())["_PrelinkInfoDictionary"]}
assert ids == {"com.example.foreign"}, ids
PY
}

case_hdau_smc_bootkc_install_and_uninstall() {
    fresh hdau-smc-bootkc
    check add-bootkc-payload valid
    check add-virtualsmc-to-esp after-lilu
    check add-hdau-payload 0.0.673 valid
    check add-bootkc-hdau-payload 0.2.1 valid
    check add-smc-payload valid
    check seed-bootkc-foreign-only-aux
    before_check
    deploy install --check --mode bootkc
    assert_check_unchanged
    grep -Fq 'BOOTKC_KERNEL_ADD=Garnet.kext GarnetHDAU.kext GarnetAccel.kext' "$base/output"

    deploy install --mode bootkc
    check check-hdau-smc-bootkc

    deploy uninstall
    check check-hdau-smc-uninstalled
}

case_hdau_smc_security_and_version_gates() {
    # 1. verify_vsmc_plugin_kext rejects org.garnet.* dependency, non-whitelisted library, or missing Lilu/VirtualSMC.
    fresh smc-reject-garnet-dep
    check add-smc-payload forbidden-garnet-dep
    before_check
    expect_failure 'declaring forbidden Garnet dependency: org.garnet.driver' deploy install --check
    assert_check_unchanged

    fresh smc-reject-non-whitelisted
    check add-smc-payload non-whitelisted-lib
    before_check
    expect_failure 'declaring non-whitelisted library: com.example.other' deploy install --check
    assert_check_unchanged

    fresh smc-reject-missing-lilu
    check add-smc-payload missing-lilu-lib
    before_check
    expect_failure 'must declare as.vit9696.Lilu' deploy install --check
    assert_check_unchanged

    fresh smc-reject-missing-vsmc
    check add-smc-payload missing-vsmc-lib
    before_check
    expect_failure 'must declare as.vit9696.VirtualSMC' deploy install --check
    assert_check_unchanged

    # 2. verify_bootkc_kext STILL rejects as.vit9696.Lilu on both Garnet.kext and GarnetHDAU.kext.
    fresh bootkc-garnet-lilu-still-rejected
    check add-bootkc-payload valid
    check add-bootkc-hdau-payload 0.2.1 garnet-lilu-dep
    before_check
    expect_failure 'Refusing BootKC kext BootKC Garnet.kext that declares forbidden library as.vit9696.Lilu' \
        deploy install --check --mode bootkc
    assert_check_unchanged

    fresh bootkc-hdau-lilu-rejected
    check add-bootkc-payload valid
    check add-bootkc-hdau-payload 0.2.1 lilu-dep
    before_check
    expect_failure 'Refusing BootKC kext BootKC GarnetHDAU.kext that declares forbidden library as.vit9696.Lilu' \
        deploy install --check --mode bootkc
    assert_check_unchanged

    # 3. AuxKC GarnetHDAU.kext declaring Lilu is also rejected.
    fresh auxkc-hdau-lilu-rejected
    check add-hdau-payload 0.0.673 lilu-dep
    before_check
    expect_failure 'Payload GarnetHDAU.kext must not declare a Lilu dependency' deploy install --check
    assert_check_unchanged

    # 4. CFBundleVersion lockstep mismatch between Garnet.kext and GarnetHDAU.kext fails in both AuxKC and BootKC.
    fresh auxkc-hdau-version-mismatch
    check add-hdau-payload 0.0.999 valid
    before_check
    expect_failure 'Payload Garnet.kext (0.0.673) and GarnetHDAU.kext (0.0.999) CFBundleVersion mismatch' \
        deploy install --check
    assert_check_unchanged

    fresh bootkc-hdau-version-mismatch
    check add-bootkc-payload valid
    check add-bootkc-hdau-payload 0.2.9 valid
    before_check
    expect_failure 'BootKC Garnet.kext (0.2.1) and GarnetHDAU.kext (0.2.9) CFBundleVersion mismatch' \
        deploy install --check --mode bootkc
    assert_check_unchanged
}

case_esp_free_space_preflight() {
    # 1. Tight ESP on fresh BootKC install (~2 MiB staged + 4 MiB margin > 5000 KiB available):
    #    both --check and real install fail closed with zero ESP or system mutations.
    fresh esp-space-preflight
    check add-bootkc-payload valid
    check pad-bootkc-garnet 2048
    check seed-bootkc-foreign-only-aux
    before_check
    GARNET_ESP_FREE_KIB_OVERRIDE=5000 expect_failure 'Insufficient free space on ESP' \
        deploy install --check --mode bootkc
    assert_check_unchanged
    # Invalid override value also fails closed with zero mutations.
    GARNET_ESP_FREE_KIB_OVERRIDE=bogus expect_failure 'Invalid GARNET_ESP_FREE_KIB_OVERRIDE' \
        deploy install --check --mode bootkc
    assert_check_unchanged
    # Real install (non---check) also fails closed before creating backups or touching ESP.
    before
    GARNET_ESP_FREE_KIB_OVERRIDE=5000 expect_failure 'Insufficient free space on ESP' \
        deploy install --mode bootkc
    check rollback

    # 2. Sufficient ESP free space succeeds on fresh BootKC install.
    GARNET_ESP_FREE_KIB_OVERRIDE=16384 deploy install --check --mode bootkc
    grep -Fq 'PREFLIGHT PASS' "$base/output"
    grep -Fq 'ESP_FREE_KIB=16384 ' "$base/output"
    GARNET_ESP_FREE_KIB_OVERRIDE=16384 deploy install --mode bootkc
    [ -f "$base/root/ESP/EFI/OC/Kexts/Garnet.kext/Contents/Resources/esp-space-fixture.bin" ]

    # 3. In-place upgrade credits existing replaced ESP kexts: net delta ~ 0 -> clamped to 4096 KiB
    #    margin, so 5000 KiB (which failed fresh install) now passes while 4095 KiB still fails closed.
    before
    GARNET_ESP_FREE_KIB_OVERRIDE=4095 expect_failure 'Insufficient free space on ESP' \
        deploy install --mode bootkc
    check rollback
    before_check
    GARNET_ESP_FREE_KIB_OVERRIDE=5000 deploy install --check --mode bootkc
    grep -Fq 'ESP_FREE_KIB=5000 ' "$base/output"
    needed_kib=$(awk '/^ESP_FREE_KIB=5000 ESP_NEEDED_KIB=/{sub(/^.*ESP_NEEDED_KIB=/, ""); print $1; exit}' "$base/output")
    [ -n "$needed_kib" ] && [ "$needed_kib" -ge 4096 ] && [ "$needed_kib" -le 4160 ]
    assert_check_unchanged
    GARNET_ESP_FREE_KIB_OVERRIDE=5000 deploy install --mode bootkc
    ! grep -Fq 'Installation failed' "$base/output"
}

case_post_install_shader_prewarm() {
    fresh post-install-shader-prewarm
    local prewarm_log="$base/prewarm.log"
    local mock_ok="$base/mock-prewarm-ok"
    local mock_fail="$base/mock-prewarm-fail"
    cat > "$mock_ok" <<'SH'
#!/bin/sh
printf 'umask=%s %s\n' "$(umask)" "$*" >> "$MOCK_PREWARM_LOG"
cache_dir=""
prev=""
for arg in "$@"; do
    if [ "$prev" = "--cache-dir" ]; then
        cache_dir="$arg"
    fi
    prev="$arg"
done
if [ -n "$cache_dir" ]; then
    mkdir -p "$cache_dir/grba-v4/part0"
    printf 'GRBA' > "$cache_dir/grba-v4/part0/sample.grba"
    chmod 0700 "$cache_dir/grba-v4" "$cache_dir/grba-v4/part0"
    chmod 0600 "$cache_dir/grba-v4/part0/sample.grba"
fi
printf 'garnet-shader-prewarm status=ok planned=23 compiled=23 failed=0\n'
exit 0
SH
    cat > "$mock_fail" <<'SH'
#!/bin/sh
printf 'FAIL %s\n' "$*" >> "$MOCK_PREWARM_LOG"
printf 'driver not ready\n' >&2
exit 1
SH
    chmod 755 "$mock_ok" "$mock_fail"

    # 1. Normal install invokes the post-install prewarm hook under umask 022 and normalizes cache modes.
    MOCK_PREWARM_LOG="$prewarm_log" GARNET_SHADER_PREWARM_BIN="$mock_ok" deploy install
    local pdir="$base/root/Library/Application Support/Garnet/cache/pso-prewarm"
    [ -d "$pdir" ]
    grep -Fq 'umask=0022 ' "$prewarm_log"
    grep -Fq -- '--cache-dir ' "$prewarm_log"
    grep -Fq '/Library/Application Support/Garnet/cache/pso-prewarm' "$prewarm_log"
    grep -Fq 'prewarm: garnet-shader-prewarm status=ok' "$base/output"
    python3 -c '
import os, stat, sys
p = sys.argv[1]
for rel, want in (("", 0o755), ("grba-v4", 0o755), ("grba-v4/part0", 0o755), ("grba-v4/part0/sample.grba", 0o644)):
    full = os.path.join(p, rel) if rel else p
    got = stat.S_IMODE(os.lstat(full).st_mode)
    assert got == want, (full, oct(got), oct(want))
' "$pdir"

    # 1b. Uninstall reports and removes cache/pso-prewarm.
    before_check
    deploy uninstall --check
    assert_check_unchanged
    grep -Fq "REMOVE=$pdir" "$base/output"
    deploy uninstall
    [ ! -e "$pdir" ] && [ ! -L "$pdir" ]

    # 2. GARNET_SKIP_SHADER_PREWARM=1 skips the hook cleanly.
    : > "$prewarm_log"
    MOCK_PREWARM_LOG="$prewarm_log" GARNET_SKIP_SHADER_PREWARM=1 GARNET_SHADER_PREWARM_BIN="$mock_ok" deploy install
    [ ! -s "$prewarm_log" ]
    grep -Fq 'prewarm: skipped (GARNET_SKIP_SHADER_PREWARM=1)' "$base/output"

    # 3. Non-zero exit from prewarm tool is non-fatal and never fails install.
    : > "$prewarm_log"
    MOCK_PREWARM_LOG="$prewarm_log" GARNET_SHADER_PREWARM_BIN="$mock_fail" deploy install
    grep -Fq '^' "$prewarm_log" || [ -s "$prewarm_log" ]
    grep -Fq 'WARN: shader precompilation did not complete' "$base/output"
    grep -Fq 'INSTALLED profile=native' "$base/output"
}

case_upgrade_03x_040_and_downgrade_cleanup() {
    # 1. 0.3.x -> 0.4.0 upgrade reclaims stale /private/var/tmp/garnet-spv files (ignoring symlinks)
    #    and refreshes an existing Garnet-managed radeon_icd.x86_64.json even when payload omits optional/vulkan/radeon_icd.x86_64.json.
    fresh upgrade-03x-to-040
    mkdir -p "$base/root/private/var/tmp/garnet-spv/sub" "$base/root/Library/Vulkan/icd.d"
    printf 'stale-03x-spv\n' > "$base/root/private/var/tmp/garnet-spv/sub/entry.spv"
    printf 'keep-target\n' > "$base/keep-outside"
    ln -s "$base/keep-outside" "$base/root/private/var/tmp/garnet-spv/symlink-keep"
    printf '{"file_format_version":"1.0.0","ICD":{"library_path":"/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib","api_version":"1.3.0"}}\n' \
        > "$base/root/Library/Vulkan/icd.d/radeon_icd.x86_64.json"

    check add-vulkan-payload
    rm -f "$base/payload/optional/vulkan/radeon_icd.x86_64.json"
    printf '#!/bin/sh\nexit 0\n' > "$base/payload/garnet-shader-prewarm"
    chmod 755 "$base/payload/garnet-shader-prewarm"
    python3 - "$base/payload" <<'PY'
import hashlib, sys
from pathlib import Path
p = Path(sys.argv[1])
files = sorted(x for x in p.rglob("*") if x.is_file() and x.name != "SHA256SUMS")
with (p / "SHA256SUMS").open("w") as f:
    for x in files:
        f.write(f"{hashlib.sha256(x.read_bytes()).hexdigest()}  ./{x.relative_to(p).as_posix()}\n")
PY
    GARNET_SKIP_SHADER_PREWARM=1 deploy install
    [ -d "$base/root/private/var/tmp/garnet-spv" ]
    [ ! -e "$base/root/private/var/tmp/garnet-spv/sub" ]
    [ -L "$base/root/private/var/tmp/garnet-spv/symlink-keep" ]
    [ -f "$base/keep-outside" ]
    [ -d "$base/root/Library/GPUBundles/GarnetVulkan.bundle" ]
    [ -f "$base/root/Library/Application Support/Garnet/native/garnet-shader-prewarm" ]
    [ -d "$base/root/Library/Application Support/Garnet/cache/pso-prewarm" ]
    grep -Fq '/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib' \
        "$base/root/Library/Vulkan/icd.d/radeon_icd.x86_64.json"

    # 2. 0.4.0 -> 0.3.x downgrade: build a pre-0.4.0 payload (bundled RADV inside GarnetMetal.bundle, no GarnetVulkan / prewarm).
    rm -rf "$base/payload/optional/vulkan" "$base/payload/garnet-shader-prewarm"
    mkdir -p "$base/GarnetMetal.bundle/Contents/Resources"
    printf 'legacy-03x-radv\n' > "$base/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
    chmod 755 "$base/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib"
    python3 - "$base/GarnetMetal.bundle" "$base/payload" <<'PY'
import hashlib, sys, tarfile
from pathlib import Path
bundle, payload = Path(sys.argv[1]), Path(sys.argv[2])
with tarfile.open(payload / "GarnetMetal.bundle.tar", "w") as ar:
    ar.add(bundle, arcname=bundle.name)
files = sorted(x for x in payload.rglob("*") if x.is_file() and x.name != "SHA256SUMS")
with (payload / "SHA256SUMS").open("w") as f:
    for x in files:
        f.write(f"{hashlib.sha256(x.read_bytes()).hexdigest()}  ./{x.relative_to(payload).as_posix()}\n")
PY

    # 2a. Full SIP (0x00000000) must block downgrade fail-closed because GarnetVulkan.bundle deletion mutates /Library/GPUBundles.
    local sip_bin="$base/sip-downgrade-stubs"
    mkdir -p "$sip_bin"
    cat > "$sip_bin/csrutil" <<'SH'
#!/usr/bin/env bash
printf 'System Integrity Protection status: enabled.\n'
SH
    cat > "$sip_bin/ioreg" <<'SH'
#!/usr/bin/env bash
printf '    "csr-active-config" = <00000000>\n'
SH
    cat > "$sip_bin/ls-unrestricted" <<'SH'
#!/usr/bin/env bash
printf 'drwxr-xr-x  3 root  wheel  - 96 Jan  1 00:00 %s\n' "$2"
SH
    chmod 700 "$sip_bin/csrutil" "$sip_bin/ioreg" "$sip_bin/ls-unrestricted"
    GARNET_CSRUTIL_BIN="$sip_bin/csrutil" \
    GARNET_IOREG_BIN="$sip_bin/ioreg" \
    GARNET_LS_BIN="$sip_bin/ls-unrestricted" \
        expect_failure 'Full SIP protects /Library/GPUBundles (SF_RESTRICTED)' \
        deploy install --check
    [ -d "$base/root/Library/GPUBundles/GarnetVulkan.bundle" ]

    # 2b. Unlocked FS-SIP performs symmetric 0.4.0 artifact cleanup, rewrites ICD back to GarnetMetal.bundle, and deletes garnet-od-state NVRAM.
    : > "$base/trace"
    rm -f "$base/trace.nvram-state" "$base/trace.nvram-state.init"
    RDNA4_DEPLOY_TEST_NVRAM_INITIAL="$(printf 'garnet-od-state\tarmed')" \
        GARNET_NVRAM_BIN="$work/bin/nvram" deploy install
    [ ! -e "$base/root/Library/GPUBundles/GarnetVulkan.bundle" ]
    [ ! -e "$base/root/Library/Application Support/Garnet/native/garnet-shader-prewarm" ]
    [ ! -e "$base/root/Library/Application Support/Garnet/cache/pso-prewarm" ]
    grep -Fq '/Library/GPUBundles/GarnetMetal.bundle/Contents/Resources/libvulkan_radeon.dylib' \
        "$base/root/Library/Vulkan/icd.d/radeon_icd.x86_64.json"
    grep -Fqx 'nvram -d garnet-od-state' "$base/trace"
}

base=
failures=0
run_case() {
    local name=$1 fn=$2 rc=0
    case "$name" in ${RDNA4_DEPLOY_TEST_CASE:-*}) ;; *) return 0;; esac
    set +e
    (set -e; "$fn") > "$work/case-output" 2>&1
    rc=$?
    set -e
    if [ "$rc" -eq 0 ]; then
        printf 'CASE_PASS %s\n' "$name"
    else
        local failed_base=
        [ ! -f "$work/last-base" ] || failed_base=$(cat "$work/last-base")
        printf 'CASE_FAIL %s exit=%s\n' "$name" "$rc"
        cat "$work/case-output"
        [ -z "$failed_base" ] || [ ! -f "$failed_base/output" ] || cat "$failed_base/output"
        failures=$((failures + 1))
    fi
}
run_case a-install-check case_check
run_case b-native-install-order-deps-cleanup case_install
run_case b2-install-uncommitted-exit case_install_uncommitted_exit
run_case c-no-lilu-required case_no_lilu_required
run_case d-missing-garnet case_missing_garnet
run_case e-lilu-dependency-rejected case_lilu_dependency_rejected
run_case f-tampered-payload case_tampered_payload
run_case f2-payload-changed-after-verification case_payload_changed_after_verification
run_case g-install-rollback case_install_rollback
run_case h-aux-inspect-rollback case_aux_inspect_rollback
run_case i-loaded-job-rollback case_loaded_job_rollback
run_case j-bad-legacy-identity case_bad_legacy_identity
run_case j2-bad-current-component case_bad_current_component
run_case k-uninstall-check case_uninstall_check
run_case l-uninstall case_uninstall
run_case m-uninstall-rollback case_uninstall_rollback
run_case m2-uninstall-uncommitted-exit case_uninstall_uncommitted_exit
run_case n-uninstall-preboot-failure case_uninstall_preboot_failure
run_case o-vm-refusal case_vm_refusal
run_case p-legacy-only case_legacy_only
run_case q-manifest-inputs case_manifest_inputs
run_case r-payload-identity case_bad_payload_identity
run_case s-aux-preservation case_aux_preservation
run_case t-v010-migration-idempotent case_v010_migration_idempotent
run_case u-controlled-rejected case_controlled_rejected
run_case v-macos-version-gate case_macos_version_gate
run_case w-vadriver-install-uninstall case_vadriver_install_uninstall
run_case w2-vadriver-rejections case_vadriver_rejections
run_case w3-vadriver-rollback case_vadriver_rollback
run_case x1-bootkc-check case_bootkc_check
run_case x2-bootkc-install-full-sip case_bootkc_install_full_sip
run_case x3-bootkc-rejections case_bootkc_rejections
run_case x4-bootkc-rollback case_bootkc_rollback
run_case y1-vulkan-install-and-uninstall case_vulkan_install_and_uninstall
run_case y2-vulkan-preserve-foreign-usr-local case_vulkan_preserve_foreign_usr_local
run_case y3-vulkan-install-uninstall-rollback case_vulkan_rollback
run_case z1-kmod-abi-gate-rejects-broken-kext case_kmod_abi_gate
run_case z2-dortania-missing-boot-args-and-garnetctl case_dortania_missing_boot_args_and_garnetctl
run_case z3-bootkc-uninstall-full-sip-and-tmp-symlink case_bootkc_uninstall_full_sip_and_tmp_symlink
run_case z4-opengl-install-and-uninstall case_opengl_install_and_uninstall
run_case z5-opengl-java-tool-options-preservation case_opengl_java_tool_options_preservation
run_case z6-opengl-rejections-and-rollback case_opengl_rejections_and_rollback
run_case z7-cpu-x86_64-v3-gate case_cpu_x86_64_v3_gate
run_case z8-auxkc-amfianchor-and-optin-bootargs case_auxkc_amfianchor_and_optin_bootargs
run_case z9-afmf-install-and-uninstall case_afmf_install_and_uninstall
run_case z10-afmf-rejections-and-rollback case_afmf_rejections_and_rollback
run_case z11-post-install-watchdog-nvram-arming case_post_install_watchdog_nvram_arming
run_case z12-rdna4-navi48-no-flag-install case_rdna4_navi48_no_flag_install
run_case z13-uninstall-clears-watchdog-nvram case_uninstall_clears_watchdog_nvram
run_case z14-bootkc-sip-gpubundles-gate case_bootkc_sip_gpubundles_gate
run_case z15-hdau-smc-auxkc-install-and-uninstall case_hdau_smc_auxkc_install_and_uninstall
run_case z16-hdau-smc-bootkc-install-and-uninstall case_hdau_smc_bootkc_install_and_uninstall
run_case z17-hdau-smc-security-and-version-gates case_hdau_smc_security_and_version_gates
run_case z18-post-install-shader-prewarm case_post_install_shader_prewarm
run_case z18-esp-free-space-preflight case_esp_free_space_preflight
run_case z19-dev-metal-bundle-refused case_dev_metal_bundle_refused
run_case z20-vaulted-opencore-refused case_vaulted_opencore_refused
run_case z21-upgrade-03x-040-and-downgrade-cleanup case_upgrade_03x_040_and_downgrade_cleanup
printf 'DEPLOY_SUITE cases=56 filter=%s failures=%s hardware_commands=stubbed installation=not_performed\n' "${RDNA4_DEPLOY_TEST_CASE:-all}" "$failures"
[ "$failures" -eq 0 ]
