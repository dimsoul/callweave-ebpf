// SPDX-License-Identifier: MIT
#include "callback_blame.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(CW_BLAME_MAX_EDGES >= CW_BLAME_MAX_CALLBACKS,
               "edge budget must reserve evidence for every blocker");

struct cw_callback_blame *cw_callback_blame_create(void)
{
    struct cw_callback_blame *blame = calloc(1, sizeof(*blame));

    if (!blame)
        return NULL;
    blame->callbacks = calloc(CW_BLAME_MAX_CALLBACKS, sizeof(*blame->callbacks));
    blame->edges = calloc(CW_BLAME_MAX_EDGES, sizeof(*blame->edges));
    if (!blame->callbacks || !blame->edges) {
        cw_callback_blame_destroy(blame);
        return NULL;
    }
    return blame;
}

void cw_callback_blame_destroy(struct cw_callback_blame *blame)
{
    if (blame) {
        free(blame->callbacks);
        free(blame->edges);
        free(blame);
    }
}

static bool same_thread(const struct cw_blame_callback *a,
                        const struct cw_blame_callback *b)
{
    return a->global_pid == b->global_pid && a->global_tid == b->global_tid;
}

void cw_callback_blame_window(struct cw_callback_blame *b,
                              uint64_t start, uint64_t end,
                              uint64_t evicted, uint64_t dropped)
{
    if (!b) return;
    b->incident = true;
    b->window_start_ns = start;
    b->window_end_ns = end;
    b->history_evicted = evicted;
    b->history_dropped = dropped;
    b->analyzed = false;
}

static uint64_t clip(const struct cw_callback_blame *b, uint64_t ns)
{
    if (!b->incident) return ns;
    if (ns < b->window_start_ns) return b->window_start_ns;
    return ns > b->window_end_ns ? b->window_end_ns : ns;
}

void cw_callback_blame_add(struct cw_callback_blame *blame,
                           const struct cw_blame_callback *callback)
{
    size_t i;

    if (!blame || !callback)
        return;
    bool ready = callback->state == CW_BLAME_READY;
    uint64_t until = callback->state == CW_BLAME_COMPLETE ?
        callback->end_ns : callback->observed_until_ns;
    if (!callback->global_pid || !callback->global_tid || !callback->ready_ns ||
        callback->state < CW_BLAME_COMPLETE || callback->state > CW_BLAME_READY ||
        (callback->state != CW_BLAME_COMPLETE && (!blame->incident || callback->end_ns)) ||
        (ready ? (callback->start_ns || callback->ready_ns >= until) :
                 (callback->ready_ns > callback->start_ns || callback->start_ns >= until))) {
        blame->invalid++;
        return;
    }
    if (blame->incident && (until <= blame->window_start_ns ||
                            callback->ready_ns >= blame->window_end_ns)) {
        blame->outside_window++;
        return;
    }
    if (blame->count == CW_BLAME_MAX_CALLBACKS) {
        blame->omitted++;
        return;
    }
    for (i = 0; i < blame->count; i++) {
        const struct cw_blame_callback *old = &blame->callbacks[i];

        if (same_thread(old, callback) && old->state == callback->state &&
            old->ready_ns == callback->ready_ns && old->start_ns == callback->start_ns &&
            old->end_ns == callback->end_ns && old->address == callback->address &&
            old->key == callback->key && old->fd == callback->fd) {
            blame->duplicates++;
            return;
        }
    }
    blame->callbacks[blame->count] = *callback;
    blame->callbacks[blame->count].name[sizeof(callback->name) - 1] = '\0';
    blame->count++;
    blame->analyzed = false;
}

static uint64_t overlap(uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
    uint64_t start = a > c ? a : c, end = b < d ? b : d;

    return end > start ? end - start : 0;
}

struct blocker_rank {
    size_t index;
    uint64_t impact;
};

static int compare_blockers(const void *left, const void *right)
{
    const struct blocker_rank *a = left, *b = right;

    if (a->impact != b->impact)
        return a->impact > b->impact ? -1 : 1;
    return (a->index > b->index) - (a->index < b->index);
}

