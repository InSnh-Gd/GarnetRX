# Contributing to Garnet

Garnet is a standalone x86_64 macOS driver stack for AMD Radeon RX 9000 (RDNA 4: Navi 44 and Navi 48) GPUs. Because `Garnet.kext` and `GarnetAccel.kext` program GPU hardware and integrate directly with `IOGraphicsFamily` and `IOAcceleratorFamily2`, correctness, fail-closed safety, and clear hardware verification matter more than patch volume.

## Reading order

Read these documents before changing code or opening a pull request:

1. [GLOSSARY.md](GLOSSARY.md): canonical names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`), deployment modes (`BootKC` and `AuxKC`), and terms to avoid.
2. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): stack architecture, module ownership, `'GRNT'` ABI `2.2`, boot arguments, and environment variables.
3. [docs/INVARIANTS.md](docs/INVARIANTS.md): subsystem invariants, lock rank hierarchy, historical failure modes, and regression gates.
4. [docs/decisions/README.md](docs/decisions/README.md): engineering decisions organized by functional domain (`compute-and-compiler`, `display-and-scanout`, `metal-and-surfaces`, `video-and-media`) and the [superseded fallback retirement ledger](docs/decisions/legacy-retirement.md).
5. [BUILDING.md](BUILDING.md): build prerequisites (`MacKernelSDK`, `linux-firmware`), Full SIP BootKC vs AuxKC builds, Linux kernel cross-builds, and companion targets.
6. [docs/README.md](docs/README.md): index of subsystem specs, SDK contracts, and test guides.

Before proposing an architectural change or reversing a default, check `docs/decisions/` and `git log --grep` to see why the current behavior exists and whether an alternative was already tested or disproven on hardware.

## Branching Model and PR Routing

Garnet (`InSnh-Gd/GarnetRX`) maintains three long-lived branches:

| Branch | Channel | Purpose | Accepted PRs |
| --- | --- | --- | --- |
| `stable` | `stable` / `beta` (`0.2.x`) | Maintenance and stability fixes for the `v0.2.x` series | Targeted `hotfix/*` fixes backported after hardware verification |
| `main` | `beta` / `stable` (`0.3.0+`) | Active release line (`0.3.0b1` on `libgarnet_m2vrt.dylib` ABI v2 + RADV) | Hardware-verified `0.3.0` release fixes, docs, and release promotions |
| `cutting-edge` | `cutting-edge` (`0.4.0-alpha`) | Next-generation pure-native `AIR -> NIR -> ACO -> PM4` track ([InSnh-Gd/NativeMetal-AMD](https://github.com/InSnh-Gd/NativeMetal-AMD)) | Active `feat/*`, `perf/*`, `refactor/*`, and compiler/runtime PRs |

- Open next-generation pure-native Metal/compiler work against **`cutting-edge`**, and `0.3.0` stabilization/documentation PRs against **`main`**.
- Critical `0.2.x` fixes branch from `stable` as `hotfix/v0.2.x`, merge into `stable` after hardware verification, and are forward-ported to `main` (and `cutting-edge` when shared).
- Never force-push `stable`, `main`, or `cutting-edge`.

## Design principles

- Normal installations require no `garnet-*` boot arguments. Completed features are enabled by default and keep an explicit `=0` (or `GARNET_*=0`) kill-switch for triage. Do not hide an unverified bug or missing hardware test by silently turning a default-on capability off.
- Keep user-facing labels and diagnostics in `Garnet.app` and `garnetctl` (`Status & Denylist`, `OpenCore Assistant`, `Install / Uninstall`) plain, accurate, and aligned with [GLOSSARY.md](GLOSSARY.md). Never emit raw Markdown backticks in `GarnetCLI` `print(...)` strings or SwiftUI `Text`/`Label` literals.
- Maintain parity across Navi 44 (`gfx1200`, RX 9060 XT 8 GB / 16 GB) and Navi 48 (`gfx1201`, RX 9070 XT / RX 9070 / RX 9070 GRE / non-kicker R9700), both 256 MiB Small-BAR and 64-bit Full-BAR apertures, and both Full SIP BootKC (`0x00000000`) and AuxKC (`0x0003`) modes. Shared headers across `src/garnet/src/` and `src/garnet-accel/src/` (`GarnetDisplayOps.h`, `GarnetMetalOps.h`, `GarnetBootArgs.h`, `GarnetPciIds.h`, `GarnetUserspaceABI.h`) must stay byte-identical.
- Fail closed at hardware and ABI boundaries: validate PCI IDs and revisions, kernel-collection vtable layouts (`tools/ioaccel-layout/`), `'GRNT'` ABI `2.2` payloads, firmware SHA-256 manifests, and scanout/DMA lifetimes before mutating hardware state. Keep recovery rails (`GarnetBootWatchdog`, `GarnetRecover.efi`, and system `IONDRVFramebuffer` fallback) intact.

## Code style, comments, and commits

- Comment why, not what. Document hardware errata, lock-rank constraints, ABI offsets, and non-obvious lifecycle invariants; skip comments that restate the next line of code.
- Leave debug diaries, post-deletion justifications, internal planning labels, temporary draft nicknames, and filler out of source comments and commit messages.
- Document public interfaces once on the `.h`/`.hpp` declaration instead of repeating docstrings in `.c`/`.cpp`/`.m` files.
- Keep kernel display and accelerator code (`src/garnet/`, `src/garnet-accel/`, `src/dcn41/`) free of floating-point and SIMD instructions outside isolated host/offline oracle code.
- Use [Conventional Commits](https://www.conventionalcommits.org/) (`<type>(<scope>): <imperative summary>`), with types `feat`, `fix`, `perf`, `refactor`, `build`, `ci`, `docs`, `test`, `chore`, and concise durable messages free of internal task trackers or local paths.

## Version SSOT (`VERSION.json`) and `deps/deps.lock`

- **`VERSION.json`** at the repository root is the single source of truth for SemVer, release channel (`stable`, `rc`, `beta`, `cutting-edge`), monotonic `bundle_build`, supported Darwin kernel bounds, and component ABI numbers.
- Validate version metadata and live C ABI headers locally with:

  ```sh
  python3 tools/build/sync-version.py --check
  ```

- Apple `OSKext` and `pluginkit` require strict numeric/stage bundle versions (`X.Y.Z` or `X.Y.Z[dab]N`). Never put arbitrary hyphenated suffixes (such as `-ce.YYYYMMDD.<sha>`) in `CFBundleShortVersionString` or `CFBundleVersion`; full channel strings belong in `GarnetDisplayVersion`, `GarnetChannel`, and `MANIFEST.txt`.
- External dependencies are pinned in [deps/deps.lock](deps/deps.lock) (`SCHEMA=garnet-deps-lock-v1`), fetched with [tools/rdna4/fetch-deps.sh](tools/rdna4/fetch-deps.sh), and never vendored in this repository:

| Dependency | Repository and branch / tag | Role |
| --- | --- | --- |
| Mesa RADV Darwin | `https://github.com/InSnh-Gd/mesa.git` on `garnet-radv-darwin-v27-v030` | Darwin Vulkan 1.4 RADV driver (`libvulkan_radeon.dylib`) and Zink OpenGL support |
| `metal2vulkan` | `https://github.com/InSnh-Gd/metal2vulkan.git` on `garnet-v030-runtime` | External LGPL-3.0-or-later Metal AIR-to-SPIR-V translator and runtime (`libgarnet_m2vrt.dylib`) |
| `Vulkan-Loader` | `https://github.com/KhronosGroup/Vulkan-Loader.git` (`v1.4.328`) | Native Vulkan loader |
| `GLFW` | `https://github.com/glfw/glfw.git` (`3.4`) | Windowing helper for optional Zink OpenGL |

- **`deps/deps.lock`** must pin exact 40-character hexadecimal commit SHAs (floating branch names are rejected). Keep Mesa and `metal2vulkan` patches cleanly scoped against `MESA_UPSTREAM_BASE` and `M2V_UPSTREAM_BASE`, and run `python3 tools/rdna4/check-dep-abi.py` whenever changing `'GRNT'` wire headers or translator signatures.

## Local Testing

### Linux (offline host suites and static checks)

Requires `clang`, `clang++`, `make`, `python3`, `llvm` tools, Vulkan headers, and (for AFMF shaders) `glslangValidator` / `spirv-val`:

```sh
python3 tools/ci/check-all.py --ci-fast
make -C src/garnet/tests all large-pt system-memory prt-sparse
make -C src/garnet-accel/tests test
make -C src/garnet-metal/tests CC=clang all
make -C src/garnet-fx/tests test
make -C src/garnet-pci-compat test
make -C src/garnet-vt/tests CC=clang test
make -C src/garnet-va-gva/tests test
make -C src/garnet-gl test
```

If you have local checkouts of the pinned Mesa and `metal2vulkan` forks, also verify wire and translator ABI parity:

```sh
GARNET_MESA_SRC=/path/to/mesa GARNET_M2V_SRC=/path/to/metal2vulkan \
  python3 tools/rdna4/check-dep-abi.py
```

### macOS (Xcode Command Line Tools)

See [BUILDING.md](BUILDING.md) for prerequisites (`MacKernelSDK`, `linux-firmware`, and layout inputs). Run Swift and macOS component checks on macOS:

```sh
swift run --package-path src/garnet-app GarnetCoreTests
make -C src/garnet-app all
```

When reporting verification in a PR, distinguish clearly between offline Linux/macOS test runs and bare-metal GPU hardware testing.

## Licensing and Repository Hygiene

- Code contributed to this repository is licensed under the MIT License ([LICENSE](LICENSE)).
- External `metal2vulkan` (`libgarnet_m2vrt.dylib` on `main`, retired on `cutting-edge` in favor of `InSnh-Gd/NativeMetal-AMD`) is LGPL-3.0-or-later and stays outside this repository (`deps/deps.lock`); preserve all corresponding-source notices in `third-party/`.
- AMD GPU microcode is distributed under AMD's firmware license and is never committed to Git.
- Never copy code from closed-source, source-available, or non-permissive repositories into Garnet.
- Never commit personal paths, usernames, private LAN IPs, hardware/ESP UUIDs, build outputs, or diagnostic logs. Run `bash tools/ci/check-public-hygiene.sh` before opening a PR.

## AI-assisted contributions

AI coding assistants are welcome when contributions meet the same engineering bar as human-authored patches:

- Keep each pull request or commit series focused on one logical bugfix or feature, without unrelated formatting churn or unsolicited refactors.
- Include before/after verification in every PR description, listing target macOS version/build (`sw_vers`), target GPU SKU and aperture mode, deployment mode (`BootKC` or `AuxKC`), offline sanitizer gates run, and live bench results when touching kernel, display, or runtime GPU paths.
- Run the repository hygiene check (`check-hygiene.sh`) before submitting so shared header byte parity, shell syntax, `GarnetCLI`/SwiftUI strings, and commit messages pass.
- An optional `Assisted-by:` trailer in commit messages is welcome; omit tool links, marketing copy, and badges.
