#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Capture real good/bad runs, then compare them offline. Run as root."""
import json
import os
from pathlib import Path
import subprocess

assert os.geteuid() == 0, "run as root"
root = Path("callweave-diff-tests")
root.mkdir(exist_ok=True)


def capture(name, arguments):
    path = root / (name + ".jsonl")
    result = subprocess.run(["./callweave", "--format", "json", "--output", str(path), *arguments],
                            capture_output=True, text=True, timeout=20)
    (root / (name + ".log")).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, result.stderr[-2000:]
    return path


def compare(name, good, bad):
    result = subprocess.run(["./callweave", "diff", str(good), str(bad), "--format", "json",
                             "--report", str(root / (name + ".html"))],
                            capture_output=True, text=True, timeout=10)
    assert result.returncode == 0, result.stderr
    (root / (name + "-diff.json")).write_text(result.stdout)
    return json.loads(result.stdout)["groups"]


for runtime in ("epoll", "libuv", "libevent"):
    args = ["--" + runtime, "--verbose", "--duration", "4", "--epoll-top", "1"]
    if runtime == "epoll":
        args += ["--epoll-callback", "blame_dispatch", "--epoll-callback-match", "fd"]
    args += ["--exec", "./test/trace_blame_" + runtime]
    good = capture(runtime + "-good", [*args, "--", "--fast"])
    bad = capture(runtime + "-bad", args)
    groups = compare(runtime, good, bad)
    callbacks = [g for g in groups if g["title"].startswith(runtime + ":")]
    assert callbacks and all(g["status"] == "matched" for g in callbacks), callbacks
    assert any(g["delta_ns"] > 15000000 for g in callbacks), callbacks
    if runtime != "epoll":
        slow = next(g for g in callbacks if "slow_callback" in g["title"])
        fast = next(g for g in callbacks if "fast_callback" in g["title"])
        assert "execution" in slow["stages"][slow["largest_stage"]]["label"]
        assert "dispatch" in fast["stages"][fast["largest_stage"]]["label"]
    print("PASS live", runtime, "callback/dispatch comparison", flush=True)

args = ["--config", "examples/libuv-work-delay.yaml", "--min-total-ms", "0",
        "--max-events", "100", "--duration", "8", "--exec", "./test/trace_libuv_work_test",
        "--", "--startup-delay", "0", "--iterations", "24", "--block-loop-ms"]
good = capture("libuv-work-good", [*args, "0"])
bad = capture("libuv-work-bad", [*args, "50"])
groups = compare("libuv-work", good, bad)
assert len(groups) == 1 and groups[0]["status"] == "matched", groups
g = groups[0]
assert g["baseline"]["count"] == g["candidate"]["count"] == 24
assert g["delta_ns"] > 40000000, g
assert "queue/handoff" in g["stages"][g["largest_stage"]]["label"], g
assert g["largest_detail"] >= 0 and "active/backlog" in g["stages"][g["largest_detail"]]["label"], g
print(f"PASS live libuv work: largest increase in loop backlog; total delta={g['delta_ns']/1e6:.3f} ms", flush=True)

# Check actual io_uring export compatibility, without claiming that two
# unchanged workloads must have identical (or consistently slower) timings.
def capture_io(name):
    # Standalone io_uring does not use the --exec launcher. The fixture's
    # startup delay lets us attach by PID before it submits the requests.
    with subprocess.Popen(["./test/trace_io_uring_test", "40"], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as target:
        try:
            path = capture(name, ["-p", str(target.pid), "--io-uring",
                                  "--io-callback", "process_io_completion",
                                  "--io-callback-arg", "1", "--duration", "8"])
            output, _ = target.communicate(timeout=5)
            assert target.returncode == 0, output
            return path
        finally:
            if target.poll() is None:
                target.terminate()
                try:
                    target.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    target.kill()
                    target.wait(timeout=2)


good = capture_io("io-uring-good")
bad = capture_io("io-uring-bad")
groups = compare("io-uring", good, bad)
assert groups and all(g["status"] == "matched" for g in groups), groups
assert any(g["title"].startswith("io_uring opcode=") for g in groups), groups
assert any(g["title"].startswith("io_uring_callback opcode=") for g in groups), groups
print("PASS live io_uring request and callback boundaries", flush=True)
print("Reports:", root.resolve())
