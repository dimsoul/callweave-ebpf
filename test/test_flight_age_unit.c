// SPDX-License-Identifier: MIT
#include "flight/age.h"
#include "async/async_snapshot.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "age CHECK line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define NOW 2000000000ULL
struct entry { int fd; uint64_t key[2]; size_t key_size, size; unsigned char value[sizeof(struct async_chain_snapshot)]; };
static struct entry entries[600];
static size_t count;
static unsigned reads;
static int mutation, churn;
static void put(int fd, const void *key, size_t key_size, const void *value, size_t size)
{
    CHECK(count < 600 && size <= sizeof(entries[0].value) && key_size <= 16);
    struct entry *e = &entries[count++];
    memset(e, 0, sizeof(*e));
    e->fd = fd; e->key_size = key_size; e->size = size;
    memcpy(e->key, key, key_size); memcpy(e->value, value, size);
}
static int next(int fd, const void *key, void *out)
{
    bool found = !key || churn;
    for (size_t i = 0; i < count; i++) {
        struct entry *e = &entries[i];
        if (e->fd != fd) continue;
        if (found) { memcpy(out, e->key, e->key_size); return 0; }
        if (!memcmp(key, e->key, e->key_size)) found = true;
    }
    errno = ENOENT; return -1;
}
static int lookup(int fd, const void *key, void *out)
{
    for (size_t i = 0; i < count; i++) {
        struct entry *e = &entries[i];
        if (fd != e->fd || memcmp(key, e->key, e->key_size)) continue;
        if ((fd == 3 || fd == 10) && ++reads == 2 && mutation) {
            if (mutation == 1) { errno = ENOENT; return -1; }
            if (mutation == 3) { errno = EIO; return -1; }
            if (fd == 3) ((struct io_uring_request_state *)e->value)->submit_ns = NOW - 1;
            else ((struct io_uring_completion_context *)e->value)->completion_ns = NOW - 1;
        }
        memcpy(out, e->value, e->size); return 0;
    }
    errno = ENOENT; return -1;
}
static const struct cw_flight_map_ops ops = {.next = next, .lookup = lookup};
static struct cw_flight_age_maps maps;
static struct cw_flight_age_scan scan;
static struct cw_flight flight;
static void reset(void)
{
    count = reads = mutation = churn = 0;
    maps = (struct cw_flight_age_maps){.fd = {-1,-1,-1,-1,-1,-1,-1},
        .active_invocations = 6, .final_invocations = 7, .epoll_batches = 8, .fd_generations = 9};
    scan = (struct cw_flight_age_scan){0};
    flight = (struct cw_flight){.age_threshold_ns = 200000000, .after_ns = 1000000000};
}
static void io(uint64_t key, uint64_t start)
{
    struct io_uring_request_state r = {.submit_ns = start, .user_data = key,
        .pid = 12, .tid = 13, .global_pid = 112, .global_tid = 113, .fd = 4,
        .ring_ctx = UINT64_MAX, .opcode = 22};
    maps.fd[CW_AGE_IO] = 3;
    put(3, &key, sizeof(key), &r, sizeof(r));
}
static bool poll(uint64_t now) { return cw_flight_scan_age(&flight, &scan, &maps, &ops, now); }
int main(void)
{
    reset(); io(7, NOW - 300000000);
    CHECK(poll(NOW));
    CHECK(flight.triggered && flight.trigger_retained && flight.age_evidence.state == 3);
    CHECK(flight.age_evidence.key == 7 && flight.trigger_latency_ns == 300000000);
    CHECK(flight.age_evidence.ring_ctx == UINT64_MAX && flight.age_evidence.opcode == 22);
    CHECK(flight.deadline_ns == NOW + 1000000000);
    count = 0; /* recovery cannot erase or overwrite evidence */
    CHECK(!poll(NOW + 500000000));
    char *text = cw_flight_metadata(&flight);
    CHECK(text && strstr(text, "\"trigger_mode\":\"unfinished_age\"") &&
        strstr(text, "\"key\":\"0x0000000000000007\"")); free(text);
    for (int mode = 1; mode <= 3; mode++) {
        reset(); io(7, NOW - 300000000); mutation = mode;
        CHECK(!poll(NOW) && !flight.triggered);
        CHECK(flight.age_scan_errors == (mode == 3 ? 1U : 0U));
    }
    reset(); io(1, 0); io(2, NOW + 1); io(3, NOW - 1000);
    CHECK(!poll(NOW)); /* invalid, future and young timestamps */
    reset(); io(1, NOW - 300000000); flight.frozen = true;
    CHECK(!poll(NOW) && !flight.age_scanned);
    reset(); io(1, NOW - 300000000); flight.draining = true;
    CHECK(!poll(NOW));
    reset(); io(1, NOW - 300000000); flight.age_threshold_ns = 0;
    CHECK(!poll(NOW));
    reset(); io(1, NOW - 1); churn = 1;
    CHECK(!poll(NOW) && flight.age_scanned == CW_FLIGHT_SCAN_BATCH && flight.age_scan_budget_hits == 1);
    CHECK(!poll(NOW + 1) && flight.age_scanned == CW_FLIGHT_SCAN_BATCH);
    reset();
    for (unsigned i = 0; i < 300; i++) io(i, i == 299 ? NOW - 300000000 : NOW + 1000000000);
    CHECK(!poll(NOW) && flight.age_scan_budget_hits == 1);
    CHECK(poll(NOW + CW_FLIGHT_SCAN_INTERVAL_NS) && flight.age_evidence.key == 299);

    struct async_chain_snapshot chain = {.hop_count = 1};
    chain.hops[0] = (struct async_hop_event){.source_ns = NOW - 500000000,
        .pid = 12, .tid = 13, .global_tid = 113, .key = 777, .reserved = 2};
    struct async_context_key_snapshot pending = {.global_pid = 112, .value = 777};
    reset(); maps.fd[0] = 0; put(0, &pending, sizeof(pending), &chain, sizeof(chain));
    CHECK(poll(NOW) && flight.age_evidence.state == 1 && flight.age_evidence.hop == 1);
    chain.hops[0].queue_ns = 100;
    reset(); maps.fd[0] = 0; put(0, &pending, sizeof(pending), &chain, sizeof(chain));
    CHECK(!poll(NOW)); /* target is already consuming the pending entry */
    struct invocation_key_snapshot key = {.pid_tgid = (112ULL << 32) | 113};
    struct invocation_state_snapshot invocation = {.start_ns = NOW - 400000000, .async_stats_done = 1};
    for (int index = 1; index <= 2; index++) {
        reset(); maps.fd[index] = index;
        put(index, &key, sizeof(key), &chain, sizeof(chain));
        put(index == 1 ? 6 : 7, &key, sizeof(key), &invocation, sizeof(invocation));
        CHECK(poll(NOW) && flight.age_evidence.state == 2 && flight.age_evidence.global_tid == 113);
    }
    struct cw_epoll_dispatch_key ready_key = {.pid_tgid = key.pid_tgid, .fd = 4};
    struct cw_epoll_dispatch_candidate ready = {.item = {.fd = 4, .ready_ns = NOW - 300000000,
        .epoll_generation = 1, .fd_generation = 1, .data = 777}};
    struct cw_epoll_dispatch_batch batch = {.ready_ns = ready.item.ready_ns,
        .epoll_fd = 3, .epoll_generation = 1, .pid = 12, .tid = 13};
    uint32_t gen = 1;
    struct cw_epoll_fd_key fd_key = {.pid = 12, .fd = 4}, epfd_key = {.pid = 12, .fd = 3};
    for (unsigned mode = 0; mode < 5; mode++) {
        reset(); maps.fd[4] = 4; maps.callback_expected = mode != 0;
        ready.item.flags = mode == 2 ? CW_EPOLL_DISPATCH_CALLBACK_STARTED : 0;
        gen = mode == 3 ? 2 : 1;
        batch.ready_ns = ready.item.ready_ns + (mode == 4 ? 1 : 0);
        put(4, &ready_key, sizeof(ready_key), &ready, sizeof(ready));
        put(8, &ready_key.pid_tgid, 8, &batch, sizeof(batch));
        put(9, &fd_key, sizeof(fd_key), &gen, sizeof(gen));
        put(9, &epfd_key, sizeof(epfd_key), &gen, sizeof(gen));
        CHECK(poll(NOW) == (mode < 2));
        if (mode < 2) CHECK(flight.age_evidence.state == (mode == 0 ? 6U : 4U));
    }
    struct cw_epoll_callback_key cbkey = {.pid_tgid = key.pid_tgid};
    struct cw_epoll_callback_frame frame = {.matched = 1,
        .event = {.start_ns = NOW - 300000000, .callback_address = 0x1234, .fd = 4}};
    reset(); maps.fd[5] = 5;
    put(5, &cbkey, sizeof(cbkey), &frame, sizeof(frame));
    CHECK(poll(NOW) && flight.age_evidence.state == 5 && flight.age_evidence.callback_address == 0x1234);
    struct io_uring_completion_key completion_key = {.global_pid = 112, .user_data = 0xc011beef};
    struct io_uring_completion_context completion = {.completion_ns = NOW - 300000000,
        .submit_ns = NOW - 900000000, .ring_ctx = UINT64_MAX, .request = 0x1234,
        .result = -9, .cqe_flags = 2, .opcode = 22};
    reset(); maps.fd[CW_AGE_IO_CALLBACK] = 10;
    put(10, &completion_key, sizeof(completion_key), &completion, sizeof(completion));
    CHECK(poll(NOW) && flight.age_evidence.state == 7);
    CHECK(flight.trigger_latency_ns == 300000000 && flight.age_evidence.global_tid == 0);
    CHECK(flight.age_evidence.result == -9 && flight.age_evidence.cqe_flags == 2);
    CHECK(flight.age_evidence.request == 0x1234 && flight.age_evidence.key == 0xc011beef);
    for (int mode = 1; mode <= 3; mode++) {
        reset(); maps.fd[CW_AGE_IO_CALLBACK] = 10; mutation = mode;
        put(10, &completion_key, sizeof(completion_key), &completion, sizeof(completion));
        CHECK(!poll(NOW) && !flight.triggered);
        CHECK(flight.age_scan_errors == (mode == 3 ? 1U : 0U));
    }
    reset(); maps.fd[CW_AGE_IO_CALLBACK] = 10;
    completion.completion_ns = NOW - 1; /* old SQE does not mean old callback wait */
    put(10, &completion_key, sizeof(completion_key), &completion, sizeof(completion));
    CHECK(!poll(NOW));
    puts("PASS flight age: seven maps, recovery, reuse/deletion, FD generations, bounded cursors and throttling");
    return 0;
}
