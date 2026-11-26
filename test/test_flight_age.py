#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Real BPF age-trigger coverage. Requires root and built optional native fixtures."""
import json
import os
import subprocess
import time
from test_flight import root, inspect


def capture(name, options, state, after=0, duration=6, recovered=False, both=False):
    name = "age-" + name
    cmd = ["./callweave", "--flight-recorder", "--trigger-age-ms", "200",
           "--history-sec", "1", "--after-trigger-sec", str(after), "--flight-memory-mb", "1",
           "--output", str(root / (name + ".jsonl")), "--report", str(root / (name + ".html"))]
    if both:
        cmd += ["--trigger-latency-ms", "10000"]
    # CLI duration follows config so the test safety limit takes precedence.
    if options[:1] == ["--config"]:
        cmd += options[:2] + ["--duration", str(duration)] + options[2:]
    else:
        cmd += ["--duration", str(duration)] + options
    start = time.monotonic()
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
    (root / (name + ".log")).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (name, result.stderr[-4000:])
    meta, records, chains = inspect(name)
    assert not meta["age_scan_errors"], meta
    assert meta["triggered"] == bool(state), meta
    if state:
        assert meta["trigger_mode"] == "unfinished_age" and meta["trigger_retained"], meta
        e = meta["age_evidence"]
        assert e["state"] == state and 200000000 <= e["age_ns"] < 1200000000, e
        assert e["age_ns"] == e["observed_ns"] - e["start_ns"]
        assert meta["post_window_complete"], meta
        # Trigger cutoff rather than --duration or target exit ended capture.
        assert meta["stopped_ns"] - meta["started_ns"] < (duration - 1) * 10**9, meta
        if recovered:
            assert not any(r.get("status") == "open_at_stop" for r in records), records
            assert any(r.get("type") in ("epoll_callback", "chain") and
                       r.get("status") != "open_at_stop" for r in records), records
        else:
            assert any(r.get("status") == "open_at_stop" and r["state"] == state for r in records)
            assert any(c.get("status") == "open_at_stop" and c["state"] == state for c in chains)
    else:
        assert meta["age_evidence"] is None
    print(f"PASS {name}: state={state} recovery={recovered}, exited in {time.monotonic()-start:.2f}s", flush=True)


def main():
    assert os.geteuid() == 0, "root required"
    root.mkdir(exist_ok=True)
    for scenario, state in (("target-entry", 1), ("worker-return", 2), ("final-entry", 1),
                            ("final-return", 2), ("complete", 0), ("worker-recover", 2)):
        capture(scenario, ["--config", "examples/unfinished.yaml", "--exec",
            "./test/trace_unfinished_test", "--", scenario], state,
            after=1 if scenario.endswith("recover") else 0,
            duration=1 if not state else 6, recovered=scenario.endswith("recover"), both=scenario == "final-return")
    for scenario, state in (("callback-entry", 4), ("callback-return", 5), ("io-dispatch", 6),
                            ("callback-complete", 0), ("callback-recover", 5)):
        options = ["--epoll", "--epoll-top", "1"]
        if scenario != "io-dispatch":
            options += ["--epoll-callback", "unfinished_callback", "--epoll-callback-match", "fd"]
        capture(scenario, options + ["--exec", "./test/trace_unfinished_test", "--", scenario], state,
                after=1 if scenario.endswith("recover") else 0,
                duration=1 if not state else 6, recovered=scenario.endswith("recover"))
    for runtime in ("libuv", "libevent"):
        capture(runtime, ["--" + runtime, "--epoll-top", "1", "--exec",
            "./test/trace_blame_" + runtime, "--", "--age-hold"], 5)
    with (root / "age-io-target.log").open("w") as log:
        target = subprocess.Popen(["./test/trace_io_uring_test", "--pending"], stdout=log, stderr=log)
        try:
            capture("io-uring", ["--io-uring", "-p", str(target.pid), "--io-top", "1"], 3)
        finally:
            target.terminate()
            try:
                target.wait(timeout=3)
            except subprocess.TimeoutExpired:
                target.kill()
                target.wait(timeout=3)


if __name__ == "__main__":
    main()
