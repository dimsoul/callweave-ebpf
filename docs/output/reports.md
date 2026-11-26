<!-- SPDX-License-Identifier: MIT -->

# JSON and HTML output

[Documentation index](../README.md) · [Project README](../../README.md)

## Self-contained HTML report

Generate an interactive, self-contained HTML report while retaining the normal
terminal output:

```sh
sudo ./callweave -p 1234 \
  --config examples/thread-pool.yaml \
  --max-events 100 \
  --report ./callweave-report.html
```

All generated-file paths in these examples are relative to the current working
directory, so the reports stay beside the command you ran instead of under
`/tmp`.

The report contains:

- aggregate chain count, average, P95, and maximum latency;
- five switchable views: a time-scaled cross-thread sequence, the existing
  causal waterfall, detailed diagnostics/tables, unfinished operations, and
  capture-wide callback blame (enabled with `--blame`);
- a selectable causal waterfall whose rows preserve handoff order;
- queue, on-CPU, blocked, run-queue, and preempted/unknown composition;
- a per-hop comparison chart and raw correlation-key table;
- the longest futex wait and candidate waker for each asynchronous hop;
- final live queue diagnostics collected in BPF, including pending/running
  tasks, peak concurrency, averages, worker count, and a deterministic
  bottleneck assessment;
- exact per-hop latency distributions calculated from completed chains.

## Stopping blocked output

The first Ctrl+C requests capture stop and normal finalization. Another Ctrl+C
forces cancellation; if finalization already began (for example, after target
exit or `--duration`), the next Ctrl+C cancels it. Cancellation also wakes output
waiting on a full pipe, FIFO, terminal, or socket, including JSON/HTML export.
Normal backpressure waits for the consumer without discarding bytes. A closed
pipe is reported as an output error rather than killing the tracer with SIGPIPE.

Forced cancellation can leave incomplete JSON lines or HTML; rerun to obtain a
complete report. An output FIFO needs an already-open reader, otherwise opening
it fails promptly. Ordinary filesystem writes still follow kernel I/O semantics:
this does not promise interruption of uninterruptible disk or filesystem I/O.

## Triggered incident windows

For intermittent spikes, [flight recorder mode](../features/flight-recorder.md)
buffers a bounded recent window and exports it at stop. Its JSON metadata and
HTML incident banner distinguish retained details from full-session BPF counters
and stop-time open records. `--trigger-age-ms` can trigger before a request
completes; its `age_evidence` is preserved separately even if it later recovers.
Report generation is deferred; this is not continuous
disk logging or a guarantee of loss-free history.
For epoll callback, libuv and libevent captures, **Blame** is automatically added
to the incident report. It includes clipped completed evidence and stop-time
running/pending observations, with lower bounds and missing coverage explicit.

## Comparing two captures

`callweave diff BASELINE.jsonl CANDIDATE.jsonl --report ./callweave-diff.html`
produces a separate, offline HTML comparison of detailed records. It does not
need root, a live target, or a BPF attachment. Use `--verbose` when collecting
epoll/libuv/libevent JSON for comparison: the default summary has no per-call
samples, and `--live` filters short events. Both runs need matching capture
settings. New `epoll_callback` records include a `runtime` field so similarly
named callbacks from different adapters remain separate.

See [causal diff](../features/causal-diff.md) for supported boundaries, matching
rules, exclusions, and a complete two-run example. This static report has no
external scripts or network requests; it is not an extra tab in a single-run
Sequence report.

## Callback blame

With `--blame`, epoll/libuv/libevent callback captures include an independent
**Blame** view and a final `callback_blame` JSON record. Unlike Sequence, this
view compares multiple callback invocations from the capture to identify
same-thread execution overlapping another callback's ready-to-entry wait.
It retains nanosecond boundaries, displays named victims, and keeps missing
evidence unexplained. See [scope, formulas, limits, and testing](../features/callback-blame.md).
In flight-recorder mode this analysis is incident-scoped, not capture-wide.
Execution still in progress is labeled **at least**, and ready-only FDs do not
receive an invented callback identity. Expand **Inspect function, thread and
timestamps** to see exact evidence for an occupier or waiting observation.

## Unfinished operations at capture stop

