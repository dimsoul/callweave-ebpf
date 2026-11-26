// SPDX-License-Identifier: MIT
#include "flight/recorder.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "CHECK failed line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
struct replay { size_t count; uint64_t values[32]; bool cancel; };
static bool cancelled(void *p) { return ((struct replay *)p)->cancel; }
static int receive(void *p, void *data, size_t size)
{
    struct replay *r = p;
    CHECK(size == sizeof(uint64_t));
    CHECK((uintptr_t)data % _Alignof(max_align_t) == 0);
    CHECK(r->count < 32);
    r->values[r->count++] = *(uint64_t *)data;
    return 0;
}
static void send(struct cw_flight *f, uint64_t at, uint64_t latency)
{ CHECK(cw_flight_add(f, at, at - 1, latency, "test", receive, &at, sizeof(at)) == 0); }
int main(void)
{
    struct cw_flight f = {.capacity = 1024, .history_ns = 100, .after_ns = 50, .threshold_ns = 10};
    struct replay r = {0};
    send(&f, 100, 1); send(&f, 150, 1);
    cw_flight_tick(&f, 201);
    CHECK(f.count == 1 && f.age_evicted == 1);
    send(&f, 202, 10);
    CHECK(f.triggered && f.trigger_retained && f.trigger_ns == 202 && f.deadline_ns == 252);
    f.age_threshold_ns = 1;
    struct cw_flight_age_evidence older = {.state = 3, .start_ns = 1};
    CHECK(!cw_flight_trigger_age(&f, 203, &older) && !f.age_evidence.state);
    send(&f, 230, 1000); send(&f, 253, 1000);
    CHECK(f.count == 3 && f.trigger_ns == 202);
    cw_flight_freeze(&f, 9999);
    send(&f, 9999, 999);
    CHECK(f.count == 3);
    CHECK(!cw_flight_replay(&f, &r, cancelled));
    CHECK(r.count == 3 && r.values[0] == 150 && r.values[2] == 230);
    r.cancel = true;
    CHECK(cw_flight_replay(&f, &r, cancelled) == -ECANCELED);
    char *metadata = cw_flight_metadata(&f);
    CHECK(metadata && strstr(metadata, "\"post_window_complete\":true")); free(metadata);
    cw_flight_destroy(&f);
    CHECK(!f.bytes && !f.count && !f.head && !f.tail);

    f = (struct cw_flight){.capacity = 128, .history_ns = 999999, .after_ns = 100, .threshold_ns = 10};
    for (unsigned i = 1; i <= 20; i++) send(&f, i, 1);
    CHECK(f.capacity_evicted && f.peak_bytes <= f.capacity);
    send(&f, 21, 10);
    CHECK(f.trigger_retained);
    size_t saved = f.count;
    for (unsigned i = 22; i < 100; i++) send(&f, i, 11);
    CHECK(f.dropped > 0 && f.count == saved);
    r = (struct replay){0};
    CHECK(!cw_flight_replay(&f, &r, NULL));
    CHECK(r.values[r.count - 1] == 21); /* trigger survives post overflow */
    cw_flight_freeze(&f, 100);
    metadata = cw_flight_metadata(&f);
    CHECK(metadata && strstr(metadata, "\"post_window_complete\":false")); free(metadata);
    cw_flight_destroy(&f);

    f = (struct cw_flight){.capacity = 1, .history_ns = 100, .threshold_ns = 1};
    send(&f, 1, 1);
    CHECK(f.triggered && !f.trigger_retained && f.dropped == 1);
    cw_flight_destroy(&f);
    f = (struct cw_flight){.capacity = 1024, .history_ns = 100, .threshold_ns = 10};
    send(&f, 1, 1); cw_flight_freeze(&f, 200);
    CHECK(!f.count && !f.triggered);
    cw_flight_destroy(&f);
    puts("PASS flight core: time/capacity bounds, pinned trigger, post window, cancellation, metadata");
    f = (struct cw_flight){.capacity = 1024, .history_ns = 100, .age_threshold_ns = 10};
    send(&f, 20, 999);
    CHECK(!f.triggered && f.count == 1); /* age-only must not trigger on completion */
    struct cw_flight_age_evidence evidence = {.state = 1, .start_ns = 10, .fd = -1};
    CHECK(cw_flight_trigger_age(&f, 20, &evidence));
    CHECK(!cw_flight_trigger_age(&f, 30, &evidence) && f.trigger_ns == 20);
    cw_flight_destroy(&f);
    return 0;
}
