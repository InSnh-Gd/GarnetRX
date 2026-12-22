#!/usr/bin/env python3
"""Unit tests for tools/build/sync-version.py."""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[3]
SYNC_SCRIPT = REPO_ROOT / "tools/build/sync-version.py"


def load_module():
    spec = importlib.util.spec_from_file_location("sync_version", SYNC_SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sv = load_module()


def make_fixture_repo(root: Path, ver_data: dict, mesa_sha: str = "a" * 40) -> None:
    (root / "VERSION.json").write_text(json.dumps(ver_data, indent=2), encoding="utf-8")
    deps = root / "deps"
    deps.mkdir(parents=True, exist_ok=True)
    (deps / "deps.lock").write_text(
        "\n".join(
            [
                "SCHEMA=garnet-deps-lock-v1",
                f"MESA_COMMIT={mesa_sha}",
                f"M2V_COMMIT={'b' * 40}",
                f"VULKAN_LOADER_COMMIT={'c' * 40}",
                f"GLFW_COMMIT={'d' * 40}",
            ]
        )
        + "\n",
        encoding="utf-8",
    )
    # Create minimal ABI headers matching ver_data["abi"]
    abi = ver_data["abi"]
    maj, minor = abi["native_grnt"].split(".")
    (root / "src/garnet/src").mkdir(parents=True, exist_ok=True)
    (root / "src/garnet/src/GarnetNativeABI.h").write_text(
        f"#define GARNET_NATIVE_ABI_VERSION {maj}u\n#define GARNET_NATIVE_ABI_MINOR {minor}u\n",
        encoding="utf-8",
    )
    (root / "src/garnet/src/GarnetMetalOps.h").write_text(
        f"#define GARNET_METAL_ABI {abi['metal_ops']}u\n", encoding="utf-8"
    )
    (root / "src/garnet/src/GarnetDisplayOps.h").write_text(
        f"#define GARNET_DISP_ABI {abi['display_ops']}u\n", encoding="utf-8"
    )
    (root / "src/garnet-metal").mkdir(parents=True, exist_ok=True)
    (root / "src/garnet-metal/garnet_m2vrt.h").write_text(
        f"#define GM2VRT_ABI_VERSION {abi['m2vrt_abi']}u\n", encoding="utf-8"
    )
    (root / "sdk/include").mkdir(parents=True, exist_ok=True)
    (root / "sdk/include/garnet_plugin_v1.h").write_text(
        f"#define GARNET_PLUGIN_ABI_V1 {abi['fx_plugin']}u\n", encoding="utf-8"
    )
    for rel, _ in sv.BUNDLE_PLISTS:
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        plist_data = {
            "CFBundleIdentifier": "org.garnet.test",
            "CFBundleShortVersionString": "0.2.0",
            "CFBundleVersion": "0.2.0",
        }
        p.write_bytes(plistlib.dumps(plist_data))


BASE_VER = {
    "schema": "garnet-version-v1",
    "semver": {"major": 0, "minor": 3, "patch": 0},
    "channel": "cutting-edge",
    "prerelease": "alpha.0",
    "bundle_build": 30000,
    "abi": {
        "native_grnt": "2.0",
        "metal_ops": 6,
        "display_ops": 3,
        "m2vrt_abi": 2,
        "fx_plugin": 1,
    },
    "min_darwin_kernel": "24.0.0",
    "max_darwin_kernel": "25.99.99",
}


class SyncVersionTests(unittest.TestCase):
    def test_real_repo_check_passes(self) -> None:
        rc = sv.main(["--repo-root", str(REPO_ROOT), "--check"])
        self.assertEqual(rc, 0)

    def test_apple_kext_version_compliance(self) -> None:
        stable = {**BASE_VER, "channel": "stable", "prerelease": ""}
        self.assertEqual(sv.format_apple_kext_version(stable), "0.3.0")

        rc1 = {**BASE_VER, "channel": "rc", "prerelease": "rc.2"}
        self.assertEqual(sv.format_apple_kext_version(rc1), "0.3.0b2")
        self.assertEqual(sv.format_display_version(rc1), "0.3.0-rc.2")

        beta1 = {
            **BASE_VER,
            "semver": {"major": 0, "minor": 2, "patch": 7},
            "channel": "beta",
            "prerelease": "b1",
            "bundle_build": 207,
        }
        self.assertEqual(sv.format_apple_kext_version(beta1), "0.2.7b1")
        self.assertEqual(sv.format_display_version(beta1), "0.2.7b1")

        beta_dot = {**beta1, "prerelease": "beta.3"}
        self.assertEqual(sv.format_apple_kext_version(beta_dot), "0.2.7b3")
        self.assertEqual(sv.format_display_version(beta_dot), "0.2.7-beta.3")

        alpha1 = {**BASE_VER, "channel": "cutting-edge", "prerelease": "alpha.1"}
        self.assertEqual(sv.format_apple_kext_version(alpha1), "0.3.0a1")

        alpha0 = {**BASE_VER, "channel": "cutting-edge", "prerelease": "alpha.0", "bundle_build": 30000}
        kext_v = sv.format_apple_kext_version(alpha0)
        self.assertRegex(kext_v, sv.APPLE_KEXT_VERS_RE)
        self.assertNotIn("-", kext_v)

        ce_disp = sv.format_display_version(alpha0, ce_stamp="20261215", git_sha_short="9d7b23a")
        self.assertEqual(ce_disp, "0.3.0-ce.20261215.9d7b23a")

    def test_deterministic_build_uuid_and_sensitivity(self) -> None:
        sha1 = "1" * 40
        sha2 = "2" * 40
        deps1 = b"SCHEMA=garnet-deps-lock-v1\nMESA_COMMIT=" + b"a" * 40 + b"\n"
        deps2 = b"SCHEMA=garnet-deps-lock-v1\nMESA_COMMIT=" + b"f" * 40 + b"\n"

        u1, b1 = sv.derive_build_uuid(BASE_VER, deps1, sha1)
        u1_again, b1_again = sv.derive_build_uuid(BASE_VER, deps1, sha1)
        self.assertEqual(u1, u1_again)
        self.assertEqual(b1, b1_again)
        self.assertEqual(len(b1), 16)
        self.assertRegex(
            u1,
            r"^[0-9a-f]{8}-[0-9a-f]{4}-5[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$",
        )

        u_diff_sha, _ = sv.derive_build_uuid(BASE_VER, deps1, sha2)
        u_diff_deps, _ = sv.derive_build_uuid(BASE_VER, deps2, sha1)
        u_diff_ver, _ = sv.derive_build_uuid({**BASE_VER, "bundle_build": 30001}, deps1, sha1)
        self.assertEqual(len({u1, u_diff_sha, u_diff_deps, u_diff_ver}), 4)

    def test_generate_sync_plists_and_strict_roundtrip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_fixture_repo(root, BASE_VER)
            sha = "9" * 40

            # Pre-sync strict check must fail on 0.2.0 fixtures.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--strict-bundles"]),
                1,
            )

            out_h = root / "out/garnet_version_generated.h"
            out_s = root / "out/GarnetVersionGenerated.swift"
            rc = sv.main(
                [
                    "--repo-root",
                    str(root),
                    "--git-sha",
                    sha,
                    "--generate",
                    "--sync-plists",
                    "--out-header",
                    str(out_h),
                    "--out-swift",
                    str(out_s),
                ]
            )
            self.assertEqual(rc, 0)
            self.assertTrue(out_h.is_file())
            self.assertTrue(out_s.is_file())
            hdr_text = out_h.read_text(encoding="utf-8")
            self.assertIn('#define GARNET_DISPLAY_VERSION_STR "0.3.0-alpha.0"', hdr_text)
            self.assertIn("#define GARNET_BUILD_UUID_BYTES", hdr_text)
            self.assertIn('public static let channel: String = "cutting-edge"', out_s.read_text(encoding="utf-8"))

            # Post-sync strict check must pass.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--strict-bundles"]),
                0,
            )

    def test_abi_drift_and_tag_mismatch_fail_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_fixture_repo(root, BASE_VER)
            sha = "e" * 40

            # Stable tag rejected when channel is cutting-edge.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--expect-tag", "v0.3.0"]),
                1,
            )

            # Mutate MetalOps ABI header -> must fail closed.
            (root / "src/garnet/src/GarnetMetalOps.h").write_text("#define GARNET_METAL_ABI 99u\n", encoding="utf-8")
            self.assertEqual(sv.main(["--repo-root", str(root), "--git-sha", sha, "--check"]), 1)

            # Mutate GM2VRT_ABI_VERSION header -> must fail closed.
            make_fixture_repo(root, BASE_VER)
            (root / "src/garnet-metal/garnet_m2vrt.h").write_text("#define GM2VRT_ABI_VERSION 99u\n", encoding="utf-8")
            self.assertEqual(sv.main(["--repo-root", str(root), "--git-sha", sha, "--check"]), 1)

            # Fix ABI header and switch to stable -> expect-tag v0.3.0 passes, v0.3.1 fails.
            stable = {**BASE_VER, "channel": "stable", "prerelease": ""}
            make_fixture_repo(root, stable)
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--expect-tag", "v0.3.0"]),
                0,
            )
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--expect-tag", "v0.3.1"]),
                1,
            )

    def test_beta_channel_sync_and_kext_parity(self) -> None:
        beta_ver = {
            **BASE_VER,
            "semver": {"major": 0, "minor": 2, "patch": 7},
            "channel": "beta",
            "prerelease": "b1",
            "bundle_build": 207,
        }
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_fixture_repo(root, beta_ver)
            (root / "src/garnet/VERSION").write_text("0.2.6\n", encoding="utf-8")
            (root / "src/garnet/src/garnet_version.h").write_text(
                '#define GARNET_KEXT_VERSION_STR "0.2.6"\n#define GARNET_KEXT_BUILD       206u\n',
                encoding="utf-8",
            )
            sha = "7" * 40
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--generate", "--sync-plists"]),
                0,
            )
            self.assertEqual((root / "src/garnet/VERSION").read_text(encoding="utf-8").strip(), "0.2.7b1")
            hdr_text = (root / "src/garnet/src/garnet_version.h").read_text(encoding="utf-8")
            self.assertIn('#define GARNET_KEXT_VERSION_STR "0.2.7b1"', hdr_text)
            self.assertIn('#define GARNET_KEXT_BUILD       207u', hdr_text)
            garnet_plist = plistlib.loads((root / "src/garnet/Info.plist").read_bytes())
            self.assertEqual(garnet_plist["CFBundleShortVersionString"], "0.2.7")
            self.assertEqual(garnet_plist["CFBundleVersion"], "0.2.7b1")
            self.assertEqual(garnet_plist["GarnetDisplayVersion"], "0.2.7b1")
            self.assertEqual(garnet_plist["GarnetChannel"], "beta")
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--strict-bundles"]),
                0,
            )

    def test_kext_build_drift_caught_by_strict_check_and_fixed_by_sync(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_fixture_repo(root, BASE_VER)
            kext_ver = sv.format_apple_kext_version(BASE_VER)
            (root / "src/garnet/VERSION").write_text(kext_ver + "\n", encoding="utf-8")
            hdr = root / "src/garnet/src/garnet_version.h"
            hdr.write_text(
                f'#define GARNET_KEXT_VERSION_STR "{kext_ver}"\n'
                f"#define GARNET_KEXT_BUILD       {BASE_VER['bundle_build']}u\n",
                encoding="utf-8",
            )
            sha = "4" * 40

            # Align every bundle first so only the stale header build can fail.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--generate", "--sync-plists"]),
                0,
            )
            stale_build = BASE_VER["bundle_build"] - 1
            hdr.write_text(
                f'#define GARNET_KEXT_VERSION_STR "{kext_ver}"\n'
                f"#define GARNET_KEXT_BUILD       {stale_build}u\n",
                encoding="utf-8",
            )

            # A pending header cutover is only a note without --strict-bundles ...
            self.assertEqual(sv.main(["--repo-root", str(root), "--git-sha", sha, "--check"]), 0)
            # ... but fails closed with --strict-bundles.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--strict-bundles"]),
                1,
            )

            # --sync-plists rewrites GARNET_KEXT_BUILD from VERSION.json.
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--generate", "--sync-plists"]),
                0,
            )
            self.assertRegex(
                hdr.read_text(encoding="utf-8"),
                rf"#define\s+GARNET_KEXT_BUILD\s+{BASE_VER['bundle_build']}u\b",
            )
            self.assertEqual(
                sv.main(["--repo-root", str(root), "--git-sha", sha, "--check", "--strict-bundles"]),
                0,
            )

    def test_invalid_schemas_rejected(self) -> None:
        bad_cases = [
            {**BASE_VER, "schema": "wrong"},
            {**BASE_VER, "channel": "stable", "prerelease": "alpha.1"},
            {**BASE_VER, "channel": "cutting-edge", "prerelease": ""},
            {**BASE_VER, "min_darwin_kernel": "26.0.0", "max_darwin_kernel": "25.0.0"},
            {**BASE_VER, "bundle_build": 0},
            {**BASE_VER, "semver": {"major": True, "minor": 3, "patch": 0}},
            {**BASE_VER, "abi": {**BASE_VER["abi"], "xlate_v4": 4}},
            {
                **BASE_VER,
                "abi": {k: v for k, v in BASE_VER["abi"].items() if k != "m2vrt_abi"} | {"xlate_v4": 4},
            },
        ]
        for bad in bad_cases:
            with self.assertRaises(sv.VersionError):
                sv.validate_version_data(bad)

    def test_check_with_print_json_emits_pure_stdout_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_fixture_repo(root, BASE_VER)
            sha = "a" * 40

            # --check --print-json (with pending bundle notes) must emit only valid JSON on stdout.
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SYNC_SCRIPT),
                    "--repo-root",
                    str(root),
                    "--git-sha",
                    sha,
                    "--check",
                    "--ce-stamp",
                    "20261218",
                    "--print-json",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            parsed = json.loads(proc.stdout)
            self.assertEqual(parsed["semver_str"], "0.3.0")
            self.assertEqual(parsed["display_version"], "0.3.0-ce.20261218.aaaaaaa")
            self.assertEqual(parsed["abi"]["m2vrt_abi"], 2)
            self.assertIn("sync-version.py: NOTE:", proc.stderr)
            self.assertIn("sync-version.py: PASS (", proc.stderr)

            # --generate --sync-plists --check --print-json must also keep stdout pure JSON.
            proc_sync = subprocess.run(
                [
                    sys.executable,
                    str(SYNC_SCRIPT),
                    "--repo-root",
                    str(root),
                    "--git-sha",
                    sha,
                    "--generate",
                    "--sync-plists",
                    "--check",
                    "--strict-bundles",
                    "--print-json",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_sync.returncode, 0, proc_sync.stderr)
            parsed_sync = json.loads(proc_sync.stdout)
            self.assertEqual(parsed_sync["semver_str"], "0.3.0")
            self.assertIn("sync-version.py: synced ", proc_sync.stderr)
            self.assertIn("sync-version.py: PASS (", proc_sync.stderr)

            # Without --print-json, --check status remains on stdout.
            proc_plain = subprocess.run(
                [
                    sys.executable,
                    str(SYNC_SCRIPT),
                    "--repo-root",
                    str(root),
                    "--git-sha",
                    sha,
                    "--check",
                    "--strict-bundles",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_plain.returncode, 0, proc_plain.stderr)
            self.assertIn("sync-version.py: PASS (", proc_plain.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
