# GitHub Governance and Release Operations Guide

This guide documents the one-time GitHub repository settings and release handoff steps required to enforce GarnetRX (`InSnh-Gd/GarnetRX`) three-branch governance (`stable` `0.2.x`, `main` `0.3.0+`, and `cutting-edge` `0.4.0-alpha`).

## 1. Branch Protection Rulesets

Configure three GitHub Branch Rulesets under **Settings -> Rules -> Rulesets**:

### `stable` (`0.2.x` Maintenance)
- **Target branch**: `stable`
- **Restrictions**:
  - Restrict deletions and block force pushes.
  - Require a pull request before merging (verified `0.2.x` maintenance hotfixes only).
  - Require `Linux CI / Static Checks & Offline Suites` and `macOS CI / Cross-Build & Binary Gates`.

### `main` (`0.3.0+` Active Release Line)
- **Target branch**: `main` (default branch)
- **Restrictions**:
  - Restrict deletions and block force pushes.
  - Require a pull request before merging (no direct pushes).
  - Require approval from Code Owners (`.github/CODEOWNERS`) and dismiss stale approvals on new pushes.
  - Require conversation resolution before merging.
  - Require linear or clean merge history (only `release/vX.Y` promotion PRs and verified `hotfix/*` PRs).
- **Required status checks**:
  - `Linux CI / Static Checks & Offline Suites`
  - `macOS CI / Cross-Build & Binary Gates`
- **Human gate**: Before merging any PR to `main`, record bare-metal RX 9060 XT (and applicable Navi 48) sign-off in the PR description.

### `cutting-edge` (Rolling Integration)
- **Target branch**: `cutting-edge`
- **Restrictions**:
  - Restrict deletions and block force pushes.
  - Require a pull request before merging.
  - Require status checks to pass before merging:
    - `Linux CI / Static Checks & Offline Suites`
    - `macOS CI / Cross-Build & Binary Gates`

## 2. Tag Protection and `production-release` Environment

1. Under **Settings -> Rules -> Rulesets**, add a **Tag Ruleset** matching `v*.*.*`:
   - Block tag deletion and force-updates (immutable release tags).
   - Restrict tag creation to repository maintainers.
2. Under **Settings -> Environments**, create **`production-release`**:
   - Enable **Required reviewers** and assign the release maintainer(s).
   - Restrict **Deployment branches and tags** to tags matching `v*.*.*` (and `main` for `workflow_dispatch` verification).
   - Do **not** store official `AMFIAnchor` CA private keys in GitHub Secrets.

## 3. Recommended Issue and PR Labels

Create or align these labels under **Issues -> Labels**:

| Label | Purpose |
| --- | --- |
| `bug` | Confirmed defect or regression |
| `enhancement` | Feature or compatibility request |
| `hardware-report` | Bare-metal GPU / display / macOS compatibility report |
| `triage` | Newly opened item awaiting maintainer review |
| `cutting-edge` | Issue or PR specific to the rolling `cutting-edge` channel |
| `stable-backport` | Fix nominated for backport to `stable` (`0.2.x`) or `main` via `hotfix/*` |
| `abi` | Changes affecting `'GRNT'`, `GarnetMetalOps`, `GarnetDisplayOps`, `garnet_m2vrt`, or plugin SDK |
| `security` | Security hardening or advisory follow-up |
| `ci` | Workflows, build tooling, or test infrastructure |

## 4. Offline CA Signing Handoff (Stable Releases)

Official release binaries are signed with an offline `AMFIAnchor` CA that stays exclusively on a controlled local or self-hosted macOS signing host:

1. **Freeze and verify on `release/vX.Y`**:
   - Set `VERSION.json` to `"channel": "stable"`, `"prerelease": ""`, and target SemVer.
   - Verify `deps/deps.lock` points to immutable upstream tags/commits in `InSnh-Gd/mesa` and `InSnh-Gd/metal2vulkan`.
   - Update `CHANGELOG.md` with the final `## [X.Y.Z] - YYYY-MM-DD` section.
   - Merge the hardware-verified PR into `main`.
2. **Build and sign on the controlled macOS signing host**:
   - Check out the exact `main` commit and run:

     ```sh
     GARNET_SIGN_CA_DIR=/path/to/offline-ca \
     GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext \
     RDNA4_RELEASE=1 CHIPS="navi48 navi44" \
       bash tools/rdna4/build-all.sh OUT_DIR

     bash tools/rdna4/build-release-dmg.sh OUT_DIR DIST_DIR
     ```

   - Verify `SHA256SUMS`, `MANIFEST.txt`, `.dmg.sha256`, and `.zip.sha256` on the signing host.
3. **Publish via `release-stable.yml`**:
   - Push the annotated SemVer tag `vX.Y.Z` on `main` (e.g., `git tag -a v0.3.0 -m "Release v0.3.0"`), or trigger `release-stable.yml` via `workflow_dispatch`.
   - Approve the `production-release` environment gate after confirming hardware sign-off and artifact digests.
   - Upload the CA-signed `.dmg`, `.zip`, `.sha256`, and `MANIFEST.txt` from the controlled signing host to the draft/published GitHub Release (`gh release upload vX.Y.Z ...`), then verify published SHA-256 digests match the local manifest before marking the release live.
4. **Back-merge to `cutting-edge`**:
   - Merge `main` back into `cutting-edge` so the release tag and final fixes stay synchronized, then advance `cutting-edge` `VERSION.json` to the next development cycle.
