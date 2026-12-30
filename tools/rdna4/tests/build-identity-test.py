#!/usr/bin/env python3
"""Host tests for tools/rdna4/build_identity.py and build-all label checks."""

import hashlib
import os
import pathlib
import plistlib
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = pathlib.Path(__file__).resolve().parents[3]
SCRIPT_DIR = REPO / "tools" / "rdna4"
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import build_identity  # noqa: E402


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def make_kext(
    path: pathlib.Path,
    bundle_id: str,
    executable: str,
    version: str,
    libraries=None,
    binary_bytes: bytes = b"\xcf\xfa\xed\xfe\x07\x00\x00\x01garnet-binary\n",
    extra_plist=None,
):
    contents = path / "Contents"
    macos = contents / "MacOS"
    macos.mkdir(parents=True, exist_ok=True)
    plist = {
        "CFBundleIdentifier": bundle_id,
        "CFBundleExecutable": executable,
        "CFBundleVersion": version,
        "CFBundleShortVersionString": version,
    }
    if libraries is not None:
        plist["OSBundleLibraries"] = libraries
    if bundle_id == "org.garnet.accel" and (not extra_plist or "IOKitPersonalities" not in extra_plist):
        plist["IOKitPersonalities"] = {
            "GarnetAccelerator": {
                "CFBundleIdentifier": "org.garnet.accel",
                "IOClass": "GarnetAccelerator",
                "IOMatchCategory": "IOAccelerator",
                "IOPCIPrimaryMatch": "0x75501002 0x75511002 0x75901002",
                "IOProbeScore": 1000,
                "IOPropertyMatch": {"Garnet,AccelLink": True},
                "IOProviderClass": "IOPCIDevice",
                "MetalPluginClassName": "GarnetDevice",
                "MetalPluginName": "GarnetMetal",
            }
        }
    if extra_plist:
        plist.update(extra_plist)
    with (contents / "Info.plist").open("wb") as stream:
        plistlib.dump(plist, stream)
    exe_path = macos / executable
    exe_path.write_bytes(binary_bytes)
    exe_path.chmod(0o755)
    return contents / "Info.plist", exe_path


def parse_kv(text: str) -> dict:
    parsed = {}
    for line in text.splitlines():
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        parsed[key] = value
    return parsed


