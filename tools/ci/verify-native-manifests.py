#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Garnet Contributors.
#
# verify-native-manifests.py - Pure-native runtime size and build manifest gate.
#
# Checks:
#   1. Every src/garnet-metal/native/gm_native_*.{cpp,mm,h} stays <= 3500 lines.
#   2. Every non-live src/garnet-metal/tests/test_native_m3_*.cpp is registered
#      in meson/tests/meson.build (*_live.cpp harnesses are reported as skipped).
#   3. When --native-metal-dir is supplied, verifies 3-way parity across:
#        - <native-metal-dir>/amd/compiler/**/*.{cpp,c}
#        - <native-metal-dir>/amd/compiler/sources.mk
#        - tools/rdna4/build-native-metal.sh collect_nativemetal_sources()
#      with zero missing, zero dead, and zero duplicate entries.
#
# Pure stdlib Python 3, zero network dependencies, no private paths.

from __future__ import annotations

import argparse
from collections import Counter
from pathlib import Path
import re
import sys
import tempfile

MAX_NATIVE_LINES = 3500
NATIVE_GLOB_EXTS = (".cpp", ".mm", ".h")


def _find_duplicates(items: list[str]) -> list[str]:
    counts = Counter(items)
    return sorted(k for k, v in counts.items() if v > 1)


def check_native_line_limits(repo_root: Path, max_lines: int = MAX_NATIVE_LINES) -> list[str]:
    errors: list[str] = []
    native_dir = repo_root / "src" / "garnet-metal" / "native"
    if not native_dir.is_dir():
        return [f"missing native runtime directory: {native_dir}"]

    matched = sorted(
        p for p in native_dir.iterdir()
        if p.is_file() and p.name.startswith("gm_native_") and p.suffix in NATIVE_GLOB_EXTS
    )
    if not matched:
        return [f"no gm_native_*{{.cpp,.mm,.h}} files found in {native_dir}"]

    for path in matched:
        line_count = len(path.read_text(encoding="utf-8", errors="replace").splitlines())
        if line_count > max_lines:
            errors.append(
                f"line-limit violation: {path.relative_to(repo_root)} has {line_count} lines "
                f"(limit {max_lines})"
            )
    return errors


def check_m3_meson_registration(repo_root: Path) -> tuple[list[str], list[str]]:
    errors: list[str] = []
    skipped: list[str] = []
    tests_dir = repo_root / "src" / "garnet-metal" / "tests"
    meson_file = repo_root / "meson" / "tests" / "meson.build"
    if not tests_dir.is_dir():
        return [f"missing tests directory: {tests_dir}"], skipped
    if not meson_file.is_file():
        return [f"missing meson test manifest: {meson_file}"], skipped

    meson_text = meson_file.read_text(encoding="utf-8")
    test_files = sorted(tests_dir.glob("test_native_m3_*.cpp"))
    for path in test_files:
        if path.name.endswith("_live.cpp"):
            skipped.append(path.name)
            continue
        if path.name not in meson_text:
            errors.append(
                f"unregistered M3 test: {path.relative_to(repo_root)} is missing from "
                f"{meson_file.relative_to(repo_root)}"
            )
    return errors, skipped


def parse_sources_mk(sources_mk: Path) -> list[str]:
    text = sources_mk.read_text(encoding="utf-8")
    # Strip line continuations into logical assignments.
    joined = re.sub(r"\\\r?\n", " ", text)
    entries: list[str] = []
    for match in re.finditer(r"\$\(COMPILER_DIR\)/([A-Za-z0-9_./-]+\.(?:cpp|c))\b", joined):
        entries.append(match.group(1))
    return entries


def parse_build_script_sources(build_script: Path) -> list[str]:
    text = build_script.read_text(encoding="utf-8")
    fn_match = re.search(
        r"collect_nativemetal_sources\(\)\s*\{(?P<body>.*?)\n\}",
        text,
        re.DOTALL,
    )
    if not fn_match:
        raise ValueError(f"collect_nativemetal_sources() not found in {build_script}")
    body = fn_match.group("body")
    arr_match = re.search(r"NM_SRCS=\((?P<arr>.*?)\)", body, re.DOTALL)
    if not arr_match:
        raise ValueError(f"NM_SRCS=(...) not found in collect_nativemetal_sources() of {build_script}")
    entries: list[str] = []
    for match in re.finditer(r"\$\{cdir\}/([A-Za-z0-9_./-]+\.(?:cpp|c))\b", arr_match.group("arr")):
        entries.append(match.group(1))
    return entries


