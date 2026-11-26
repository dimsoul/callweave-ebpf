// SPDX-License-Identifier: MIT
#include "callweave_internal.h"
#include "analysis/callback_blame.h"
#include "epoll/epoll.h"
#include "runtime/runtime_adapter.h"
#include "test_check.h"
#include <bpf/bpf.h>
#include <errno.h>
#include <string.h>

static struct cw_epoll_callback_frame frame;
static struct cw_epoll_dispatch_candidate ready;
static struct cw_epoll_dispatch_batch batch;
static uint32_t fd_generation = 7;
static bool missing_batch;
static bool iterator_error;

bool cw_capture_cancelled(struct cw_capture_control *control)
{ (void)control; return false; }
int cw_runtime_format_callback(const struct cw_runtime_callback_registry *r,
    uint64_t address, char *label, size_t size)
{ (void)r; (void)address; snprintf(label, size, "observed_callback"); return 0; }
int bpf_map_get_next_key(int fd, const void *key, void *next)
{
    if (iterator_error) { errno = EIO; return -1; }
    if (key) { errno = ENOENT; return -1; }
    if (fd == 1) {
        struct cw_epoll_callback_key k = {.pid_tgid = (10ULL << 32) | 11};
        memcpy(next, &k, sizeof(k));
    } else if (fd == 2) {
        struct cw_epoll_dispatch_key k = {.pid_tgid = (10ULL << 32) | 11, .fd = 4};
        memcpy(next, &k, sizeof(k));
    } else return -1;
    return 0;
}
int bpf_map_lookup_elem(int fd, const void *key, void *value)
{
    if (fd == 1) memcpy(value, &frame, sizeof(frame));
    else if (fd == 2) memcpy(value, &ready, sizeof(ready));
    else if (fd == 3 && !missing_batch) memcpy(value, &batch, sizeof(batch));
    else if (fd == 4) {
        const struct cw_epoll_fd_key *k = key;
        uint32_t gen = k->fd == 8 ? 9 : fd_generation;
        memcpy(value, &gen, sizeof(gen));
    } else { errno = ENOENT; return -1; }
    return 0;
}

static void check(size_t count, uint64_t overlap, uint64_t skipped)
{
    struct output_options o = {
        .epoll_callback_frames_map_fd = 1, .epoll_dispatch_candidates_map_fd = 2,
        .epoll_dispatch_batches_map_fd = 3, .epoll_fd_generation_map_fd = 4,
        .epoll_callback_name = "observed_callback",
        .callback_blame = cw_callback_blame_create(),
    };
    CHECK(o.callback_blame);
    cw_callback_blame_window(o.callback_blame, 100, 200, 0, 0);
    cw_epoll_capture_blame_snapshot(&o, 200);
    cw_callback_blame_analyze(o.callback_blame);
    CHECK(o.callback_blame->count == count);
    CHECK(o.callback_blame->explained_ns == overlap);
    CHECK(o.callback_blame->snapshot_skipped == skipped);
    cw_callback_blame_destroy(o.callback_blame);
}

int main(void)
{
    frame.matched = 1;
    frame.event = (struct cw_epoll_callback_event){
        .ready_ns = 20, .start_ns = 50, .pid = 1, .tid = 2,
        .global_pid = 10, .global_tid = 11, .fd = 3,
    };
    ready.item = (struct cw_epoll_dispatch_item){
        .ready_ns = 20, .fd = 4, .data = 44, .fd_generation = 7, .epoll_generation = 9,
    };
    batch = (struct cw_epoll_dispatch_batch){
        .ready_ns = 20, .pid = 1, .tid = 2, .global_pid = 10, .global_tid = 11,
        .epoll_fd = 8, .epoll_generation = 9,
    };
    check(2, 100, 0);
    fd_generation++; check(1, 0, 1); fd_generation--; /* Reused/closed FD. */
    missing_batch = true; check(1, 0, 1); missing_batch = false;
    batch.ready_ns++; check(1, 0, 1); batch.ready_ns--; /* Stale ready batch. */
    batch.epoll_generation++; check(1, 0, 1); batch.epoll_generation--;
    batch.global_tid++; check(1, 0, 1); batch.global_tid--;
    ready.item.flags = CW_EPOLL_DISPATCH_CALLBACK_STARTED; check(1, 0, 0);
    ready.item.flags = CW_EPOLL_DISPATCH_CALLBACK_COMPLETED; check(1, 0, 0);
    ready.item.flags = 0;
    frame.event.global_tid++; check(1, 0, 1); frame.event.global_tid--;
    frame.matched = 0; check(1, 0, 0); /* Unobserved callback never blamed. */
    iterator_error = true; check(0, 0, 2);
    puts("PASS incident snapshot: open frames, FD generations, stale batches, thread identity, consumed entries");
    return 0;
}