class BuildIdentityTests(unittest.TestCase):
    def setUp(self):
        scratch_root = pathlib.Path(os.environ["TMPDIR"]) if "TMPDIR" in os.environ else REPO / "temp" / "scratch"
        scratch_root.mkdir(parents=True, exist_ok=True)
        self._tmpdir = tempfile.TemporaryDirectory(
            prefix="build-identity-test.",
            dir=str(scratch_root),
        )
        self.root = pathlib.Path(self._tmpdir.name)

    def tearDown(self):
        self._tmpdir.cleanup()

    def run_cli(self, *args: str, env=None) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, "-B", str(SCRIPT_DIR / "build_identity.py"), *args],
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )

    def test_valid_garnet_and_accel_and_manifest(self):
        garnet_kext = self.root / "Garnet.kext"
        g_plist, g_exe = make_kext(
            garnet_kext,
            "org.garnet.driver",
            "Garnet",
            "0.0.673",
            libraries={"com.apple.iokit.IOPCIFamily": "2.9"},
        )
        accel_kext = self.root / "GarnetAccel.kext"
        a_plist, a_exe = make_kext(
            accel_kext,
            "org.garnet.accel",
            "GarnetAccel",
            "0.0.8",
            libraries={"com.apple.iokit.IOAcceleratorFamily2": "400.0"},
        )

        g_res = self.run_cli("garnet", str(garnet_kext))
        self.assertEqual(g_res.returncode, 0, g_res.stderr)
        g_kv = parse_kv(g_res.stdout)
        self.assertEqual(g_kv["garnet.bundle"], "Garnet.kext")
        self.assertEqual(g_kv["garnet.identifier"], "org.garnet.driver")
        self.assertEqual(g_kv["garnet.executable"], "Garnet")
        self.assertEqual(g_kv["garnet.version"], "0.0.673")
        self.assertEqual(g_kv["garnet.standalone"], "true")
        self.assertEqual(g_kv["garnet.legacy_identity"], "absent")
        self.assertEqual(g_kv["garnet.info_plist_sha256"], sha256_bytes(g_plist.read_bytes()))
        self.assertEqual(g_kv["garnet.executable_sha256"], sha256_bytes(g_exe.read_bytes()))

        a_res = self.run_cli("accel", str(accel_kext))
        self.assertEqual(a_res.returncode, 0, a_res.stderr)
        a_kv = parse_kv(a_res.stdout)
        self.assertEqual(a_kv["accel.bundle"], "GarnetAccel.kext")
        self.assertEqual(a_kv["accel.identifier"], "org.garnet.accel")
        self.assertEqual(a_kv["accel.executable"], "GarnetAccel")
        self.assertEqual(a_kv["accel.version"], "0.0.8")
        self.assertEqual(a_kv["accel.standalone"], "true")
        self.assertEqual(a_kv["accel.legacy_identity"], "absent")
        self.assertEqual(a_kv["accel.info_plist_sha256"], sha256_bytes(a_plist.read_bytes()))
        self.assertEqual(a_kv["accel.executable_sha256"], sha256_bytes(a_exe.read_bytes()))

        g_file = self.root / "garnet.id"
        a_file = self.root / "accel.id"
        g_file.write_text(g_res.stdout)
        a_file.write_text(a_res.stdout)
        m_res = self.run_cli(
            "manifest",
            "--garnet-identity",
            str(g_file),
            "--accel-identity",
            str(a_file),
        )
        self.assertEqual(m_res.returncode, 0, m_res.stderr)
        m_kv = parse_kv(m_res.stdout)
        self.assertEqual(m_kv["FORMAT"], "garnet-delivery-v1")
        self.assertEqual(m_kv["GARNET_BUNDLE_ID"], "org.garnet.driver")
        self.assertEqual(m_kv["GARNET_VERSION"], "0.0.673")
        self.assertEqual(m_kv["GARNET_EXECUTABLE_SHA256"], g_kv["garnet.executable_sha256"])
        self.assertEqual(m_kv["GARNET_INFO_SHA256"], g_kv["garnet.info_plist_sha256"])
        self.assertEqual(m_kv["GARNET_STANDALONE"], "true")
        self.assertEqual(m_kv["ACCEL_BUNDLE_ID"], "org.garnet.accel")
        self.assertEqual(m_kv["ACCEL_VERSION"], "0.0.8")
        self.assertEqual(m_kv["ACCEL_EXECUTABLE_SHA256"], a_kv["accel.executable_sha256"])
        self.assertEqual(m_kv["ACCEL_INFO_SHA256"], a_kv["accel.info_plist_sha256"])
        self.assertEqual(m_kv["ACCEL_STANDALONE"], "true")
        self.assertNotIn("PCIBARCOMPAT_BUNDLE_ID", m_kv)

    def test_valid_pcibarcompat_and_optional_manifest(self):
        garnet_kext = self.root / "Garnet.kext"
        make_kext(garnet_kext, "org.garnet.driver", "Garnet", "0.0.673")
        accel_kext = self.root / "GarnetAccel.kext"
        make_kext(accel_kext, "org.garnet.accel", "GarnetAccel", "0.0.8")
        compat_kext = self.root / "GarnetPCIBarCompat.kext"
        c_plist, c_exe = make_kext(
            compat_kext,
            "org.garnet.pcibarcompat",
            "GarnetPCIBarCompat",
            "1.0.0",
            libraries={
                "com.apple.iokit.IOPCIFamily": "1.1",
                "com.apple.kpi.iokit": "20.0",
                "com.apple.kpi.libkern": "20.0",
                "com.apple.kpi.mach": "20.0",
                "com.apple.kpi.unsupported": "20.0",
            },
            extra_plist={"OSBundleRequired": "Root"},
        )
        c_res = self.run_cli("pcibarcompat", str(compat_kext))
        self.assertEqual(c_res.returncode, 0, c_res.stderr)
        c_kv = parse_kv(c_res.stdout)
        self.assertEqual(c_kv["pcibarcompat.bundle"], "GarnetPCIBarCompat.kext")
        self.assertEqual(c_kv["pcibarcompat.identifier"], "org.garnet.pcibarcompat")
        self.assertEqual(c_kv["pcibarcompat.executable"], "GarnetPCIBarCompat")
        self.assertEqual(c_kv["pcibarcompat.version"], "1.0.0")
        self.assertEqual(c_kv["pcibarcompat.standalone"], "true")
        self.assertEqual(c_kv["pcibarcompat.legacy_identity"], "absent")
        self.assertEqual(c_kv["pcibarcompat.info_plist_sha256"], sha256_bytes(c_plist.read_bytes()))
        self.assertEqual(c_kv["pcibarcompat.executable_sha256"], sha256_bytes(c_exe.read_bytes()))

        g_file = self.root / "g.id"
        a_file = self.root / "a.id"
        c_file = self.root / "c.id"
        g_file.write_text(self.run_cli("garnet", str(garnet_kext)).stdout)
        a_file.write_text(self.run_cli("accel", str(accel_kext)).stdout)
        c_file.write_text(c_res.stdout)
        m_res = self.run_cli(
            "manifest",
            "--garnet-identity",
            str(g_file),
            "--accel-identity",
            str(a_file),
            "--pcibarcompat-identity",
            str(c_file),
        )
        self.assertEqual(m_res.returncode, 0, m_res.stderr)
        m_kv = parse_kv(m_res.stdout)
        self.assertEqual(m_kv["PCIBARCOMPAT_BUNDLE_ID"], "org.garnet.pcibarcompat")
        self.assertEqual(m_kv["PCIBARCOMPAT_VERSION"], "1.0.0")
        self.assertEqual(m_kv["PCIBARCOMPAT_EXECUTABLE_SHA256"], c_kv["pcibarcompat.executable_sha256"])
        self.assertEqual(m_kv["PCIBARCOMPAT_INFO_SHA256"], c_kv["pcibarcompat.info_plist_sha256"])
        self.assertEqual(m_kv["PCIBARCOMPAT_STANDALONE"], "true")

        # Rejects Lilu dependency, wrong bundle ID, and legacy token in pcibarcompat.
        bad_lilu = self.root / "bad-pcibar-lilu" / "GarnetPCIBarCompat.kext"
        make_kext(
            bad_lilu,
            "org.garnet.pcibarcompat",
            "GarnetPCIBarCompat",
            "1.0.0",
            libraries={"as.vit9696.Lilu": "1.7.2"},
        )
        self.assertNotEqual(self.run_cli("pcibarcompat", str(bad_lilu)).returncode, 0)

        bad_id = self.root / "bad-pcibar-id" / "GarnetPCIBarCompat.kext"
        make_kext(bad_id, "org.wrong.pcibarcompat", "GarnetPCIBarCompat", "1.0.0")
        self.assertNotEqual(self.run_cli("pcibarcompat", str(bad_id)).returncode, 0)

        bad_tok = self.root / "bad-pcibar-tok" / "GarnetPCIBarCompat.kext"
        make_kext(
            bad_tok,
            "org.garnet.pcibarcompat",
            "GarnetPCIBarCompat",
            "1.0.0",
            binary_bytes=b"\xcf\xfa\xed\xfeNavi48\n",
        )
        self.assertNotEqual(self.run_cli("pcibarcompat", str(bad_tok)).returncode, 0)

        # Rejects non-standalone or mismatched pcibarcompat identity in manifest.
        c_file.write_text(c_res.stdout.replace("pcibarcompat.standalone=true", "pcibarcompat.standalone=false"))
        self.assertNotEqual(
            self.run_cli(
                "manifest",
                "--garnet-identity",
                str(g_file),
                "--accel-identity",
                str(a_file),
                "--pcibarcompat-identity",
                str(c_file),
            ).returncode,
            0,
        )

    def test_rejects_lilu_dependency_and_wrong_identity(self):
        lilu_garnet = self.root / "bad-lilu" / "Garnet.kext"
        make_kext(
            lilu_garnet,
            "org.garnet.driver",
            "Garnet",
            "0.0.673",
            libraries={"as.vit9696.Lilu": "1.7.2"},
        )
        res = self.run_cli("garnet", str(lilu_garnet))
        self.assertNotEqual(res.returncode, 0)
        self.assertTrue("Lilu" in res.stderr or "legacy" in res.stderr, res.stderr)

        wrong_name = self.root / "RDNA4Bringup.kext"
        make_kext(wrong_name, "org.garnet.driver", "Garnet", "0.0.673")
        res = self.run_cli("garnet", str(wrong_name))
        self.assertNotEqual(res.returncode, 0)

        wrong_id = self.root / "wrong-id" / "Garnet.kext"
        make_kext(wrong_id, "com.rdna4.bringup", "Garnet", "0.0.673")
        res = self.run_cli("garnet", str(wrong_id))
        self.assertNotEqual(res.returncode, 0)

        wrong_accel_exec = self.root / "wrong-exec" / "GarnetAccel.kext"
        make_kext(wrong_accel_exec, "org.garnet.accel", "RDNA4Accel", "0.0.8")
        res = self.run_cli("accel", str(wrong_accel_exec))
        self.assertNotEqual(res.returncode, 0)

    def test_rejects_every_legacy_token_in_plist_or_binary(self):
        for token in build_identity.LEGACY_IDENTITY_TOKENS:
            case_dir = self.root / ("tok-" + token.decode("ascii", errors="replace"))
            gk = case_dir / "Garnet.kext"
            make_kext(
                gk,
                "org.garnet.driver",
                "Garnet",
                "0.0.673",
                binary_bytes=b"\xcf\xfa\xed\xfe payload " + token + b"\n",
            )
            res = self.run_cli("garnet", str(gk))
            self.assertNotEqual(res.returncode, 0, f"binary token not rejected: {token!r}")

            ak = case_dir / "GarnetAccel.kext"
            make_kext(
                ak,
                "org.garnet.accel",
                "GarnetAccel",
                "0.0.8",
                extra_plist={"LegacyMarker": token.decode("ascii")},
            )
            res = self.run_cli("accel", str(ak))
            self.assertNotEqual(res.returncode, 0, f"plist token not rejected: {token!r}")

    def test_manifest_rejects_missing_or_mismatched_fields(self):
        g_file = self.root / "g.id"
        a_file = self.root / "a.id"
        g_file.write_text(
            "garnet.bundle=Garnet.kext\n"
            "garnet.identifier=com.rdna4.bringup\n"
            "garnet.executable=Garnet\n"
            "garnet.version=0.0.673\n"
            "garnet.standalone=true\n"
            "garnet.legacy_identity=absent\n"
            "garnet.info_plist_sha256=" + "a" * 64 + "\n"
            "garnet.executable_sha256=" + "b" * 64 + "\n"
        )
        a_file.write_text(
            "accel.bundle=GarnetAccel.kext\n"
            "accel.identifier=org.garnet.accel\n"
            "accel.executable=GarnetAccel\n"
            "accel.version=0.0.8\n"
            "accel.standalone=true\n"
            "accel.legacy_identity=absent\n"
            "accel.info_plist_sha256=" + "c" * 64 + "\n"
            "accel.executable_sha256=" + "d" * 64 + "\n"
        )
        res = self.run_cli(
            "manifest",
            "--garnet-identity",
            str(g_file),
            "--accel-identity",
            str(a_file),
        )
        self.assertNotEqual(res.returncode, 0)

        g_file.write_text(g_file.read_text().replace("com.rdna4.bringup", "org.garnet.driver"))
        a_file.write_text(a_file.read_text().replace("accel.standalone=true", "accel.standalone=false"))
        res2 = self.run_cli(
            "manifest",
            "--garnet-identity",
            str(g_file),
            "--accel-identity",
            str(a_file),
        )
        self.assertNotEqual(res2.returncode, 0)

    def test_input_determinism_and_exclusions(self):
        tree = self.root / "mksdk"
        (tree / "include").mkdir(parents=True)
        subprocess.run(["git", "-C", str(tree), "init", "-q"], check=True)
        header = tree / "include" / "a.h"
        header.write_text("#define GARNET 1\n")
        subprocess.run(["git", "-C", str(tree), "add", "include/a.h"], check=True)
        subprocess.run(
            ["git", "-C", str(tree), "-c", "user.name=Test", "-c", "user.email=test@example.com", "commit", "-q", "-m", "init"],
            check=True,
        )

        res1 = self.run_cli("input", "MKSDK", str(tree), "--exclude", ".git")
        self.assertEqual(res1.returncode, 0, res1.stderr)
        kv1 = parse_kv(res1.stdout)
        self.assertEqual(kv1["MKSDK.kind"], "directory")
        self.assertEqual(kv1["MKSDK.file_count"], "1")
        self.assertIn("MKSDK.git_head", kv1)

        # Updating mtime alone must not alter the digest.
        os.utime(header, (1700000000, 1700000000))
        res2 = self.run_cli("input", "MKSDK", str(tree), "--exclude", ".git")
        self.assertEqual(res2.returncode, 0, res2.stderr)
        self.assertEqual(parse_kv(res2.stdout)["MKSDK.sha256"], kv1["MKSDK.sha256"])

        # Changing excluded .git metadata must not change the digest, changing included file must.
        (tree / ".git" / "description").write_text("changed description\n")
        res3 = self.run_cli("input", "MKSDK", str(tree), "--exclude", ".git")
        self.assertEqual(res3.returncode, 0, res3.stderr)
        self.assertEqual(parse_kv(res3.stdout)["MKSDK.sha256"], kv1["MKSDK.sha256"])

        header.write_text("#define GARNET 2\n")
        res4 = self.run_cli("input", "MKSDK", str(tree), "--exclude", ".git")
        self.assertNotEqual(parse_kv(res4.stdout)["MKSDK.sha256"], kv1["MKSDK.sha256"])

        unborn = self.root / "unborn"
        unborn.mkdir()
        (unborn / ".git").mkdir()
        bad_git = self.run_cli("input", "BADGIT", str(unborn), "--exclude", ".git")
        self.assertNotEqual(bad_git.returncode, 0)

        missing = self.run_cli("input", "MKSDK", str(self.root / "missing"))
        self.assertNotEqual(missing.returncode, 0)

    def test_local_source_tracks_declared_ignored_and_excludes_ignored_temp(self):
        repo = self.root / "repo"
        repo.mkdir()
        subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
        (repo / ".gitignore").write_text("temp/\nsrc/garnet/firmware/\n*.o\n")
        (repo / "src/garnet/src").mkdir(parents=True)
        (repo / "src/garnet/src/Garnet.cpp").write_text("// tracked\n")
        (repo / "deps").mkdir()
        lockfile = repo / "deps/deps.lock"
        lockfile.write_bytes((REPO / "deps/deps.lock").read_bytes())
        subprocess.run(["git", "-C", str(repo), "add", ".gitignore", "src/garnet/src/Garnet.cpp", "deps/deps.lock"], check=True)

        (repo / "src/garnet/src/Untracked.cpp").write_text("// untracked source\n")
        (repo / "src/garnet/firmware").mkdir(parents=True)
        fw = repo / "src/garnet/firmware/gc.bin"
        fw.write_bytes(b"fw-v1")
        (repo / "src/garnet-metal/spvcache").mkdir(parents=True)
        (repo / "src/garnet-metal/spvcache/0.spv").write_bytes(b"spv-v1")
        (repo / "temp/scratch").mkdir(parents=True)
        (repo / "temp/scratch/noise.txt").write_text("ignored scratch\n")

        sidecar = self.root / "local-source.txt"
        res1 = self.run_cli("local-source", "--repo", str(repo), "--output", str(sidecar))
        self.assertEqual(res1.returncode, 0, res1.stderr)
        kv1 = parse_kv(res1.stdout)
        self.assertEqual(kv1["local_source.scope"], "git-tracked+untracked-nonignored+declared-ignored-inputs")
        self.assertEqual(kv1["local_source.deps_lock_sha256"], hashlib.sha256(lockfile.read_bytes()).hexdigest())
        manifest_text = sidecar.read_text()
        self.assertIn("src/garnet/firmware/gc.bin", manifest_text)
        self.assertIn("src/garnet-metal/spvcache/0.spv", manifest_text)
        self.assertIn("src/garnet/src/Untracked.cpp", manifest_text)
        self.assertNotIn("temp/scratch/noise.txt", manifest_text)

        # Ignored scratch changes must not alter the digest.
        (repo / "temp/scratch/noise.txt").write_text("changed noise\n")
        res2 = self.run_cli("local-source", "--repo", str(repo), "--output", str(sidecar))
        self.assertEqual(parse_kv(res2.stdout)["local_source.digest"], kv1["local_source.digest"])

        # Declared ignored firmware changes MUST alter the digest.
        fw.write_bytes(b"fw-v2")
        res3 = self.run_cli("local-source", "--repo", str(repo), "--output", str(sidecar))
        self.assertNotEqual(parse_kv(res3.stdout)["local_source.digest"], kv1["local_source.digest"])

        # Non-git directory must fail.
        nongit = self.root / "nongit"
        nongit.mkdir()
        res4 = self.run_cli("local-source", "--repo", str(nongit), "--output", str(self.root / "bad.txt"))
        self.assertNotEqual(res4.returncode, 0)

    def test_build_all_label_self_check(self):
        env = dict(os.environ)
        env["TMPDIR"] = str(self.root)
        res = subprocess.run(
            ["bash", str(SCRIPT_DIR / "build-all.sh"), "--label-self-check"],
            cwd=str(REPO),
            env=env,
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(res.returncode, 0, res.stderr + res.stdout)
        self.assertIn("build-all label self-check passed", res.stdout)
        self.assertIn("build-all va-gva policy self-check passed", res.stdout)
        self.assertIn("build-all media-ext policy self-check passed", res.stdout)
        self.assertIn("build-all amfianchor release policy self-check passed", res.stdout)

    def test_anchor_signs_media_ext_appex_with_entitlements(self):
        appex = self.root / "GarnetVideoDecoder.appex"
        exe = appex / "Contents/MacOS/GarnetVideoDec"
        radv = appex / "Contents/Resources/libvulkan_radeon.dylib"
        exe.parent.mkdir(parents=True)
        radv.parent.mkdir(parents=True)
        exe.write_bytes(b"candidate media-ext")
        radv.write_bytes(b"candidate radv")
        ent = self.root / "GarnetVideoDecoder.entitlements"
        ent.write_text(
            "<plist><dict><key>com.apple.security.app-sandbox</key><true/>"
            "<key>com.apple.developer.mediaextension.videodecoder</key><true/></dict></plist>\n",
            encoding="utf-8",
        )
        for name in ("leaf.key.pem", "leaf.cert.pem", "intermediate.cert.pem", "root.cert.pem"):
            (self.root / name).touch()
        sign_log = self.root / "sign-log.txt"
        signer = self.root / "signer-appex"
        signer.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            f'log_file="{sign_log}"\n'
            'if [[ $1 == sign ]]; then\n'
            '    has_ent=0\n'
            '    for arg in "$@"; do [[ $arg == --entitlements-xml-file ]] && has_ent=1; done\n'
            '    source=${@: -2:1}\n'
            '    dest=${@: -1}\n'
            '    printf "%s|ent=%s\\n" "$(basename "$source")" "$has_ent" >> "$log_file"\n'
            '    if [[ -d $source ]]; then\n'
            '        [[ $has_ent == 1 ]]\n'
            '        [[ $(cat "$source/Contents/Resources/libvulkan_radeon.dylib") == signed ]]\n'
            '        cp -R "$source" "$dest"\n'
            '        mkdir -p "$dest/Contents/_CodeSignature"\n'
            '        printf seal > "$dest/Contents/_CodeSignature/CodeResources"\n'
            '        printf signed-ent > "$dest/Contents/MacOS/GarnetVideoDec"\n'
            '    else\n'
            '        [[ $has_ent == 0 ]]\n'
            '        printf signed > "$dest"\n'
            '    fi\n'
            'else\n'
            '    [[ $1 == verify && -f $2 ]]\n'
            '    [[ $(cat "$2") == signed || $(cat "$2") == signed-ent ]]\n'
            'fi\n'
        )
        signer.chmod(0o755)
        stub_bin = self.root / "stub-bin-appex"
        stub_bin.mkdir(exist_ok=True)
        codesign_stub = stub_bin / "codesign"
        codesign_stub.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            '[[ $1 == --verify && -s "${@: -1}/Contents/_CodeSignature/CodeResources" ]]\n'
        )
        codesign_stub.chmod(0o755)
        command = [
            "bash",
            str(SCRIPT_DIR / "sign-with-anchor.sh"),
            "--entitlements",
            str(ent),
            str(self.root),
            str(appex),
        ]
        env = {
            **os.environ,
            "PATH": f"{stub_bin}:{os.environ.get('PATH', '')}",
            "RCODESIGN": str(signer),
            "TMPDIR": str(self.root),
        }
        result = subprocess.run(command, env=env, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(radv.read_bytes(), b"signed")
        self.assertEqual(exe.read_bytes(), b"signed-ent")
        self.assertEqual(
            sign_log.read_text(encoding="utf-8").splitlines(),
            ["libvulkan_radeon.dylib|ent=0", "GarnetVideoDecoder.appex|ent=1"],
        )

    def test_anchor_signs_thin_vadriver_bundle_without_inner_dylibs(self):
        bundle = self.root / "GarnetVADriver.bundle"
        exe = bundle / "Contents/MacOS/GarnetVADriver"
        exe.parent.mkdir(parents=True)
        exe.write_bytes(b"candidate vadriver")
        (bundle / "Contents/Resources").mkdir(parents=True)
        for name in ("leaf.key.pem", "leaf.cert.pem", "intermediate.cert.pem", "root.cert.pem"):
            (self.root / name).touch()
        signer = self.root / "signer-va"
        signer.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            'if [[ $1 == sign ]]; then\n'
            '    source=${@: -2:1}\n'
            '    if [[ -d $source ]]; then\n'
            '        cp -R "$source" "${@: -1}"\n'
            '        mkdir -p "${@: -1}/Contents/_CodeSignature"\n'
            '        printf seal > "${@: -1}/Contents/_CodeSignature/CodeResources"\n'
            '        printf signed > "${@: -1}/Contents/MacOS/GarnetVADriver"\n'
            '    else\n'
            '        printf signed > "${@: -1}"\n'
            '    fi\n'
            'else\n'
            '    [[ $1 == verify && -f $2 && $(cat "$2") == signed ]]\n'
            'fi\n'
        )
        signer.chmod(0o755)
        stub_bin = self.root / "stub-bin-va"
        stub_bin.mkdir(exist_ok=True)
        codesign_stub = stub_bin / "codesign"
        codesign_stub.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            '[[ $1 == --verify && -s "${@: -1}/Contents/_CodeSignature/CodeResources" ]]\n'
        )
        codesign_stub.chmod(0o755)
        command = ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(bundle)]
        env = {
            **os.environ,
            "PATH": f"{stub_bin}:{os.environ.get('PATH', '')}",
            "RCODESIGN": str(signer),
            "TMPDIR": str(self.root),
        }
        result = subprocess.run(command, env=env, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(exe.read_bytes(), b"signed")
        self.assertFalse((bundle / "Contents/Resources/libvulkan_radeon.dylib").exists())

    def test_vadriver_identity_manifest_and_release_payload(self):
        garnet_kext = self.root / "va-case" / "Garnet.kext"
        make_kext(garnet_kext, "org.garnet.driver", "Garnet", "0.2.1")
        accel_kext = self.root / "va-case" / "GarnetAccel.kext"
        make_kext(accel_kext, "org.garnet.accel", "GarnetAccel", "0.2.1")
        va_bundle = self.root / "va-case" / "GarnetVADriver.bundle"
        va_plist, va_exe = make_kext(
            va_bundle,
            "org.garnet.GarnetVADriver",
            "GarnetVADriver",
            "0.2.1",
        )
        (va_bundle / "Contents/Resources").mkdir(parents=True, exist_ok=True)

        v_res = self.run_cli("vadriver", str(va_bundle))
        self.assertEqual(v_res.returncode, 0, v_res.stderr)
        v_kv = parse_kv(v_res.stdout)
        self.assertEqual(v_kv["vadriver.bundle"], "GarnetVADriver.bundle")
        self.assertEqual(v_kv["vadriver.identifier"], "org.garnet.GarnetVADriver")
        self.assertEqual(v_kv["vadriver.executable"], "GarnetVADriver")
        self.assertEqual(v_kv["vadriver.version"], "0.2.1")
        self.assertEqual(v_kv["vadriver.shared_radv"], "true")
        self.assertEqual(v_kv["vadriver.info_plist_sha256"], sha256_bytes(va_plist.read_bytes()))
        self.assertEqual(v_kv["vadriver.executable_sha256"], sha256_bytes(va_exe.read_bytes()))

        # Duplicate bundled libvulkan_radeon.dylib must be rejected fail-closed.
        dup_radv = va_bundle / "Contents/Resources/libvulkan_radeon.dylib"
        dup_radv.write_bytes(b"duplicate-14mb-radv")
        dup_res = self.run_cli("vadriver", str(va_bundle))
        self.assertNotEqual(dup_res.returncode, 0)
        self.assertIn("libvulkan_radeon.dylib", dup_res.stderr)
        dup_radv.unlink()

        # Wrong bundle ID and symlink inside bundle must be rejected.
        bad_id = self.root / "va-bad-id" / "GarnetVADriver.bundle"
        make_kext(bad_id, "com.example.wrong", "GarnetVADriver", "0.2.1")
        self.assertNotEqual(self.run_cli("vadriver", str(bad_id)).returncode, 0)

        sym_res_link = va_bundle / "Contents/Resources/link.dylib"
        sym_res_link.symlink_to("/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib")
        self.assertNotEqual(self.run_cli("vadriver", str(va_bundle)).returncode, 0)
        sym_res_link.unlink()

        # Manifest records VA_GVA_BUNDLED=1 with hashes when --vadriver-identity is supplied, and 0 when omitted.
        g_file = self.root / "va-case" / "g.id"
        a_file = self.root / "va-case" / "a.id"
        v_file = self.root / "va-case" / "v.id"
        g_file.write_text(self.run_cli("garnet", str(garnet_kext)).stdout)
        a_file.write_text(self.run_cli("accel", str(accel_kext)).stdout)
        v_file.write_text(v_res.stdout)

        m_with = self.run_cli(
            "manifest",
            "--garnet-identity", str(g_file),
            "--accel-identity", str(a_file),
            "--vadriver-identity", str(v_file),
        )
        self.assertEqual(m_with.returncode, 0, m_with.stderr)
        m_with_kv = parse_kv(m_with.stdout)
        self.assertEqual(m_with_kv["VA_GVA_BUNDLED"], "1")
        self.assertEqual(m_with_kv["VA_GVA_BUNDLE_ID"], "org.garnet.GarnetVADriver")
        self.assertEqual(m_with_kv["VA_GVA_EXECUTABLE_SHA256"], v_kv["vadriver.executable_sha256"])
        self.assertEqual(m_with_kv["VA_GVA_INFO_SHA256"], v_kv["vadriver.info_plist_sha256"])

        m_without = self.run_cli(
            "manifest",
            "--garnet-identity", str(g_file),
            "--accel-identity", str(a_file),
        )
        self.assertEqual(m_without.returncode, 0, m_without.stderr)
        self.assertEqual(parse_kv(m_without.stdout)["VA_GVA_BUNDLED"], "0")

        # Release payload verification with VA_GVA_BUNDLED=1, duplicate RADV refusal, and VA_GVA_BUNDLED=0 opt-out.
        payload = self._make_release_payload(self.root / "va-rel")
        staged_va = payload / "optional" / "GarnetVADriver.bundle"
        shutil.copytree(va_bundle, staged_va)
        m_base = (payload / "MANIFEST.txt").read_text()
        m_va_on = m_base.replace(
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\n",
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\n"
            "VA_GVA_BUNDLED=1\n"
            "VA_GVA_BUNDLE_ID=org.garnet.GarnetVADriver\n"
            "VA_GVA_VERSION=0.2.1\n"
            f"VA_GVA_EXECUTABLE_SHA256={v_kv['vadriver.executable_sha256']}\n"
            f"VA_GVA_INFO_SHA256={v_kv['vadriver.info_plist_sha256']}\n",
        )
        (payload / "MANIFEST.txt").write_text(m_va_on)
        self._write_sha256sums(payload)
        ok_va = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok_va.returncode, 0, ok_va.stderr)
        self.assertIn("release_payload.va_gva_bundled=1", ok_va.stdout)

        # Duplicate RADV inside staged GarnetVADriver.bundle must fail verify-release-payload.
        (staged_va / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(b"dup")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (staged_va / "Contents/Resources/libvulkan_radeon.dylib").unlink()
        self._write_sha256sums(payload)

        # Stray GarnetVADriver.bundle when VA_GVA_BUNDLED=0 must fail.
        m_va_off = m_base.replace(
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\n",
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\nVA_GVA_BUNDLED=0\n",
        )
        (payload / "MANIFEST.txt").write_text(m_va_off)
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        # Clean VA_GVA_BUNDLED=0 opt-out without bundle passes.
        shutil.rmtree(staged_va)
        self._write_sha256sums(payload)
        ok_optout = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok_optout.returncode, 0, ok_optout.stderr)
        self.assertIn("release_payload.va_gva_bundled=0", ok_optout.stdout)

        # Missing bundle while VA_GVA_BUNDLED=1 must fail.
        (payload / "MANIFEST.txt").write_text(m_va_on)
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

    def test_anchor_signs_video_library_before_sealing_bundle(self):
        bundle = self.root / "Candidate.bundle"
        bridge = bundle / "Contents/MacOS/libgarnetvt.dylib"
        bridge.parent.mkdir(parents=True)
        bridge.write_bytes(b"candidate")
        (bridge.parent / "GarnetMetal").write_bytes(b"candidate main")
        radv = bundle / "Contents/Resources/lib/libvulkan_radeon.dylib"
        radv.parent.mkdir(parents=True)
        radv.write_bytes(b"candidate RADV")
        for name in ("leaf.key.pem", "leaf.cert.pem", "intermediate.cert.pem", "root.cert.pem"):
            (self.root / name).touch()
        signer = self.root / "signer"
        signer.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            'if [[ $1 == sign ]]; then\n'
            '    source=${@: -2:1}\n'
            '    if [[ -d $source ]]; then\n'
            '        [[ $(cat "$source/Contents/MacOS/libgarnetvt.dylib") == signed ]]\n'
            '        [[ $(cat "$source/Contents/Resources/lib/libvulkan_radeon.dylib") == signed ]]\n'
            '        cp -R "$source" "${@: -1}"\n'
            '        mkdir -p "${@: -1}/Contents/_CodeSignature"\n'
            '        printf seal > "${@: -1}/Contents/_CodeSignature/CodeResources"\n'
            '        printf signed > "${@: -1}/Contents/MacOS/GarnetMetal"\n'
            '        if [[ -n ${CORRUPT_NESTED_DYLIB:-} ]]; then\n'
            '            printf broken > "${@: -1}/Contents/$CORRUPT_NESTED_DYLIB"\n'
            '        fi\n'
            '    else\n'
            '        printf signed > "${@: -1}"\n'
            '    fi\n'
            'else\n'
            '    [[ $1 == verify && -f $2 && $(cat "$2") == signed ]]\n'
            'fi\n'
        )
        signer.chmod(0o755)
        stub_bin = self.root / "stub-bin-va"
        stub_bin.mkdir(exist_ok=True)
        codesign_stub = stub_bin / "codesign"
        codesign_stub.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            '[[ $1 == --verify && -s "${@: -1}/Contents/_CodeSignature/CodeResources" ]]\n'
        )
        codesign_stub.chmod(0o755)
        command = ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(bundle)]
        env = {
            **os.environ,
            "PATH": f"{stub_bin}:{os.environ.get('PATH', '')}",
            "RCODESIGN": str(signer),
            "TMPDIR": str(self.root),
        }
        result = subprocess.run(command, env=env, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(bridge.read_bytes(), b"signed")
        self.assertEqual(radv.read_bytes(), b"signed")
        self.assertEqual((bridge.parent / "GarnetMetal").read_bytes(), b"signed")

        for dylib in (bridge, radv):
            with self.subTest(dylib=dylib.name):
                corrupt_env = {**env, "CORRUPT_NESTED_DYLIB": str(dylib.relative_to(bundle / "Contents"))}
                result = subprocess.run(command, env=corrupt_env, capture_output=True, text=True, check=False)
                self.assertNotEqual(result.returncode, 0, result.stderr)
                self.assertEqual(dylib.read_bytes(), b"signed")

        outside = self.root / "outside"
        outside.mkdir()
        outside_bridge = outside / bridge.name
        outside_bridge.write_bytes(b"candidate")
        shutil.rmtree(bridge.parent)
        bridge.parent.symlink_to(outside, target_is_directory=True)
        result = subprocess.run(command, env=env, capture_output=True, text=True, check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(outside_bridge.read_bytes(), b"candidate")

    def _write_sha256sums(self, payload: pathlib.Path):
        lines = []
        for p in sorted(payload.rglob("*")):
            if p.is_file() and p.relative_to(payload).as_posix() != "SHA256SUMS":
                rel = p.relative_to(payload).as_posix()
                digest = sha256_bytes(p.read_bytes())
                lines.append(f"{digest}  ./{rel}\n")
        (payload / "SHA256SUMS").write_text("".join(lines), encoding="utf-8")

    def _make_fingerprint_doc(self, last_class_slots: int = 320, expect_slots_override=None) -> dict:
        import json
        classes = [
            {
                "leaf": f"Class{i}",
                "parent": f"Parent{i}",
                "instanceSize": 64 + i * 8,
                "nslots": 200 if i < 12 else last_class_slots,
                "overrideSlots": [0, 1],
                "inheritedBindings": [{"slot": 2, "symbol": f"__ZN6Parent{i}3fooEv"}],
            }
            for i in range(13)
        ]
        expect_slots = (
            12 * 200 + last_class_slots
            if expect_slots_override is None
            else expect_slots_override
        )
        canonical_core = {
            "schema": "garnet-layout-fingerprint-v1",
            "arch": "x86_64",
            "expectClasses": 13,
            "expectSlots": expect_slots,
            "classes": classes,
        }
        canonical = json.dumps(
            canonical_core, sort_keys=True, separators=(",", ":"), ensure_ascii=True
        ).encode("utf-8")
        lid = sha256_bytes(canonical)
        sid = lid[:16]
        return {
            "schema": "garnet-layout-fingerprint-v1",
            "arch": "x86_64",
            "expectClasses": 13,
            "expectSlots": expect_slots,
            "layoutId": lid,
            "shortId": sid,
            "classes": classes,
        }

    def _make_release_payload(
        self,
        root: pathlib.Path,
        last_class_slots: int = 320,
        verified_build: str = "25G332",
        expect_slots_override=None,
    ) -> pathlib.Path:
        import json
        payload = root / "release-payload"
        payload.mkdir(parents=True, exist_ok=True)
        fp_doc = self._make_fingerprint_doc(
            last_class_slots=last_class_slots,
            expect_slots_override=expect_slots_override,
        )
        lid = fp_doc["layoutId"]
        sid = fp_doc["shortId"]
        fp_json = json.dumps(fp_doc, indent=2, sort_keys=True) + "\n"
        (payload / "layout-fingerprint.json").write_text(fp_json, encoding="utf-8")
        vdir = payload / "variants" / sid
        vdir.mkdir(parents=True, exist_ok=True)
        (vdir / "layout-fingerprint.json").write_text(fp_json, encoding="utf-8")
        make_kext(payload / "Garnet.kext", "org.garnet.driver", "Garnet", "0.0.673")
        make_kext(payload / "GarnetHDAU.kext", "org.garnet.hdau", "GarnetHDAU", "0.0.673")
        make_kext(vdir / "GarnetAccel.kext", "org.garnet.accel", "GarnetAccel", "0.0.8")
        make_kext(
            payload / "optional" / "GarnetPCIBarCompat.kext",
            "org.garnet.pcibarcompat",
            "GarnetPCIBarCompat",
            "0.1.0",
        )
        idx_doc = {
            "schema": "garnet-accel-variants-v2",
            "defaultVariant": lid,
            "variants": [
                {
                    "layoutId": lid,
                    "shortId": sid,
                    "metalAbi": 4,
                    "accelBundleRelPath": f"variants/{sid}/GarnetAccel.kext",
                    "fingerprintRelPath": f"variants/{sid}/layout-fingerprint.json",
                    "verifiedBuilds": [verified_build],
                }
            ],
        }
        (payload / "variants" / "index.json").write_text(
            json.dumps(idx_doc, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        (payload / "optional" / "vulkan").mkdir(parents=True, exist_ok=True)
        (payload / "optional" / "vulkan" / "radeon_icd.x86_64.json").write_text(
            json.dumps(
                {
                    "file_format_version": "1.0.1",
                    "ICD": {
                        "library_path": "/Library/GPUBundles/GarnetVulkan.bundle/Contents/Resources/libvulkan_radeon.dylib",
                        "api_version": "1.4.305",
                        "is_portability_driver": False,
                    },
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
        (payload / "optional" / "vulkan" / "libvulkan_radeon.dylib").write_bytes(b"standalone-radv-fixture\n")
        (payload / "optional" / "vulkan" / "radv-app.sh").write_text("#!/bin/bash\nexit 0\n", encoding="utf-8")
        (payload / "LICENSE.amdgpu").write_text("AMD firmware license fixture\n", encoding="utf-8")
        (payload / "default-app-denylist.txt").write_text("# default empty\n", encoding="utf-8")
        for fname in (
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
            "LOCAL-SOURCE-MANIFEST.txt",
        ):
            (payload / fname).write_bytes(b"fixture-content-" + fname.encode("ascii") + b"\n")
        # Minimal valid x86_64 PE32+ EFI application header for optional/GarnetRecover.efi
        efi_bytes = bytearray(0x200)
        efi_bytes[0:2] = b"MZ"
        efi_bytes[0x3C:0x40] = (0x80).to_bytes(4, "little")
        efi_bytes[0x80:0x84] = b"PE\x00\x00"
        efi_bytes[0x84:0x86] = (0x8664).to_bytes(2, "little")
        efi_bytes[0x98:0x9A] = (0x020B).to_bytes(2, "little")
        efi_bytes[0x98 + 68 : 0x98 + 70] = (10).to_bytes(2, "little")
        (payload / "optional" / "GarnetRecover.efi").write_bytes(bytes(efi_bytes))
        (payload / "MANIFEST.txt").write_text(
            "\n".join(
                [
                    "FORMAT=garnet-delivery-v1",
                    "RELEASE_MODE=1",
                    "TARGET_SILICON=navi44",
                    "TARGET_PCI_IDS=1002:7590",
                    "CHIPS=navi44",
                    f"DEFAULT_LAYOUT_ID={lid}",
                    "AMD_FIRMWARE_LICENSE=LICENSE.amdgpu",
                    "GARNET_BUNDLE_ID=org.garnet.driver",
                    "ACCEL_BUNDLE_ID=org.garnet.accel",
                    "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat",
                    "#",
                    "# Payload files",
                    "",
                    "SHA256 content files (SHA256SUMS also covers MANIFEST.txt):",
                    "0" * 64 + "  ./Garnet.kext/Contents/Info.plist",
                ]
            )
            + "\n",
            encoding="utf-8",
        )
        self._write_sha256sums(payload)
        return payload

    def test_release_manifest_requires_navi44_pcibar_and_license(self):
        g_file = self.root / "g.id"
        a_file = self.root / "a.id"
        p_file = self.root / "p.id"
        g_file.write_text(
            "garnet.bundle=Garnet.kext\ngarnet.identifier=org.garnet.driver\ngarnet.executable=Garnet\n"
            "garnet.version=0.0.673\ngarnet.standalone=true\ngarnet.legacy_identity=absent\n"
            f"garnet.info_plist_sha256={'a'*64}\ngarnet.executable_sha256={'b'*64}\n"
        )
        a_file.write_text(
            "accel.bundle=GarnetAccel.kext\naccel.identifier=org.garnet.accel\naccel.executable=GarnetAccel\n"
            "accel.version=0.0.8\naccel.standalone=true\naccel.legacy_identity=absent\n"
            f"accel.info_plist_sha256={'c'*64}\naccel.executable_sha256={'d'*64}\n"
        )
        p_file.write_text(
            "pcibarcompat.bundle=GarnetPCIBarCompat.kext\npcibarcompat.identifier=org.garnet.pcibarcompat\n"
            "pcibarcompat.executable=GarnetPCIBarCompat\npcibarcompat.version=0.1.0\npcibarcompat.standalone=true\n"
            f"pcibarcompat.legacy_identity=absent\npcibarcompat.info_plist_sha256={'e'*64}\npcibarcompat.executable_sha256={'f'*64}\n"
        )
        good_lid = "0" * 64
        ok = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi44", "--target-pci-ids", "1002:7590",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertEqual(ok.returncode, 0, ok.stderr)
        kv = parse_kv(ok.stdout)
        self.assertEqual(kv["RELEASE_MODE"], "1")
        self.assertEqual(kv["TARGET_SILICON"], "navi44")
        self.assertEqual(kv["TARGET_PCI_IDS"], "1002:7590")

        ok_navi48 = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi48", "--target-pci-ids", "1002:7550,1002:7551",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertEqual(ok_navi48.returncode, 0, ok_navi48.stderr)
        kv48 = parse_kv(ok_navi48.stdout)
        self.assertEqual(kv48["RELEASE_MODE"], "1")
        self.assertEqual(kv48["TARGET_SILICON"], "navi48")
        self.assertEqual(kv48["TARGET_PCI_IDS"], "1002:7550,1002:7551")

        unified = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "rdna4", "--target-pci-ids", "1002:7590,1002:7550,1002:7551",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertEqual(unified.returncode, 0, unified.stderr)
        self.assertEqual(parse_kv(unified.stdout)["TARGET_PCI_IDS"], "1002:7590,1002:7550,1002:7551")

        bad_navi48_incomplete = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi48", "--target-pci-ids", "1002:7550",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertNotEqual(bad_navi48_incomplete.returncode, 0)

        bad_mismatch = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi48", "--target-pci-ids", "1002:7590",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertNotEqual(bad_mismatch.returncode, 0)

        bad_multi = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi48 navi44", "--target-pci-ids", "1002:7550",
            "--default-layout-id", good_lid, "--amd-firmware-license", "LICENSE.amdgpu",
        )
        self.assertNotEqual(bad_multi.returncode, 0)

        bad_no_lic = self.run_cli(
            "manifest", "--garnet-identity", str(g_file), "--accel-identity", str(a_file),
            "--pcibarcompat-identity", str(p_file), "--release-mode", "1",
            "--target-silicon", "navi44", "--target-pci-ids", "1002:7590",
            "--default-layout-id", good_lid, "--amd-firmware-license", "",
        )
        self.assertNotEqual(bad_no_lic.returncode, 0)

    def test_verify_release_payload_contract_and_negative_cases(self):
        payload = self._make_release_payload(self.root)
        ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("release_payload.verified=true", ok.stdout)

        # Uncovered stray file must fail
        stray = payload / "uncovered.txt"
        stray.write_text("stray\n")
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        stray.unlink()

        # Missing LICENSE.amdgpu (even if re-hashed) must fail
        saved_lic = (payload / "LICENSE.amdgpu").read_text()
        (payload / "LICENSE.amdgpu").unlink()
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (payload / "LICENSE.amdgpu").write_text(saved_lic)
        self._write_sha256sums(payload)

        # Top-level duplicate GarnetAccel.kext must fail in release layout
        make_kext(payload / "GarnetAccel.kext", "org.garnet.accel", "GarnetAccel", "0.0.8")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        shutil.rmtree(payload / "GarnetAccel.kext")
        self._write_sha256sums(payload)

        # Symlink inside payload must fail
        (payload / "evil-link").symlink_to("LICENSE.amdgpu")
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (payload / "evil-link").unlink()

        # Mismatched TARGET_SILICON vs TARGET_PCI_IDS / CHIPS must fail
        m_text = (payload / "MANIFEST.txt").read_text()
        (payload / "MANIFEST.txt").write_text(m_text.replace("TARGET_SILICON=navi44", "TARGET_SILICON=navi48"))
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        # Full single-chip navi48 payload must pass, whereas multi-chip CHIPS must fail
        m_navi48 = (
            m_text.replace("TARGET_SILICON=navi44", "TARGET_SILICON=navi48")
            .replace("TARGET_PCI_IDS=1002:7590", "TARGET_PCI_IDS=1002:7550,1002:7551")
            .replace("CHIPS=navi44", "CHIPS=navi48")
        )
        (payload / "MANIFEST.txt").write_text(m_navi48)
        self._write_sha256sums(payload)
        ok_48 = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok_48.returncode, 0, ok_48.stderr)
        self.assertIn("release_payload.verified=true", ok_48.stdout)

        (payload / "MANIFEST.txt").write_text(m_navi48.replace("CHIPS=navi48", "CHIPS=navi48 navi44"))
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        m_rdna4 = (m_text.replace("TARGET_SILICON=navi44", "TARGET_SILICON=rdna4")
                   .replace("TARGET_PCI_IDS=1002:7590", "TARGET_PCI_IDS=1002:7590,1002:7550,1002:7551")
                   .replace("CHIPS=navi44", "CHIPS=navi48 navi44"))
        for manifest, expected in (
            (m_rdna4, True),
            (m_rdna4.replace(",1002:7551", ""), False),
            (m_rdna4.replace("1002:7551", "1002:7552"), False),
            (m_rdna4.replace("CHIPS=navi48 navi44", "CHIPS=navi44"), False),
        ):
            with self.subTest(manifest=manifest.splitlines()[2:5]):
                (payload / "MANIFEST.txt").write_text(manifest)
                self._write_sha256sums(payload)
                result = self.run_cli("verify-release-payload", str(payload))
                self.assertEqual(result.returncode == 0, expected, result.stderr)

        (payload / "MANIFEST.txt").write_text(
            m_text.replace("CHIPS=navi44\n", "CHIPS=navi44\nBUILD_METAL_FSR3=builtin-hlsl\n")
        )
        self._write_sha256sums(payload)
        ok_fsr3 = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok_fsr3.returncode, 0, ok_fsr3.stderr)

        (payload / "MANIFEST.txt").write_text(m_text)
        self._write_sha256sums(payload)

        # Legacy identifier inside layout-fingerprint.json must fail
        fp_text = (payload / "layout-fingerprint.json").read_text()
        (payload / "layout-fingerprint.json").write_text(fp_text.replace("Class0", "/Users/leak/Class0"))
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (payload / "layout-fingerprint.json").write_text(fp_text)
        self._write_sha256sums(payload)

        # Malformed optional/GarnetRecover.efi must fail
        orig_efi = (payload / "optional" / "GarnetRecover.efi").read_bytes()
        (payload / "optional" / "GarnetRecover.efi").write_bytes(b"not-a-pe-file" * 32)
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (payload / "optional" / "GarnetRecover.efi").write_bytes(orig_efi)
        self._write_sha256sums(payload)

    def test_verify_release_payload_refuses_development_metal_bundle(self):
        payload = self._make_release_payload(self.root)
        (payload / "GarnetMetal.bundle.tar").write_bytes(b"tar\0GARNET LOCK ORDER VIOLATION: fixture\0")
        self._write_sha256sums(payload)
        clean_env = {k: v for k, v in os.environ.items() if k != "GARNET_ALLOW_DEV_BUNDLE"}
        refused = self.run_cli("verify-release-payload", str(payload), env=clean_env)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("development build", refused.stderr)
        allowed = self.run_cli(
            "verify-release-payload", str(payload), env=dict(clean_env, GARNET_ALLOW_DEV_BUNDLE="1")
        )
        self.assertEqual(allowed.returncode, 0, allowed.stderr)
        self.assertIn("development build", allowed.stderr)

    def test_release_payload_trust_anchor_dual_track(self):
        payload = self._make_release_payload(self.root / "anchor-case")
        # Build a codeless GarnetAnchorInjector.kext fixture
        skid = bytes.fromhex("11" * 20)
        spki = b"\x30" * 160
        inj_dir = payload / "optional" / "GarnetAnchorInjector.kext" / "Contents"
        inj_dir.mkdir(parents=True, exist_ok=True)
        inj_plist = {
            "CFBundleIdentifier": "org.garnet.anchor-injector",
            "CFBundleName": "GarnetAnchorInjector",
            "CFBundleVersion": "1.0.0",
            "CFBundleShortVersionString": "1.0.0",
            "CFBundlePackageType": "KEXT",
            "OSBundleRequired": "Root",
            "OSBundleLibraries": {"org.b00t0x.AMFIAnchor": "0.1.0"},
            "IOKitPersonalities": {
                "org.garnet.anchor-injector": {
                    "CFBundleIdentifier": "org.b00t0x.AMFIAnchor",
                    "IOClass": "AMFIAnchorProvider",
                    "IOProviderClass": "IOResources",
                    "IOResourceMatch": "IOKit",
                    "IOMatchCategory": "org.garnet.anchor-injector",
                    "AMFIAnchorProviderID": "org.garnet.anchor-injector",
                    "AMFIAnchorConfig": {
                        "SchemaVersion": 1,
                        "Anchors": {
                            "org.garnet.code-signing": {
                                "Enabled": True,
                                "SPKI": spki,
                                "SKID": skid,
                            }
                        },
                    },
                }
            },
        }
        (inj_dir / "Info.plist").write_bytes(plistlib.dumps(inj_plist))
        self._write_sha256sums(payload)
        # Stray injector while TRUST_ANCHOR_ENABLED=0 must fail
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        # Enable TRUST_ANCHOR_ENABLED=1 + AMFIANCHOR_BUNDLED=1 with valid AMFIAnchor.kext -> pass
        make_kext(
            payload / "optional" / "AMFIAnchor.kext",
            "org.b00t0x.AMFIAnchor",
            "AMFIAnchor",
            "0.2.0",
            libraries={"as.vit9696.Lilu": "1.7.2"},
        )
        m_text = (payload / "MANIFEST.txt").read_text()
        m_anchor = m_text.replace(
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\n",
            "PCIBARCOMPAT_BUNDLE_ID=org.garnet.pcibarcompat\n"
            "TRUST_ANCHOR_ENABLED=1\n"
            "TRUST_ANCHOR_BUNDLE_ID=org.garnet.anchor-injector\n"
            "TRUST_ANCHOR_ID=org.garnet.code-signing\n"
            f"TRUST_ANCHOR_SKID={skid.hex()}\n"
            "AMFIANCHOR_BUNDLED=1\n",
        )
        (payload / "MANIFEST.txt").write_text(m_anchor)
        recover_sig = payload / "optional" / "GarnetRecover.efi.p7s"
        self._write_sha256sums(payload)
        # Missing optional/GarnetRecover.efi.p7s under TRUST_ANCHOR_ENABLED=1 must fail closed
        fail_no_sig = self.run_cli("verify-release-payload", str(payload))
        self.assertNotEqual(fail_no_sig.returncode, 0)
        self.assertIn("GarnetRecover.efi.p7s", fail_no_sig.stderr)

        # Empty optional/GarnetRecover.efi.p7s under TRUST_ANCHOR_ENABLED=1 must fail closed
        recover_sig.write_bytes(b"")
        self._write_sha256sums(payload)
        fail_empty_sig = self.run_cli("verify-release-payload", str(payload))
        self.assertNotEqual(fail_empty_sig.returncode, 0)
        self.assertIn("GarnetRecover.efi.p7s", fail_empty_sig.stderr)

        # Symlink optional/GarnetRecover.efi.p7s under TRUST_ANCHOR_ENABLED=1 must fail closed
        recover_sig.unlink()
        recover_sig.symlink_to(payload / "optional" / "GarnetRecover.efi")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        recover_sig.unlink()

        # Valid non-empty optional/GarnetRecover.efi.p7s passes
        recover_sig.write_bytes(b"detached-cms-signature-fixture\n")
        self._write_sha256sums(payload)
        ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("release_payload.trust_anchor_enabled=1", ok.stdout)
        self.assertIn("release_payload.amfianchor_bundled=1", ok.stdout)

        # Mismatched SKID in MANIFEST must fail
        (payload / "MANIFEST.txt").write_text(m_anchor.replace(skid.hex(), "22" * 20))
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        # TRUST_ANCHOR_ENABLED=1 with AMFIANCHOR_BUNDLED=0 and AMFIAnchor.kext still present must fail
        m_unbundled = m_anchor.replace("AMFIANCHOR_BUNDLED=1\n", "AMFIANCHOR_BUNDLED=0\n")
        (payload / "MANIFEST.txt").write_text(m_unbundled)
        self._write_sha256sums(payload)
        self.assertNotEqual(
            self.run_cli("verify-release-payload", "--allow-unbundled-amfianchor", str(payload)).returncode,
            0,
        )

        # TRUST_ANCHOR_ENABLED=1 with AMFIANCHOR_BUNDLED=0 (AMFIAnchor.kext absent) fails closed by default
        shutil.rmtree(payload / "optional" / "AMFIAnchor.kext")
        self._write_sha256sums(payload)
        clean_env = dict(os.environ)
        clean_env.pop("GARNET_ALLOW_UNBUNDLED_AMFIANCHOR", None)
        fail_default = self.run_cli("verify-release-payload", str(payload), env=clean_env)
        self.assertNotEqual(fail_default.returncode, 0)
        self.assertIn("AMFIANCHOR_BUNDLED=1", fail_default.stderr)

        # Explicit CLI opt-out --allow-unbundled-amfianchor succeeds
        ok_cli_optout = self.run_cli(
            "verify-release-payload", "--allow-unbundled-amfianchor", str(payload), env=clean_env
        )
        self.assertEqual(ok_cli_optout.returncode, 0, ok_cli_optout.stderr)
        self.assertIn("release_payload.amfianchor_bundled=0", ok_cli_optout.stdout)

        # Explicit env opt-out GARNET_ALLOW_UNBUNDLED_AMFIANCHOR=1 succeeds
        optout_env = dict(clean_env)
        optout_env["GARNET_ALLOW_UNBUNDLED_AMFIANCHOR"] = "1"
        ok_env_optout = self.run_cli("verify-release-payload", str(payload), env=optout_env)
        self.assertEqual(ok_env_optout.returncode, 0, ok_env_optout.stderr)
        self.assertIn("release_payload.amfianchor_bundled=0", ok_env_optout.stdout)

        # Invalid GARNET_ALLOW_UNBUNDLED_AMFIANCHOR value fails closed
        bad_env = dict(clean_env)
        bad_env["GARNET_ALLOW_UNBUNDLED_AMFIANCHOR"] = "yes"
        self.assertNotEqual(
            self.run_cli("verify-release-payload", str(payload), env=bad_env).returncode, 0
        )

        # Missing AMFIANCHOR_BUNDLED key under TRUST_ANCHOR_ENABLED=1 also fails closed by default
        m_missing_key = m_anchor.replace("AMFIANCHOR_BUNDLED=1\n", "")
        (payload / "MANIFEST.txt").write_text(m_missing_key)
        self._write_sha256sums(payload)
        self.assertNotEqual(
            self.run_cli("verify-release-payload", str(payload), env=clean_env).returncode, 0
        )
        self.assertEqual(
            self.run_cli("verify-release-payload", "--allow-unbundled-amfianchor", str(payload), env=clean_env).returncode,
            0,
        )

        # AMFIANCHOR_BUNDLED=1 while optional/AMFIAnchor.kext is missing must fail even with opt-out
        (payload / "MANIFEST.txt").write_text(m_anchor)
        self._write_sha256sums(payload)
        self.assertNotEqual(
            self.run_cli("verify-release-payload", "--allow-unbundled-amfianchor", str(payload), env=optout_env).returncode,
            0,
        )

    def test_non_2720_fingerprint_and_self_consistency(self):
        # Non-2720 slot total (2744 slots) passes when expectSlots == sum(nslots)
        payload = self._make_release_payload(
            self.root / "non-2720", last_class_slots=344, verified_build="25G83"
        )
        ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertIn("release_payload.verified=true", ok.stdout)

        # Mismatched expectSlots vs sum(nslots) fails even with a matching layoutId hash
        bad_sum = self._make_release_payload(
            self.root / "bad-slot-sum",
            last_class_slots=344,
            expect_slots_override=2745,
        )
        res = self.run_cli("verify-release-payload", str(bad_sum))
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("disagrees with sum(nslots)", res.stderr)

        # Zero expectSlots fails
        zero_slots = self._make_release_payload(
            self.root / "zero-slots",
            last_class_slots=344,
            expect_slots_override=0,
        )
        self.assertNotEqual(self.run_cli("verify-release-payload", str(zero_slots)).returncode, 0)

    def test_merge_extra_variants_and_multi_variant_payload(self):
        import json

        payload = self._make_release_payload(
            self.root / "multi", last_class_slots=320, verified_build="25G332"
        )
        primary_fp = json.loads((payload / "layout-fingerprint.json").read_text(encoding="utf-8"))
        primary_lid = primary_fp["layoutId"]
        primary_sid = primary_fp["shortId"]
        primary_exe = payload / "variants" / primary_sid / "GarnetAccel.kext" / "Contents/MacOS/GarnetAccel"
        primary_exe_bytes = primary_exe.read_bytes()

        # Prepare extra variants directory with one distinct non-2720 variant + one matching primary layoutId
        extra_dir = self.root / "extra-variants"
        extra_fp = self._make_fingerprint_doc(last_class_slots=344)
        extra_lid = extra_fp["layoutId"]
        extra_sid = extra_fp["shortId"]
        self.assertNotEqual(extra_lid, primary_lid)

        v_new = extra_dir / "variants" / extra_sid
        v_new.mkdir(parents=True)
        (v_new / "layout-fingerprint.json").write_text(
            json.dumps(extra_fp, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        make_kext(
            v_new / "GarnetAccel.kext",
            "org.garnet.accel",
            "GarnetAccel",
            "0.2.0",
            binary_bytes=b"\xcf\xfa\xed\xfe\x07\x00\x00\x01extra-26x-variant\n",
        )

        v_same = extra_dir / "variants" / primary_sid
        v_same.mkdir(parents=True)
        (v_same / "layout-fingerprint.json").write_text(
            json.dumps(primary_fp, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        make_kext(
            v_same / "GarnetAccel.kext",
            "org.garnet.accel",
            "GarnetAccel",
            "0.2.0",
            binary_bytes=b"\xcf\xfa\xed\xfe\x07\x00\x00\x01should-not-overwrite-primary\n",
        )
        (extra_dir / "variants" / "index.json").write_text(
            json.dumps(
                {
                    "schema": "garnet-accel-variants-v2",
                    "defaultVariant": extra_lid,
                    "variants": [
                        {
                            "layoutId": extra_lid,
                            "shortId": extra_sid,
                            "metalAbi": 4,
                            "accelBundleRelPath": f"variants/{extra_sid}/GarnetAccel.kext",
                            "fingerprintRelPath": f"variants/{extra_sid}/layout-fingerprint.json",
                            "verifiedBuilds": ["25G83"],
                        },
                        {
                            "layoutId": primary_lid,
                            "shortId": primary_sid,
                            "metalAbi": 4,
                            "accelBundleRelPath": f"variants/{primary_sid}/GarnetAccel.kext",
                            "fingerprintRelPath": f"variants/{primary_sid}/layout-fingerprint.json",
                            "verifiedBuilds": ["25G340"],
                        },
                    ],
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )

        merge_res = self.run_cli(
            "merge-variants", "--extra-dir", str(extra_dir), "--payload", str(payload)
        )
        self.assertEqual(merge_res.returncode, 0, merge_res.stderr)
        self.assertIn("merged_variants.added=1", merge_res.stdout)
        self.assertIn("merged_variants.merged_existing=1", merge_res.stdout)
        self.assertIn("merged_variants.total=2", merge_res.stdout)

        # Primary kext and defaultVariant remain untouched; verifiedBuilds merged cleanly
        self.assertEqual(primary_exe.read_bytes(), primary_exe_bytes)
        idx = json.loads((payload / "variants" / "index.json").read_text(encoding="utf-8"))
        self.assertEqual(idx["defaultVariant"], primary_lid)
        by_lid = {item["layoutId"]: item for item in idx["variants"]}
        self.assertEqual(set(by_lid.keys()), {primary_lid, extra_lid})
        self.assertEqual(by_lid[primary_lid]["verifiedBuilds"], ["25G332", "25G340"])
        self.assertEqual(by_lid[extra_lid]["verifiedBuilds"], ["25G83"])
        self.assertEqual(by_lid[primary_lid]["metalAbi"], 4)
        self.assertEqual(by_lid[extra_lid]["metalAbi"], 4)

        self._write_sha256sums(payload)
        verify_res = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(verify_res.returncode, 0, verify_res.stderr)
        self.assertIn("release_payload.verified=true", verify_res.stdout)
        self.assertIn("release_payload.variant_count=2", verify_res.stdout)

        # Negative merge cases: mismatched dir shortId, legacy kext token, symlink
        bad_dir_payload = self._make_release_payload(self.root / "multi-neg")
        bad_extra = self.root / "bad-extra-shortid"
        bad_v = bad_extra / "variants" / ("0" * 16)
        bad_v.mkdir(parents=True)
        (bad_v / "layout-fingerprint.json").write_text(
            json.dumps(extra_fp, indent=2) + "\n", encoding="utf-8"
        )
        make_kext(bad_v / "GarnetAccel.kext", "org.garnet.accel", "GarnetAccel", "0.2.0")
        self.assertNotEqual(
            self.run_cli(
                "merge-variants", "--extra-dir", str(bad_extra), "--payload", str(bad_dir_payload)
            ).returncode,
            0,
        )

        bad_legacy = self.root / "bad-extra-legacy"
        bad_lv = bad_legacy / "variants" / extra_sid
        bad_lv.mkdir(parents=True)
        (bad_lv / "layout-fingerprint.json").write_text(
            json.dumps(extra_fp, indent=2) + "\n", encoding="utf-8"
        )
        make_kext(
            bad_lv / "GarnetAccel.kext",
            "org.garnet.accel",
            "GarnetAccel",
            "0.2.0",
            binary_bytes=b"\xcf\xfa\xed\xfeRDNA4Accel\n",
        )
        self.assertNotEqual(
            self.run_cli(
                "merge-variants", "--extra-dir", str(bad_legacy), "--payload", str(bad_dir_payload)
            ).returncode,
            0,
        )

        bad_sym = self.root / "bad-extra-symlink"
        (bad_sym / "variants").mkdir(parents=True)
        (bad_sym / "variants" / extra_sid).symlink_to(v_new)
        self.assertNotEqual(
            self.run_cli(
                "merge-variants", "--extra-dir", str(bad_sym), "--payload", str(bad_dir_payload)
            ).returncode,
            0,
        )

    def test_variants_v2_metal_abi_and_pci_provider_enforcement(self):
        import json

        # Non-IOPCIDevice GarnetAccelerator personality must be refused by accel check.
        bad_accel = self.root / "bad-provider" / "GarnetAccel.kext"
        make_kext(
            bad_accel,
            "org.garnet.accel",
            "GarnetAccel",
            "0.2.0",
            extra_plist={
                "IOKitPersonalities": {
                    "GarnetAccelerator": {
                        "IOClass": "GarnetAccelerator",
                        "IOProviderClass": "GarnetMetalNub",
                    }
                }
            },
        )
        res = self.run_cli("accel", str(bad_accel))
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("IOPCIDevice", res.stderr)

        # Missing IOPropertyMatch Garnet,AccelLink must be refused.
        no_prop = self.root / "no-prop" / "GarnetAccel.kext"
        make_kext(
            no_prop,
            "org.garnet.accel",
            "GarnetAccel",
            "0.2.0",
            extra_plist={
                "IOKitPersonalities": {
                    "GarnetAccelerator": {
                        "IOClass": "GarnetAccelerator",
                        "IOProviderClass": "IOPCIDevice",
                    }
                }
            },
        )
        res = self.run_cli("accel", str(no_prop))
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Garnet,AccelLink", res.stderr)

        # v1 schema or wrong/bool/missing metalAbi must be refused in verify-release-payload.
        for label, mutator in (
            ("v1-schema", lambda idx: idx.__setitem__("schema", "garnet-accel-variants-v1")),
            ("missing-abi", lambda idx: idx["variants"][0].pop("metalAbi")),
            ("abi-3", lambda idx: idx["variants"][0].__setitem__("metalAbi", 3)),
            ("abi-bool", lambda idx: idx["variants"][0].__setitem__("metalAbi", True)),
        ):
            payload = self._make_release_payload(self.root / f"abi-neg-{label}")
            idx_p = payload / "variants" / "index.json"
            idx = json.loads(idx_p.read_text(encoding="utf-8"))
            mutator(idx)
            idx_p.write_text(json.dumps(idx, indent=2) + "\n", encoding="utf-8")
            self._write_sha256sums(payload)
            res = self.run_cli("verify-release-payload", str(payload))
            self.assertNotEqual(res.returncode, 0, f"{label} should have failed")

    def test_anchor_signs_driver_bundle_standalone_dylibs_and_fx_dylib(self):
        for name in ("leaf.key.pem", "leaf.cert.pem", "intermediate.cert.pem", "root.cert.pem"):
            (self.root / name).touch()
        sign_log = self.root / "ca-cov-log.txt"
        signer = self.root / "signer-cov"
        signer.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            'if [[ $1 == sign ]]; then\n'
            '    source=${@: -2:1}\n'
            '    dest=${@: -1}\n'
            f'    printf "%s\\n" "$(basename "$source")" >> "{sign_log}"\n'
            '    if [[ -d $source ]]; then\n'
            '        cp -R "$source" "$dest"\n'
            '        mkdir -p "$dest/Contents/_CodeSignature"\n'
            '        printf seal > "$dest/Contents/_CodeSignature/CodeResources"\n'
            '        for exe in "$dest"/Contents/MacOS/*; do\n'
            '            if [[ -f $exe && $exe != *.dylib ]]; then printf signed > "$exe"; fi\n'
            '        done\n'
            '    else\n'
            '        printf signed > "$dest"\n'
            '    fi\n'
            'else\n'
            '    [[ $1 == verify && -f $2 && $(cat "$2") == signed ]]\n'
            'fi\n'
        )
        signer.chmod(0o755)
        stub_bin = self.root / "stub-bin-cov"
        stub_bin.mkdir(exist_ok=True)
        codesign_stub = stub_bin / "codesign"
        codesign_stub.write_text(
            '#!/usr/bin/env bash\n'
            'set -euo pipefail\n'
            '[[ $1 == --verify && -s "${@: -1}/Contents/_CodeSignature/CodeResources" ]]\n'
        )
        codesign_stub.chmod(0o755)
        env = {
            **os.environ,
            "PATH": f"{stub_bin}:{os.environ.get('PATH', '')}",
            "RCODESIGN": str(signer),
            "TMPDIR": str(self.root),
        }

        # 1. CoreAudio HAL .driver bundle
        driver = self.root / "GarnetDisplayAudio.driver"
        (driver / "Contents/MacOS").mkdir(parents=True)
        (driver / "Contents/Resources").mkdir(parents=True)
        (driver / "Contents/MacOS/GarnetDisplayAudio").write_bytes(b"candidate-audio")
        res = subprocess.run(
            ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(driver)],
            env=env, capture_output=True, text=True, check=False,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual((driver / "Contents/MacOS/GarnetDisplayAudio").read_bytes(), b"signed")

        # 2. Standalone dylibs (OpenCL / AFMF) and standalone tool (garnettest)
        for fname in ("libgarnetopencl.dylib", "clspv", "libgarnet_afmf_layer.dylib", "garnettest"):
            target = self.root / fname
            target.write_bytes(b"candidate")
            res = subprocess.run(
                ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(target)],
                env=env, capture_output=True, text=True, check=False,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(target.read_bytes(), b"signed")

        # 3. GarnetMetal.bundle with libgarnetvt, libgarnetfx, libvulkan_radeon, libgarnet_m2vrt
        metal = self.root / "GarnetMetal.bundle"
        (metal / "Contents/MacOS").mkdir(parents=True)
        (metal / "Contents/Resources").mkdir(parents=True)
        (metal / "Contents/MacOS/GarnetMetal").write_bytes(b"candidate-metal")
        (metal / "Contents/MacOS/libgarnetvt.dylib").write_bytes(b"candidate-vt")
        (metal / "Contents/Resources/libvulkan_radeon.dylib").write_bytes(b"candidate-radv")
        (metal / "Contents/Resources/libgarnet_m2vrt.dylib").write_bytes(b"candidate-m2vrt")
        (metal / "Contents/Resources/libgarnetfx.dylib").write_bytes(b"candidate-fx")
        res = subprocess.run(
            ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(metal)],
            env=env, capture_output=True, text=True, check=False,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        for rel in (
            "Contents/MacOS/GarnetMetal",
            "Contents/MacOS/libgarnetvt.dylib",
            "Contents/Resources/libvulkan_radeon.dylib",
            "Contents/Resources/libgarnet_m2vrt.dylib",
            "Contents/Resources/libgarnetfx.dylib",
        ):
            self.assertEqual((metal / rel).read_bytes(), b"signed", f"{rel} not signed")

        # 4. Symlinked dylib inside Contents/Resources must be rejected fail-closed.
        sym_dylib = metal / "Contents/Resources/libevil.dylib"
        sym_dylib.symlink_to(metal / "Contents/Resources/libgarnetfx.dylib")
        bad_res = subprocess.run(
            ["bash", str(SCRIPT_DIR / "sign-with-anchor.sh"), str(self.root), str(metal)],
            env=env, capture_output=True, text=True, check=False,
        )
        self.assertNotEqual(bad_res.returncode, 0)
        sym_dylib.unlink()

    def test_ca_signing_coverage_in_build_scripts(self):
        build_all = (SCRIPT_DIR / "build-all.sh").read_text(encoding="utf-8")
        build_dmg = (SCRIPT_DIR / "build-release-dmg.sh").read_text(encoding="utf-8")
        build_tools = (SCRIPT_DIR / "build-native-tools.sh").read_text(encoding="utf-8")
        app_makefile = (SCRIPT_DIR.parents[1] / "src" / "garnet-app" / "Makefile").read_text(encoding="utf-8")

        # build-all.sh must sign and verify_ca_signed every shipped binary/bundle class.
        for snippet in (
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$bundle"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/$name"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/garnetctl"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetDisplayAudio.driver"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/opencl/libgarnetopencl.dylib"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/opencl/clspv"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/afmf/libgarnet_afmf_layer.dylib"',
            '"$payload/optional/vulkan/libvulkan_radeon.dylib"',
            'sign-with-anchor.sh" \\\n            "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetVADriver.bundle"',
            'sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$payload/optional/GarnetZinkGLDriver.bundle"',
            'verify_ca_signed "$bundle"',
            'verify_ca_signed "$payload/$name"',
            'verify_ca_signed "$staged_media_ext"',
            'verify_ca_signed "$payload/optional/GarnetVADriver.bundle"',
            'verify_ca_signed "$payload/optional/GarnetZinkGLDriver.bundle"',
            'verify_ca_signed "$gl_bin"',
            'verify_ca_signed "$payload/garnetctl"',
            'verify_ca_signed "$payload/optional/GarnetDisplayAudio.driver"',
            'verify_ca_signed "$payload/optional/opencl/libgarnetopencl.dylib"',
            'verify_ca_signed "$payload/optional/opencl/clspv"',
            'verify_ca_signed "$payload/optional/afmf/libgarnet_afmf_layer.dylib"',
            'ensure_kext_signed "$payload/Garnet.kext"',
            'ensure_kext_signed "$payload/optional/bootkc/Garnet.kext"',
            'ensure_kext_signed "$payload/optional/GarnetPCIBarCompat.kext"',
            'KEXT_SIGNING=amfianchor-ca-rcodesign',
        ):
            self.assertIn(snippet, build_all, f"build-all.sh missing CA coverage snippet: {snippet}")

        # build-release-dmg.sh must audit Garnet.app, garnetctl, appex, and embedded Payload/.
        for snippet in (
            'verify_ca_signed_target "$APP_BUILD/Garnet.app"',
            'verify_ca_signed_target "$APP_BUILD/Garnet.app/Contents/Resources/garnetctl"',
            'verify_ca_signed_target "$EMBEDDED_APPEX"',
            '$EMBEDDED_PAYLOAD/Garnet.kext',
            '$EMBEDDED_PAYLOAD/optional/bootkc/Garnet.kext',
            '$EMBEDDED_PAYLOAD/optional/GarnetDisplayAudio.driver',
            '$EMBEDDED_PAYLOAD/optional/GarnetVADriver.bundle',
            '$EMBEDDED_PAYLOAD/optional/GarnetZinkGLDriver.bundle',
            '$EMBEDDED_PAYLOAD/optional/opencl/libgarnetopencl.dylib',
            '$EMBEDDED_PAYLOAD/optional/opencl/clspv',
            '$EMBEDDED_PAYLOAD/optional/afmf/libgarnet_afmf_layer.dylib',
            '$EMBEDDED_PAYLOAD/optional/vulkan/libvulkan_radeon.dylib',
            '$EMBEDDED_PAYLOAD/garnettest',
            '$EMBEDDED_PAYLOAD/optional/gl',
            'verify_ca_signed_target "$METAL_AUDIT/GarnetMetal.bundle"',
            'gen_pinned_anchor.py',
        ):
            self.assertIn(snippet, build_dmg, f"build-release-dmg.sh missing CA audit snippet: {snippet}")

        # build-native-tools.sh must honor GARNET_SIGN_CA_DIR via sign-with-anchor.sh.
        self.assertIn('sign-with-anchor.sh" "$GARNET_SIGN_CA_DIR" "$scratch/$name"', build_tools)
        self.assertIn("Signature=adhoc", build_tools)

        # src/garnet-app/Makefile must reject ad-hoc signatures on garnetctl, Garnet.app, and appex under CA mode.
        self.assertIn("garnetctl remained ad-hoc signed despite GARNET_SIGN_CA_DIR", app_makefile)
        self.assertIn("Garnet.app remained ad-hoc signed despite GARNET_SIGN_CA_DIR", app_makefile)
        self.assertIn("Embedded GarnetVideoDecoder.appex remained ad-hoc signed despite GARNET_SIGN_CA_DIR", app_makefile)

        # Run build-all.sh --label-self-check (exercises verify_ca_signed positive & negative mocks).
        self_check = subprocess.run(
            ["bash", str(SCRIPT_DIR / "build-all.sh"), "--label-self-check"],
            env={**os.environ, "TMPDIR": str(self.root)},
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(self_check.returncode, 0, self_check.stderr + self_check.stdout)
        self.assertIn("build-all ca-signing verification self-check passed", self_check.stdout)

    def test_garnet_abi_descriptor_generation_and_validation(self):
        out_path = self.root / "GarnetMetal.bundle/Contents/Resources/garnet-abi"
        uuid_hex = "0123456789abcdef0123456789abcdef"
        res = self.run_cli(
            "garnet-abi",
            "--uc", "6",
            "--native-major", "2",
            "--native-min-minor", "1",
            "--build-uuid", uuid_hex,
            "--out", str(out_path),
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        raw = out_path.read_bytes()
        self.assertEqual(len(raw), 32)
        self.assertEqual(raw[:4], b"GRNA")
        import struct
        magic, fmt, flags, uc, maj, min_minor, uuid_bytes = struct.unpack("<4sHHIHH16s", raw)
        self.assertEqual((magic, fmt, flags, uc, maj, min_minor), (b"GRNA", 1, 0, 6, 2, 1))
        self.assertEqual(uuid_bytes.hex(), uuid_hex)

        bad_res = self.run_cli(
            "garnet-abi",
            "--uc", "6",
            "--native-major", "2",
            "--native-min-minor", "1",
            "--build-uuid", "NOT-A-VALID-HEX-UUID",
            "--out", str(self.root / "bad-abi"),
        )
        self.assertNotEqual(bad_res.returncode, 0)
        self.assertIn("--build-uuid must be 32 lowercase hex", bad_res.stderr)

    def test_verify_release_payload_extended_components(self):
        import json

        payload = self._make_release_payload(self.root / "ext-payload")
        # 1. Missing GarnetHDAU.kext must fail closed by default.
        shutil.rmtree(payload / "GarnetHDAU.kext")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        make_kext(payload / "GarnetHDAU.kext", "org.garnet.hdau", "GarnetHDAU", "0.0.673")

        # 2. Populate optional/bootkc (external-FW mode), firmware, SMCGarnetGPU, opencl, afmf, gl, display audio, vulkan loader, garnetctl.
        bootkc = payload / "optional" / "bootkc"
        make_kext(
            bootkc / "Garnet.kext",
            "org.garnet.driver",
            "Garnet",
            "0.0.673",
            extra_plist={"GarnetBootKCLateBind": True, "GarnetExternalFirmware": True},
        )
        make_kext(bootkc / "GarnetHDAU.kext", "org.garnet.hdau", "GarnetHDAU", "0.0.673", extra_plist={"GarnetBootKCLateBind": True})
        make_kext(bootkc / "GarnetAccel.kext", "org.garnet.accel", "GarnetAccel", "0.0.8", extra_plist={"GarnetBootKCLateBind": True, "IOKitPersonalities": {}})
        fw_dir = payload / "firmware"
        fw_dir.mkdir(parents=True, exist_ok=True)
        fw_blob = b"firmware-blob-bytes\n"
        (fw_dir / "psp_14_0_2_sos.bin").write_bytes(fw_blob)
        (fw_dir / "manifest.sha256").write_text(f"{sha256_bytes(fw_blob)}  psp_14_0_2_sos.bin\n", encoding="utf-8")

        make_kext(
            payload / "optional" / "SMCGarnetGPU.kext",
            "org.garnet.smc",
            "SMCGarnetGPU",
            "0.2.7",
            libraries={
                "as.vit9696.Lilu": "1.6.0",
                "as.vit9696.VirtualSMC": "1.3.0",
                "com.apple.kpi.iokit": "20.0",
            },
        )
        ocl_dir = payload / "optional" / "opencl"
        ocl_dir.mkdir(parents=True, exist_ok=True)
        (ocl_dir / "libgarnetopencl.dylib").write_bytes(b"opencl-dylib\n")
        (ocl_dir / "garnet.icd").write_text("/usr/local/lib/libgarnetopencl.dylib\n", encoding="utf-8")

        afmf_dir = payload / "optional" / "afmf"
        afmf_dir.mkdir(parents=True, exist_ok=True)
        (afmf_dir / "libgarnet_afmf_layer.dylib").write_bytes(b"afmf-dylib\n")
        (afmf_dir / "garnet_afmf_layer.json").write_text(
            json.dumps({
                "file_format_version": "1.0.0",
                "layer": {
                    "name": "VK_LAYER_GARNET_afmf",
                    "library_path": "/usr/local/lib/libgarnet_afmf_layer.dylib",
                    "disable_environment": {"GARNET_AFMF": "0"},
                },
            }) + "\n",
            encoding="utf-8",
        )

        gl_dir = payload / "optional" / "gl"
        gl_dir.mkdir(parents=True, exist_ok=True)
        for lib in ("libEGL.1.dylib", "libGLESv2.2.dylib", "libGLzink.dylib", "libglfw.3.dylib", "libgallium-26.0.0.dylib"):
            (gl_dir / lib).write_bytes(b"gl-lib-" + lib.encode("ascii") + b"\n")
        zink_bundle = payload / "optional" / "GarnetZinkGLDriver.bundle"
        make_kext(
            zink_bundle,
            "org.garnet.GarnetZinkGLDriver",
            "GarnetZinkGLDriver",
            "0.3.0",
        )
        zink_res = zink_bundle / "Contents" / "Resources"
        zink_res.mkdir(parents=True, exist_ok=True)
        for lib in ("libEGL.1.dylib", "libGLESv2.2.dylib", "libglfw.3.dylib", "libgallium-26.0.0.dylib"):
            (zink_res / lib).write_bytes(b"zink-bundle-" + lib.encode("ascii") + b"\n")

        make_kext(
            payload / "optional" / "GarnetDisplayAudio.driver",
            "org.garnet.GarnetDisplayAudio",
            "GarnetDisplayAudio",
            "0.2.7",
        )
        vk_bridge = payload / "optional" / "vulkan" / "garnet-mvk-bridge"
        vk_bridge.mkdir(parents=True, exist_ok=True)
        (payload / "optional" / "vulkan" / "libvulkan.1.dylib").write_bytes(b"vk-loader\n")
        (vk_bridge / "libMoltenVK.dylib").write_bytes(b"mvk-bridge\n")
        ctl = payload / "garnetctl"
        ctl.write_bytes(b"#!/bin/sh\nexit 0\n")
        ctl.chmod(0o755)
        self._write_sha256sums(payload)
        ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok.returncode, 0, ok.stderr)

        # 3. Negative checks: corrupt BootKC flag, mixed embedded-FW + payload/firmware, corrupt firmware blob, forbidden SMC dep, bad OpenCL ICD.
        make_kext(bootkc / "Garnet.kext", "org.garnet.driver", "Garnet", "0.0.673")  # missing GarnetBootKCLateBind
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

        # Embedded-FW BootKC (GarnetExternalFirmware absent/false) refuses stray payload/firmware/ and succeeds once removed.
        make_kext(bootkc / "Garnet.kext", "org.garnet.driver", "Garnet", "0.0.673", extra_plist={"GarnetBootKCLateBind": True})
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        shutil.rmtree(fw_dir)
        self._write_sha256sums(payload)
        embedded_ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(embedded_ok.returncode, 0, embedded_ok.stderr)

        # Restore external-FW mode for remaining negative checks.
        fw_dir.mkdir(parents=True, exist_ok=True)
        (fw_dir / "psp_14_0_2_sos.bin").write_bytes(fw_blob)
        (fw_dir / "manifest.sha256").write_text(f"{sha256_bytes(fw_blob)}  psp_14_0_2_sos.bin\n", encoding="utf-8")
        make_kext(
            bootkc / "Garnet.kext",
            "org.garnet.driver",
            "Garnet",
            "0.0.673",
            extra_plist={"GarnetBootKCLateBind": True, "GarnetExternalFirmware": True},
        )

        (fw_dir / "psp_14_0_2_sos.bin").write_bytes(b"corrupted-fw\n")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (fw_dir / "psp_14_0_2_sos.bin").write_bytes(fw_blob)

        make_kext(
            payload / "optional" / "SMCGarnetGPU.kext",
            "org.garnet.smc",
            "SMCGarnetGPU",
            "0.2.7",
            libraries={"as.vit9696.Lilu": "1.6.0", "as.vit9696.VirtualSMC": "1.3.0", "org.garnet.driver": "0.2.7"},
        )
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        make_kext(
            payload / "optional" / "SMCGarnetGPU.kext",
            "org.garnet.smc",
            "SMCGarnetGPU",
            "0.2.7",
            libraries={"as.vit9696.Lilu": "1.6.0", "as.vit9696.VirtualSMC": "1.3.0"},
        )

        (ocl_dir / "garnet.icd").write_text("/tmp/evil.dylib\n", encoding="utf-8")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (ocl_dir / "garnet.icd").write_text("/usr/local/lib/libgarnetopencl.dylib\n", encoding="utf-8")

        # An OpenCL compiler that is there must not be empty.
        (ocl_dir / "clspv").write_bytes(b"")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (ocl_dir / "clspv").write_bytes(b"clspv\n")
        self._write_sha256sums(payload)
        res = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(res.returncode, 0, res.stderr)

        # Duplicate libvulkan_radeon.dylib inside GarnetZinkGLDriver.bundle must fail closed.
        dup_vk = zink_res / "libvulkan_radeon.dylib"
        dup_vk.write_bytes(b"dup-radv\n")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        dup_vk.unlink()

        # Mismatched libgallium-*.dylib between optional/gl and GarnetZinkGLDriver.bundle must fail closed.
        (zink_res / "libgallium-26.0.0.dylib").rename(zink_res / "libgallium-27.0.0.dylib")
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)
        (zink_res / "libgallium-27.0.0.dylib").rename(zink_res / "libgallium-26.0.0.dylib")

        # Omitting GarnetZinkGLDriver.bundle while optional/gl is shipped must fail closed.
        shutil.rmtree(zink_bundle)
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

    def test_verify_release_payload_pure_native_zero_vulkan_and_standalone_radv(self):
        import tarfile

        payload = self._make_release_payload(self.root / "pure-native-rel")
        stage = self.root / "pure-native-stage"
        bundle = stage / "GarnetMetal.bundle"
        (bundle / "Contents/MacOS").mkdir(parents=True)
        (bundle / "Contents/Resources").mkdir(parents=True)
        (bundle / "Contents/Info.plist").write_bytes(b"plist\n")
        (bundle / "Contents/MacOS/GarnetMetal").write_bytes(b"pure-native-bin\n")
        (bundle / "Contents/MacOS/libgarnetvt.dylib").write_bytes(b"vt-bridge\n")

        def pack_bundle():
            with tarfile.open(payload / "GarnetMetal.bundle.tar", "w") as tf:
                tf.add(bundle, arcname="GarnetMetal.bundle")
            self._write_sha256sums(payload)

        pack_bundle()
        ok = self.run_cli("verify-release-payload", str(payload))
        self.assertEqual(ok.returncode, 0, ok.stderr)

        # Pure-native GarnetMetal.bundle.tar must reject bundled Vulkan/m2vrt/spvcache.
        for bad_rel in (
            "Contents/Resources/libvulkan_radeon.dylib",
            "Contents/Resources/libgarnet_m2vrt.dylib",
            "Contents/Resources/libgarnetxlate.dylib",
            "Contents/Resources/spvcache/shader.spv",
        ):
            bad_path = bundle / bad_rel
            bad_path.parent.mkdir(parents=True, exist_ok=True)
            bad_path.write_bytes(b"forbidden\n")
            pack_bundle()
            res = self.run_cli("verify-release-payload", str(payload))
            self.assertNotEqual(res.returncode, 0, f"expected failure for {bad_rel}")
            bad_path.unlink()
            if bad_path.parent.name == "spvcache":
                bad_path.parent.rmdir()

        pack_bundle()
        # Removing standalone optional/vulkan/libvulkan_radeon.dylib must fail closed.
        (payload / "optional/vulkan/libvulkan_radeon.dylib").unlink()
        self._write_sha256sums(payload)
        self.assertNotEqual(self.run_cli("verify-release-payload", str(payload)).returncode, 0)

if __name__ == "__main__":
    unittest.main(verbosity=2)