def check_compiler_manifest_parity(repo_root: Path, native_metal_dir: Path) -> list[str]:
    errors: list[str] = []
    compiler_dir = native_metal_dir / "amd" / "compiler"
    sources_mk = compiler_dir / "sources.mk"
    build_script = repo_root / "tools" / "rdna4" / "build-native-metal.sh"

    if not compiler_dir.is_dir():
        return [f"missing NativeMetal-AMD compiler directory: {compiler_dir}"]
    if not sources_mk.is_file():
        return [f"missing NativeMetal-AMD sources.mk: {sources_mk}"]
    if not build_script.is_file():
        return [f"missing build script: {build_script}"]

    disk_files = sorted(
        p.relative_to(compiler_dir).as_posix()
        for p in compiler_dir.rglob("*")
        if p.is_file() and p.suffix in (".cpp", ".c")
    )
    mk_list = parse_sources_mk(sources_mk)
    try:
        sh_list = parse_build_script_sources(build_script)
    except ValueError as exc:
        return [str(exc)]

    for label, entries in (("sources.mk", mk_list), ("build-native-metal.sh", sh_list)):
        dups = _find_duplicates(entries)
        if dups:
            errors.append(f"duplicate entries in {label}: {', '.join(dups)}")

    disk_set = set(disk_files)
    mk_set = set(mk_list)
    sh_set = set(sh_list)

    for label, mset in (("sources.mk", mk_set), ("build-native-metal.sh", sh_set)):
        missing = sorted(disk_set - mset)
        dead = sorted(mset - disk_set)
        if missing:
            errors.append(f"missing from {label}: {', '.join(missing)}")
        if dead:
            errors.append(f"dead path in {label}: {', '.join(dead)}")

    only_mk = sorted(mk_set - sh_set)
    only_sh = sorted(sh_set - mk_set)
    if only_mk:
        errors.append(f"present in sources.mk but missing from build-native-metal.sh: {', '.join(only_mk)}")
    if only_sh:
        errors.append(f"present in build-native-metal.sh but missing from sources.mk: {', '.join(only_sh)}")

    return errors


def run_checks(repo_root: Path, native_metal_dir: Path | None) -> int:
    all_errors: list[str] = []

    line_errors = check_native_line_limits(repo_root)
    all_errors.extend(line_errors)

    m3_errors, m3_skipped = check_m3_meson_registration(repo_root)
    all_errors.extend(m3_errors)
    for name in m3_skipped:
        print(f"verify-native-manifests: SKIP (live HW harness): {name}")

    parity_status = "skipped (no --native-metal-dir)"
    if native_metal_dir is not None:
        parity_errors = check_compiler_manifest_parity(repo_root, native_metal_dir)
        all_errors.extend(parity_errors)
        parity_status = "PASS" if not parity_errors else "FAIL"

    if all_errors:
        for err in all_errors:
            print(f"verify-native-manifests: ERROR: {err}", file=sys.stderr)
        return 1

    print(
        f"verify-native-manifests: PASS (line_limit<={MAX_NATIVE_LINES}, "
        f"m3_meson=PASS, compiler_parity={parity_status})"
    )
    return 0


