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

void cw_callback_blame_add(struct cw_callback_blame *blame,
                           const struct cw_blame_callback *callback)
{
    size_t i;

    if (!blame || !callback)
        return;
    if (!callback->global_pid || !callback->global_tid || !callback->ready_ns ||
        callback->ready_ns > callback->start_ns ||
        callback->start_ns >= callback->end_ns) {
        blame->invalid++;
        return;
    }
    if (blame->count == CW_BLAME_MAX_CALLBACKS) {
        blame->omitted++;
        return;
    }
    for (i = 0; i < blame->count; i++) {
        const struct cw_blame_callback *old = &blame->callbacks[i];

        if (same_thread(old, callback) && old->start_ns == callback->start_ns &&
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
        blame->wait_ns += c->start_ns - c->ready_ns;
    }
    /* Nested/reentrant callbacks cannot be treated as independent occupiers.
     * Conservatively exclude BOTH intervals, including malformed crossings.
     * This leaves the time unexplained instead of double-counting the parent. */
    for (i = 0; i < blame->count; i++) {
        struct cw_blame_callback *a = &blame->callbacks[i];

        for (j = i + 1; j < blame->count; j++) {
            struct cw_blame_callback *b = &blame->callbacks[j];

            if (same_thread(a, b) &&
                overlap(a->start_ns, a->end_ns, b->start_ns, b->end_ns))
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
            ns = overlap(blocker->start_ns, blocker->end_ns,
                         victim->ready_ns, victim->start_ns);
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
            ns = overlap(blocker->start_ns, blocker->end_ns,
                         victim->ready_ns, victim->start_ns);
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
            "{\"type\":\"callback_blame\",\"version\":1,"
            "\"scope\":\"retained_ready_matched_completed_callbacks\","
            "\"kernel_counters_available\":%s,"
            "\"clock\":\"monotonic_ns\",\"retained\":%zu,"
            "\"omitted\":%" PRIu64 ",\"invalid\":%" PRIu64
            ",\"duplicates\":%" PRIu64 ",\"omitted_edges\":%" PRIu64
            ",\"transport_dropped\":%" PRIu64 ",\"unmatched\":%" PRIu64
            ",\"depth_overflow\":%" PRIu64 ",\"overlapping_callbacks\":%u,"
            "\"affected_callbacks\":%u,\"wait_ns\":%" PRIu64
            ",\"explained_ns\":%" PRIu64 ",\"unexplained_ns\":%" PRIu64
            ",\"callbacks\":[",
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
                "\"end_ns\":\"%" PRIu64 "\",\"duration_ns\":%" PRIu64
                ",\"wait_ns\":%" PRIu64 ",\"impact_ns\":%" PRIu64
                ",\"explained_ns\":%" PRIu64 ",\"victims\":%u,"
                "\"overlapping\":%s}",
                c->pid, c->tid, c->global_pid, c->global_tid, c->fd,
                c->key, c->address, c->ready_ns, c->start_ns, c->end_ns,
                c->end_ns - c->start_ns, c->start_ns - c->ready_ns,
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
            "  Scope       : %zu retained, ready-matched completed callbacks\n"
            "  Wait        : %.3f ms; explained=%.3f ms; unexplained=%.3f ms\n"
            "  Affected    : %u callbacks\n"
            "  Coverage    : omitted=%" PRIu64 " ring-dropped=%" PRIu64
            " unmatched=%" PRIu64 " depth-overflow=%" PRIu64 " invalid=%" PRIu64 "\n"
            "  Conservative: %u nested/overlapping callbacks excluded as blockers\n"
            "  Evidence is occupancy, not CPU time or predicted speedup.\n",
            blame->count, blame->wait_ns / 1e6, blame->explained_ns / 1e6,
            (blame->wait_ns - blame->explained_ns) / 1e6, blame->affected_callbacks,
            blame->omitted, blame->transport_dropped, blame->unmatched,
            blame->depth_overflow, blame->invalid, blame->overlapping_callbacks);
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
                "       execution=%.3f ms  victims=%u  overlap=%.3f ms  amplification=%.2fx\n",
                best + 1, c->name, c->pid, c->tid, c->fd,
                (c->end_ns - c->start_ns) / 1e6, c->victims, c->impact_ns / 1e6,
                (double)c->impact_ns / (c->end_ns - c->start_ns));
        size_t displayed = 0;
        for (i = 0; i < blame->edge_count && displayed < 3; i++) {
            const struct cw_blame_edge *edge = &blame->edges[i];
            if (edge->blocker != best)
                continue;
            const struct cw_blame_callback *v = &blame->callbacks[edge->victim];
            fprintf(stream, "       -> #%u %s fd=%d: %.3f / %.3f ms dispatch wait\n",
                    edge->victim + 1, v->name, v->fd, edge->overlap_ns / 1e6,
                    (v->start_ns - v->ready_ns) / 1e6);
            displayed++;
        }
        if (c->victims > displayed)
            fprintf(stream, "       ... %u more victims (see HTML/JSON)\n",
                    c->victims - (unsigned)displayed);
    }
    if (!blame->affected_callbacks)
        fputs("  No same-thread blocking overlap was retained; this does not prove absence of contention.\n", stream);
}
