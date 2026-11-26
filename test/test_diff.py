#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline diff regression suite: no root, BTF, or live process required."""
import copy
from html.parser import HTMLParser
import json
import os
from pathlib import Path
import random
import shlex
import subprocess
import tempfile

COMMAND = shlex.split(os.environ.get("CW_DIFF_COMMAND", "./callweave diff"))


def chain(loop=970000):
    return {"type": "chain", "kind": "async", "duration_ns": 123,
            "status": "complete", "state": 0, "truncated": 0,
            "pid": 123, "timestamp_ms": 10000000000000001,
            "hops": [
                {"index": 0, "source": "submit_work", "target": "work_cb",
                 "queue_ns": 100000, "work_ns": 2000000, "key": "0x123"},
                {"index": 1, "source": "work_cb", "source_exit": True,
                 "target": "after_work_cb", "queue_ns": loop + 30000,
                 "work_ns": 100000, "handoff_kind": 1, "handoff_flags": 7,
                 "publish_ns": 10000, "notify_ns": 10000, "loop_ns": loop,
                 "poll_ns": 5000, "dispatch_ns": 5000}]}


def callback(name="callback", runtime="libevent", wait=100, work=200):
    return {"type": "epoll_callback", "runtime": runtime, "callback": name,
            "ready_to_callback_ns": wait, "duration_ns": work}


def run(base, candidate, *options, ok=True):
    result = subprocess.run([*COMMAND, str(base), str(candidate), *options],
                            capture_output=True, text=True, timeout=10)
    assert (result.returncode == 0) == ok, (result.returncode, result.stdout[-2000:], result.stderr)
    return result


def write(path, records):
    path.write_text("".join(json.dumps(x, ensure_ascii=False) + "\n" for x in records), encoding="utf-8")


class HTMLCheck(HTMLParser):
    def __init__(self):
        super().__init__()
        self.text = []

    def handle_starttag(self, tag, attrs):
        assert tag not in ("script", "iframe", "img"), tag
        assert all(not k.startswith("on") for k, _ in attrs), attrs

    def handle_data(self, data):
        self.text.append(data)


