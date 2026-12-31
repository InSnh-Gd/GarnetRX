# Build, Release, Installer and Recovery

## 1. Release Gates (`0.3.1`)

- Development-bundle detection reuses the lock-order abort message already absent from release builds, instead of adding a new build stamp. The tar is scanned raw because `build.sh` writes it uncompressed.
- Release CI results are read with `gh run list` and fail closed; no workflow is triggered or re-run. Tagging before CI finishes therefore needs a manual re-run.
- `0.3.2`: `clspv` ships in the release payload because `libgarnetopencl.dylib` cannot compile OpenCL C without it, and release builds run only the root-owned copy in `/Library/Application Support/Garnet/bin`. It adds about 63 MB installed and 15 MB compressed (measured on Linux). Rejected: asking users to build it, which needs a full LLVM build and would drop the patch.
- `0.3.2`: the `clspv` patch is part of the build identity. Unpatched, it compiles some byte reads of 32-bit data wrongly without a message, so a prebuilt binary must name the patch in its `.garnet-rev`.

## 2. Installer and Recovery (`0.3.1`)

- Accepted: the elevated garnetctl digest is taken at app launch. Not covered: a bundle modified before launch. Follow-up (not implemented, changes release signing): have the release build record the CA leaf certificate SHA-256, and have Garnet.app and PayloadVerifier require `codesign --verify -R="certificate leaf = H\"...\""` on garnetctl and on payload Mach-O files when the build is CA signed; ad-hoc builds keep the digest check only.
- The installer verifies and installs a private copy of the payload. Rejected: checking the hash of each file again after copying it, because every new copy step could forget it. Not covered: a payload changed before the installer starts. `SHA256SUMS` is not signed, so unsigned files such as `recover-uninstall.sh` and `com.garnet.recovery.plist` can be changed together with their hashes. Follow-up (not implemented, changes release signing): a detached CMS signature on `SHA256SUMS`, checked against the pinned Root CA like `GarnetRecover.efi.p7s`.
- Accepted: rebuild-aux still refuses on a missing third-party kext (with the remedy in the message); only uninstall skips it.
- Accepted: FAT has no atomic replace, so GarnetRecover.efi has a moment between delete and rename where only config.plist.new exists.
