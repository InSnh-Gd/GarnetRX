#!/usr/bin/env python3
"""Fail unless the newest run of every named workflow for a commit succeeded.

Read-only: it only lists runs through `gh run list`. A result that cannot be
read, is missing, or is still in progress counts as a failure.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys


def check_workflow(workflow: str, sha: str) -> str | None:
    """Return why the workflow does not count as passed, or None if it does."""
    command = [
        "gh", "run", "list",
        "--workflow", workflow,
        "--commit", sha,
        "--limit", "100",
        "--json", "databaseId,status,conclusion,headSha",
    ]
    try:
        output = subprocess.run(command, check=True, capture_output=True, text=True, timeout=120).stdout
        runs = json.loads(output)
        if not runs:
            return "no run for this commit"
        newest = max(runs, key=lambda run: run["databaseId"])
        head, status, conclusion = newest["headSha"], newest["status"], newest["conclusion"]
    except subprocess.CalledProcessError as exc:
        return f"cannot read results: {exc.stderr.strip()}"
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, TypeError) as exc:
        return f"cannot read results: {exc!r}"
    if head != sha:
        return f"newest run is for another commit ({head})"
    if status != "completed" or conclusion != "success":
        return f"newest run is {status}/{conclusion or 'no conclusion'}"
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sha", required=True, help="full 40-character commit SHA")
    parser.add_argument("workflows", nargs="+", metavar="WORKFLOW")
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{40}", args.sha):
        parser.error(f"--sha must be a 40-character commit SHA, got {args.sha!r}")

    failed = False
    for workflow in args.workflows:
        reason = check_workflow(workflow, args.sha)
        if reason is None:
            print(f"PASS: {workflow} succeeded for {args.sha}")
        else:
            failed = True
            print(f"FAIL: {workflow} for {args.sha}: {reason}", file=sys.stderr)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
