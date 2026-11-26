<!-- SPDX-License-Identifier: MIT -->

# Callback blame: who occupied the event loop?

[Documentation index](../README.md) · [Report guide](../output/reports.md)

`--blame` connects a slow callback invocation to other, already-ready callbacks
that waited on the **same native thread**. It supports the epoll callback probe,
the libuv `uv_poll_t` adapter, and the libevent I/O callback adapter. This is a
source-build feature; previously published binaries may not include it.

It answers a different question from a slow-function ranking: not only “A ran
for 50 ms”, but “A occupied this event-loop thread while B and C were waiting”.
It does not yet attribute generic async worker-pool contention, io_uring callback
delivery, or callbacks without an epoll-ready match.

In [flight-recorder mode](flight-recorder.md#automatic-incident-attribution),
supported callback captures enable Blame automatically, without another flag.
That mode analyzes retained incident details plus stop-time open observations,
not the entire session. Ordinary `--blame` retains its completed-callback scope.

## Reproduce a blocker and its victims

Build with the usual dependencies; the libevent/libuv test binaries additionally
require their development packages. Reports below go in the current directory.

```sh
make -j2

sudo ./callweave --libevent --blame --duration 4 --epoll-top 1 \
  --report ./callweave-blame-libevent.html \
  --exec ./test/trace_blame_libevent
```

Open **Blame** in the HTML. Select an invocation of `slow_callback`: it occupies
the event-loop thread for about 50 ms and normally delays two `fast_callback`
invocations. FD and invocation ID distinguish victims that share a function.
The diagram uses complete, wrapping function names, not fictional thread lanes.
Blame is **capture-wide**, independent of the operation selector above the tabs.

Control: remove the 50 ms work, keeping the same FDs and dispatch path:

```sh
sudo ./callweave --libevent --blame --duration 4 --epoll-top 1 \
  --report ./callweave-blame-libevent-fast.html \
  --exec ./test/trace_blame_libevent -- --fast
```

Equivalent tests for libuv and explicit epoll callbacks:

```sh
sudo ./callweave --libuv --blame --duration 4 --epoll-top 1 \
  --report ./callweave-blame-libuv.html \
  --exec ./test/trace_blame_libuv

sudo ./callweave --epoll --blame --duration 4 --epoll-top 1 \
  --epoll-callback blame_dispatch --epoll-callback-match fd \
  --report ./callweave-blame-epoll.html \
  --exec ./test/trace_blame_epoll
```

For an existing application:

```sh
sudo ./callweave -p PID --libevent --blame --duration 15 \
  --format json --output ./callback-blame.jsonl \
  --report ./callback-blame.html
```

The terminal prints the five highest-impact **invocations**, their execution
times, victim counts, and up to three named victims each. These are not merged
function totals. The HTML selector includes all retained blockers.

## Evidence and numbers

For blocker A and victim B, using BPF monotonic timestamps:

```text
A execution = [A.entry, A.exit)
B dispatch wait = [B.ready, B.entry)
overlap = max(0, min(A.exit, B.entry) - max(A.entry, B.ready))
```

An edge requires the same **global PID and TID** and positive overlap. Ring
delivery order, rounded report timestamps, and function names do not determine
the match. Different threads are never blamed merely for concurrent execution.

| Field | Meaning |
| --- | --- |
| Execution | Observed callback entry→exit wall time, including blocking/scheduling delays; not CPU time |
| Victims | Other callback invocations with positive dispatch-wait overlap |
| Summed overlap / impact | Sum of those victim overlaps |
| Amplification | Summed overlap ÷ blocker execution; two victims waiting for 50 ms during one 50 ms callback gives about 2× |
| Explained wait | Dispatch-wait overlap assigned to retained, non-overlapping callback execution |
| Unexplained wait | Remaining observed dispatch wait; not automatically scheduler or framework overhead |

This identifies an **observed thread occupier**, not a counterfactual performance
guarantee. It does not establish why the blocker was slow, or that removing it
would save exactly the same time. Use its execution/lock diagnostics and a
controlled rerun. “Amplification” can exceed 1× because several victims wait
simultaneously; it is neither CPU utilization nor predicted speedup.

## Coverage and conservative exclusions

- Ordinary `--blame` uses **ready-matched callbacks with both entry and exit observed**.
  Flight-recorder Blame additionally uses matched running frames and validated
  ready-only FDs at stop. Running execution and pending dispatch end at the
  observation cutoff, not a fabricated exit or entry. Those durations are lower
  bounds, clipped to the incident window. Timers without an I/O-ready
  match, unprobed callbacks, worker functions and pre-readiness time are outside
  scope. Empty results do not establish that no callback blocked the loop.
- `ready` is the epoll return observed by the tracer, not the instant a kernel
  resource first became ready. Repeated polling may replace the retained ready
  boundary. For example, libevent priority processing can poll again between
  callback groups. Delays before that latest boundary are not recovered here.
- Native adapter discovery can miss early callback invocations. Starting with
  `--exec` captures registration earlier but does not eliminate the dynamic
  attachment window. Zero ring drops does **not** guarantee complete coverage.
- Nested, reentrant, or crossing execution intervals on the same thread are
  excluded as blockers, on **both** sides of the overlap. No parent/child double
  counting or invented exclusive execution is performed. Their wait may still
  overlap an independent earlier callback. Duplicate records are discarded.
- The collector retains the first **4,096 callback invocations**, separately
  from the 2,048-operation lifecycle report. It stores up to **32,768 edges**;
  aggregate totals still include every eligible overlap among retained samples.
  At the edge limit, higher-impact blockers receive priority, with at least one
  evidence edge reserved for every blocker; lower-ranked details may be partial.
  HTML displays up to 50 victim edges for the selected blocker. Omitted records,
  edges, invalid timestamps, nested exclusions, unmatched probes, depth overflow,
  and ring drops are reported. Totals describe retained evidence, not all traffic.
- `--blame` emits every matched callback return to userspace regardless of
  `--live`, `--summary-only`, or `--min-epoll-callback-us`. Those settings still
  govern normal callback detail display/lifecycle retention, not Blame input.
  This adds per-event traffic and bounded userspace storage/analysis overhead.
  For busy applications use a short `--duration` and inspect coverage counters.

## JSON and tests

`--format json` adds one final `type: "callback_blame"`, `version: 2` record,
even with no HTML or in summary-only mode. It contains the same analysis embedded
in HTML: `callbacks`, `edges`, totals and coverage. Callback IDs are zero-based
in JSON, one-based in the display. `ready_ns`, `start_ns`, and `end_ns` are decimal
**strings** to preserve exact nanoseconds beyond JavaScript's 53-bit integer
range; durations remain numbers. Display `pid/tid` are tracer-namespace IDs;
`global_pid/global_tid` are the host IDs used for correlation.

Version 2 adds `incident`, analysis `window_start_ns`/`window_end_ns`, history
loss and snapshot coverage counters, and per-observation `state` (`complete`,
`return_pending`, or `entry_pending`). Unobserved `end_ns`/`start_ns` remain
`"0"`; `observed_until_ns` is a separate cutoff. `wait_from_ns`/`wait_until_ns`
and `exec_from_ns`/`exec_until_ns` are the actual clipped analysis boundaries;
`duration_ns` and `wait_ns` use those boundaries. Ready-only observations have
zero execution and cannot be blockers. `callbacks`, `affected_callbacks` and
`victims` retain their JSON field names for compatibility, but in incident mode
can include ready-only FD observations, not confirmed callback invocations.
HTML reports show this distinction, uncovered wait, and expandable exact
function/thread/timestamp evidence. Missing overlaps never prove absence of
contention or identify the residual time as scheduler overhead.

```sh
mkdir -p ./callweave-blame-tests
./test/trace_blame_unit ./callweave-blame-tests/unit.html
python3 test/test_callback_blame_ndebug.py
python3 test/test_output_stream.py
sudo python3 test/test_callback_blame.py
sudo python3 test/test_output_stream.py --live
node test/test_report_ui.js ./callweave-blame-tests
```

Unit tests cover overlap arithmetic, event delivery order, thread/process
isolation, duplicate/invalid samples, reentrancy exclusion, and capacity limits
(including a late high-impact blocker after the edge budget would fill).
The NDEBUG build verifies that fixture operations and checks remain active.
Output tests cover stalled/slow/closed consumers, inherited pipe flags, sockets,
FIFOs, and Ctrl+C during real CLI JSON finalization with and without Blame.
Live tests compare the slow and fast workloads on all three backends and verify
that high detail thresholds do not remove short victims from analysis. The Node
test checks report scripting and selector changes; it is not a browser layout
or screenshot test.