void cw_callback_blame_analyze(struct cw_callback_blame *blame)
{
    struct blocker_rank ranked[CW_BLAME_MAX_CALLBACKS];
    size_t ranked_count = 0;
    size_t i, j;

    if (!blame || blame->analyzed)
        return;
    blame->edge_count = 0;
    blame->omitted_edges = 0;
    blame->wait_ns = blame->explained_ns = 0;
    blame->overlapping_callbacks = blame->affected_callbacks = 0;
    for (i = 0; i < blame->count; i++) {
        struct cw_blame_callback *c = &blame->callbacks[i];

        c->impact_ns = c->explained_ns = c->victims = 0;
        c->overlapping = false;
        c->wait_from_ns = clip(blame, c->ready_ns);
        c->wait_until_ns = clip(blame, c->state == CW_BLAME_READY ? c->observed_until_ns : c->start_ns);
        c->exec_from_ns = c->state == CW_BLAME_READY ? 0 : clip(blame, c->start_ns);
        c->exec_until_ns = c->state == CW_BLAME_READY ? 0 :
            clip(blame, c->state == CW_BLAME_RUNNING ? c->observed_until_ns : c->end_ns);
        blame->wait_ns += c->wait_until_ns - c->wait_from_ns;
    }
    /* Nested/reentrant callbacks cannot be treated as independent occupiers.
     * Conservatively exclude BOTH intervals, including malformed crossings.
     * This leaves the time unexplained instead of double-counting the parent. */
    for (i = 0; i < blame->count; i++) {
        struct cw_blame_callback *a = &blame->callbacks[i];

        for (j = i + 1; j < blame->count; j++) {
            struct cw_blame_callback *b = &blame->callbacks[j];

            if (same_thread(a, b) &&
                overlap(a->exec_from_ns, a->exec_until_ns, b->exec_from_ns, b->exec_until_ns))
                a->overlapping = b->overlapping = true;
        }
        blame->overlapping_callbacks += a->overlapping;
    }
    for (i = 0; i < blame->count; i++) {
        struct cw_blame_callback *blocker = &blame->callbacks[i];

        if (blocker->overlapping)
            continue;
        for (j = 0; j < blame->count; j++) {
            struct cw_blame_callback *victim = &blame->callbacks[j];
            uint64_t ns;

            if (i == j || !same_thread(blocker, victim))
                continue;
            ns = overlap(blocker->exec_from_ns, blocker->exec_until_ns,
                         victim->wait_from_ns, victim->wait_until_ns);
            if (!ns)
                continue;
            blocker->impact_ns += ns;
            blocker->victims++;
            victim->explained_ns += ns;
            blame->explained_ns += ns;
            blame->omitted_edges++;
        }
        if (blocker->victims)
            ranked[ranked_count++] = (struct blocker_rank){i, blocker->impact_ns};
    }
    /* Aggregate first, retain evidence second. Prioritize the largest impact,
     * reserving at least one edge for EVERY remaining blocker so selecting a
     * lower-ranked invocation never produces an empty graph. Capacity exceeds
     * the maximum number of blockers. Ties use stable callback IDs. */
    qsort(ranked, ranked_count, sizeof(*ranked), compare_blockers);
    for (i = 0; i < ranked_count; i++) {
        size_t index = ranked[i].index;
        const struct cw_blame_callback *blocker = &blame->callbacks[index];
        size_t budget = CW_BLAME_MAX_EDGES - blame->edge_count -
                        (ranked_count - i - 1);

        for (j = 0; j < blame->count && budget; j++) {
            const struct cw_blame_callback *victim = &blame->callbacks[j];
            uint64_t ns;

            if (index == j || !same_thread(blocker, victim))
                continue;
            ns = overlap(blocker->exec_from_ns, blocker->exec_until_ns,
                         victim->wait_from_ns, victim->wait_until_ns);
            if (!ns)
                continue;
            blame->edges[blame->edge_count++] = (struct cw_blame_edge){
                (uint32_t)index, (uint32_t)j, ns};
            blame->omitted_edges--;
            budget--;
        }
    }
    for (i = 0; i < blame->count; i++)
        blame->affected_callbacks += blame->callbacks[i].explained_ns != 0;
    blame->analyzed = true;
}

/* Also safe when JSON is embedded in a script element. */
static void json_string(FILE *stream, const char *value)
{
    const unsigned char *p = (const unsigned char *)value;

    fputc('"', stream);
    for (; *p; p++) {
        if (*p == '"' || *p == '\\')
            fprintf(stream, "\\%c", *p);
        else if (*p < 32 || *p == '<' || *p == '>' || *p == '&')
            fprintf(stream, "\\u%04x", *p);
        else
            fputc(*p, stream);
    }
    fputc('"', stream);
}