Callweave closes a shared BPF capture gate, detaches probes, then snapshots
correlation maps before terminating an `--exec` child or destroying the BPF
object. Age is measured at the gate closure, excluding probe detach, symbol
resolution, and child shutdown. This preserves operations whose closing
boundary was not observed:

- an async source whose target was not entered;
- an intermediate or final async target whose return was not observed;
- an io_uring SQE for which no final CQE was observed (a multishot request may
  already have produced intermediate CQEs with `IORING_CQE_F_MORE`);
- an epoll ready event for which callback entry was not observed;
- an epoll/libuv/libevent callback that entered but did not return;
- an epoll ready event with no correlated I/O dispatch in standalone mode.

The terminal prints these records under an `Open ... at capture stop` heading.
The HTML selector marks them `OPEN`, selects the oldest open operation by
default, and lists all of them in the **Unfinished** view with the last observed
stage, correlation key, thread, and age. JSON chain records use
`"status":"open_at_stop"`, a numeric `state`, and `open_age_ns`.

| State | Last observed boundary | Age starts at |
| --- | --- | --- |
| 1 | Async source; target entry not observed | Source entry/exit configured for that hop |
| 2 | Async target entry; return not observed | Target entry |
| 3 | io_uring SQE; final CQE not observed | SQE submission |
| 4 | epoll ready; callback entry not observed | Ready event |
| 5 | Callback entry; return not observed | Callback entry |
| 6 | epoll ready; I/O dispatch not observed | Ready event |
| 7 | io_uring CQE; configured application callback entry not observed | Most recent correlated CQE |

Open records are excluded from completed-chain averages, maxima, and percentiles.
Completed-event latency filters do not hide open snapshots, and `--max-events`
does not cap the number of open records exported at stop.
Their Sequence view is an ordered evidence diagram, **not a proportional time
scale**: dashed red lines end at capture stop, never at an invented completion.
Only observed threads receive lanes. An entered function's open wall-clock time
uses `work_kind: 3` (elapsed, scheduler state unknown), not inferred on-CPU time.
Async open snapshots use host/global thread IDs from BPF map keys; JSON records
mark these with `pid_namespace: "global"`. Event-loop records normally use IDs
in the tracer's namespace (`"tracer"`).

`OPEN` describes the tracer's stop-time boundary; it is not automatically a
hang diagnosis. A request may simply have been in flight when `--duration`,
`--max-events`, target exit, or Ctrl+C stopped collection. A large age at a
stable stage, especially when repeated across captures, is stronger evidence
of a real stall.

This is a bounded best-effort snapshot, not an audit of every submitted task:
expired/evicted contexts, map-update failures, missed probes, and events before
attachment cannot be recovered. Callback expectations depend on the configured
or discovered probes. io_uring state 7 requires `--io-callback` and records only
the latest completion per process/`user_data`; it may coexist with state 3
for a still-active multishot request. Its thread IDs remain unavailable until
callback entry; it is dispatch waiting, not kernel execution or callback work.
Standalone I/O syscalls that have already entered but not returned are not covered. Runtime
HTML retains at most 2,048 records and prioritizes open entries at stop; the
terminal reports all retained map entries unless finalization is cancelled.

### Reproducible self-test

```sh
make -j2
sudo ./callweave --config examples/unfinished.yaml \
  --report ./callweave-open-final.html \
  --exec ./test/trace_unfinished_test -- final-return
```

`final-return` holds the final function for 30 seconds; the tracer stops after
two seconds and preserves its open frame. Replace it with `target-entry`,
`worker-return`, or `final-entry` to exercise other boundaries, or `complete`
for a no-open-record control. These synthetic holds do not represent deadlocks.

```sh
sudo ./callweave --epoll --duration 2 \
  --epoll-callback unfinished_callback --epoll-callback-match fd \
  --report ./callweave-open-callback.html \
  --exec ./test/trace_unfinished_test -- callback-return

# All live BPF checks, including a 30-second io_uring TIMEOUT stopped early:
sudo python3 test/test_unfinished.py
# Offline JavaScript/DOM logic checks (no browser or CSS layout validation):
node test/test_report_ui.js ./callweave-unfinished-tests
```

Reports and logs are stored under `./callweave-unfinished-tests/`. Use
`--skip-io-uring` with the Python test only on kernels without io_uring support.
`./test/trace_io_uring_test --pending` can also be run in one terminal, with
`sudo ./callweave -p PID --io-uring --duration 5 --report ./callweave-open-io.html`
in a second terminal before its timeout completes.