def run_self_test() -> int:
    with tempfile.TemporaryDirectory(prefix="garnet-manifest-selftest-") as tmp:
        root = Path(tmp) / "repo"
        nm = Path(tmp) / "nm"
        (root / "src/garnet-metal/native").mkdir(parents=True)
        (root / "src/garnet-metal/tests").mkdir(parents=True)
        (root / "meson/tests").mkdir(parents=True)
        (root / "tools/rdna4").mkdir(parents=True)
        (nm / "amd/compiler/sub").mkdir(parents=True)

        (root / "src/garnet-metal/native/gm_native_ok.mm").write_text("int ok = 1;\n", encoding="utf-8")
        (root / "src/garnet-metal/tests/test_native_m3_alpha.cpp").write_text("int main(){}\n", encoding="utf-8")
        (root / "src/garnet-metal/tests/test_native_m3_alpha_live.cpp").write_text("int main(){}\n", encoding="utf-8")
        (root / "meson/tests/meson.build").write_text("files('../../src/garnet-metal/tests/test_native_m3_alpha.cpp')\n", encoding="utf-8")
        (nm / "amd/compiler/a.cpp").write_text("// a\n", encoding="utf-8")
        (nm / "amd/compiler/sub/b.cpp").write_text("// b\n", encoding="utf-8")
        (nm / "amd/compiler/sources.mk").write_text(
            "SRCS := \\\n\t$(COMPILER_DIR)/a.cpp \\\n\t$(COMPILER_DIR)/sub/b.cpp\n",
            encoding="utf-8",
        )
        (root / "tools/rdna4/build-native-metal.sh").write_text(
            'collect_nativemetal_sources() {\n'
            '    NM_SRCS=(\n'
            '        "${cdir}/a.cpp"\n'
            '        "${cdir}/sub/b.cpp"\n'
            '    )\n'
            '}\n',
            encoding="utf-8",
        )

        # Clean baseline must pass.
        assert not check_native_line_limits(root), "baseline line limits failed"
        m3_err, m3_skip = check_m3_meson_registration(root)
        assert not m3_err and m3_skip == ["test_native_m3_alpha_live.cpp"], (m3_err, m3_skip)
        assert not check_compiler_manifest_parity(root, nm), "baseline parity failed"

        # Negative: oversize native file.
        big = root / "src/garnet-metal/native/gm_native_big.mm"
        big.write_text("\n" * (MAX_NATIVE_LINES + 1), encoding="utf-8")
        assert check_native_line_limits(root), "oversize file unexpectedly passed"
        big.unlink()

        # Negative: unregistered non-live M3 test.
        unreg = root / "src/garnet-metal/tests/test_native_m3_beta.cpp"
        unreg.write_text("int main(){}\n", encoding="utf-8")
        m3_err, _ = check_m3_meson_registration(root)
        assert m3_err, "unregistered M3 test unexpectedly passed"
        unreg.unlink()

        # Negative: missing file from build-native-metal.sh.
        extra = nm / "amd/compiler/sub/c.cpp"
        extra.write_text("// c\n", encoding="utf-8")
        assert check_compiler_manifest_parity(root, nm), "missing compiler file unexpectedly passed"
        extra.unlink()

        # Negative: duplicate entry in sources.mk.
        mk_path = nm / "amd/compiler/sources.mk"
        mk_orig = mk_path.read_text(encoding="utf-8")
        mk_path.write_text(mk_orig + "MORE := $(COMPILER_DIR)/a.cpp\n", encoding="utf-8")
        assert any("duplicate" in e for e in check_compiler_manifest_parity(root, nm)), \
            "duplicate sources.mk entry unexpectedly passed"
        mk_path.write_text(mk_orig, encoding="utf-8")

        # Negative: dead path in build-native-metal.sh.
        sh_path = root / "tools/rdna4/build-native-metal.sh"
        sh_path.write_text(
            'collect_nativemetal_sources() {\n'
            '    NM_SRCS=(\n'
            '        "${cdir}/a.cpp"\n'
            '        "${cdir}/sub/b.cpp"\n'
            '        "${cdir}/sub/ghost.cpp"\n'
            '    )\n'
            '}\n',
            encoding="utf-8",
        )
        assert any("dead path" in e for e in check_compiler_manifest_parity(root, nm)), \
            "dead path unexpectedly passed"

    print("verify-native-manifests: SELF-TEST PASS")
    return 0


def main(argv: list[str] | None = None) -> int:
    default_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(
        description="Verify pure-native runtime file size limits and build manifests."
    )
    parser.add_argument(
        "--repo-root",
        type=Path,
        default=default_root,
        help="Path to Garnet repository root (default: inferred from script location)",
    )
    parser.add_argument(
        "--native-metal-dir",
        type=Path,
        default=None,
        help="Optional path to NativeMetal-AMD checkout for 3-way compiler source parity",
    )
    parser.add_argument(
        "--self-test",
        action="store_true",
        help="Run built-in positive and negative manifest verification tests",
    )
    args = parser.parse_args(argv)
    if args.self_test:
        return run_self_test()
    return run_checks(args.repo_root.resolve(), args.native_metal_dir.resolve() if args.native_metal_dir else None)


if __name__ == "__main__":
    raise SystemExit(main())
