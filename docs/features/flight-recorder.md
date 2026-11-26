<!-- SPDX-License-Identifier: MIT -->

# Triggered flight recorder

[Documentation index](../README.md) · [Project README](../../README.md)

For an intermittent latency spike, keep a bounded recent history in memory
instead of continuously writing every event. The first completed operation
whose measured latency reaches its threshold, or observed unfinished stage
whose age reaches its threshold, triggers a short post-event
capture. Callweave then stops and exports the retained window using the usual
JSON and Sequence/Waterfall/Details HTML views.

This is a userspace retention and deferred-export mode, **not a new low-overhead
BPF sampling scheme or a validated production daemon**. Probes still collect
unfiltered details and transfer them to userspace. Measure overhead for your
workload before leaving it running. The raw-event buffer has a hard budget;
BPF maps, runtime registries, resource/symbol caches, and report construction
have their own existing limits and are not included in that budget.

## One-command reproducible incident

Build from source, then run in the repository directory:

```sh
make
sudo ./callweave --config examples/flight-recorder.yaml \
  --flight-recorder --trigger-latency-ms 20 \
  --history-sec 1 --after-trigger-sec 1 --flight-memory-mb 16 \
  --duration 10 \
  --output ./flight-incident.jsonl --report ./flight-incident.html \
  --exec ./test/trace_flight_test
```

The fixture submits normal requests, executes one approximately 80 ms worker
call, then recovers. The report should contain normal chains before and after
that slow chain. No second terminal or manual stop is needed. `--duration 10`
is a safety limit if no threshold is reached; the recorder normally stops
earlier after its one-second post-trigger window.

To test the no-trigger path, append `-- --fast` to the command. It stops when
the target exits and labels the exported window **stopped without trigger**.
The fixture also supports `-- --burst` to exercise a busy buffer. With a small
memory budget, post-trigger drops are expected and reported.

## Event-loop example

The optional fixture needs `libevent-dev` at build time:

```sh
sudo ./callweave --libevent --flight-recorder \
  --trigger-latency-ms 20 --history-sec 5 --after-trigger-sec 1 \
  --duration 10 --epoll-top 1 \
  --output ./flight-libevent.jsonl --report ./flight-libevent.html \
  --exec ./test/trace_blame_libevent
```

For an already-running application, replace the `--exec ...` portion with
`-p PID`. Standalone io_uring currently uses `-p PID`, not the `--exec` launcher.
Its existing `--io-callback FUNCTION --io-callback-arg N` options also work.

## Trigger semantics

| Mode / observed record | Compared against `--trigger-latency-ms` |
| --- | --- |
| Generic async completed chain | Sum of observed hop queue and work durations; truncated chains do not trigger |
| epoll/libuv/libevent completed callback | Readiness-to-entry delay plus callback execution |
| Consumed epoll I/O dispatch | Readiness-to-first-I/O delay |
| io_uring CQE | SQE-to-that-CQE duration, including intermediate multishot CQEs |
| io_uring user callback entry | CQE-to-callback-entry delay |

An epoll wait by itself **never triggers**: a long wait can be healthy idle
time. io_uring timeout requests do participate, so a deliberately long
`TIMEOUT` can trigger; reaching the threshold is not a declaration of failure.
All enabled eligible event kinds share the threshold, and the first observed
match wins. There is no re-arm or multi-incident mode in this version.

### Unfinished-operation age triggers

`--trigger-age-ms MS` works without a completion event. It may be used alone
or with `--trigger-latency-ms`; the first observed match wins. It measures the
**current stage**, not total chain age:

| Observed unfinished state | Age starts at |
| --- | --- |
| Generic async target entry pending (state 1) | That hop's source observation |
| Intermediate or final target return pending (state 2) | Target function entry |
| io_uring final CQE pending (state 3) | Original SQE submission |
| epoll/libuv/libevent callback entry pending (state 4) | Observed ready event |
| Matched callback return pending (state 5) | Callback entry |
| epoll I/O dispatch pending, without callback tracing (state 6) | Observed ready event |
| io_uring application callback entry pending (state 7; requires `--io-callback`) | Most recent correlated CQE observation |

