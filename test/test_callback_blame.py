#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Live BPF callback blame regressions; run as root from the repository root."""
import json
import os
from pathlib import Path
import re
import subprocess


def capture(runtime, fast=False, html=True, filtered=False):
    name = runtime + ("-fast" if fast else "-slow") + ("-filtered" if filtered else "")
    output = Path("callweave-blame-tests")
    output.mkdir(exist_ok=True)
    command = ["./callweave", "--" + runtime, "--blame", "--duration", "4",
               "--epoll-top", "1", "--format", "json", "--output", str(output / (name + ".jsonl"))]
    if html:
        command += ["--report", str(output / (name + ".html"))]
    if runtime == "epoll":
        command += ["--epoll-callback", "blame_dispatch", "--epoll-callback-match", "fd"]
    if filtered:
        # Even with a high display threshold, short victims must reach analysis.
        command += ["--min-epoll-callback-us", "1000000"]
    command += ["--exec", "./test/trace_blame_" + runtime]
    if fast:
        command += ["--", "--fast"]
    result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    (output / (name + ".log")).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (name, result.stderr[-4000:])
    records = [json.loads(line) for line in (output / (name + ".jsonl")).read_text().splitlines()]
    analysis, = [r for r in records if r.get("type") == "callback_blame"]
    assert analysis["kernel_counters_available"]
    assert analysis["retained"] >= 15, (name, analysis)
    assert analysis["omitted"] == analysis["transport_dropped"] == 0
    assert analysis["explained_ns"] <= analysis["wait_ns"]
    cs = analysis["callbacks"]
    for edge in analysis["edges"]:
        a, b = cs[edge["blocker"]], cs[edge["victim"]]
        assert (a["global_pid"], a["global_tid"]) == (b["global_pid"], b["global_tid"])
        assert edge["overlap_ns"] == max(0, min(int(a["end_ns"]), int(b["start_ns"])) -
                                            max(int(a["start_ns"]), int(b["ready_ns"])))
    if not fast:
        blockers = [c for c in cs if c["impact_ns"] > 80000000 and c["victims"] >= 2]
        assert blockers, (name, cs)
        if runtime != "epoll":
            assert all("slow_callback" in c["name"] for c in blockers), blockers
        assert analysis["explained_ns"] > 350000000, (name, analysis["explained_ns"])
    if html:
        text = (output / (name + ".html")).read_text()
        embedded = re.search(r"const blameReport=(.*?);\n", text)[1]
        assert json.loads(embedded) == analysis, "HTML and JSON attribution differs"
    print(f"PASS {name}: callbacks={len(cs)}, affected={analysis['affected_callbacks']}, "
          f"overlap={analysis['explained_ns'] / 1e6:.3f} ms", flush=True)
    return analysis


if __name__ == "__main__":
    assert os.geteuid() == 0, "run as root"
    for options in (["--blame"], ["--io-uring", "--blame"], ["--epoll", "--blame"]):
        invalid = subprocess.run(["./callweave", *options], capture_output=True,
                                 text=True, timeout=3)
        assert invalid.returncode and "--blame requires" in invalid.stderr
    for runtime in ("epoll", "libuv", "libevent"):
        slow = capture(runtime)
        fast = capture(runtime, fast=True)
        assert fast["explained_ns"] < slow["explained_ns"] / 5, runtime
    capture("libevent", html=False, filtered=True)
