// SPDX-License-Identifier: MIT
#include "flight/age.h"
#include "async/async_snapshot.h"
#include <errno.h>
#include <string.h>

union scan_key {
    uint64_t words[2];
    struct async_context_key_snapshot pending;
    struct invocation_key_snapshot invocation;
    struct cw_epoll_dispatch_key ready;
    struct cw_epoll_callback_key callback;
    struct io_uring_completion_key completion;
};
_Static_assert(sizeof(union scan_key) == 16, "age scanner cursor size");

static bool lookup(struct cw_flight *f, const struct cw_flight_map_ops *ops,
                   int fd, const void *key, void *value)
{
    if (fd < 0) return false;
    if (!ops->lookup(fd, key, value)) return true;
    if (errno != ENOENT) f->age_scan_errors++;
    return false;
}

static bool generation_matches(struct cw_flight *f, const struct cw_flight_map_ops *ops,
    int fd, uint32_t pid, int32_t resource, uint32_t expected)
{
    struct cw_epoll_fd_key key = {.pid = pid, .fd = resource};
    uint32_t generation;
    return expected && lookup(f, ops, fd, &key, &generation) && generation == expected;
}

static bool read_evidence(struct cw_flight *f, const struct cw_flight_age_maps *m,
    const struct cw_flight_map_ops *ops, unsigned index, const union scan_key *key,
    struct cw_flight_age_evidence *e)
{
    memset(e, 0, sizeof(*e));
    e->fd = -1;
    e->opcode = 255;
    if (index <= CW_AGE_ASYNC_FINAL) {
        struct async_chain_snapshot chain;
        if (!lookup(f, ops, m->fd[index], key, &chain) || !chain.hop_count ||
            chain.hop_count > MAX_ASYNC_HOPS) return false;
        const struct async_hop_event *h = &chain.hops[chain.hop_count - 1];
        e->key = h->key;
        uint32_t id = h->reserved & ASYNC_HOP_ID_MASK;
        e->hop = id ? id - 1 : 0;
        if (index == CW_AGE_ASYNC_PENDING) {
            /* Target entry mutates queue_ns before deleting the pending key. */
            if (h->queue_ns || h->target_ns) return false;
            e->state = 1;
            e->start_ns = h->source_ns;
            e->pid = h->pid;
            e->tid = h->tid;
            e->global_pid = key->pending.global_pid;
            e->global_tid = h->global_tid;
        } else {
            struct invocation_state_snapshot invocation;
            int fd = index == CW_AGE_ASYNC_ACTIVE ? m->active_invocations : m->final_invocations;
            if (!lookup(f, ops, fd, key, &invocation) || h->target_ns ||
                invocation.start_ns < h->source_ns) return false;
            e->state = 2;
            e->start_ns = invocation.start_ns;
            /* These map keys use host IDs, not the submitter's namespace IDs. */
            e->global_pid = key->invocation.pid_tgid >> 32;
            e->global_tid = (uint32_t)key->invocation.pid_tgid;
            e->depth = key->invocation.depth;
        }
    } else if (index == CW_AGE_IO) {
        struct io_uring_request_state r;
        if (!lookup(f, ops, m->fd[index], key, &r)) return false;
        e->state = 3;
        e->start_ns = r.submit_ns;
        e->key = r.user_data;
        e->ring_ctx = r.ring_ctx;
        e->opcode = r.opcode;
        e->pid = r.pid; e->tid = r.tid;
        e->global_pid = r.global_pid; e->global_tid = r.global_tid;
        e->fd = r.fd;
    } else if (index == CW_AGE_READY) {
        struct cw_epoll_dispatch_candidate c;
        struct cw_epoll_dispatch_batch batch;
        if (!lookup(f, ops, m->fd[index], key, &c)) return false;
        uint32_t done = m->callback_expected ?
            CW_EPOLL_DISPATCH_CALLBACK_STARTED | CW_EPOLL_DISPATCH_CALLBACK_COMPLETED :
            CW_EPOLL_DISPATCH_CONSUMED;
        if (c.item.flags & done) return false;
        if (!lookup(f, ops, m->epoll_batches, &key->ready.pid_tgid, &batch) ||
            batch.ready_ns != c.item.ready_ns ||
            batch.epoll_generation != c.item.epoll_generation ||
            !generation_matches(f, ops, m->fd_generations, batch.pid,
                batch.epoll_fd, batch.epoll_generation) ||
            !generation_matches(f, ops, m->fd_generations, batch.pid,
                c.item.fd, c.item.fd_generation)) return false;
        e->state = m->callback_expected ? 4 : 6;
        e->start_ns = c.item.ready_ns;
        e->key = c.item.data;
        e->pid = batch.pid; e->tid = batch.tid;
        e->global_pid = batch.global_pid; e->global_tid = batch.global_tid;
        e->fd = c.item.fd; e->fd_generation = c.item.fd_generation;
    } else if (index == CW_AGE_IO_CALLBACK) {
        struct io_uring_completion_context c;
        if (!lookup(f, ops, m->fd[index], key, &c)) return false;
        e->state = 7;
        e->start_ns = c.completion_ns;
        e->key = key->completion.user_data;
        e->global_pid = key->completion.global_pid;
        /* No callback thread has been observed. Do not reuse submitter TID. */
        e->ring_ctx = c.ring_ctx;
        e->opcode = c.opcode;
        e->request = c.request;
        e->result = c.result;
        e->cqe_flags = c.cqe_flags;
    } else {
        struct cw_epoll_callback_frame frame;
        if (!lookup(f, ops, m->fd[index], key, &frame) || !frame.matched ||
            frame.event.duration_ns) return false;
        e->state = 5;
        e->depth = key->callback.depth;
        e->start_ns = frame.event.start_ns;
        e->key = frame.event.callback_key;
        e->callback_address = frame.event.callback_address;
        e->pid = frame.event.pid; e->tid = frame.event.tid;
        e->global_pid = frame.event.global_pid; e->global_tid = frame.event.global_tid;
        e->fd = frame.event.fd; e->fd_generation = frame.event.fd_generation;
        /* A running callback may legitimately close its FD: its return is
         * tracked by the invocation frame, not the FD's current generation. */
    }
    return true;
}

