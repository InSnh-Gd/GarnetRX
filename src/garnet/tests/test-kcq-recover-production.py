#!/usr/bin/env python3
"""Extract the production compute-queue recovery so host tests can run it against a fake queue."""
from pathlib import Path
import sys

source = Path(sys.argv[2]).read_text()
begin = source.index("IOReturn kcq_recover(")
end = source.index("\n}\n", begin) + 3
Path(sys.argv[1]).write_text(source[begin:end])
