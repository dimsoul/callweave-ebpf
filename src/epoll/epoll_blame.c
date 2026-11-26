// SPDX-License-Identifier: MIT
/* Frozen-map evidence for incident attribution. No callback thread or function
 * is inferred for a ready-only FD: it belongs to the observed polling thread. */
#include "callweave_internal.h"
#include "analysis/callback_blame.h"
#include "epoll/epoll.h"
#include "runtime/runtime_adapter.h"
#include <bpf/bpf.h>
#include <errno.h>
#include <stdio.h>

static bool next_key(struct cw_callback_blame *b, int fd, const void *key, void *next)
{
    if (fd < 0) { b->snapshot_skipped++; return false; }
    if (!bpf_map_get_next_key(fd, key, next)) return true;
    if (errno != ENOENT) b->snapshot_skipped++;
    return false;
}

static bool generation(struct output_options *o, uint32_t pid, int fd, uint32_t expected)
{
    struct cw_epoll_fd_key key = {.pid = pid, .fd = fd};
    uint32_t current = 0;
    return expected && o->epoll_fd_generation_map_fd >= 0 &&
        !bpf_map_lookup_elem(o->epoll_fd_generation_map_fd, &key, &current) && current == expected;
}

void cw_epoll_capture_blame_snapshot(struct output_options *o, uint64_t cutoff)
{
    struct cw_callback_blame *b = o->callback_blame;
    struct cw_epoll_callback_key key, next;
    const void *previous = NULL;
    size_t scanned = 0;
    if (!b || !b->incident) return;

    /* Keep open occupiers before replayed completed records fill the budget. */
    while (!cw_capture_cancelled(o->control) &&
           next_key(b, o->epoll_callback_frames_map_fd, previous, &next)) {
        struct cw_epoll_callback_frame frame;
        if (scanned++ == CW_BLAME_MAX_CALLBACKS) { b->snapshot_budget_hits++; break; }
        key = next; previous = &key;
        if (bpf_map_lookup_elem(o->epoll_callback_frames_map_fd, &key, &frame)) {
            b->snapshot_skipped++; continue;
        }
        if (!frame.matched || frame.event.duration_ns) continue;
        const struct cw_epoll_callback_event *e = &frame.event;
        if (e->global_pid != (uint32_t)(key.pid_tgid >> 32) ||
            e->global_tid != (uint32_t)key.pid_tgid) {
            b->snapshot_skipped++; continue;
        }
        struct cw_blame_callback c = {
            .state = CW_BLAME_RUNNING, .ready_ns = e->ready_ns, .start_ns = e->start_ns,
            .observed_until_ns = cutoff, .pid = e->pid, .tid = e->tid,
            .global_pid = e->global_pid, .global_tid = e->global_tid,
            .address = e->callback_address, .key = e->callback_key, .fd = e->fd,
        };
        snprintf(c.name, sizeof(c.name), "%s", o->epoll_callback_name ? o->epoll_callback_name : "application_callback");
        if (o->runtime_callbacks && e->callback_address)
            cw_runtime_format_callback(o->runtime_callbacks, e->callback_address, c.name, sizeof(c.name));
        cw_callback_blame_add(b, &c);
    }

    struct cw_epoll_dispatch_key ready_key, next_ready;
    previous = NULL; scanned = 0;
    while (!cw_capture_cancelled(o->control) &&
           next_key(b, o->epoll_dispatch_candidates_map_fd, previous, &next_ready)) {
        struct cw_epoll_dispatch_candidate c;
        struct cw_epoll_dispatch_batch batch;
        if (scanned++ == CW_BLAME_MAX_CALLBACKS) { b->snapshot_budget_hits++; break; }
        ready_key = next_ready; previous = &ready_key;
        if (bpf_map_lookup_elem(o->epoll_dispatch_candidates_map_fd, &ready_key, &c)) {
            b->snapshot_skipped++; continue;
        }
        if (c.item.flags & (CW_EPOLL_DISPATCH_CALLBACK_STARTED | CW_EPOLL_DISPATCH_CALLBACK_COMPLETED)) continue;
        if (o->epoll_dispatch_batches_map_fd < 0 ||
            bpf_map_lookup_elem(o->epoll_dispatch_batches_map_fd, &ready_key.pid_tgid, &batch) ||
            c.item.fd != ready_key.fd || batch.ready_ns != c.item.ready_ns ||
            batch.epoll_generation != c.item.epoll_generation ||
            batch.global_pid != (uint32_t)(ready_key.pid_tgid >> 32) ||
            batch.global_tid != (uint32_t)ready_key.pid_tgid ||
            !generation(o, batch.pid, batch.epoll_fd, batch.epoll_generation) ||
            !generation(o, batch.pid, c.item.fd, c.item.fd_generation)) {
            b->snapshot_skipped++; continue;
        }
        struct cw_blame_callback sample = {
            .state = CW_BLAME_READY, .ready_ns = c.item.ready_ns,
            .observed_until_ns = cutoff, .pid = batch.pid, .tid = batch.tid,
            .global_pid = batch.global_pid, .global_tid = batch.global_tid,
            .key = c.item.data, .fd = c.item.fd,
        };
        snprintf(sample.name, sizeof(sample.name), "ready fd=%d (callback entry unobserved)", c.item.fd);
        cw_callback_blame_add(b, &sample);
    }
}
