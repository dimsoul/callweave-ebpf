// SPDX-License-Identifier: GPL-2.0-only
#ifndef CALLWEAVE_CAPTURE_BPF_H
#define CALLWEAVE_CAPTURE_BPF_H

/* One stop gate shared by every producer. Detaching many links can take
 * appreciable time; no new invocation may mutate snapshot maps during it. */
struct {
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u32);
} capture_stop SEC(".maps");

static __always_inline bool cw_capture_is_stopped(void)
{
    __u32 zero = 0;
    __u32 *stopped = bpf_map_lookup_elem(&capture_stop, &zero);

    return stopped && *stopped;
}

#endif
