#!/usr/bin/env python3
"""Extract the production compute-queue wait and recovery so host tests can run them against a fake queue."""
from pathlib import Path
import sys


def function(path, signature):
    source = Path(path).read_text()
    begin = source.index(signature)
    return source[begin:source.index("\n}\n", begin) + 3]


if len(sys.argv) == 3:
    Path(sys.argv[1]).write_text("\n".join([
        function(sys.argv[2], "void n1c_set_gpu_restart_callback("),
        function(sys.argv[2], "void n1c_notify_gpu_restart("),
    ]))
    sys.exit(0)

Path(sys.argv[1]).write_text("\n".join([
    function(sys.argv[2], "IOReturn kcq_recover("),
    function(sys.argv[2], "IOReturn kcq_wait("),
    function(sys.argv[3], "IOReturn ring_drain("),
]))
