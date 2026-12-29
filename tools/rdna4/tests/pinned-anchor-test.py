#!/usr/bin/env python3
"""Host tests for build-time Root CA pinned anchor generation and SPKI/SKID parity."""

from __future__ import annotations

import base64
import hashlib
import os
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[3]
TOOLS_DIR = REPO / "tools" / "rdna4"
APP_DIR = REPO / "src" / "garnet-app"
GEN_SCRIPT = APP_DIR / "scripts" / "gen_pinned_anchor.py"


class PinnedAnchorGeneratorTests(unittest.TestCase):
    def setUp(self):
        self._tmpdir = tempfile.TemporaryDirectory(prefix="garnet-pinned-anchor-test.")
        self.root = Path(self._tmpdir.name)

    def tearDown(self):
        self._tmpdir.cleanup()

    def run_gen(self, *args: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, "-B", str(GEN_SCRIPT), *args],
            text=True,
            capture_output=True,
            check=False,
        )

    def test_parity_with_make_anchor_injector_and_negative_guards(self):
        ca_dir = self.root / "local-ca"
        ca_res = subprocess.run(
            ["bash", str(TOOLS_DIR / "make-signing-ca.sh"), str(ca_dir), "Garnet Pin Test"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(ca_res.returncode, 0, ca_res.stderr + ca_res.stdout)

        # Generate GarnetAnchorInjector.kext via make_anchor_injector.py
        inj_kext = self.root / "GarnetAnchorInjector.kext"
        inj_res = subprocess.run(
            [
                sys.executable,
                "-B",
                str(TOOLS_DIR / "make_anchor_injector.py"),
                "generate",
                "--certificate",
                str(ca_dir / "root.cert.pem"),
                "--bundle",
                str(inj_kext),
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(inj_res.returncode, 0, inj_res.stderr)
        inj_kv = dict(line.split("=", 1) for line in inj_res.stdout.splitlines() if "=" in line)
        inj_plist = plistlib.loads((inj_kext / "Contents" / "Info.plist").read_bytes())
        inj_anchor = inj_plist["IOKitPersonalities"]["org.garnet.anchor-injector"]["AMFIAnchorConfig"]["Anchors"][
            "org.garnet.code-signing"
        ]

        # Generate Swift pinned anchor source
        out_swift = self.root / "generated" / "GarnetPinnedRootAnchorGenerated.swift"
        gen_res = self.run_gen("--certificate", str(ca_dir / "root.cert.pem"), "--out", str(out_swift))
        self.assertEqual(gen_res.returncode, 0, gen_res.stderr)
        pin_kv = dict(line.split("=", 1) for line in gen_res.stdout.splitlines() if "=" in line)

        # Exact byte-for-byte SKID and SPKI parity with make_anchor_injector.py
        self.assertEqual(pin_kv["pinned.anchor_id"], inj_kv["anchor.id"])
        self.assertEqual(pin_kv["pinned.skid"], inj_kv["anchor.skid"])
        self.assertEqual(pin_kv["pinned.spki_sha256"], inj_kv["anchor.spki_sha256"])

        # Decode base64 payloads embedded in generated Swift source and verify byte-for-byte parity.
        swift_text = out_swift.read_text(encoding="utf-8")
        cert_match = re.search(r"let certB64 = (.*?)\n    let spkiB64 = ", swift_text, re.S)
        spki_match = re.search(r"let spkiB64 = (.*?)\n    return GarnetPinnedRootAnchor", swift_text, re.S)
        self.assertIsNotNone(cert_match)
        self.assertIsNotNone(spki_match)
        cert_b64 = "".join(re.findall(r'"([^"]+)"', cert_match.group(1)))
        spki_b64 = "".join(re.findall(r'"([^"]+)"', spki_match.group(1)))
        cert_der = base64.b64decode(cert_b64)
        spki_der = base64.b64decode(spki_b64)

        self.assertEqual(spki_der, inj_anchor["SPKI"], "SPKI DER bytes must match GarnetAnchorInjector.kext exactly")
        self.assertEqual(hashlib.sha256(cert_der).hexdigest(), pin_kv["pinned.root_der_sha256"])
        self.assertEqual(hashlib.sha256(spki_der).hexdigest(), pin_kv["pinned.spki_sha256"])
        self.assertIn(f'rootCertDERSHA256Hex: "{pin_kv["pinned.root_der_sha256"]}"', swift_text)
        self.assertIn(f'rootSPKISHA256Hex: "{pin_kv["pinned.spki_sha256"]}"', swift_text)
        self.assertIn(f'rootSKIDHex: "{pin_kv["pinned.skid"]}"', swift_text)

        # --print-only produces identical metadata without creating a file.
        print_res = self.run_gen("--certificate", str(ca_dir / "root.cert.pem"), "--print-only")
        self.assertEqual(print_res.returncode, 0, print_res.stderr)
        self.assertEqual(print_res.stdout, gen_res.stdout)

        # Negative guards: private key, leaf cert (CA:FALSE), symlink cert, symlink output, invalid anchor id.
        self.assertNotEqual(self.run_gen("--certificate", str(ca_dir / "root.key.pem"), "--print-only").returncode, 0)
        self.assertNotEqual(self.run_gen("--certificate", str(ca_dir / "leaf.cert.pem"), "--print-only").returncode, 0)

        sym_cert = self.root / "sym-root.pem"
        sym_cert.symlink_to(ca_dir / "root.cert.pem")
        self.assertNotEqual(self.run_gen("--certificate", str(sym_cert), "--print-only").returncode, 0)

        sym_out = self.root / "sym-out.swift"
        sym_out.symlink_to(out_swift)
        self.assertNotEqual(
            self.run_gen("--certificate", str(ca_dir / "root.cert.pem"), "--out", str(sym_out)).returncode, 0
        )

        self.assertNotEqual(
            self.run_gen(
                "--certificate",
                str(ca_dir / "root.cert.pem"),
                "--out",
                str(self.root / "bad-id.swift"),
                "--anchor-id",
                "bad anchor id!",
            ).returncode,
            0,
        )

    def test_makefile_and_dmg_wire_pinned_root_anchor(self):
        makefile = (APP_DIR / "Makefile").read_text(encoding="utf-8")
        build_dmg = (TOOLS_DIR / "build-release-dmg.sh").read_text(encoding="utf-8")
        build_all = (TOOLS_DIR / "build-all.sh").read_text(encoding="utf-8")

        self.assertIn("GARNET_HAS_PINNED_ROOT_ANCHOR", makefile)
        self.assertIn("scripts/gen_pinned_anchor.py", makefile)
        self.assertIn("PINNED_ANCHOR_GEN := $(BUILD)/generated/GarnetPinnedRootAnchorGenerated.swift", makefile)
        self.assertIn("gen_pinned_anchor.py", build_dmg)
        self.assertIn("TRUST_ANCHOR_SKID", build_dmg)
        self.assertIn("ensure_kext_signed", build_all)
        self.assertIn("KEXT_SIGNING=amfianchor-ca-rcodesign", build_all)


if __name__ == "__main__":
    unittest.main(verbosity=2)
