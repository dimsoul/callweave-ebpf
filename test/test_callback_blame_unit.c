// SPDX-License-Identifier: MIT
#include "analysis/callback_blame.h"
#include "report.h"
#include "test_check.h"
#include <stdio.h>
#include <string.h>

static void add(struct cw_callback_blame *b, const char *name,
                uint32_t tid, uint64_t ready, uint64_t start, uint64_t end)
{
    struct cw_blame_callback c = {
        .pid = 1, .tid = tid, .global_pid = 100, .global_tid = tid,
        /* Deliberately beyond JS's safe integer range. */
        .ready_ns = 10000000000000000ULL + ready,
        .start_ns = 10000000000000000ULL + start,
        .end_ns = 10000000000000000ULL + end,
        .fd = 3,
    };

    snprintf(c.name, sizeof(c.name), "%s", name);
    cw_callback_blame_add(b, &c);
}

int main(int argc, char **argv)
{
    struct cw_callback_blame *b = cw_callback_blame_create();
    FILE *file;

    CHECK(b);
    /* Arrival order reversed: processing must use timestamps, not ring order. */
    add(b, "victim B", 1, 10, 100, 110);
    add(b, "victim C", 1, 40, 120, 130);
    add(b, "blocker </script><b>", 1, 0, 0, 100);
    add(b, "other thread", 2, 0, 150, 160);
    add(b, "duplicate", 1, 0, 0, 100);
    add(b, "bad timestamps", 1, 20, 10, 11);
    cw_callback_blame_analyze(b);
    CHECK(b->count == 4 && b->duplicates == 1 && b->invalid == 1);
    CHECK(b->callbacks[2].impact_ns == 150 && b->callbacks[2].victims == 2);
    CHECK(b->callbacks[0].impact_ns == 10);
    CHECK(b->callbacks[1].explained_ns == 70);
    CHECK(b->callbacks[3].explained_ns == 0);
    CHECK(b->explained_ns == 160 && b->wait_ns == 320);
    cw_callback_blame_analyze(b); /* Idempotent. */
    CHECK(b->explained_ns == 160);
    file = fopen(argc > 1 ? argv[1] : "callweave-blame-tests/unit.html", "w");
    CHECK(file);
    CHECK(cw_html_report_begin_mode(file, "libevent") == 0);
    CHECK(cw_html_report_end_blame(file, NULL, 0, b) == 0);
    CHECK(fclose(file) == 0);
    cw_callback_blame_destroy(b);
    /* An open occupier and ready-only victims: no invented entry/return. */
    b = cw_callback_blame_create();
    CHECK(b);
    cw_callback_blame_window(b, 100, 200, 3, 2);
    struct cw_blame_callback open = {
        .state = CW_BLAME_RUNNING, .ready_ns = 10, .start_ns = 50,
        .observed_until_ns = 200, .global_pid = 1, .global_tid = 1,
        .name = "still_running", .fd = 3,
    };
    cw_callback_blame_add(b, &open);
    struct cw_blame_callback waiting = {
        .state = CW_BLAME_READY, .ready_ns = 80, .observed_until_ns = 200,
        .global_pid = 1, .global_tid = 1, .fd = 4, .name = "ready fd=4",
    };
    cw_callback_blame_add(b, &waiting);
    cw_callback_blame_add(b, &waiting); /* Duplicate snapshot. */
    waiting.global_tid = 2;
    cw_callback_blame_add(b, &waiting);
    waiting.global_tid = 1; waiting.ready_ns = 201;
    cw_callback_blame_add(b, &waiting); /* Invalid cutoff. */
    cw_callback_blame_analyze(b);
    CHECK(b->count == 3 && b->duplicates == 1 && b->invalid == 1);
    CHECK(b->callbacks[0].end_ns == 0 && b->callbacks[1].start_ns == 0);
    CHECK(b->callbacks[0].impact_ns == 100 && b->callbacks[0].victims == 1);
    CHECK(b->wait_ns == 200 && b->explained_ns == 100 && b->edge_count == 1);
    CHECK(b->callbacks[0].exec_from_ns == 100 && b->callbacks[0].exec_until_ns == 200);
    CHECK(b->callbacks[1].exec_from_ns == 0 && b->callbacks[1].exec_until_ns == 0);
    if (argc > 3) {
        file = fopen(argv[3], "w"); CHECK(file);
        CHECK(cw_html_report_begin_mode(file, "libevent") == 0);
        CHECK(cw_html_report_end_blame(file, NULL, 0, b) == 0);
        CHECK(fclose(file) == 0);
    }
    /* Nested running intervals remain conservatively excluded. */
    open.start_ns = 120; open.fd = 9;
    cw_callback_blame_add(b, &open);
    cw_callback_blame_analyze(b);
    CHECK(b->overlapping_callbacks == 2 && b->explained_ns == 0);
    cw_callback_blame_destroy(b);

    b = cw_callback_blame_create();
    CHECK(b);
    cw_callback_blame_window(b, 100, 200, 0, 0);
    struct cw_blame_callback complete = {
        .ready_ns = 10, .start_ns = 20, .end_ns = 80,
        .global_pid = 1, .global_tid = 1, .name = "outside history",
    };
    cw_callback_blame_add(b, &complete);
    complete.ready_ns = 210; complete.start_ns = 220; complete.end_ns = 230;
    cw_callback_blame_add(b, &complete);
    CHECK(b->outside_window == 2 && b->count == 0);
    complete.ready_ns = 80; complete.start_ns = 90; complete.end_ns = 140;
    cw_callback_blame_add(b, &complete);
    complete.ready_ns = 90; complete.start_ns = 160; complete.end_ns = 220;
    cw_callback_blame_add(b, &complete);
    cw_callback_blame_analyze(b);
    CHECK(b->wait_ns == 60 && b->explained_ns == 40);
    CHECK(b->callbacks[0].exec_from_ns == 100 && b->callbacks[1].exec_until_ns == 200);
    cw_callback_blame_destroy(b);

    b = cw_callback_blame_create();
    CHECK(b);
    add(b, "parent", 1, 0, 0, 100);
    add(b, "nested", 1, 5, 10, 20);
    add(b, "victim", 1, 5, 100, 110);
    add(b, "different process", 1, 0, 110, 120);
    b->callbacks[3].global_pid++;
    cw_callback_blame_analyze(b);
    CHECK(b->overlapping_callbacks == 2);
    CHECK(b->explained_ns == 0); /* No parent double-counting / cross-PID edge. */
    cw_callback_blame_destroy(b);

    b = cw_callback_blame_create();
    CHECK(b);
    for (unsigned i = 0; i < CW_BLAME_MAX_CALLBACKS + 1; i++)
        add(b, "capacity", 1, 0, i * 2, i * 2 + 1);
    cw_callback_blame_analyze(b);
    CHECK(b->count == CW_BLAME_MAX_CALLBACKS && b->omitted == 1);
    CHECK(b->edge_count == CW_BLAME_MAX_EDGES && b->omitted_edges > 0);
    for (size_t i = 0; i < b->count; i++)
        CHECK(b->callbacks[i].explained_ns <=
               b->callbacks[i].start_ns - b->callbacks[i].ready_ns);
    cw_callback_blame_destroy(b);
    /* A late, high-impact blocker must not lose all evidence to earlier ones. */
    b = cw_callback_blame_create();
    CHECK(b);
    uint64_t cursor = 0;
    unsigned retained[600] = {0};
    for (unsigned i = 0; i < 600; i++) {
        uint64_t duration = i == 400 ? 50000000 : 1000;
        add(b, i == 400 ? "late slow blocker" : "capacity", 1,
            0, cursor, cursor + duration);
        cursor += duration;
    }
    cw_callback_blame_analyze(b);
    CHECK(b->edge_count == CW_BLAME_MAX_EDGES);
    CHECK(b->omitted_edges == 600 * 599 / 2 - CW_BLAME_MAX_EDGES);
    CHECK(b->callbacks[400].impact_ns == 9950000000ULL);
    for (size_t i = 0; i < b->edge_count; i++) {
        CHECK(b->edges[i].blocker < 600 && b->edges[i].victim < 600);
        retained[b->edges[i].blocker]++;
    }
    CHECK(retained[400] == 199);
    for (unsigned i = 0; i < 599; i++)
        CHECK(retained[i] > 0);
    if (argc > 2) {
        file = fopen(argv[2], "w");
        CHECK(file);
        CHECK(cw_html_report_begin_mode(file, "libevent") == 0);
        CHECK(cw_html_report_end_blame(file, NULL, 0, b) == 0);
        CHECK(fclose(file) == 0);
    }
    cw_callback_blame_destroy(b);
    puts("PASS callback blame: overlap, arrival order, thread/PID isolation, nesting, dedup, invalid, limits, ranked evidence");
    return 0;
}
