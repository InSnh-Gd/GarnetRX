#!/usr/bin/env python3
"""Generate a build-time Swift source file pinning the Garnet Root CA anchor.

Extracts Root CA DER bytes, DER SHA-256, DER SubjectPublicKeyInfo (SPKI),
SPKI SHA-256, and 20-byte Subject Key Identifier (SKID) using the exact same
OpenSSL derivation as tools/rdna4/make_anchor_injector.py so byte-for-byte
parity holds between GarnetAnchorInjector.kext and the compiled binary pin.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


DEFAULT_ANCHOR_ID = "org.garnet.code-signing"
ID_PATTERN = re.compile(r"^[A-Za-z0-9._-]{1,63}$")
SKID_PATTERN = re.compile(r"X509v3 Subject Key Identifier:\s*\n\s*([0-9A-Fa-f:]+)")


class PinnedAnchorError(Exception):
    """Raised when Root CA certificate extraction or Swift generation fails."""


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run_openssl(args: list[str], input_data: bytes | None = None) -> bytes:
    env = dict(os.environ, LC_ALL="C")
    openssl_bin = os.environ.get("GARNET_OPENSSL_BIN", "openssl")
    try:
        res = subprocess.run(
            [openssl_bin, *args],
            input=input_data,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            check=False,
        )
    except OSError as err:
        raise PinnedAnchorError(f"cannot execute openssl ({openssl_bin}): {err}") from err
    if res.returncode != 0:
        detail = res.stderr.decode("utf-8", "replace").strip() or res.stdout.decode("utf-8", "replace").strip()
        raise PinnedAnchorError(f"openssl {' '.join(args)} failed: {detail}")
    return res.stdout


def extract_root_anchor(cert_path: Path) -> dict[str, object]:
    if cert_path.is_symlink():
        raise PinnedAnchorError(f"refusing symlink certificate: {cert_path}")
    if not cert_path.is_file():
        raise PinnedAnchorError(f"certificate file not found: {cert_path}")

    raw = cert_path.read_bytes()
    if not raw:
        raise PinnedAnchorError(f"certificate file is empty: {cert_path}")
    if b"PRIVATE KEY" in raw.upper():
        raise PinnedAnchorError("refusing input containing PRIVATE KEY material; pass public Root CA cert only")

    inform = "PEM" if raw.lstrip().startswith(b"-----BEGIN") else "DER"
    prefix = ["x509", "-inform", inform, "-in", str(cert_path)]

    text = run_openssl([*prefix, "-noout", "-text"]).decode("utf-8", "replace")
    if "CA:TRUE" not in text:
        raise PinnedAnchorError("certificate must be a CA certificate (Basic Constraints CA:TRUE required)")

    skid_match = SKID_PATTERN.search(text)
    if not skid_match:
        raise PinnedAnchorError("certificate is missing X509v3 Subject Key Identifier")
    try:
        skid = bytes.fromhex(skid_match.group(1).replace(":", ""))
    except ValueError as err:
        raise PinnedAnchorError(f"malformed Subject Key Identifier hex: {err}") from err
    if len(skid) != 20 or not any(skid):
        raise PinnedAnchorError(f"SKID must be 20 non-zero bytes, got {len(skid)} byte(s)")

    cert_der = run_openssl([*prefix, "-outform", "DER"])
    if not cert_der or len(cert_der) > 16384:
        raise PinnedAnchorError(f"unexpected Root CA DER certificate size: {len(cert_der)} bytes")

    pub_pem = run_openssl([*prefix, "-pubkey", "-noout"])
    spki_der = run_openssl(["pkey", "-pubin", "-outform", "DER"], input_data=pub_pem)
    if not (64 <= len(spki_der) <= 1024):
        raise PinnedAnchorError(f"DER SPKI length must be 64..1024 bytes, got {len(spki_der)}")

    return {
        "cert_der": cert_der,
        "cert_der_sha256": sha256_hex(cert_der),
        "spki_der": spki_der,
        "spki_sha256": sha256_hex(spki_der),
        "skid": skid,
        "skid_hex": skid.hex(),
    }


def _chunk_base64(data: bytes, width: int = 76) -> list[str]:
    encoded = base64.b64encode(data).decode("ascii")
    return [encoded[i : i + width] for i in range(0, len(encoded), width)]


def render_swift_source(info: dict[str, object], anchor_id: str) -> str:
    if not ID_PATTERN.fullmatch(anchor_id):
        raise PinnedAnchorError(f"invalid anchor identifier: {anchor_id!r}")
    cert_b64_lines = _chunk_base64(bytes(info["cert_der"]))
    spki_b64_lines = _chunk_base64(bytes(info["spki_der"]))
    cert_expr = " +\n        ".join(f'"{chunk}"' for chunk in cert_b64_lines)
    spki_expr = " +\n        ".join(f'"{chunk}"' for chunk in spki_b64_lines)
    cert_sha = str(info["cert_der_sha256"])
    spki_sha = str(info["spki_sha256"])
    skid_hex = str(info["skid_hex"])
    return (
        "// Generated at build time from GARNET_SIGN_CA_DIR/root.cert.pem. Do not edit.\n"
        "import Foundation\n\n"
        "internal func _garnetGeneratedPinnedRootAnchor() -> GarnetPinnedRootAnchor {\n"
        f"    let certB64 = {cert_expr}\n"
        f"    let spkiB64 = {spki_expr}\n"
        "    return GarnetPinnedRootAnchor(\n"
        "        rootCertDER: Data(base64Encoded: certB64)!,\n"
        f'        rootCertDERSHA256Hex: "{cert_sha}",\n'
        "        rootSPKIDER: Data(base64Encoded: spkiB64)!,\n"
        f'        rootSPKISHA256Hex: "{spki_sha}",\n'
        f'        rootSKIDHex: "{skid_hex}",\n'
        f'        anchorID: "{anchor_id}"\n'
        "    )\n"
        "}\n"
    )


def write_swift_atomically(content: str, out_path: Path) -> None:
    if out_path.is_symlink():
        raise PinnedAnchorError(f"refusing symlink output path: {out_path}")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".garnet-pinned-anchor.", dir=str(out_path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(content)
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, out_path)
    except Exception:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate Swift source pinning a Garnet Root CA certificate.")
    parser.add_argument("--certificate", type=Path, required=True, help="Public Root CA certificate (PEM or DER)")
    parser.add_argument("--out", type=Path, default=None, help="Output Swift source path (omit with --print-only)")
    parser.add_argument("--anchor-id", default=DEFAULT_ANCHOR_ID, help="AMFIAnchor anchor ID")
    parser.add_argument("--print-only", action="store_true", help="Only extract and print metadata without writing")
    args = parser.parse_args(argv)

    if not args.print_only and args.out is None:
        sys.stderr.write("gen_pinned_anchor: error: --out is required unless --print-only is set\n")
        return 2

    try:
        info = extract_root_anchor(args.certificate)
        if not args.print_only and args.out is not None:
            swift_src = render_swift_source(info, anchor_id=args.anchor_id)
            write_swift_atomically(swift_src, args.out)
    except PinnedAnchorError as err:
        sys.stderr.write(f"gen_pinned_anchor: error: {err}\n")
        return 1

    print(f"pinned.anchor_id={args.anchor_id}")
    print(f"pinned.root_der_sha256={info['cert_der_sha256']}")
    print(f"pinned.spki_sha256={info['spki_sha256']}")
    print(f"pinned.skid={info['skid_hex']}")
    print(f"pinned.cert_der_bytes={len(bytes(info['cert_der']))}")
    print(f"pinned.spki_bytes={len(bytes(info['spki_der']))}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