int cw_callback_blame_write_json(FILE *stream,
                                 const struct cw_callback_blame *blame)
{
    size_t i;

    if (!blame)
        return fputs("null", stream) == EOF ? -1 : 0;
    fprintf(stream,
            "{\"type\":\"callback_blame\",\"version\":2,"
            "\"scope\":\"%s\",\"incident\":%s,"
            "\"window_start_ns\":\"%" PRIu64 "\",\"window_end_ns\":\"%" PRIu64 "\","
            "\"history_evicted\":%" PRIu64 ",\"history_dropped\":%" PRIu64 ","
            "\"outside_window\":%" PRIu64 ",\"snapshot_skipped\":%" PRIu64 ","
            "\"snapshot_budget_hits\":%" PRIu64 ","
            "\"kernel_counters_available\":%s,"
            "\"clock\":\"monotonic_ns\",\"retained\":%zu,"
            "\"omitted\":%" PRIu64 ",\"invalid\":%" PRIu64
            ",\"duplicates\":%" PRIu64 ",\"omitted_edges\":%" PRIu64
            ",\"transport_dropped\":%" PRIu64 ",\"unmatched\":%" PRIu64
            ",\"depth_overflow\":%" PRIu64 ",\"overlapping_callbacks\":%u,"
            "\"affected_callbacks\":%u,\"wait_ns\":%" PRIu64
            ",\"explained_ns\":%" PRIu64 ",\"unexplained_ns\":%" PRIu64
            ",\"callbacks\":[",
            blame->incident ? "incident_window_and_stop_snapshot" : "retained_ready_matched_completed_callbacks",
            blame->incident ? "true" : "false", blame->window_start_ns, blame->window_end_ns,
            blame->history_evicted, blame->history_dropped, blame->outside_window,
            blame->snapshot_skipped, blame->snapshot_budget_hits,
            blame->kernel_counters_available ? "true" : "false",
            blame->count, blame->omitted, blame->invalid, blame->duplicates,
            blame->omitted_edges, blame->transport_dropped, blame->unmatched,
            blame->depth_overflow, blame->overlapping_callbacks,
            blame->affected_callbacks, blame->wait_ns, blame->explained_ns,
            blame->wait_ns - blame->explained_ns);
    for (i = 0; i < blame->count; i++) {
        const struct cw_blame_callback *c = &blame->callbacks[i];

        fprintf(stream, "%s{\"id\":%zu,\"name\":", i ? "," : "", i);
        json_string(stream, c->name);
        /* Strings preserve exact ns beyond JavaScript's 53-bit integer limit. */
        fprintf(stream,
                ",\"pid\":%u,\"tid\":%u,\"global_pid\":%u,\"global_tid\":%u,"
                "\"fd\":%d,\"key\":\"0x%016" PRIx64 "\","
                "\"address\":\"0x%016" PRIx64 "\","
                "\"ready_ns\":\"%" PRIu64 "\",\"start_ns\":\"%" PRIu64 "\","
                "\"end_ns\":\"%" PRIu64 "\",\"state\":\"%s\","
                "\"observed_until_ns\":\"%" PRIu64 "\","
                "\"wait_from_ns\":\"%" PRIu64 "\",\"wait_until_ns\":\"%" PRIu64 "\","
                "\"exec_from_ns\":\"%" PRIu64 "\",\"exec_until_ns\":\"%" PRIu64 "\","
                "\"duration_ns\":%" PRIu64
                ",\"wait_ns\":%" PRIu64 ",\"impact_ns\":%" PRIu64
                ",\"explained_ns\":%" PRIu64 ",\"victims\":%u,"
                "\"overlapping\":%s}",
                c->pid, c->tid, c->global_pid, c->global_tid, c->fd,
                c->key, c->address, c->ready_ns, c->start_ns, c->end_ns,
                c->state == CW_BLAME_READY ? "entry_pending" : c->state == CW_BLAME_RUNNING ? "return_pending" : "complete",
                c->observed_until_ns, c->wait_from_ns, c->wait_until_ns, c->exec_from_ns, c->exec_until_ns,
                c->exec_until_ns - c->exec_from_ns, c->wait_until_ns - c->wait_from_ns,
                c->impact_ns, c->explained_ns, c->victims,
                c->overlapping ? "true" : "false");
    }
    fputs("],\"edges\":[", stream);
    for (i = 0; i < blame->edge_count; i++)
        fprintf(stream, "%s{\"blocker\":%u,\"victim\":%u,\"overlap_ns\":%" PRIu64 "}",
                i ? "," : "", blame->edges[i].blocker, blame->edges[i].victim,
                blame->edges[i].overlap_ns);
    fputs("]}", stream);
    return ferror(stream) ? -1 : 0;
}

