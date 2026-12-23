# Build, Release, Installer and Recovery

## 1. Release Gates (`0.3.1`)

- Development-bundle detection reuses the lock-order abort message already absent from release builds, instead of adding a new build stamp. The tar is scanned raw because `build.sh` writes it uncompressed.
- Release CI results are read with `gh run list` and fail closed; no workflow is triggered or re-run. Tagging before CI finishes therefore needs a manual re-run.

## 2. Installer and Recovery (`0.3.1`)

- Accepted: the elevated garnetctl digest is taken at app launch. Not covered: a bundle modified before launch. Follow-up (not implemented, changes release signing): have the release build record the CA leaf certificate SHA-256, and have Garnet.app and PayloadVerifier require `codesign --verify -R="certificate leaf = H\"...\""` on garnetctl and on payload Mach-O files when the build is CA signed; ad-hoc builds keep the digest check only.
- Accepted: rebuild-aux still refuses on a missing third-party kext (with the remedy in the message); only uninstall skips it.
- Accepted: FAT has no atomic replace, so GarnetRecover.efi has a moment between delete and rename where only config.plist.new exists.
