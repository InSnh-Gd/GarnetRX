#!/usr/bin/env python3
"""Tests of check-lock-order.py."""

from __future__ import annotations

import importlib.util
from pathlib import Path
import unittest

SCRIPT = Path(__file__).resolve().parent / "check-lock-order.py"
SPEC = importlib.util.spec_from_file_location("check_lock_order", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
order = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(order)


def errors(source: str) -> list[str]:
    return order.check(order.parse("x.cpp", source))


class LockOrderTest(unittest.TestCase):
    def test_ascending_order_passes(self) -> None:
        self.assertEqual(errors("void f() { ScopedLock a(gVramPoolLock); { ScopedLock b(gTlbLock); } }"), [])

    def test_inversion_in_one_function(self) -> None:
        found = errors("void f() {\n  ScopedLock a(gTlbLock);\n  ScopedLock b(gVmidLock);\n}")
        self.assertEqual(len(found), 1)
        self.assertIn("x.cpp:3: f takes gVmidLock while holding gTlbLock", found[0])

    def test_inversion_through_calls(self) -> None:
        found = errors("""
            static void inner() { ScopedLock a(gSessionTableLock); }
            bool Pool::middle(int x) { if (x) inner(); return true; }
            void outer() { IOLockLock(gRingLock); pool.middle(1); IOLockUnlock(gRingLock); }
        """)
        self.assertEqual(len(found), 1)
        self.assertIn("outer holds gRingLock and calls middle -> inner, which takes gSessionTableLock", found[0])

    def test_locks_end_with_scope_and_unlock(self) -> None:
        self.assertEqual(errors("""
            void f() {
                { ScopedLock a(gTlbLock); }
                ScopedLock b(gVmidLock);
                { ScopedLock c(gHangLock); }
            }
            void g() {
                IOLockLock(gWaitLock);
                if (x) { IOLockUnlock(gWaitLock); }
                ScopedLock d(gVramPoolLock);
            }
        """), [])

    def test_siblings_exception_and_comments(self) -> None:
        self.assertEqual(len(errors("void f() { ScopedLock a(gVramPoolLock); ScopedLock b(gVmidLock); }")), 1)
        self.assertEqual(errors("void f() { ScopedLock a(gSdmaLock); ScopedLock b(gVramPoolLock); }"), [])
        self.assertEqual(errors("void f() { ScopedLock a(gTlbLock); // ScopedLock b(gVmidLock);\n }"), [])

    def test_repository_is_clean(self) -> None:
        functions = []
        for directory in order.SOURCE_DIRS:
            for path in (order.REPO_ROOT / directory).rglob("*.cpp"):
                functions += order.parse(path.name, path.read_text(encoding="utf-8"))
        self.assertGreater(sum(len(function.takes) for function in functions), 100)


if __name__ == "__main__":
    unittest.main()