void cw_callback_blame_print(FILE *stream,
                             const struct cw_callback_blame *blame)
{
    size_t rank, i, best;
    bool shown[CW_BLAME_MAX_CALLBACKS] = {false};

    if (!blame)
        return;
    fprintf(stream, "\nCallback blame (observed same-thread occupancy)\n"
            "  Scope       : %zu retained observations (%s)\n"
            "  Wait        : %.3f ms; explained=%.3f ms; unexplained=%.3f ms\n"
            "  Affected    : %u waiting observations\n"
            "  Coverage    : omitted=%" PRIu64 " ring-dropped=%" PRIu64
            " unmatched=%" PRIu64 " depth-overflow=%" PRIu64 " invalid=%" PRIu64 "\n"
            "  Conservative: %u nested/overlapping callbacks excluded as blockers\n"
            "  Evidence is occupancy, not CPU time or predicted speedup.\n",
            blame->count, blame->incident ? "incident window + stop-time snapshot" : "ready-matched completed callbacks",
            blame->wait_ns / 1e6, blame->explained_ns / 1e6,
            (blame->wait_ns - blame->explained_ns) / 1e6, blame->affected_callbacks,
            blame->omitted, blame->transport_dropped, blame->unmatched,
            blame->depth_overflow, blame->invalid, blame->overlapping_callbacks);
    if (blame->incident)
        fprintf(stream, "  Window      : [%" PRIu64 ", %" PRIu64 "] monotonic ns; durations clipped to window\n"
                "  History     : capacity-evicted=%" PRIu64 " dropped=%" PRIu64
                " snapshot-skipped=%" PRIu64 " snapshot-budget-hits=%" PRIu64 "\n"
                "  Open calls use the stop cutoff, NOT a return. Ready-only FDs are not confirmed callback invocations.\n",
                blame->window_start_ns, blame->window_end_ns, blame->history_evicted,
                blame->history_dropped, blame->snapshot_skipped, blame->snapshot_budget_hits);
    if (!blame->kernel_counters_available)
        fputs("  Coverage note: kernel drop/unmatched counters unavailable; zeros above are unknown.\n", stream);
    for (rank = 0; rank < 5; rank++) {
        best = blame->count;
        for (i = 0; i < blame->count; i++)
            if (!shown[i] && blame->callbacks[i].impact_ns &&
                (best == blame->count || blame->callbacks[i].impact_ns >
                                         blame->callbacks[best].impact_ns))
                best = i;
        if (best == blame->count)
            break;
        shown[best] = true;
        const struct cw_blame_callback *c = &blame->callbacks[best];
        fprintf(stream, "  #%zu %s [PID %u/TID %u fd=%d]\n"
                "       execution=%s%.3f ms  victims=%u  overlap=%.3f ms  amplification=%.2fx\n",
                best + 1, c->name, c->pid, c->tid, c->fd,
                c->state == CW_BLAME_RUNNING ? "at least " : "",
                (c->exec_until_ns - c->exec_from_ns) / 1e6, c->victims, c->impact_ns / 1e6,
                (double)c->impact_ns / (c->exec_until_ns - c->exec_from_ns));
        size_t displayed = 0;
        for (i = 0; i < blame->edge_count && displayed < 3; i++) {
            const struct cw_blame_edge *edge = &blame->edges[i];
            if (edge->blocker != best)
                continue;
            const struct cw_blame_callback *v = &blame->callbacks[edge->victim];
            fprintf(stream, "       -> #%u %s fd=%d: %.3f / %s%.3f ms dispatch wait\n",
                    edge->victim + 1, v->name, v->fd, edge->overlap_ns / 1e6,
                    v->state == CW_BLAME_READY ? "at least " : "",
                    (v->wait_until_ns - v->wait_from_ns) / 1e6);
            displayed++;
        }
        if (c->victims > displayed)
            fprintf(stream, "       ... %u more victims (see HTML/JSON)\n",
                    c->victims - (unsigned)displayed);
    }
    if (!blame->affected_callbacks)
        fputs("  No same-thread blocking overlap was retained; this does not prove absence of contention.\n", stream);
}
