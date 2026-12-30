# Build, Release, Installer and Recovery

## 1. Release Gates (`0.3.1`)

- Development-bundle detection reuses the lock-order abort message already absent from release builds, instead of adding a new build stamp. The tar is scanned raw because `build.sh` writes it uncompressed.
- Release CI results are read with `gh run list` and fail closed; no workflow is triggered or re-run. Tagging before CI finishes therefore needs a manual re-run.
- `0.3.2`: `clspv` ships in the release payload because `libgarnetopencl.dylib` cannot compile OpenCL C without it, and release builds run only the root-owned copy in `/Library/Application Support/Garnet/bin`. It adds about 63 MB installed and 15 MB compressed (measured on Linux). Rejected: asking users to build it, which needs a full LLVM build and would drop the patch.
- `0.3.2`: the `clspv` patch is part of the build identity. Unpatched, it compiles some byte reads of 32-bit data wrongly without a message, so a prebuilt binary must name the patch in its `.garnet-rev`.

## 2. Installer and Recovery (`0.3.1`)

- Accepted: the elevated garnetctl digest is taken at app launch. Not covered: a bundle modified before launch. Follow-up (not implemented, changes release signing): have the release build record the CA leaf certificate SHA-256, and have Garnet.app and PayloadVerifier require `codesign --verify -R="certificate leaf = H\"...\""` on garnetctl and on payload Mach-O files when the build is CA signed; ad-hoc builds keep the digest check only.
- Accepted: rebuild-aux still refuses on a missing third-party kext (with the remedy in the message); only uninstall skips it.
- Accepted: FAT has no atomic replace, so GarnetRecover.efi has a moment between delete and rename where only config.plist.new exists.
- Pinned Root CA builds sign `optional/AMFIAnchor.kext` via `sign-with-anchor.sh` and attach a detached DER CMS signature at `optional/GarnetRecover.efi.p7s` via `openssl cms -sign` (verified immediately with `openssl cms -verify`). `PayloadVerifier`, `SystemDiskInstaller.exportRecoverEFI`/`exportAMFIAnchor`, `OpenCoreValidator.configure`, and `BootKCMigrationRunner.stageBootKC`/`prepareESPRecoverySlot` fail closed on missing, tampered, or untrusted signatures before writing either artifact to the ESP. `install-native.sh` validates `AMFIAnchor.kext` bundle identity, `codesign --verify --deep --strict`, and non-ad-hoc `Authority=` chains when `TRUST_ANCHOR_ENABLED=1`.
- `GarnetCore` accepts optional `abi.display_ops` in `VERSION.json` (validating `>= 1` when present) so current app/CLI releases remain forward-compatible with unified-framebuffer releases that retire `GarnetDisplayOps.h` and drop `abi.display_ops`. `tools/build/sync-version.py` and `tools/ci/check-all.py` keep enforcing `display_ops` while `GarnetDisplayOps.h` exists on this branch.
- `Garnet.app` and `garnetctl` recognize `beta` as a first-class release channel alongside `stable` and `cutting-edge`. The `beta` channel tracks `beta`/`rc` prereleases and newer `stable` graduation builds while excluding `alpha`/`ce` experimental builds.
- On S3 wake, `n1c_s3_verify_kgq_after_umq()` returns `IOReturn` instead of silently logging failures. If the GPU is already hung or the post-UMQ KGQ EOP sanity probe fails, `GarnetDriverPmS3` transitions `s3Machine` to `WakeQuarantined` (`quarantined-post-umq-kgq`), calls `n1c_pm_quarantine()`, and returns the error without calling `n1c_pm_resume_open()`.
