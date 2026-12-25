#!/usr/bin/env python3
"""Unit tests for tools/ci/check-all.py."""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parents[2]
CHECK_ALL = REPO_ROOT / "tools/ci/check-all.py"

BASE_VERSION = {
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


def run_check_all(*args: str) -> tuple[int, dict]:
    proc = subprocess.run(
        [sys.executable, str(CHECK_ALL), "--json", *args],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.stdout.strip(), f"expected JSON stdout, got stderr={proc.stderr!r}"
    data = json.loads(proc.stdout)
    return proc.returncode, data


def check_map(report: dict) -> dict[str, dict]:
    return {entry["name"]: entry for entry in report["checks"]}


def write_text(root: Path, rel: str, content: str) -> Path:
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def git_init_and_stage(root: Path) -> None:
    subprocess.run(["git", "-C", str(root), "init", "-q"], check=True)
    subprocess.run(["git", "-C", str(root), "add", "."], check=True)


def make_clean_fixture(root: Path) -> None:
    write_text(root, "VERSION.json", json.dumps(BASE_VERSION, indent=2) + "\n")
    write_text(
        root,
        "src/garnet/src/GarnetNativeABI.h",
        "#define GARNET_NATIVE_ABI_VERSION 2u\n#define GARNET_NATIVE_ABI_MINOR 0u\n",
    )
    metal_ops = "#include <stdint.h>\n#define GARNET_METAL_ABI 6u\n"
    disp_ops = "#include <stdint.h>\n#define GARNET_DISP_ABI 3u\n"
    write_text(root, "src/garnet/src/GarnetMetalOps.h", metal_ops)
    write_text(root, "src/garnet-accel/src/GarnetMetalOps.h", metal_ops)
    write_text(root, "src/garnet/src/GarnetDisplayOps.h", disp_ops)
    write_text(root, "src/garnet-accel/src/GarnetDisplayOps.h", disp_ops)
    write_text(root, "src/garnet-metal/garnet_m2vrt.h", "#define GM2VRT_ABI_VERSION 2u\n")
    write_text(
        root,
        "shared/abi/garnet_types.h",
        "/* Comment mentioning <IOKit/IOService.h> is ignored. */\n#include <stdint.h>\n",
    )
    write_text(root, "kernel/core/core.cpp", '#include "../../shared/abi/garnet_types.h"\n')
    write_text(root, "kernel/display/disp.cpp", '#include "../../shared/abi/garnet_types.h"\n')
    write_text(root, "kernel/accel/accel.cpp", '#include "../../shared/abi/garnet_types.h"\n')
    write_text(root, "kernel/pci-compat/pci.cpp", '#include "../../shared/abi/garnet_types.h"\n')
    write_text(
        root,
        ".github/workflows/ci-linux.yml",
        "name: CI\non:\n  push:\njobs:\n  test:\n    runs-on: ubuntu-latest\n",
    )


class CheckAllTests(unittest.TestCase):
    def test_live_repo_passes_json_report(self) -> None:
        rc, report = run_check_all("--repo", str(REPO_ROOT))
        self.assertEqual(rc, 0, report)
        self.assertTrue(report["ok"])
        checks = check_map(report)
        for name in (
            "version-ssot",
            "public-hygiene",
            "include-boundaries",
            "objc-direct",
            "github-yaml",
            "kext-kpi-tests",
            "native-metal-builder-self-check",
        ):
            self.assertEqual(checks[name]["status"], "pass", checks[name])

    def test_version_direct_and_sync_script_delegation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_clean_fixture(root)
            git_init_and_stage(root)

            rc, report = run_check_all("--repo", str(root))
            self.assertEqual(rc, 0, report)
            self.assertEqual(check_map(report)["version-ssot"]["status"], "pass")

            # Mutate ABI header -> direct drift check fails closed.
            write_text(root, "src/garnet/src/GarnetMetalOps.h", "#define GARNET_METAL_ABI 99u\n")
            write_text(root, "src/garnet-accel/src/GarnetMetalOps.h", "#define GARNET_METAL_ABI 99u\n")
            rc, report = run_check_all("--repo", str(root))
            self.assertEqual(rc, 1)
            self.assertEqual(check_map(report)["version-ssot"]["status"], "fail")
            self.assertIn("metal_ops", check_map(report)["version-ssot"]["detail"])

            # Mutate GM2VRT_ABI_VERSION header -> direct drift check fails closed.
            write_text(root, "src/garnet/src/GarnetMetalOps.h", "#include <stdint.h>\n#define GARNET_METAL_ABI 6u\n")
            write_text(root, "src/garnet-accel/src/GarnetMetalOps.h", "#include <stdint.h>\n#define GARNET_METAL_ABI 6u\n")
            write_text(root, "src/garnet-metal/garnet_m2vrt.h", "#define GM2VRT_ABI_VERSION 99u\n")
            rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
            self.assertEqual(rc, 1)
            self.assertEqual(check_map(report)["version-ssot"]["status"], "fail")
            self.assertIn("m2vrt_abi", check_map(report)["version-ssot"]["detail"])
            write_text(root, "src/garnet-metal/garnet_m2vrt.h", "#define GM2VRT_ABI_VERSION 2u\n")

            # Retired xlate_v4 key fails closed.
            write_text(
                root,
                "VERSION.json",
                json.dumps({**BASE_VERSION, "abi": {**BASE_VERSION["abi"], "xlate_v4": 4}}),
            )
            rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
            self.assertEqual(rc, 1)
            self.assertEqual(check_map(report)["version-ssot"]["status"], "fail")
            self.assertIn("xlate_v4", check_map(report)["version-ssot"]["detail"])

            # Invalid schema fails closed.
            write_text(root, "VERSION.json", json.dumps({**BASE_VERSION, "schema": "bad"}))
            rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
            self.assertEqual(rc, 1)
            self.assertEqual(check_map(report)["version-ssot"]["status"], "fail")

            # Present tools/ci/sync-version.py takes precedence over direct fallback.
            write_text(
                root,
                "tools/ci/sync-version.py",
                "import sys\nprint('delegated-sync-ok')\nsys.exit(0)\n",
            )
            rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
            self.assertEqual(rc, 0, report)
            self.assertIn("delegated-sync-ok", check_map(report)["version-ssot"]["detail"])

    def test_public_hygiene_leaks_ops_drift_and_skip_flag(self) -> None:
        # Build leak test payloads dynamically so this test file itself stays hygiene-clean.
        leak_cases = [
            ("private-home-path", "src/leak.c", 'const char *p = "/ho' + 'me/alice/work";\n'),
            ("private-lan-ip", "docs/note.md", "Host at 192." + "168.1.50\n"),
            ("private-uuid", "src/esp.c", 'const char *u = "12345678-' + '1234-4321-8765-123456789abc";\n'),
            ("legacy-env", "tools/run.sh", 'echo "${' + "C" + '64_WORK}"\n'),
            ("dead-spec-ref", "README.md", "See open" + "spec/changes/x/proposal.md\n"),
            ("dead-logs-ref", "README.md", "See lo" + "gs/rdna4-trace.log\n"),
        ]
        for label, rel, payload in leak_cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                make_clean_fixture(root)
                # Untracked file with private data must be ignored in a git repo.
                write_text(root, "untracked_scratch.txt", "/ho" + "me/untracked/scratch\n")
                git_init_and_stage(root)

                # Untracked only -> passes.
                subprocess.run(["git", "-C", str(root), "rm", "-q", "--cached", "untracked_scratch.txt"], check=True)
                rc_clean, rep_clean = run_check_all("--repo", str(root))
                self.assertEqual(rc_clean, 0, rep_clean)

                # Now add tracked leak -> fails hygiene, passes with --skip-hygiene.
                write_text(root, rel, payload)
                subprocess.run(["git", "-C", str(root), "add", rel], check=True)
                rc_bad, rep_bad = run_check_all("--repo", str(root))
                self.assertEqual(rc_bad, 1, f"{label} should fail hygiene")
                self.assertEqual(check_map(rep_bad)["public-hygiene"]["status"], "fail")

                rc_skip, rep_skip = run_check_all("--repo", str(root), "--skip-hygiene")
                self.assertEqual(rc_skip, 0, rep_skip)
                self.assertEqual(check_map(rep_skip)["public-hygiene"]["status"], "skip")

        # Ops-header byte drift fails hygiene.
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_clean_fixture(root)
            write_text(
                root,
                "src/garnet-accel/src/GarnetDisplayOps.h",
                "#include <stdint.h>\n#define GARNET_DISP_ABI 3u\n/* drift */\n",
            )
            git_init_and_stage(root)
            rc, report = run_check_all("--repo", str(root))
            self.assertEqual(rc, 1)
            self.assertIn("ops-header drift", check_map(report)["public-hygiene"]["detail"])

    def test_include_boundaries_shared_pure_and_4kext(self) -> None:
        bad_shared_headers = [
            "#include <IOKit/IOService.h>\n",
            "#include <Metal/Metal.h>\n",
            "#include <vulkan/vulkan.h>\n",
            "#include <Foundation/Foundation.h>\n",
            '#include "kernel/core/priv.h"\n',
        ]
        for inc in bad_shared_headers:
            with self.subTest(include=inc.strip()), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                make_clean_fixture(root)
                write_text(root, "shared/abi/bad.h", inc)
                rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
                self.assertEqual(rc, 1)
                self.assertEqual(check_map(report)["include-boundaries"]["status"], "fail")

        # 4-Kext cross-include and userspace->kernel/objc violations fail closed.
        cross_cases = [
            ("4kext-relative", "kernel/display/bad.cpp", '#include "../core/core.cpp"\n'),
            ("legacy-kext-relative", "src/garnet-accel/src/bad.cpp", '#include "../../garnet/src/GarnetNativeABI.h"\n'),
            ("userspace-to-kernel", "userspace/metal/core/bad.c", '#include "../../../kernel/core/core.cpp"\n'),
            ("metal-core-to-metal-fw", "userspace/metal/core/bad.c", "#include <Metal/Metal.h>\n"),
        ]
        for label, rel, line in cross_cases:
            with self.subTest(case=label), tempfile.TemporaryDirectory() as td:
                root = Path(td)
                make_clean_fixture(root)
                write_text(root, rel, line)
                rc, report = run_check_all("--repo", str(root), "--skip-hygiene")
                self.assertEqual(rc, 1, f"{label} should fail include-boundaries")
                self.assertEqual(check_map(report)["include-boundaries"]["status"], "fail")

    def test_reuses_objc_direct_and_dep_abi_scripts(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            make_clean_fixture(root)
            write_text(root, "src/garnet-metal/stub.m", "// stub\n")
            write_text(
                root,
                "tools/rdna4/check-objc-direct.py",
                "import sys\nprint('objc-ok', sys.argv[1])\nsys.exit(0)\n",
            )
            write_text(
                root,
                "tools/rdna4/check-dep-abi.py",
                "import sys\nprint('dep-abi-fail', file=sys.stderr)\nsys.exit(1)\n",
            )
            mesa = root / "ext-mesa"
            m2v = root / "ext-m2v"
            mesa.mkdir()
            m2v.mkdir()

            rc, report = run_check_all(
                "--repo",
                str(root),
                "--skip-hygiene",
                "--mesa-dir",
                str(mesa),
                "--m2v-dir",
                str(m2v),
            )
            self.assertEqual(rc, 1)
            checks = check_map(report)
            self.assertEqual(checks["objc-direct"]["status"], "pass")
            self.assertEqual(checks["dep-abi"]["status"], "fail")

    def test_nonexistent_repo_fails_closed(self) -> None:
        rc, report = run_check_all("--repo", "/nonexistent-garnet-ci-path-check")
        self.assertEqual(rc, 1)
        self.assertFalse(report["ok"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
