#!/usr/bin/env python3
"""Check the documented order of the kernel driver's global locks (docs/INVARIANTS.md, section 1).

Reads the sources and follows calls by function name. Only the global locks below are known, so
`lock_`-style members, function pointers, and thread callbacks are not covered: a clean run does
not prove that no deadlock exists. Stdlib-only Python 3.
"""

from __future__ import annotations

import argparse
from bisect import bisect_right
from pathlib import Path
import re
import sys

REPO_ROOT = Path(__file__).resolve().parents[2]
SOURCE_DIRS = ("src/garnet/src/amd",)

# Locks may only be taken in ascending rank. Locks of one rank are never held together.
RANKS = {
    "gSessionTableLock": 20,
    "gVramPoolLock": 21,
    "gVmidLock": 21,
    "gRingLock": 30,
    "gKcqRingLock": 30,
    "gSdmaLock": 30,
    "gHangLock": 40,
    "gTlbLock": 40,
    "gWaitLock": 40,
}
# (held, taken): documented exceptions. SDMA ring allocation takes the VRAM pool under the SDMA lock.
ALLOWED = {("gSdmaLock", "gVramPoolLock")}

KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "catch", "else", "do", "defined",
            "alignof", "decltype", "static_assert", "case", "new", "delete"}
TOKEN_RE = re.compile(
    r"\bScoped(?:Try)?Lock\s+\w+\s*[({]\s*(?P<scoped>\w+)\s*[)}]"
    r"|\bIOLockLock\s*\(\s*(?P<lock>\w+)\s*\)"
    r"|\bIOLockUnlock\s*\(\s*(?P<unlock>\w+)\s*\)"
    r"|(?P<callee>(?:\w+::)*~?\w+)\s*\("
    r"|(?P<open>\{)|(?P<close>\})|(?P<semi>;)"
)


def strip_comments(text: str) -> str:
    """Blank out comments, strings, and preprocessor lines, and keep the line numbers."""
    def blank(match: re.Match[str]) -> str:
        return re.sub(r"[^\n]", " ", match.group(0))

    text = re.sub(r"//[^\n]*|/\*.*?\*/|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", blank, text, flags=re.S)
    return re.sub(r"(?m)^[ \t]*#(?:[^\n]*\\\n)*[^\n]*", blank, text)


class Function:
    def __init__(self, name: str, path: str):
        self.name = name
        self.path = path
        # (line, lock, locks held) and (line, callee, locks held)
        self.takes: list[tuple[int, str, tuple[str, ...]]] = []
        self.calls: list[tuple[int, str, tuple[str, ...]]] = []


def parse(path: str, text: str) -> list[Function]:
    text = strip_comments(text)
    newlines = [match.start() for match in re.finditer("\n", text)]
    functions: list[Function] = []
    current: Function | None = None
    depth = 0
    body_depth = 0
    held: list[tuple[str, int]] = []
    candidate = ""
    for match in TOKEN_RE.finditer(text):
        line = bisect_right(newlines, match.start()) + 1
        names = tuple(name for name, _ in held)
        lock = match.group("scoped") or match.group("lock")
        if match.group("open"):
            # A brace that directly follows a parameter list outside a function starts one.
            if current is None and candidate and not text[:match.start()].rstrip().endswith("="):
                current = Function(candidate, path)
                body_depth = depth
                held = []
            depth += 1
        elif match.group("close"):
            depth -= 1
            held = [(name, level) for name, level in held if level <= depth]
            if current is not None and depth == body_depth:
                functions.append(current)
                current = None
                candidate = ""
        elif match.group("semi"):
            if current is None:
                candidate = ""
        elif current is None:
            callee = match.group("callee")
            if callee and not candidate and callee not in KEYWORDS:
                candidate = callee.split("::")[-1]
        elif match.group("unlock"):
            for index in range(len(held) - 1, -1, -1):
                if held[index][0] == match.group("unlock"):
                    del held[index]
                    break
        elif lock:
            if lock in RANKS:
                current.takes.append((line, lock, names))
                # IOLockLock lasts until its unlock; a scoped lock until the brace closes.
                held.append((lock, depth if match.group("scoped") else body_depth + 1))
        elif match.group("callee"):
            callee = match.group("callee").split("::")[-1]
            if callee not in KEYWORDS:
                current.calls.append((line, callee, names))
    return functions


def order_error(held: str, taken: str) -> bool:
    return (held, taken) not in ALLOWED and RANKS[taken] <= RANKS[held]


def check(functions: list[Function]) -> list[str]:
    by_name: dict[str, list[Function]] = {}
    for function in functions:
        by_name.setdefault(function.name, []).append(function)
    # lock -> how a function comes to take it, over any number of calls
    reach: dict[str, dict[str, str]] = {
        name: {lock: name for item in items for _, lock, _ in item.takes} for name, items in by_name.items()
    }
    changed = True
    while changed:
        changed = False
        for function in functions:
            mine = reach[function.name]
            for _, callee, _ in function.calls:
                for lock, chain in reach.get(callee, {}).items():
                    if lock not in mine:
                        mine[lock] = f"{function.name} -> {chain}"
                        changed = True

    errors: list[str] = []
    for function in functions:
        for line, lock, held in function.takes:
            for other in held:
                if order_error(other, lock):
                    errors.append(f"{function.path}:{line}: {function.name} takes {lock} while holding {other}")
        for line, callee, held in function.calls:
            for lock, chain in reach.get(callee, {}).items():
                for other in held:
                    if order_error(other, lock):
                        errors.append(
                            f"{function.path}:{line}: {function.name} holds {other} and calls {chain}, which takes {lock}"
                        )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=REPO_ROOT, help="repository to check")
    args = parser.parse_args()
    functions: list[Function] = []
    for directory in SOURCE_DIRS:
        for path in sorted((args.root / directory).rglob("*")):
            if path.suffix in {".c", ".cpp", ".h", ".hpp"}:
                functions += parse(str(path.relative_to(args.root)), path.read_text(encoding="utf-8"))
    takes = sum(len(function.takes) for function in functions)
    if not takes:
        print("check-lock-order: found no lock use; the parser no longer matches the sources", file=sys.stderr)
        return 1
    errors = check(functions)
    for error in errors:
        print(f"check-lock-order: {error}", file=sys.stderr)
    if errors:
        return 1
    print(f"check-lock-order: OK ({takes} lock uses in {len(functions)} functions)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