For example, reproduce a worker that has entered but does not return:

```sh
sudo ./callweave --config examples/unfinished.yaml \
  --flight-recorder --trigger-age-ms 200 \
  --history-sec 1 --after-trigger-sec 1 --duration 8 \
  --output ./flight-unfinished.jsonl --report ./flight-unfinished.html \
  --exec ./test/trace_unfinished_test -- worker-return
```

Replace `worker-return` with `target-entry`, `final-entry`, or `final-return`
to test other async stages. Use `worker-recover` to return after about 700 ms:
the trigger evidence remains, but that recovered request is not open at stop.

Native callback example (optional `libevent-dev` fixture):

```sh
sudo ./callweave --libevent --flight-recorder --trigger-age-ms 200 \
  --after-trigger-sec 0 --duration 8 --epoll-top 1 \
  --output ./flight-callback.jsonl --report ./flight-callback.html \
  --exec ./test/trace_blame_libevent -- --age-hold
```

Use `--libuv` with `trace_blame_libuv` for the same test on libuv. The fixture
holds one callback for 700 ms; the tracer should trigger before it returns.

The userspace scanner checks existing BPF maps at most every 250 ms, also
during busy event drains. Each scan examines at most 256 keys per map and
continues from its cursor on the next scan. Large maps, churn, scheduling,
transport handling and runtime attachment can delay detection; the threshold
is **not a hard timeout guarantee**. Eligible candidates are read twice before
triggering to reject disappearance, changed identity/start time and stage
transitions. Ready candidates must also match their current batch and FD
generations. This reduces races, but is not an atomic kernel snapshot.

Only observed, correlated map state is covered. Unresolved FDs, missed native
callback registration, lost/evicted entries, and activity before attach can
leave gaps. A ready FD not handled by the selected callback may also qualify:
"callback entry pending" means entry was not observed, not that the configured
callback was necessarily responsible for that FD. Long intentional TIMEOUT
and multishot io_uring requests can trigger while behaving correctly; multishot
age remains measured from original submission until final CQE. With
`--io-callback`, CQE-to-user-callback age is scanned separately, starting at
the most recent completion stored for that process and `user_data`. This is
not a per-CQE queue: repeated/multishot completions or reused `user_data`
overwrite the previous context, including across rings in the same process.
Use unique outstanding callback keys and configure a callback that consumes
those keys; intentionally unhandled CQEs can otherwise trigger legitimately.
No callback thread or callback execution time is inferred before entry.
A long epoll wait
without a ready event still never triggers. Pending-count and poll-gap
triggers are not implemented.

## Options and retention

| Option | Default / range |
| --- | --- |
| `--flight-recorder` | Enable; requires a supported capture mode and `--output` or `--report` |
| `--trigger-latency-ms MS` | Completed-observation threshold; integer 1–4,294,967,295 ms |
| `--trigger-age-ms MS` | Unfinished-stage threshold; same range; at least one trigger option is required |
| `--history-sec SEC` | 5; integer 1–3600 |
| `--after-trigger-sec SEC` | 2; integer 0–60; zero stops after observing the trigger |
| `--flight-memory-mb MB` | 16 MiB; integer 1–256; raw records plus their bookkeeping |
| `--duration SEC` | Optional overall safety limit, not a post-trigger duration |

The mode implies JSON detail output and unfiltered event-loop collection.
`--format json` and `--verbose` may be written explicitly but are unnecessary.
Without `--output`, retained JSON goes to stdout at stop (including when only
`--report` is specified). Status messages go to stderr.

`--live`, `--summary-only`, slow-detail filters, `--io-errors-only`,
and `--max-events` are rejected. A config file's filters also count:
use an unfiltered config such as the example above. Filtering the fast context
away would defeat the recorder's purpose. Native API registration and FD
learning remain active while details are buffered; symbol/report processing
is deferred until export.

