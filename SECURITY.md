# Security Policy

## Reporting a Vulnerability

Do **not** open a public GitHub issue for security vulnerabilities.

Report suspected vulnerabilities privately through [GitHub Private Vulnerability Reporting](https://github.com/InSnh-Gd/GarnetRX/security/advisories/new). Include:

- Affected component (`Garnet.kext`, `GarnetAccel.kext`, `GarnetPCIBarCompat.kext`, `GarnetMetal.bundle`, `Garnet.app` / `garnetctl`, `GarnetRecover.efi`, or signing/build scripts)
- Garnet version, channel (`stable` / `cutting-edge`), and macOS build (`sw_vers`)
- Reproduction steps, proof-of-concept input, or crash/panic trace
- Impact assessment (local privilege escalation, kernel memory corruption, sandbox escape, signature bypass, or destructive installer action)

We aim to acknowledge reports within 5 business days and coordinate a fix before public disclosure.

## Security-Critical Boundaries

Security reports are highest priority when they affect trust boundaries:

- **Kernel user-client ABI (`'GRNT'`)**: `IOConnectCallMethod` input sizing, magic/ABI version checks, integer overflow guards, handle/session ownership, and GCVM/GPU-hang quarantine (never freeing in-flight DMA/VRAM backing).
- **Hardware and PCIe access**: BAR/MMIO bounds checks, `IOPCIFamily` structural/UUID gating in `GarnetPCIBarCompat.kext`, and `IOAcceleratorFamily2` layout verification in `GarnetAccel.kext`.
- **External firmware loading**: `O_NOFOLLOW` symlink refusal and compile-time SHA-256 verification against the pinned firmware manifest before loading microcode.
- **Userspace sandboxing**: fail-closed Seatbelt cache/kill-file checks (`garnet_gate.h`) and refusal to follow symlinks during installer, recovery, and cache cleanup operations.
- **Recovery and EFI safety**: `GarnetRecover.efi` and `garnetctl` backup validation before touching OpenCore `config.plist` or `/Library/Extensions`.

## Signing Trust Model (`AMFIAnchor`) and Full SIP Posture

### Official Release Signing vs. Local Self-Signing

- **Official releases**: Official Garnet release binaries are signed on a controlled offline or self-hosted macOS signing machine. **Official CA private keys are never stored in GitHub Actions Secrets, never placed on shared runners, and never committed to Git.** GitHub Releases verify published `SHA256SUMS` and `MANIFEST.txt` digests against artifacts produced by the controlled signing host.
- **Local self-signing (`make-signing-ca.sh`)**: Developers and users building from source can generate an independent local offline CA outside the repository:

  ```sh
  bash tools/rdna4/make-signing-ca.sh "$HOME/garnet-signing-ca"
  GARNET_SIGN_CA_DIR="$HOME/garnet-signing-ca" bash tools/rdna4/build-all.sh OUT_DIR
  ```

  `make-signing-ca.sh` refuses to place keys inside the Git working tree, sets `0600` permissions on private keys, and produces a codeless Schema-1 `GarnetAnchorInjector.kext` paired with `AMFIAnchor.kext`. Each local CA trusts only the binaries signed by that CA.

### System Integrity Protection (SIP) and AMFI Posture

- **AMFIAnchor mode (recommended)**: When a CA-signed payload is paired with `Lilu.kext` and `AMFIAnchor.kext`, macOS AMFI remains enabled (`amfi=0x80` is not required).
- **BootKC / Full SIP target**: OpenCore BootKC injection avoids modifying `/Library/Extensions` or rebuilding AuxKC and embeds the pinned firmware in the kext, moving toward a Full SIP posture. `GarnetRecover.efi` backs up `config.plist` and restores the pre-Garnet copy; it is not a transaction, so keep a bootable USB stick for the case where the write is interrupted.
- **Legacy AuxKC mode (`amfi=0x80`)**: Ad-hoc signed builds (including automated `cutting-edge` CI builds) do not carry an official CA trust anchor and are intended for dedicated test machines only.
- **macOS Software Updates**: Always disable (`garnet=0`) or uninstall Garnet before applying any macOS update, since kernel collection rebuilds can invalidate layout assumptions until a matching release is verified.
