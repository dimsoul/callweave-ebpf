#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Bounded output/cancellation regressions; --live adds root-only CLI checks."""
import argparse
import fcntl
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import tempfile
import time


def finish(proc):
    if proc.poll() is None:
        proc.kill()
    proc.wait(timeout=3)


def interrupt(proc, running):
    assert proc.poll() is None, "writer did not block"
    proc.send_signal(signal.SIGINT)
    if running:
        time.sleep(0.15)
        assert proc.poll() is None, "first Ctrl+C should preserve finalization"
        proc.send_signal(signal.SIGINT)
    proc.wait(timeout=2)


def unit_checks():
    binary = "./test/trace_output_test"
    for dest in ("stdout", "stderr"):
        for phase in ("running", "finalizing"):
            proc = subprocess.Popen([binary, dest, phase], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE)
            try:
                time.sleep(0.15)  # 256 KiB exceeds a normal pipe's capacity.
                interrupt(proc, phase == "running")
                assert proc.returncode == 2
            finally:
                finish(proc)
                proc.stdout.close()
                proc.stderr.close()
            print("PASS paused", dest, phase, flush=True)

    # Slow readers must receive all bytes, including short-write retries.
    proc = subprocess.Popen([binary, "stdout", "running"], stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE)
    try:
        chunks = []
        poll = selectors.DefaultSelector()
        poll.register(proc.stdout, selectors.EVENT_READ)
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            if not poll.select(0.2):
                continue
            piece = os.read(proc.stdout.fileno(), 4096)
            if not piece:
                break
            chunks.append(piece)
            time.sleep(0.003)
        poll.close()
        proc.wait(timeout=2)
        assert proc.returncode == 0 and b"".join(chunks) == b"x" * (64 * 4096)
    finally:
        finish(proc)
        proc.stdout.close()
        proc.stderr.close()
    print("PASS slow reader: exact complete output", flush=True)

    # Closed consumer must be an ordinary error, not death from SIGPIPE.
    read_fd, write_fd = os.pipe()
    proc = subprocess.Popen([binary, "stdout", "running"], stdout=write_fd,
                            stderr=subprocess.PIPE)
    os.close(read_fd)
    os.close(write_fd)
    try:
        proc.wait(timeout=2)
        assert proc.returncode == 3, proc.returncode
    finally:
        finish(proc)
        proc.stderr.close()
    print("PASS closed pipe: clean error", flush=True)

    # Preserve use of an inherited pipe even when procfs reopening is denied.
    # The original descriptor still grants write access despite mode 000.
    for paused in (False, True):
        read_fd, write_fd = os.pipe()
        os.fchmod(write_fd, 0)
        before = fcntl.fcntl(write_fd, fcntl.F_GETFL)
        proc = subprocess.Popen([binary, "stdout", "running"], stdout=write_fd,
                                stderr=subprocess.PIPE)
        try:
            if paused:
                time.sleep(0.15)
                interrupt(proc, True)
                assert proc.returncode == 2
            else:
                chunks = []
                poll = selectors.DefaultSelector()
                poll.register(read_fd, selectors.EVENT_READ)
                deadline = time.monotonic() + 8
                remaining = 64 * 4096
                while remaining and time.monotonic() < deadline:
                    if poll.select(0.1):
                        piece = os.read(read_fd, min(4096, remaining))
                        chunks.append(piece)
                        remaining -= len(piece)
                poll.close()
                proc.wait(timeout=2)
                assert proc.returncode == 0 and b"".join(chunks) == b"x" * (64 * 4096)
            assert fcntl.fcntl(write_fd, fcntl.F_GETFL) == before
        finally:
            finish(proc)
            proc.stderr.close()
            os.close(read_fd)
            os.close(write_fd)
    print("PASS restricted inherited pipe: full output, cancellation, flags unchanged", flush=True)

    with tempfile.TemporaryDirectory() as directory:
        # Regular files and named pipes exercise --output/--report's open path.
        path = Path(directory) / "report"
        result = subprocess.run([binary, str(path), "running"], timeout=3, capture_output=True)
        assert result.returncode == 0 and path.read_bytes() == b"x" * (64 * 4096)
        fifo = Path(directory) / "fifo"
        os.mkfifo(fifo)
        result = subprocess.run([binary, str(fifo), "running"], timeout=3, capture_output=True)
        assert result.returncode == 3, "opening FIFO with no reader should not hang"
        reader = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
        proc = subprocess.Popen([binary, str(fifo), "finalizing"],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            time.sleep(0.15)
            interrupt(proc, False)
            assert proc.returncode == 2
        finally:
            finish(proc)
            os.close(reader)
            proc.stdout.close()
            proc.stderr.close()
    print("PASS regular file and FIFO cancellation/open", flush=True)

    reader, writer = socket.socketpair()
    writer.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
    proc = subprocess.Popen([binary, "stdout", "running"], stdout=writer,
                            stderr=subprocess.PIPE)
    try:
        time.sleep(0.15)
        interrupt(proc, True)
        assert proc.returncode == 2
        assert not (fcntl.fcntl(writer, fcntl.F_GETFL) & os.O_NONBLOCK)
    finally:
        finish(proc)
        reader.close()
        writer.close()
        proc.stderr.close()
    print("PASS socket cancellation; inherited flags unchanged", flush=True)


def live_checks():
    assert os.geteuid() == 0, "--live requires root"
    directory = Path("callweave-blame-tests")
    directory.mkdir(exist_ok=True)
    for blame in (False, True):
        with (directory / f"cancellation-{blame}.log").open("w") as log:
            command = ["./callweave", "--epoll", "--epoll-callback", "blame_dispatch",
                       "--epoll-callback-match", "fd", "--duration", "4", "--epoll-top", "1",
                       "--summary-only", "--format", "json", "--exec", "./test/trace_blame_epoll"]
            if blame:
                command.insert(1, "--blame")
            proc = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=log)
            try:
                fcntl.fcntl(proc.stdout, fcntl.F_SETPIPE_SZ, 4096)
                poll = selectors.DefaultSelector()
                poll.register(proc.stdout, selectors.EVENT_READ)
                prefix = bytearray()
                deadline = time.monotonic() + 10
                marker = b'"type":"callback_blame"' if blame else b'"type":"epoll_summary"'
                while marker not in prefix and time.monotonic() < deadline:
                    if poll.select(0.1):
                        piece = os.read(proc.stdout.fileno(), 64)
                        if not piece:
                            break
                        prefix.extend(piece)
                poll.close()
                assert marker in prefix, prefix[-500:]
                time.sleep(0.15)
                # Target has exited; a signal during finalization forces exit.
                interrupt(proc, False)
                assert proc.returncode >= 0, "should clean up, not die from a signal"
            finally:
                finish(proc)
                proc.stdout.close()
        print("PASS actual CLI paused JSON, blame=" + str(blame), flush=True)

    with tempfile.TemporaryDirectory(prefix="callweave-report-pipe-") as directory:
        fifo = Path(directory) / "report.html"
        os.mkfifo(fifo)
        reader = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
        fcntl.fcntl(reader, fcntl.F_SETPIPE_SZ, 4096)
        command = ["./callweave", "--epoll", "--blame", "--epoll-callback", "blame_dispatch",
                   "--epoll-callback-match", "fd", "--duration", "4", "--epoll-top", "1",
                   "--summary-only", "--report", str(fifo),
                   "--exec", "./test/trace_blame_epoll"]
        with open(os.devnull, "wb") as sink:
            proc = subprocess.Popen(command, stdout=sink, stderr=sink)
            try:
                # Runtime HTML is emitted during finalization, after the target
                # exits. Wait for bytes without consuming the 4 KiB pipe.
                poll = selectors.DefaultSelector()
                poll.register(reader, selectors.EVENT_READ)
                assert poll.select(10), "report output did not start"
                poll.close()
                time.sleep(0.15)
                interrupt(proc, False)
                assert proc.returncode >= 0
            finally:
                finish(proc)
                os.close(reader)
    print("PASS actual CLI paused HTML FIFO during finalization", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--live", action="store_true")
    args = parser.parse_args()
    unit_checks()
    if args.live:
        live_checks()
