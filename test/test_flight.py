#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline by default; --live adds bounded, root-only BPF captures."""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import shlex
import subprocess
import tempfile
import time


def offline():
    with tempfile.TemporaryDirectory(prefix="callweave-blame-snapshot-") as directory:
        binary = str(Path(directory) / "snapshot")
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-O2",
                        "-Wall", "-Wextra", "-Wpedantic", "-Isrc",
                        "test/test_blame_snapshot_unit.c", "src/epoll/epoll_blame.c",
                        "src/analysis/callback_blame.c", "-o", binary], check=True, timeout=30)
        subprocess.run([binary], check=True, timeout=5)
    subprocess.run(["./test/trace_flight_unit"], check=True, timeout=5)
    subprocess.run(["./test/trace_flight_age_unit"], check=True, timeout=5)
    subprocess.run(["./callweave", "--check-config", "examples/flight-recorder.yaml"], check=True, timeout=3)
    options = [
        ["--history-sec", "1"], ["--flight-recorder"],
        ["--flight-recorder", "--trigger-latency-ms", "0"],
        ["--flight-recorder", "--trigger-age-ms", "0"],
        ["--trigger-age-ms", "200"],
        ["--flight-recorder", "--history-sec", "-1"],
        ["--flight-recorder", "--flight-memory-mb", "257"],
    ]
    base = ["--flight-recorder", "--trigger-latency-ms", "10", "--epoll", "--report", "unused.html"]
    options += [[*base, *extra] for extra in (["--live"], ["--summary-only"],
                                            ["--max-events", "1"], ["--min-epoll-wait-us", "1"])]
    for args in options:
        result = subprocess.run(["./callweave", *args], capture_output=True, timeout=3)
        assert result.returncode != 0 and b"flight" in result.stderr, result.stderr
    print("PASS flight CLI rejects missing/incompatible options", flush=True)


root = Path("callweave-flight-tests")


def inspect(name):
    text = (root / (name + ".jsonl")).read_text()
    records = [json.loads(line) for line in text.splitlines()]
    meta, = [r for r in records if r["type"] == "flight_recorder"]
    assert records[0] == meta
    assert meta["peak_bytes"] <= meta["capacity_bytes"]
    assert meta["retained"] <= 65536
    html = (root / (name + ".html")).read_text()
    embedded = json.loads(re.search(r"const flightRecorder=(.*?);const flightTail", html)[1])
    assert embedded == meta
    chains = json.loads(re.search(r"const chains=(.*?);const flightRecorder", html)[1])
    assert html.endswith("</html>\n") or "</html>" in html
    return meta, records, chains


def command(name, args, threshold=20, after=1, duration=6):
    return ["./callweave", "--flight-recorder", "--trigger-latency-ms", str(threshold),
            "--history-sec", "1", "--after-trigger-sec", str(after), "--flight-memory-mb", "1",
            "--duration", str(duration), "--output", str(root / (name + ".jsonl")),
            "--report", str(root / (name + ".html")), *args]


def capture(name, args, **kwargs):
    start = time.monotonic()
    result = subprocess.run(command(name, args, **kwargs), capture_output=True, text=True, timeout=20)
    (root / (name + ".log")).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (name, result.stderr[-4000:])
    meta, records, chains = inspect(name)
    if name != "burst": assert not meta["dropped"], meta
    print(f"PASS flight {name}: trigger={meta['triggered']} retained={meta['retained']} "
          f"elapsed={time.monotonic()-start:.2f}s", flush=True)
    return meta, records, chains


def live():
    assert os.geteuid() == 0, "--live requires root"
    root.mkdir(exist_ok=True)
    args = ["--config", "examples/flight-recorder.yaml", "--exec", "./test/trace_flight_test"]
    meta, records, chains = capture("async", args)
    assert meta["triggered"] and meta["trigger_retained"] and meta["post_window_complete"], meta
    samples = [r for r in records if r["type"] == "chain" and r.get("status") == "complete"]
    assert len(samples) > 20 and len(chains) >= len(samples), (len(samples), len(chains))
    slow = [i for i, r in enumerate(samples) if sum(h["queue_ns"] + h["work_ns"] for h in r["hops"]) >= 20000000]
    assert slow and slow[0] >= 5 and slow[-1] < len(samples) - 5, slow
    meta, records, _ = capture("burst", [*args, "--", "--burst"])
    assert meta["trigger_retained"] and meta["post_window_complete"] and meta["dropped"] > 0, meta
    assert any(r["type"] == "chain" and any(h["work_ns"] >= 20000000 for h in r["hops"])
               for r in records)
    for option in ("--report", "--output"):
        cmd = command("single-output", args, after=0)
        i = cmd.index(option)
        del cmd[i:i+2]
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
        assert result.returncode == 0, result.stderr[-2000:]
        if option == "--output":
            assert json.loads(result.stdout.splitlines()[0])["triggered"]
            assert "const flightRecorder=" in (root / "single-output.html").read_text()
        else:
            assert json.loads((root / "single-output.jsonl").read_text().splitlines()[0])["triggered"]
    print("PASS flight independent JSON-only/HTML-only exports", flush=True)
    meta, _, _ = capture("async-short-post", args, after=60, duration=1)
    assert meta["triggered"] and not meta["post_window_complete"], meta
    meta, _, _ = capture("async-no-trigger", [*args, "--", "--fast"], threshold=10000)
    assert not meta["triggered"] and meta["age_evicted"] > 0, meta
    for runtime in ("epoll", "libuv", "libevent"):
        args = ["--" + runtime, "--epoll-top", "1"]
        if runtime == "epoll":
            args += ["--epoll-callback", "blame_dispatch", "--epoll-callback-match", "fd"]
        args += ["--exec", "./test/trace_blame_" + runtime]
        meta, records, chains = capture(runtime, args, after=0)
        assert meta["triggered"] and meta["trigger_retained"] and meta["post_window_complete"], meta
        assert chains and any(r["type"] == "epoll_callback" for r in records)
        meta, _, _ = capture(runtime + "-no-trigger", [*args, "--", "--fast"], threshold=10000)
        assert not meta["triggered"] and meta["retained"] > 0, meta
    with subprocess.Popen(["./test/trace_io_uring_test", "40"], stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True) as target:
        try:
            meta, records, chains = capture("io-uring", ["--io-uring", "-p", str(target.pid),
                "--io-callback", "process_io_completion", "--io-callback-arg", "1"], threshold=10)
            assert meta["triggered"] and chains
            assert any(r["type"] == "io_uring" for r in records)
            assert any(r["type"] == "io_uring_callback" for r in records)
        finally:
            if target.poll() is None:
                target.terminate()
                try:
                    target.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    target.kill()
                    target.wait(timeout=3)
    args = ["--config", "examples/flight-recorder.yaml", "--exec", "./test/trace_flight_test", "--", "--fast"]
    with tempfile.TemporaryFile() as log:
        proc = subprocess.Popen(command("interrupt", args, threshold=10000), stdout=log, stderr=log)
        try:
            time.sleep(1)
            assert proc.poll() is None
            proc.send_signal(signal.SIGINT)
            assert proc.wait(timeout=8) == 0
            meta, _, _ = inspect("interrupt")
            assert not meta["triggered"]
        finally:
            if proc.poll() is None: proc.kill()
            proc.wait(timeout=3)
    print("PASS flight Ctrl+C exports a non-triggered snapshot", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--live", action="store_true")
    args = parser.parse_args()
    offline()
    if args.live: live()