bool cw_flight_scan_age(struct cw_flight *f, struct cw_flight_age_scan *scan,
    const struct cw_flight_age_maps *maps, const struct cw_flight_map_ops *ops, uint64_t now)
{
    if (!f->age_threshold_ns || f->triggered || f->frozen || f->draining || now < scan->next_ns)
        return false;
    scan->next_ns = now > UINT64_MAX - CW_FLIGHT_SCAN_INTERVAL_NS ? UINT64_MAX :
        now + CW_FLIGHT_SCAN_INTERVAL_NS;
    for (unsigned i = 0; i < CW_FLIGHT_SCAN_MAPS; i++) {
        if (maps->fd[i] < 0) continue;
        unsigned step;
        for (step = 0; step < CW_FLIGHT_SCAN_BATCH; step++) {
            union scan_key key = {0};
            if (ops->next(maps->fd[i], scan->cursor[i].valid ? scan->cursor[i].key : NULL, &key)) {
                if (errno != ENOENT) f->age_scan_errors++;
                scan->cursor[i].valid = false;
                break;
            }
            memcpy(scan->cursor[i].key, &key, sizeof(key));
            scan->cursor[i].valid = true;
            f->age_scanned++;
            struct cw_flight_age_evidence first, second;
            if (!read_evidence(f, maps, ops, i, &key, &first) || !first.start_ns ||
                first.start_ns > now || now - first.start_ns < f->age_threshold_ns) continue;
            /* No map iterator snapshot is atomic with BPF writers. Re-read
             * eligible identity + start + stage before firing; disappearance,
             * key reuse and stage transitions must not fire stale evidence. */
            if (read_evidence(f, maps, ops, i, &key, &second) &&
                !memcmp(&first, &second, sizeof(first)) && cw_flight_trigger_age(f, now, &second))
                return true;
        }
        /* A deleted cursor can make GET_NEXT_KEY restart at the beginning;
         * this cap is mandatory even for a nominally small map. */
        if (step == CW_FLIGHT_SCAN_BATCH) f->age_scan_budget_hits++;
    }
    return false;
}