with tempfile.TemporaryDirectory(prefix="callweave-diff-") as directory:
    root = Path(directory)
    good, bad, report = root / "good.jsonl", root / "bad.jsonl", root / "report.html"
    write(good, [chain() for _ in range(20)])
    records = [chain(48970000) for _ in range(20)]
    for i, c in enumerate(records):
        c["pid"] = 999 + i
        c["hops"][0]["key"] = hex(0x99999 + i)
    write(bad, records)
    data = json.loads(run(good, bad, "--format", "json", "--report", str(report)).stdout)
    assert len(data["groups"]) == 1
    g = data["groups"][0]
    assert g["delta_ns"] == 48000000
    assert g["baseline"]["mean_ns"] == 3200000  # Not the legacy final-function duration.
    assert g["p95_ns"] == [3200000, 51200000]
    assert "queue/handoff" in g["stages"][g["largest_stage"]]["label"]
    assert "event-loop active/backlog" in g["stages"][g["largest_detail"]]["label"]
    parser = HTMLCheck()
    parser.feed(report.read_text())
    assert "48.000000" in "".join(parser.text)
    assert "Largest observed stage increase" in run(good, bad).stdout
    reverse = json.loads(run(bad, good, "--format", "json").stdout)["groups"][0]
    assert reverse["delta_ns"] == -48000000 and reverse["largest_stage"] == -1
    print("PASS async matching, phase decomposition, mean/P95, regression/improvement, HTML")

    # Incomplete breakdown must not become 0 or be promoted as a root cause.
    partial = copy.deepcopy(records)
    partial[0]["hops"][1]["handoff_flags"] = 1
    write(bad, partial)
    g = json.loads(run(good, bad, "--format", "json").stdout)["groups"][0]
    assert g["largest_detail"] == -1
    sub = next(x for x in g["stages"] if "active/backlog" in x["label"])
    assert sub["candidate"]["count"] == 19 and not sub["complete_coverage"]
    print("PASS partial phase coverage is unavailable, not zero")

    # All native boundaries stay independent, errors don't mix with success.
    events = [callback(), callback(runtime="libuv"),
              {"type": "io_uring", "opcode": 22, "result": 64, "cqe_flags": 0,
               "duration_ns": 1000, "defer_delay_ns": 100, "io_wq_queue_ns": 200},
              {"type": "io_uring_callback", "opcode": 22, "result": 64, "cqe_flags": 0,
               "request_duration_ns": 1000, "callback_delay_ns": 2000, "callback": "complete"},
              {"type": "epoll_wait", "syscall": "epoll_pwait", "timeout_ms": 100,
               "result": 2, "wait_ns": 3000},
              {"type": "epoll_dispatch", "consumed": True, "evidence": "ready-to-I/O",
               "first_operation": "read", "dispatch_ns": 4000}]
    events += [dict(events[2], result=-9), dict(events[2], cqe_flags=2)]
    write(good, events)
    write(bad, events)
    data = json.loads(run(good, bad, "--format", "json").stdout)
    assert len(data["groups"]) == 8
    assert all(g["delta_ns"] == 0 and g["p95_ns"] == [None, None] for g in data["groups"])
    io = next(g for g in data["groups"] if g["title"] == "io_uring opcode=22 [success]")
    assert [s["baseline"]["mean_ns"] for s in io["stages"]] == [100, 200, 700]
    print("PASS native runtime isolation, io_uring boundaries/results/multishot, small samples")

    write(good, [callback("old")])
    write(bad, [callback("new")])
    groups = json.loads(run(good, bad, "--format", "json").stdout)["groups"]
    assert {g["status"] for g in groups} == {"baseline only", "candidate only"}
    assert all(g["delta_ns"] is None for g in groups)
    write(good, [callback("unicode \U0001f600 <script>alert(1)</script> \" &")])
    write(bad, [callback("unicode \U0001f600 <script>alert(1)</script> \" &")])
    run(good, bad, "--report", str(report))
    HTMLCheck().feed(report.read_text())
    assert "&lt;script&gt;" in report.read_text()
    good.write_text(json.dumps(callback("\U0001f600")))  # Escaped surrogate pair + no final newline.
    bad.write_text(json.dumps(callback("\U0001f600")))
    assert "\U0001f600" in json.loads(run(good, bad, "--format", "json").stdout)["groups"][0]["title"]
    print("PASS added/missing groups, Unicode, safe HTML and final-line parsing")

    excluded = [dict(chain(), status="open_at_stop", state=1), dict(chain(), truncated=1),
                {"type": "queue_diagnostics", "hops": []}, {"type": "callback_blame", "callbacks": []},
                {"type": "epoll_dispatch", "consumed": False},
                dict(chain(), kind="libevent")]
    write(good, [callback(), *excluded])
    write(bad, [callback(), *excluded])
    data = json.loads(run(good, bad, "--format", "json").stdout)
    assert data["inputs"][0]["accepted"] == 1
    assert data["inputs"][0]["open_excluded"] == 1
    assert data["inputs"][0]["truncated_excluded"] == 1
    assert data["inputs"][0]["ignored"] == 3
    assert data["inputs"][0]["unmatched_excluded"] == 1
    write(good, excluded)
    assert "no usable" in run(good, bad, ok=False).stderr
    print("PASS open/truncated/summary/unmatched exclusion; no fabricated detail")

    write(good, [callback()])
    bad_inputs = ['{"type":"epoll_callback",', '{"type":"x","type":"y"}',
                  '{"type":"x"} trailing', '{"type":"x",}', '[]', '{"type":"\\ud800"}',
                  '{"type":"\\u0000"}', '[' * 70 + '0' + ']' * 70,
                  json.dumps(callback(wait=1.5)), json.dumps(callback(wait=-1)),
                  json.dumps(callback(wait=2**64)), json.dumps(callback(wait=True)),
                  json.dumps(callback(wait=2**64-1, work=1)),
                  json.dumps({"type": "chain", "hops": []}),
                  '{"type":"epoll_callback","runtime":"libuv","callback":"c","duration_ns":0}',
                  '{"type":"epoll_callback","runtime":"libuv","callback":"c","ready_to_callback_ns":01,"duration_ns":0}']
    for text in bad_inputs:
        bad.write_text(text)
        report.write_text("preserve existing report")
        result = run(good, bad, "--report", str(report), ok=False)
        assert f"{bad}:1:" in result.stderr, result.stderr
        assert report.read_text() == "preserve existing report"
    bad.write_bytes(b'{"type":"x","name":"\xff"}')
    run(good, bad, ok=False)
    write(bad, [callback()])
    alias = root / "alias"
    os.link(good, alias)
    run(good, bad, "--report", str(alias), ok=False)
    assert json.loads(good.read_text())["type"] == "epoll_callback"
    fifo = root / "fifo"
    os.mkfifo(fifo)
    # Avoid opening the FIFO at all, rather than blocking waiting for a writer.
    run(fifo, bad, ok=False)
    print("PASS malformed/truncated/overflow inputs, alias protection, nonregular input rejection")

    # Non-overflowing unsigned nanoseconds remain exact through parsing.
    write(good, [callback(wait=2**63, work=0)])
    write(bad, [callback(wait=2**63 + 1024, work=0)])
    assert json.loads(run(good, bad, "--format", "json").stdout)["groups"][0]["delta_ns"] == 1024

    # Arbitrary unknown JSON values exercise parser nesting/escaping without
    # treating metadata as samples. A fixed seed keeps failures reproducible.
    rng = random.Random(42)
    noise = [{"type": "metadata", "x": [rng.uniform(-1e6, 1e6), {"k": "a\\\"\n😀"}, True, None]}
             for _ in range(100)]
    write(good, [callback(), *noise]); write(bad, [callback(), *noise])
    assert json.loads(run(good, bad, "--format", "json").stdout)["inputs"][0]["ignored"] == 100
    print("PASS unsigned ns precision and parser metadata corpus")

    write(good, [callback(wait=i, work=0) for i in range(1, 21)])
    write(bad, [callback(wait=i, work=0) for i in range(1, 22)])
    g = json.loads(run(good, bad, "--format", "json").stdout)["groups"][0]
    assert g["p95_ns"] == [19, 20]  # ceil(0.95 * n), not interpolation or max.
    write(good, [callback()])
    write(bad, [callback(str(i)) for i in range(257)])
    assert "group limit" in run(good, bad, ok=False).stderr
    write(bad, [{"type": "metadata", **{str(i): i for i in range(256)}}])
    assert "member limit" in run(good, bad, ok=False).stderr
    write(bad, [callback("x" * 513)])
    assert "callback" in run(good, bad, ok=False).stderr
    long_label = chain()
    long_label["hops"][0].update(source="s" * 512, target="t" * 512)
    write(bad, [long_label])
    assert "stage label too long" in run(good, bad, ok=False).stderr
    bad.write_text('{"type":"metadata","x":"' + "x" * (16 * 1024 * 1024) + '"}')
    assert "line exceeds" in run(good, bad, ok=False).stderr
    print("PASS nearest-rank boundaries and explicit group/member/label/line limits")