### Automatic incident attribution

With `--libuv`, `--libevent`, or `--epoll --epoll-callback`, the recorder now
automatically enables **Blame**. Explicit `--blame` is also accepted. Generic
async, bare epoll I/O dispatch, and io_uring do not acquire callback attribution.

The analyzer replays only retained callback details and adds frozen stop-time
observations: matched callbacks still running, and still-ready FDs whose callback
entry has not been observed. It does not collect a separate capture-wide callback
history. Running calls have no invented return; ready-only FDs have no inferred
callback function or execution. The observed polling thread is used for ready
FDs, so an overlap does not prove that the FD was intended for that callback
or could not have been handed off to another thread.

Analysis uses kernel event timestamps, clipped to `[max(capture start, trigger
receipt time - history), capture stop]`. Without a trigger the anchor is capture
stop. This event-time range is distinct from raw receipt-time retention. A long
operation's earlier portions can therefore appear in Sequence but be excluded
from Blame. Evicted/missing evidence remains unexplained; the analyzer does not
reconstruct callbacks that were dropped from the window.

Open occupiers and pending FDs get retention priority before completed callbacks
are replayed. The separate analysis budget is 4,096 observations and 32,768 edges;
each of the two frozen-map scans examines at most 4,096 keys. Omissions and scan
budget hits are reported. Current ready batch, process/thread IDs and FD/epoll
generations must match before a pending FD is attributed. Running frames remain
valid even if the callback has closed its FD. Nested/reentrant execution is
conservatively excluded as before. Kernel drop counters still cover the full
capture, whereas overlap totals describe the incident window only.

Reproduce a callback still occupying the loop while two other FDs wait:

```sh
sudo ./callweave --libevent --flight-recorder --trigger-age-ms 200 \
  --history-sec 1 --after-trigger-sec 0 --duration 6 --epoll-top 1 \
  --output ./flight-blame.jsonl --report ./flight-blame.html \
  --exec ./test/trace_blame_libevent -- --age-blame
```

Open **Blame** and select `slow_callback`. Execution is marked **at least**;
waiting FDs are explicitly labeled **callback entry unobserved**. Expand
**Inspect function, thread and timestamps** for exact boundaries. Set
`--after-trigger-sec 1` to allow recovery and compare completed evidence.
See [Callback blame](callback-blame.md) for formulas and limits.

Retention uses **userspace monotonic receipt time**, not wall time or exact
kernel occurrence order across ring buffers. Before triggering, records older
than the history window are discarded, including during quiet periods. If the
memory budget or 65,536-record limit is reached first, the oldest records are
evicted; five seconds is therefore an upper time bound, not a promised amount
of history. A long completed operation can carry a chain beginning before that
window, because its completion record was received inside it.

The final window ends at capture gate closure, before probe detach and report
generation. Already queued transport drained during finalization is stamped
at that cutoff; detach/export time does not expire the last retained history.

On triggering, the existing history and trigger record/evidence are preserved. New
post-trigger records use only remaining capacity; when full they are dropped
and counted, not allowed to evict the trigger. Memory allocation failure stops
with an error. Receipt after the post-trigger deadline is not retained. Idle
polling checks deadlines about every 250 ms, while busy event drains also check
them. Detach and export can take additional time.

## Reading the incident report

The first JSON record has `type: "flight_recorder"`. HTML embeds the same
metadata and shows an incident banner:

- `triggered`, `trigger_kind`, `trigger_latency_ns`: whether and what fired;
  the last field is observed age for an age trigger;
- `trigger_mode`: `completed_latency`, `unfinished_age`, or `none` (schema v2);
- `threshold_ns`, `age_threshold_ns`: configured thresholds, zero means disabled;
- `trigger_retained`: whether the triggering raw detail or fixed-size age
  evidence was saved;