The same report surface also accepts standalone runtime modes:

```sh
sudo ./callweave -p PID --io-uring \
  --io-callback process_io_completion \
  --report ./callweave-io-uring.html

sudo ./callweave --epoll --duration 10 \
  --report ./callweave-epoll.html \
  --exec ./test/trace_epoll_test -- 100 --slow-callback --data-ptr

sudo ./callweave --libuv --duration 16 \
  --report ./callweave-libuv.html \
  --exec ./test/trace_libuv_test -- 8

sudo ./callweave --libevent --duration 12 \
  --report ./callweave-libevent.html \
  --exec ./test/trace_libevent_test -- \
  --startup-delay 0 --iterations 80 --lock-contention
```

Runtime reports normalize only evidence that the tracer actually observed:

- io_uring: SQE submission, kernel queue/in-flight phases, CQE completion, and
  the optional CQE-to-callback handoff; zero-duration queue phases are omitted;
- epoll: wait/ready followed by callback when configured, otherwise the first
  correlated I/O dispatch;
- libuv and libevent: wake or epoll-ready evidence followed by the automatically
  discovered native callback and its execution time.

The report retains at most 2,048 captured operations so a high-rate trace does
not create an unbounded browser document. Use the existing latency thresholds,
`--duration`, or `--max-events` to focus a long-running workload.

No JavaScript libraries, fonts, or network requests are required. Open the
generated file directly in a browser. In the Sequence view, time runs from top
to bottom: a high-contrast violet connector and filled wait band show queue time
between a source and its target thread, while a blue activation shows work time
in the target. Vertical order follows elapsed time, while phase spacing uses a
compressed scale so short waits and callbacks remain legible beside much longer
work. Exact durations remain attached to every phase. Scheduler-state colors within
the Waterfall work segment show aggregate composition; they do not claim that
those states occurred in that exact visual order.

epoll, libuv, and libevent reports use an event-loop-specific Sequence view
instead of the generic cross-thread layout. Only observed threads receive
lanes: epoll waiting, readiness dispatch, and callback or I/O execution remain
vertical phases on the event-loop thread. A producer lane appears only when a
real cross-thread wake was observed. A gray phase is time blocked waiting for
readiness, violet is an observed wake-to-ready or ready-to-function delay, and blue is callback or I/O
execution. This prevents an ordinary same-thread event-loop cycle from being
misrepresented as a pair of thread handoffs.

For libevent, the violet phase is explicitly labeled `pre-callback dispatch`
and the selected-delay card is named `Selected pre-callback`. Event-loop lane
headers and phase labels retain the resolved callback function name; hovering
SVG text reveals the complete value when a constrained layout abbreviates it.


## JSON Lines

For automation or custom visualization, emit one completed asynchronous chain
per line as JSON:

```sh
sudo ./callweave -p 1234 \
  --config examples/thread-pool.yaml \
  --format json \
  --output trace.json \
  --report ./callweave-report.html
```

Without `--output`, JSON Lines are written to standard output and tracer status
is written to standard error. HTML `--report` supports async, epoll, libuv,
libevent, and io_uring modes. JSON Lines supports the same modes for automation.

Async output uses `type: "chain"` for completed and stop-time open chains and appends one
`type: "queue_diagnostics"` record on exit. Event-loop output uses
`epoll_callback` records plus an `epoll_summary`; runtime modes append their
own summary record. All runtime modes also append open `type: "chain"` records
at stop, even for JSON-only captures without `--report`.
Automatically discovered libuv and libevent callbacks use
their ELF symbol when one is available (for example, `poll_callback` or
`bufferevent_read_callback`). If no usable symbol exists, the stable fallback
is `callback@0xADDRESS`. Explicit epoll and io_uring callback names remain as
configured. HTML lifecycle views combine the runtime role and implementation,
for example `libevent_callback (bufferevent_read_callback)`, while Callback
JSON includes the unwrapped resolved `callback` label, the raw
`callback_address`, and a nullable `futex` object with the
wait count, total wait time, longest wait, futex address, candidate waker, and
waker stack ID. Resource callback summaries retain aggregate futex totals and
the futex data from the invocation that established maximum callback duration.
