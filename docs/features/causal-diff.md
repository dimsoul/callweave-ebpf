<!-- SPDX-License-Identifier: MIT -->

# Causal diff: what changed between two runs?

[Documentation index](../README.md) · [Project README](../../README.md)

Compare a known-good capture with a slower capture to find which observed phase
changed: queueing, event-loop dispatch, worker/callback execution, or an
io_uring completion boundary. The diff runs entirely in userspace, offline,
without root, BTF, a running target, or extra runtime dependencies.

This feature is in the source build; do not assume an older release archive
includes the `diff` subcommand.

```sh
./callweave diff ./good.jsonl ./bad.jsonl --report ./callweave-diff.html
./callweave diff ./good.jsonl ./bad.jsonl --format json > ./callweave-diff.json
./callweave diff --help
```

The first file is the baseline. All deltas are **candidate minus baseline**:
positive means longer elapsed time, negative means shorter. HTML and text show
the group means, sample counts, P95, per-stage means, and the largest observed
stage increase. Expandable stage tables retain full function names. JSON uses
nanoseconds; text and HTML use milliseconds.

## Reproduce an event-loop regression

Build Callweave and the optional libevent test fixtures (`libevent-dev` is
required only for the fixture). These commands launch and trace the target;
you do not need a second terminal. Files are written in the current directory.

```sh
make

# Baseline: all three callbacks are short.
sudo ./callweave --libevent --verbose --duration 4 --epoll-top 1 \
  --format json --output ./good.jsonl \
  --exec ./test/trace_blame_libevent -- --fast

# Candidate: one callback occupies the event loop for about 50 ms.
sudo ./callweave --libevent --verbose --duration 4 --epoll-top 1 \
  --format json --output ./bad.jsonl \
  --exec ./test/trace_blame_libevent

./callweave diff ./good.jsonl ./bad.jsonl --report ./callweave-diff.html
```

Expected evidence: `slow_callback` gains execution time, while `fast_callback`
gains ready-to-entry dispatch time. The diff shows where the elapsed time
changed; [callback blame](callback-blame.md) is the complementary single-run
analysis that connects observed occupiers to waiting callbacks.

## Reproduce the post-worker delay

This example requires `libuv1-dev` to build `trace_libuv_work_test`. The same
two-hop configuration measures `submit_work -> work_cb` and
`work_cb(exit) -> after_work_cb`, including libuv handoff breakdown.

```sh
sudo ./callweave --config examples/libuv-work-delay.yaml \
  --min-total-ms 0 --max-events 100 --duration 8 \
  --format json --output ./work-good.jsonl \
  --exec ./test/trace_libuv_work_test -- \
  --startup-delay 0 --iterations 24 --block-loop-ms 0

sudo ./callweave --config examples/libuv-work-delay.yaml \
  --min-total-ms 0 --max-events 100 --duration 8 \
  --format json --output ./work-bad.jsonl \
  --exec ./test/trace_libuv_work_test -- \
  --startup-delay 0 --iterations 24 --block-loop-ms 50

./callweave diff ./work-good.jsonl ./work-bad.jsonl --report ./work-diff.html
```

Place `--min-total-ms 0` **after** `--config` to override this example's slow
chain filter. Otherwise the fast baseline may have no exported chain samples.
The candidate should add roughly 48 ms of event-loop backlog, not 48 ms of
worker execution. Exact values depend on scheduling.

## Matching rules and observed boundaries

Records are grouped by stable function paths and observation kind, not by
PID, TID, FD number, pointer key, or wall-clock timestamp. Requests from
different runs are not paired individually.

| Input record | Group identity | Compared stages |
| --- | --- | --- |
| Generic async `chain` | Ordered hop indices, source/target names, source entry/exit, handoff/work kind | Each hop's queue/handoff and execution; fully observed libuv handoff subphases |
| `epoll_callback` | Runtime and callback name | Ready-to-entry dispatch, entry-to-return execution |
| `io_uring` | Opcode, success or individual negative result, MORE/final boundary | Observed defer delay, io-wq queue, remaining SQE-to-CQE time |
| `io_uring_callback` | Opcode, result class, MORE/final boundary, callback name | SQE-to-CQE request time, CQE-to-callback-entry delay |
| `epoll_wait` | Syscall, timeout setting, ready/timeout/error result class | Wait duration, which may be intentional idle time |
| `epoll_dispatch` | First I/O operation, with consumed `ready-to-I/O` evidence | Ready-to-first-I/O delay; not an exact callback measurement |

