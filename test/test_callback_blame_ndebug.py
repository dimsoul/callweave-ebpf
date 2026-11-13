#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the new fixtures with NDEBUG: checks and side effects must survive."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def run(command):
    return subprocess.run(command, check=True, capture_output=True, text=True, timeout=30)


with tempfile.TemporaryDirectory(prefix="callweave-ndebug-") as directory:
    base = Path(directory)
    cc = shlex.split(os.environ.get("CC", "cc"))
    flags = ["-DNDEBUG", "-O2", "-std=gnu11", "-Wall", "-Wextra", "-Wpedantic",
             "-Wno-overlength-strings", "-Isrc"]
    unit = str(base / "unit")
    run([*cc, *flags, "test/test_callback_blame_unit.c", "src/report.c",
         "src/analysis/callback_blame.c", "-o", unit])
    report = base / "unit.html"
    saturated = base / "saturated.html"
    run([unit, str(report), str(saturated)])
    assert report.stat().st_size > 1000 and saturated.stat().st_size > 1000
    invalid = subprocess.run([unit, str(base / "missing" / "report.html")],
                             capture_output=True, text=True, timeout=5)
    assert invalid.returncode != 0 and "check failed" in invalid.stderr
    print("PASS NDEBUG unit checks and HTML generation", flush=True)
    for runtime, package, macro in (("epoll", None, None),
                                    ("libuv", "libuv", "CW_TEST_LIBUV"),
                                    ("libevent", "libevent", "CW_TEST_LIBEVENT")):
        extra = []
        if package:
            probe = subprocess.run(["pkg-config", "--cflags", "--libs", package],
                                   capture_output=True, text=True, timeout=5)
            if probe.returncode:
                print("SKIP NDEBUG", runtime, "(development files unavailable)")
                continue
            extra = ["-D" + macro, *shlex.split(probe.stdout)]
        binary = str(base / runtime)
        run([*cc, *flags, "test/test_callback_blame.c", "-o", binary, *extra])
        for mode in ([], ["--fast"]):
            result = run([binary, *mode])
            assert "handled=18" in result.stdout, result.stdout
        print("PASS NDEBUG", runtime, "slow and fast", flush=True)
