// SPDX-License-Identifier: MIT
#ifndef CW_FLIGHT_AGE_H
#define CW_FLIGHT_AGE_H
#include "flight/recorder.h"

#define CW_FLIGHT_SCAN_MAPS 7
#define CW_FLIGHT_SCAN_BATCH 256
#define CW_FLIGHT_SCAN_INTERVAL_NS 250000000ULL
enum cw_flight_age_map { CW_AGE_ASYNC_PENDING, CW_AGE_ASYNC_ACTIVE,
    CW_AGE_ASYNC_FINAL, CW_AGE_IO, CW_AGE_READY, CW_AGE_CALLBACK,
    CW_AGE_IO_CALLBACK };
struct cw_flight_age_scan {
    struct { uint64_t key[2]; bool valid; } cursor[CW_FLIGHT_SCAN_MAPS];
    uint64_t next_ns;
};
struct cw_flight_age_maps {
    int fd[CW_FLIGHT_SCAN_MAPS];
    int active_invocations, final_invocations, epoll_batches, fd_generations;
    bool callback_expected;
};
/* Same error contract as libbpf map syscalls: -1 with errno set. Injectable
 * for deterministic tests of deletion/reuse and bounded iteration. */
struct cw_flight_map_ops {
    int (*next)(int, const void *, void *);
    int (*lookup)(int, const void *, void *);
};
bool cw_flight_scan_age(struct cw_flight *, struct cw_flight_age_scan *,
    const struct cw_flight_age_maps *, const struct cw_flight_map_ops *, uint64_t now);
#endif