Success byte counts are not separate io_uring groups. Different negative
results remain separate, so a different error mix is not silently presented
as a successful-I/O timing regression. An io_uring callback record stops at
callback **entry**; the diff does not invent callback execution time.

Async totals are sums of exported hop `queue_ns + work_ns`, not independently
measured end-to-end spans. The legacy chain-level `duration_ns` can describe
only the final function, so it is not used as the total. Libuv publish, notify,
loop, poll, and dispatch rows are **subsets** of their parent handoff: do not
add them to the total again. They enter the comparison only when all required
boundaries were observed and their durations partition the handoff.

Groups from different record types are independent views of potentially the
same work. **Do not sum request, callback, wait, or I/O groups together.** Native
runtime `chain` representations and exact-callback dispatch records are ignored
where the dedicated records provide the relevant evidence.

Old callback JSON without `runtime` is grouped as
`epoll-family (unspecified)`. Two such old captures can be compared, but an
unspecified group does not automatically match a newly typed runtime group.
Re-capture both runs with the same version for reliable comparison. Unresolved
callback names containing addresses may change under ASLR; use resolved symbols
and review unmatched groups instead of treating them as new regressions.

## Evidence and limitations

- Use the same workload, capture duration, probe configuration, detail filters,
  and adapter coverage. Differences in load mix or instrumentation can change
  group means even without a code regression.
- Export **detailed JSONL**. For epoll/libuv/libevent use `--verbose`; default
  summary-only output lacks per-call samples. `--live` filters short events and
  can remove the good run's entire baseline. For generic async/io_uring,
  explicitly use matching detail settings and avoid slow-only filters.
- Means and P95 describe exported samples, not all BPF counters. Filtered,
  sampled, capped, or dropped events can bias the comparison. The diff cannot
  reconstruct them from summaries or prove that capture coverage was complete.
- Missing paths appear as `baseline only` or `candidate only`, with an
  unavailable delta. Missing stages are never filled with zero. Partial
  breakdowns show sample coverage and are not selected as the largest detail
  increase unless every sample on both sides includes them.
- P95 is the exact nearest-rank value from retained totals and is shown only
  with at least 20 samples **in that group and run**. Small samples are
  descriptive evidence, not a statistical significance test.
- The largest stage increase is a timing observation, **not proof of root
  cause**. A longer epoll wait may be normal idle time; remaining io_uring
  in-flight time is not CPU execution time. Repeat measurements and confirm
  explanations with a controlled change or a single-run causal trace.
- Open-at-stop and truncated chains are excluded from completed-latency
  comparisons. Unconsumed dispatches are excluded as unmatched. Summaries,
  Blame records, unsupported records, and duplicate native representations are
  counted as ignored; the report lists these exclusions for both inputs.

Only regular UTF-8 JSONL files are accepted (no pipe, FIFO, or directory).
Malformed/truncated JSON, duplicate keys, invalid durations, overflows, and
limits fail with a file and line number. Both inputs are validated before the
report is created; a report cannot overwrite either input, including hardlink
or symlink aliases. An interrupted report write can still leave a partial
report. Exit status is 0 for a successful comparison, 1 for input/output errors,
and 2 for invalid arguments; a positive timing delta is not a nonzero exit code.

To bound memory and parser work, the first version accepts up to 200,000 usable
records per input, 256 groups across both inputs, 64 stage definitions per
group, 8 async hops, 16 MiB per JSONL line, 64 levels of nested values,
1,048,576 JSON tokens per record, and 256 members per object. Function/string
identity fields are limited to 512 bytes and formatted stage labels to 1,023
bytes. Exceeding a limit fails explicitly rather than silently sampling.

## Regression tests

```sh
# Offline parser, matching, boundary, output-escaping, and limit checks:
python3 test/test_diff.py

# Requires root and the optional libuv/libevent fixtures; captures five pairs:
sudo python3 test/test_diff_live.py
```

The live suite writes JSONL and HTML under `./callweave-diff-tests/`, an ignored
directory. It covers epoll, libuv, libevent, libuv post-worker backlog, and
io_uring request/callback export compatibility.
