#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Incident attribution across three real backends. Run as root from repo root."""
import json
import os
import re
import signal
import subprocess
import time
from test_flight import root, inspect


def capture(runtime, scenario):
    name = 'blame-' + runtime + '-' + scenario
    cmd = ['./callweave', '--' + runtime, '--flight-recorder', '--history-sec', '1',
           '--after-trigger-sec', '0' if scenario == 'open' else '1',
           '--duration', '6', '--epoll-top', '1',
           '--output', str(root / (name + '.jsonl')), '--report', str(root / (name + '.html'))]
    cmd += ['--trigger-age-ms', '200'] if scenario in ('open', 'recovery') else [
        '--trigger-latency-ms', '10000' if scenario == 'fast' else '20']
    if runtime == 'epoll':
        cmd += ['--epoll-callback', 'blame_dispatch', '--epoll-callback-match', 'fd']
    if scenario == 'recovery':
        cmd += ['--blame']  # Explicit combination works too; others are automatic.
    cmd += ['--exec', './test/trace_blame_' + runtime]
    if scenario in ('open', 'recovery'): cmd += ['--', '--age-blame']
    if scenario == 'fast': cmd += ['--', '--fast']
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=20)
    (root / (name + '.log')).write_text(result.stdout + result.stderr)
    assert result.returncode == 0, (name, result.stderr[-5000:])
    meta, records, _ = inspect(name)
    b, = [r for r in records if r['type'] == 'callback_blame']
    assert b['incident'] and b['version'] == 2 and b['kernel_counters_available'], b
    assert b['explained_ns'] <= b['wait_ns']
    assert not b['history_dropped'] and not b['omitted'] and not b['snapshot_budget_hits'], b
    cs = b['callbacks']
    for c in cs:
        assert c['explained_ns'] <= c['wait_ns']
        if c['state'] == 'entry_pending':
            assert c['start_ns'] == c['end_ns'] == '0' and c['duration_ns'] == 0
        if c['state'] == 'return_pending':
            assert c['end_ns'] == '0' and int(c['observed_until_ns']) == int(b['window_end_ns'])
    for edge in b['edges']:
        a, v = cs[edge['blocker']], cs[edge['victim']]
        assert (a['global_pid'], a['global_tid']) == (v['global_pid'], v['global_tid'])
        assert edge['overlap_ns'] == max(0, min(int(a['exec_until_ns']), int(v['wait_until_ns'])) -
                                            max(int(a['exec_from_ns']), int(v['wait_from_ns'])))
    assert meta['triggered'] == (scenario != 'fast'), meta
    if scenario == 'open':
        assert any(c['state'] == 'return_pending' and c['impact_ns'] > 100000000 for c in cs), b
        assert any(c['state'] == 'entry_pending' and c['explained_ns'] > 100000000 for c in cs), b
    elif scenario != 'fast':
        assert any(c['state'] == 'complete' and c['impact_ns'] > 50000000 for c in cs), b
    html = (root / (name + '.html')).read_text()
    assert json.loads(re.search(r'const blameReport=(.*?);\n', html)[1]) == b
    print(f'PASS {name}: {len(cs)} observations, overlap={b["explained_ns"]/1e6:.3f}ms', flush=True)
    return b


def interrupted():
    name = 'blame-interrupt'
    logpath = root / (name + '.log')
    cmd = ['./callweave', '--epoll', '--epoll-callback', 'blame_dispatch',
           '--epoll-callback-match', 'fd', '--flight-recorder', '--trigger-age-ms', '10000',
           '--history-sec', '1', '--duration', '10', '--epoll-top', '1',
           '--output', str(root / (name + '.jsonl')), '--report', str(root / (name + '.html')),
           '--exec', './test/trace_blame_epoll', '--', '--age-blame']
    with logpath.open('w') as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 10
            while 'Flight recorder armed:' not in logpath.read_text():
                assert proc.poll() is None and time.monotonic() < deadline, logpath.read_text()
                time.sleep(0.05)
            time.sleep(0.95)
            proc.send_signal(signal.SIGINT)
            assert proc.wait(timeout=8) == 0, logpath.read_text()
        finally:
            if proc.poll() is None: proc.kill()
            proc.wait(timeout=3)
    meta, records, _ = inspect(name)
    b, = [r for r in records if r['type'] == 'callback_blame']
    assert not meta['triggered'] and b['incident']
    assert b['explained_ns'] <= b['wait_ns']
    print('PASS incident Ctrl+C: valid untriggered attribution export', flush=True)


if __name__ == '__main__':
    assert os.geteuid() == 0, 'run as root'
    root.mkdir(exist_ok=True)
    for runtime in ('epoll', 'libuv', 'libevent'):
        slow = capture(runtime, 'slow')
        fast = capture(runtime, 'fast')
        assert fast['explained_ns'] < slow['explained_ns'] / 5
        capture(runtime, 'open')
        capture(runtime, 'recovery')
    interrupted()
