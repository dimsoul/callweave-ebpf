#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Root-only CQE-to-callback age and transport-pressure regression."""
import json
import os
import re
import signal
import subprocess
import time
from test_flight import root, inspect


def stop(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGCONT)
        proc.terminate()
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            proc.kill()
    proc.wait(timeout=3)


def run(name, fixture, expected, *, after=0, callback=True, flight=True, pressure=False):
    name = 'io-callback-' + name
    target_log = root / (name + '-target.log')
    trace_log = root / (name + '.log')
    with target_log.open('w') as out, trace_log.open('w') as log:
        target = subprocess.Popen(['./test/trace_io_uring_test', fixture], stdout=out, stderr=out)
        tracer = None
        try:
            command = ['./callweave', '--io-uring', '-p', str(target.pid), '--duration', '5',
                       '--io-top', '1', '--output', str(root / (name + '.jsonl')),
                       '--report', str(root / (name + '.html'))]
            if flight:
                command += ['--flight-recorder', '--trigger-age-ms', '200', '--history-sec', '1',
                            '--after-trigger-sec', str(after), '--flight-memory-mb', '1']
            else:
                command += ['--format', 'json']
            if callback:
                command += ['--io-callback', 'process_io_completion', '--io-callback-arg', '1']
            tracer = subprocess.Popen(command, stdout=log, stderr=log)
            if pressure:
                deadline = time.monotonic() + 1.8
                while 'Flight recorder armed:' not in trace_log.read_text():
                    assert tracer.poll() is None and time.monotonic() < deadline, trace_log.read_text()
                    time.sleep(.02)
                tracer.send_signal(signal.SIGSTOP)
                deadline = time.monotonic() + 12
                while 'callback fixture ready:' not in target_log.read_text():
                    assert target.poll() is None and time.monotonic() < deadline, target_log.read_text()
                    time.sleep(.05)
                tracer.send_signal(signal.SIGCONT)
            assert tracer.wait(timeout=20) == 0, trace_log.read_text()[-4000:]
            records = [json.loads(line) for line in (root / (name + '.jsonl')).read_text().splitlines()]
            html = (root / (name + '.html')).read_text()
            if flight:
                meta, records, chains = inspect(name)
                assert meta['triggered'] == expected, meta
                if expected:
                    e = meta['age_evidence']
                    assert e['state'] == 7 and e['key'] == '0x00000000c011beef', e
                    assert e['global_tid'] == 0 and e['result'] == 0 and e['opcode'] == 0, e
                    assert 200000000 <= e['age_ns'] < 1200000000, e
                    assert meta['trigger_mode'] == 'unfinished_age' and meta['post_window_complete'], meta
            else:
                chains = json.loads(re.search(r'const chains=(\[.*?\]);\s*const diagnosticReport', html, re.S)[1])
            opened = [r for r in records if r.get('status') == 'open_at_stop']
            if fixture == '--callback-pending' and callback:
                assert len(opened) == 1 and opened[0]['state'] == 7, opened
                assert len([c for c in chains if c.get('state') == 7]) == 1
                h = opened[0]['hops'][0]
                assert h['work_ns'] == 0 and h['queue_ns'] == opened[0]['open_age_ns']
                assert h['tid'] == 0 and h['target_tid'] == 0
                assert 'process_io_completion' in h['target']
            else:
                assert not opened, opened
            summary, = [r for r in records if r['type'] == 'io_uring_summary']
            if fixture in ('--callback-fast', '--callback-recover'):
                assert summary['callback_matched'] == 1 and not summary['callback_unmatched'], summary
                if fixture == '--callback-recover':
                    assert any(r['type'] == 'io_uring_callback' for r in records)
            if pressure:
                assert summary['callback_matched'] == 40000, summary
                assert summary['callback_dropped'] > 0, 'test did not fill the callback ring'
                assert not summary['callback_unmatched'], summary
                print(f"PASS callback ring pressure: {summary['callback_dropped']} details dropped, no phantom pending callback", flush=True)
            print(f'PASS {name}: trigger={expected}, open={len(opened)}', flush=True)
        finally:
            if tracer: stop(tracer)
            stop(target)


if __name__ == '__main__':
    assert os.geteuid() == 0, 'root required'
    root.mkdir(exist_ok=True)
    run('pending', '--callback-pending', True)
    run('recover', '--callback-recover', True, after=1)
    run('fast', '--callback-fast', False)
    run('disabled', '--callback-pending', False, callback=False)
    run('snapshot', '--callback-pending', False, flight=False)
    run('pressure', '--callback-burst', False, pressure=True)
