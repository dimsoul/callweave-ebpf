// SPDX-License-Identifier: MIT
#ifndef CW_ASYNC_SNAPSHOT_H
#define CW_ASYNC_SNAPSHOT_H
#include "async_events.h"

/* Userspace mirrors of the BPF maps, shared by stop-time and live readers. */
struct async_context_key_snapshot {
    uint32_t global_pid, reserved;
    uint64_t value;
};
struct invocation_key_snapshot {
    uint64_t pid_tgid;
    uint32_t depth, reserved;
};
struct invocation_state_snapshot {
    uint64_t start_ns, offcpu_ns, blocked_ns, runqueue_ns;
    struct wait_resource wait;
    uint32_t async_stats_done, reserved;
};
struct async_chain_snapshot {
    uint32_t hop_count, truncated;
    struct async_hop_event hops[MAX_ASYNC_HOPS];
};
#endif
