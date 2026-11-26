// SPDX-License-Identifier: MIT
#ifndef CW_FLIGHT_RECORDER_H
#define CW_FLIGHT_RECORDER_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef int (*cw_flight_handler)(void *, void *, size_t);
struct cw_flight_record;
struct cw_flight_age_evidence {
    uint64_t start_ns, key, callback_address, ring_ctx, request;
    uint32_t state, pid, tid, global_pid, global_tid, hop;
    int32_t fd, result;
    uint32_t fd_generation, opcode, depth, cqe_flags;
};
struct cw_flight {
    struct cw_flight_record *head, *tail;
    size_t bytes, peak_bytes, count, capacity;
    uint64_t history_ns, after_ns, threshold_ns;
    uint64_t seen, age_evicted, capacity_evicted, dropped;
    uint64_t started_ns, stopped_ns, trigger_ns, trigger_event_ns;
    uint64_t trigger_latency_ns, deadline_ns;
    const char *trigger_kind;
    uint64_t age_threshold_ns, age_scanned, age_scan_errors, age_scan_budget_hits;
    struct cw_flight_age_evidence age_evidence;
    bool triggered, trigger_retained, frozen, draining;
};
bool cw_flight_trigger_age(struct cw_flight *, uint64_t now,
                          const struct cw_flight_age_evidence *);
int cw_flight_add(struct cw_flight *, uint64_t now, uint64_t event_ns,
                  uint64_t latency, const char *kind,
                  cw_flight_handler, const void *, size_t);
void cw_flight_tick(struct cw_flight *, uint64_t now);
void cw_flight_freeze(struct cw_flight *, uint64_t now);
int cw_flight_replay(struct cw_flight *, void *context, bool (*cancelled)(void *));
char *cw_flight_metadata(const struct cw_flight *);
void cw_flight_destroy(struct cw_flight *);
#endif
