#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Live BPF regression tests. Run as root from the repository root after make."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import time


def check_case(name, options, expected_state, output_dir, max_age=1.8, with_html=True):
    json_path = output_dir / (name + ".jsonl")
    html_path = output_dir / (name + ".html")
    command = ["./callweave", "--format", "json", "--output", str(json_path)]
    if with_html:
        command += ["--report", str(html_path)]
    command += options
    begin = time.monotonic()
    result = subprocess.run(command, capture_output=True, text=True, timeout=20)
    elapsed = time.monotonic() - begin
    (output_dir / (name + ".log")).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, f"{name}: tracer failed; see {name}.log"
    records = [json.loads(line) for line in json_path.read_text().splitlines()]
    opened = [record for record in records if record.get("status") == "open_at_stop"]
    assert len(opened) == (expected_state != 0), (name, opened)
    if with_html:
        report = html_path.read_text()
        match = re.search(r"const chains=(\[.*?\]);\s*const diagnosticReport", report, re.S)
        assert match, f"{name}: HTML chains missing"
        html_open = [record for record in json.loads(match[1])
                     if record.get("status") == "open_at_stop"]
        assert html_open == opened, f"{name}: JSON and HTML snapshots differ"
    if opened:
        record = opened[0]
        assert record["state"] == expected_state, (name, record)
        age = record["open_age_ns"] / 1e9
        assert 0.1 < age < max_age, (name, "incorrect cutoff age", age, elapsed)
        if expected_state in (2, 5):
            assert record["hops"][-1]["work_kind"] == 3, "open elapsed is not CPU time"
        if expected_state in (1, 4, 6):
            assert not record["hops"][-1]["target_tid"], "unobserved target thread invented"
    print(f"PASS {name}: {len(opened)} open record(s), tracer exited in {elapsed:.2f}s",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", type=Path, default=Path("callweave-unfinished-tests"))
    parser.add_argument("--skip-io-uring", action="store_true")
    args = parser.parse_args()
    if os.geteuid() != 0:
        parser.error("root is required to load BPF programs")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    for scenario, state in [("target-entry", 1), ("worker-return", 2),
                            ("final-entry", 1), ("final-return", 2), ("complete", 0)]:
        check_case(scenario, ["--config", "examples/unfinished.yaml", "--duration", "1",
                   "--exec", "./test/trace_unfinished_test", "--", scenario],
                   state, args.output_dir)
    for scenario, state in [("callback-entry", 4), ("callback-return", 5),
                            ("callback-complete", 0), ("io-dispatch", 6)]:
        options = ["--epoll", "--duration", "1", "--epoll-top", "1"]
        if scenario != "io-dispatch":
            options += ["--epoll-callback", "unfinished_callback",
                        "--epoll-callback-match", "fd"]
        check_case(scenario, options + ["--exec", "./test/trace_unfinished_test", "--", scenario],
                   state, args.output_dir)
    check_case("json-only", ["--epoll", "--duration", "1", "--epoll-top", "1",
               "--epoll-callback", "unfinished_callback", "--epoll-callback-match", "fd",
               "--exec", "./test/trace_unfinished_test", "--", "callback-return"],
               5, args.output_dir, with_html=False)
    if not args.skip_io_uring:
        with (args.output_dir / "io-target.log").open("w") as log:
            target = subprocess.Popen(["./test/trace_io_uring_test", "--pending"],
                                      stdout=log, stderr=subprocess.STDOUT)
            try:
                check_case("io-cqe", ["--io-uring", "-p", str(target.pid),
                           "--duration", "3", "--io-top", "1"], 3, args.output_dir,
                           max_age=2.5)
            finally:
                target.terminate()
                try:
                    target.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    target.kill()
                    target.wait()
    print(f"Reports and logs: {args.output_dir.resolve()}")


if __name__ == "__main__":
    main()
