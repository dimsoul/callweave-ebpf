// SPDX-License-Identifier: MIT
#ifndef CALLWEAVE_CALLBACK_BLAME_H
#define CALLWEAVE_CALLBACK_BLAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CW_BLAME_MAX_CALLBACKS 4096
#define CW_BLAME_MAX_EDGES 32768

enum cw_blame_state {
    CW_BLAME_COMPLETE,
    CW_BLAME_RUNNING,
    CW_BLAME_READY,
};

/* Absolute CLOCK_MONOTONIC timestamps, never rounded wall-clock times. */
struct cw_blame_callback {
    uint64_t ready_ns, start_ns, end_ns;
    uint64_t observed_until_ns; /* Snapshot cutoff, never an invented return. */
    enum cw_blame_state state;
    uint64_t wait_from_ns, wait_until_ns, exec_from_ns, exec_until_ns;
    uint64_t address, key;
    uint32_t pid, tid, global_pid, global_tid;
    int fd;
    char name[256];
    uint64_t impact_ns, explained_ns;
    uint32_t victims;
    bool overlapping;
};

struct cw_blame_edge {
    uint32_t blocker, victim; /* zero-based callback IDs */
    uint64_t overlap_ns;
};

struct cw_callback_blame {
    struct cw_blame_callback *callbacks;
    struct cw_blame_edge *edges;
    size_t count, edge_count;
    uint64_t omitted, invalid, duplicates, omitted_edges;
    uint64_t transport_dropped, unmatched, depth_overflow;
    uint64_t wait_ns, explained_ns;
    uint32_t overlapping_callbacks, affected_callbacks;
    bool analyzed;
    bool kernel_counters_available;
    bool incident;
    uint64_t window_start_ns, window_end_ns;
    uint64_t history_evicted, history_dropped, outside_window;
    uint64_t snapshot_skipped, snapshot_budget_hits;
};

void cw_callback_blame_window(struct cw_callback_blame *blame,
                              uint64_t start, uint64_t end,
                              uint64_t evicted, uint64_t dropped);

struct cw_callback_blame *cw_callback_blame_create(void);
void cw_callback_blame_destroy(struct cw_callback_blame *blame);
void cw_callback_blame_add(struct cw_callback_blame *blame,
                           const struct cw_blame_callback *callback);
void cw_callback_blame_analyze(struct cw_callback_blame *blame);
int cw_callback_blame_write_json(FILE *stream,
                                 const struct cw_callback_blame *blame);
void cw_callback_blame_print(FILE *stream,
                             const struct cw_callback_blame *blame);

#endif