- `age_evidence`: state, stage start/observation/age, correlation key, hop,
  PID/TID, nesting depth, FD generation and callback address when known;
  io_uring evidence also includes ring context and opcode. Zero IDs/addresses
  mean unavailable; generic running frames only expose host/global IDs.
  Keys and addresses use hex strings to avoid JavaScript integer precision loss;
- `age_scanned`, `age_scan_errors`, `age_scan_budget_hits`: live-scan coverage
  diagnostics (keys can be counted again on later scans, not unique requests);
- `post_window_complete`: false if target exit, duration limit, or Ctrl+C
  ended the capture before the requested post-trigger deadline;
- `seen`, `retained`: eligible records received and currently retained;
- `age_evicted`: normal history expiration before trigger;
- `capacity_evicted`: old records replaced before trigger due to capacity;
- `dropped`: records not retained due to capacity (typically post-trigger);
- `peak_bytes`, `capacity_bytes`: raw-buffer usage versus budget;
- `*_received_ns`, `trigger_event_ns`, `started_ns`, `stopped_ns`: monotonic
  timestamps, not Unix timestamps. Event and receipt clocks have different
  meanings even though both use the monotonic clock domain.

For age triggers, `trigger_event_ns` is the pending stage's start time, not a
completion timestamp. `age_evidence` is fixed-size metadata, separate from the
raw-event budget and retained count. It survives even if the operation later
recovers. The incident banner shows it even with no completed chains to draw;
it does not fabricate a completion or place a recovered request in open-at-stop.

`trigger_retained` refers to raw/JSON retention, not a guarantee of a selectable
HTML operation. Native-runtime HTML retains at most 2,048 operations, and open
snapshots can replace completed operations at that limit. The incident banner
reports HTML omissions; keep JSON for the full retained detail set. Even one
epoll wait record can expand into several ready-FD operations in HTML.

Four scopes must not be confused:

1. Completed details and their HTML distributions describe the retained window.
2. BPF summaries and queue counters describe the **whole capture session**.
3. Unfinished records describe the BPF stop-time snapshot, not just submissions
   originating inside the retained history.
4. Age-trigger evidence describes the earlier trigger-time observation, even
   if that request subsequently completed. It does not prove a deadlock/hang.

Transport loss is separate from userspace buffer eviction; inspect the usual
subsystem dropped counters. Resource names and symbols are best effort, depend
on available caches/debug information, and can be unavailable after target exit
or library unload. The recorder is RAM-only, not a crash-safe persistent log:
SIGKILL, tracer crash, or forced cancellation can lose the window or leave a
partial output file.

No trigger is not an error: duration expiry, target exit, or the first Ctrl+C
exports the most recent available window. As in normal capture, another Ctrl+C
during finalization cancels export. An empty window after a quiet period is
valid and is explicitly marked as not triggered.

## Tests

```sh
python3 test/test_flight.py
sudo python3 test/test_flight.py --live
sudo python3 test/test_flight_age.py
sudo python3 test/test_flight_io_callback.py
sudo python3 test/test_flight_blame.py
```

The first command runs bounded-buffer and CLI tests without BPF privileges.
The second uses real generic async, epoll, libuv, libevent, and io_uring traces,
including normal/slow/recovery, no-trigger, shortened post-window, burst traffic,
JSON-only/HTML-only, and Ctrl+C. Artifacts go under `./callweave-flight-tests/`.
The third verifies unfinished-age triggers on all supported runtimes, async
intermediate/final stages, healthy no-trigger controls, and recovery after a
trigger. Offline tests also simulate map deletion, key reuse, FD reuse,
clock bounds, read errors, scan throttling and bounded cursor continuation.
The fourth covers CQE-to-callback pending/normal/recovery, disabled callback
tracing, stop-time snapshots and actual callback-ring overflow without false
pending entries. For a two-terminal manual test, see
[the io_uring callback wait example](io-uring.md#unfinished-callback-dispatch).
The last test covers automatic attribution on epoll, libuv and libevent with
normal/slow callbacks, open occupiers, and recovery, including explicit `--blame`.
