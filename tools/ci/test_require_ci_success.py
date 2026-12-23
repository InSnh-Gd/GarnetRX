#!/usr/bin/env python3
"""Offline tests for require-ci-success.py against a stub gh."""

import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest


SCRIPT = Path(__file__).resolve().parent / "require-ci-success.py"
SHA = "0123456789abcdef0123456789abcdef01234567"
STUB = """#!{python}
import os, sys
assert sys.argv[1:3] == ["run", "list"], sys.argv
workflow = sys.argv[sys.argv.index("--workflow") + 1]
reply = os.path.join(os.environ["STUB_DIR"], workflow)
if not os.path.exists(reply):
    sys.exit("stub gh: HTTP 403")
sys.stdout.write(open(reply).read())
"""


def run_entry(run_id=1, status="completed", conclusion="success", sha=SHA):
    return {"databaseId": run_id, "status": status, "conclusion": conclusion, "headSha": sha}


class RequireCiSuccessTest(unittest.TestCase):
    def check(self, replies, sha=SHA):
        with TemporaryDirectory() as tmp:
            gh = Path(tmp) / "gh"
            gh.write_text(STUB.format(python=sys.executable))
            gh.chmod(0o755)
            for workflow, reply in replies.items():
                (Path(tmp) / workflow).write_text(reply if isinstance(reply, str) else json.dumps(reply))
            env = dict(os.environ, STUB_DIR=tmp, PATH=tmp + os.pathsep + os.environ["PATH"])
            return subprocess.run(
                [sys.executable, str(SCRIPT), "--sha", sha, "a.yml", "b.yml"],
                capture_output=True,
                text=True,
                env=env,
            )

    def assert_refused(self, b_reply):
        replies = {"a.yml": [run_entry()]}
        if b_reply is not None:
            replies["b.yml"] = b_reply
        result = self.check(replies)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("FAIL: b.yml", result.stderr)

    def test_all_successful(self):
        result = self.check({"a.yml": [run_entry()], "b.yml": [run_entry()]})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_newest_run_decides(self):
        self.assert_refused([run_entry(1), run_entry(2, conclusion="failure")])
        result = self.check(
            {"a.yml": [run_entry()], "b.yml": [run_entry(2), run_entry(1, conclusion="failure")]}
        )
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_results_that_are_not_success(self):
        self.assert_refused([run_entry(status="in_progress", conclusion="")])
        self.assert_refused([run_entry(conclusion="cancelled")])
        self.assert_refused([run_entry(conclusion="skipped")])
        self.assert_refused([])
        self.assert_refused([run_entry(sha="f" * 40)])

    def test_unreadable_results(self):
        self.assert_refused(None)
        self.assert_refused("not json")
        self.assert_refused({"message": "Not Found"})
        self.assert_refused([{"status": "completed"}])

    def test_rejects_short_sha(self):
        result = self.check({}, sha="0123456")
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
