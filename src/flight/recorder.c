// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include "flight/recorder.h"
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

struct cw_flight_record {
    struct cw_flight_record *next;
    uint64_t received_ns;
    size_t size;
    cw_flight_handler handler;
    /* malloc and this offset preserve alignment of every event structure. */
    _Alignas(max_align_t) unsigned char data[];
};
static void remove_first(struct cw_flight *f)
{
    struct cw_flight_record *r = f->head;
    f->bytes -= sizeof(*r) + r->size;
    f->count--;
    f->head = r->next;
    if (!f->head) f->tail = NULL;
    free(r);
}
void cw_flight_tick(struct cw_flight *f, uint64_t now)
{
    if (f->frozen || f->triggered) return;
    while (f->head && now >= f->head->received_ns &&
           now - f->head->received_ns > f->history_ns) {
        remove_first(f);
        f->age_evicted++;
    }
}
static void trigger(struct cw_flight *f, uint64_t now, uint64_t event_ns,
                    uint64_t latency, const char *kind)
{
    f->triggered = true;
    f->trigger_ns = now;
    f->trigger_event_ns = event_ns;
    f->trigger_latency_ns = latency;
    f->trigger_kind = kind;
    f->deadline_ns = now > UINT64_MAX - f->after_ns ? UINT64_MAX : now + f->after_ns;
}
bool cw_flight_trigger_age(struct cw_flight *f, uint64_t now,
                          const struct cw_flight_age_evidence *e)
{
    static const char *const names[] = {NULL, "async target entry pending",
        "async target return pending", "final CQE pending", "callback entry pending",
        "callback return pending", "I/O dispatch pending", "CQE to callback entry pending"};
    if (f->frozen || f->triggered || !f->age_threshold_ns || !e->start_ns ||
        now < e->start_ns || now - e->start_ns < f->age_threshold_ns ||
        !e->state || e->state >= sizeof(names) / sizeof(names[0])) return false;
    cw_flight_tick(f, now);
    trigger(f, now, e->start_ns, now - e->start_ns, names[e->state]);
    f->age_evidence = *e;
    /* Fixed-size evidence lives outside the raw-event budget and survives
     * recovery or post-trigger overflow. It is NOT a completion record. */
    f->trigger_retained = true;
    return true;
}
int cw_flight_add(struct cw_flight *f, uint64_t now, uint64_t event_ns,
                  uint64_t latency, const char *kind,
                  cw_flight_handler handler, const void *data, size_t size)
{
    if (f->frozen || (f->triggered && now > f->deadline_ns)) return 0;
    cw_flight_tick(f, now);
    f->seen++;
    bool should_trigger = !f->triggered && f->threshold_ns && kind && latency >= f->threshold_ns;
    bool room = size <= f->capacity && sizeof(struct cw_flight_record) <= f->capacity - size;
    size_t cost = room ? sizeof(struct cw_flight_record) + size : 0;
    if (!f->triggered && room) {
        while (f->head && (f->bytes > f->capacity - cost || f->count >= 65536)) {
            remove_first(f);
            f->capacity_evicted++;
        }
    }
    room = room && f->bytes <= f->capacity - cost && f->count < 65536;
    if (should_trigger) {
        trigger(f, now, event_ns, latency, kind); /* static label */
        f->trigger_retained = room;
    }
    if (!room) { f->dropped++; return 0; }
    struct cw_flight_record *r = malloc(cost);
    if (!r) {
        if (should_trigger) f->trigger_retained = false;
        return -ENOMEM;
    }
    *r = (struct cw_flight_record){.received_ns = now, .size = size, .handler = handler};
    memcpy(r->data, data, size);
    if (f->tail) f->tail->next = r; else f->head = r;
    f->tail = r;
    f->count++;
    f->bytes += cost;
    if (f->bytes > f->peak_bytes) f->peak_bytes = f->bytes;
    return 0;
}
void cw_flight_freeze(struct cw_flight *f, uint64_t now)
{
    cw_flight_tick(f, now);
    f->frozen = true;
    f->stopped_ns = now;
}
int cw_flight_replay(struct cw_flight *f, void *context, bool (*cancelled)(void *))
{
    for (struct cw_flight_record *r = f->head; r; r = r->next) {
        if (cancelled && cancelled(context)) return -ECANCELED;
        int error = r->handler(context, r->data, r->size);
        if (error) return error;
    }
    return 0;
}
char *cw_flight_metadata(const struct cw_flight *f)
{
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) return NULL;
    fprintf(out, "{\"type\":\"flight_recorder\",\"version\":2,\"triggered\":%s,"
        "\"trigger_retained\":%s,\"post_window_complete\":%s,"
        "\"trigger_kind\":\"%s\",\"threshold_ns\":%" PRIu64 ",\"trigger_latency_ns\":%" PRIu64 ","
        "\"trigger_received_ns\":%" PRIu64 ",\"trigger_event_ns\":%" PRIu64 ","
        "\"history_ns\":%" PRIu64 ",\"after_ns\":%" PRIu64 ","
        "\"started_ns\":%" PRIu64 ",\"stopped_ns\":%" PRIu64 ","
        "\"first_received_ns\":%" PRIu64 ",\"last_received_ns\":%" PRIu64 ","
        "\"seen\":%" PRIu64 ",\"retained\":%zu,\"age_evicted\":%" PRIu64 ","
        "\"capacity_evicted\":%" PRIu64 ",\"dropped\":%" PRIu64 ","
        "\"capacity_bytes\":%zu,\"peak_bytes\":%zu,"
        "\"scope\":\"Retained details use userspace receipt time; BPF summaries cover the full session. "
        "Open records are a stop-time snapshot. Transport loss is reported in subsystem summaries.\"",
        f->triggered ? "true" : "false", f->trigger_retained ? "true" : "false",
        f->triggered && f->stopped_ns >= f->deadline_ns ? "true" : "false",
        f->trigger_kind ? f->trigger_kind : "none", f->threshold_ns, f->trigger_latency_ns,
        f->trigger_ns, f->trigger_event_ns, f->history_ns, f->after_ns, f->started_ns, f->stopped_ns,
        f->head ? f->head->received_ns : 0, f->tail ? f->tail->received_ns : 0,
        f->seen, f->count, f->age_evicted, f->capacity_evicted, f->dropped, f->capacity, f->peak_bytes);
    fprintf(out, ",\"trigger_mode\":\"%s\",\"age_threshold_ns\":%" PRIu64
        ",\"age_scan_interval_ns\":250000000,\"age_scanned\":%" PRIu64
        ",\"age_scan_errors\":%" PRIu64 ",\"age_scan_budget_hits\":%" PRIu64
        ",\"age_evidence\":", f->age_evidence.state ? "unfinished_age" :
        f->triggered ? "completed_latency" : "none", f->age_threshold_ns,
        f->age_scanned, f->age_scan_errors, f->age_scan_budget_hits);
    if (f->age_evidence.state) {
        const struct cw_flight_age_evidence *e = &f->age_evidence;
        fprintf(out, "{\"state\":%u,\"start_ns\":%" PRIu64
            ",\"observed_ns\":%" PRIu64 ",\"age_ns\":%" PRIu64
            ",\"key\":\"0x%016" PRIx64 "\",\"callback_address\":\"0x%016" PRIx64
            "\",\"pid\":%u,\"tid\":%u,\"global_pid\":%u,\"global_tid\":%u,"
            "\"hop\":%u,\"fd\":%d,\"fd_generation\":%u,\"depth\":%u,\"opcode\":%u,"
            "\"ring_ctx\":\"0x%016" PRIx64 "\",\"request\":\"0x%016" PRIx64
            "\",\"result\":%d,\"cqe_flags\":%u}", e->state, e->start_ns,
            f->trigger_ns, f->trigger_latency_ns, e->key, e->callback_address,
            e->pid, e->tid, e->global_pid, e->global_tid, e->hop, e->fd, e->fd_generation,
            e->depth, e->opcode, e->ring_ctx, e->request, e->result, e->cqe_flags);
    } else fputs("null", out);
    fputc('}', out);
    if (fclose(out)) { free(text); return NULL; }
    return text;
}
void cw_flight_destroy(struct cw_flight *f)
{
    while (f->head) remove_first(f);
}
