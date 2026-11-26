// SPDX-License-Identifier: MIT
#include "callweave_internal.h"
#include "async/async_output.h"
#include "async/async_events.h"
#include "epoll/epoll.h"
#include "io_uring/io_uring.h"
#include "io_uring/io_uring_internal.h"
#include "flight/recorder.h"
#include "flight/capture.h"
#include "flight/age.h"
#include <bpf/bpf.h>

void cw_flight_poll_age(struct output_options *o)
{
    if (!o->flight || !o->flight_age_scan || !o->flight->age_threshold_ns ||
        o->flight->triggered || o->flight->draining || !cw_capture_running(o->control)) return;
    const struct cw_flight_map_ops ops = {.next = bpf_map_get_next_key, .lookup = bpf_map_lookup_elem};
    struct cw_flight_age_maps maps = {
        .fd = {
            o->show_async ? o->async_contexts_map_fd : -1,
            o->show_async ? o->active_lineages_map_fd : -1,
            o->show_async ? o->final_lineages_map_fd : -1,
            o->io_uring_mode ? o->io_uring_requests_map_fd : -1,
            o->epoll_mode ? o->epoll_dispatch_candidates_map_fd : -1,
            o->epoll_mode ? o->epoll_callback_frames_map_fd : -1,
            o->io_uring_mode && o->io_uring_callback_name ? o->io_uring_completions_map_fd : -1,
        },
        .active_invocations = o->async_target_invocations_map_fd,
        .final_invocations = o->invocation_states_map_fd,
        .epoll_batches = o->epoll_dispatch_batches_map_fd,
        .fd_generations = o->epoll_fd_generation_map_fd,
        .callback_expected = o->epoll_callback_name || o->libuv_mode || o->libevent_mode,
    };
    if (cw_flight_scan_age(o->flight, o->flight_age_scan, &maps, &ops, monotonic_time_ns())) {
        const struct cw_flight_age_evidence *e = &o->flight->age_evidence;
        fprintf(stderr, "Flight recorder triggered: %s, age %.3f ms, global PID/TID %u/%u, "
            "key=0x%016llx; post-window %.3f s. This is an observation, not proof of a hang.\n",
            o->flight->trigger_kind, (double)o->flight->trigger_latency_ns / 1e6,
            e->global_pid, e->global_tid, (unsigned long long)e->key,
            (double)o->flight->after_ns / 1e9);
    }
}

static uint64_t add(uint64_t a, uint64_t b)
{ return a > UINT64_MAX - b ? UINT64_MAX : a + b; }
static int record(struct output_options *o, void *data, size_t size,
                  uint64_t event_ns, uint64_t latency, const char *kind, cw_flight_handler handler)
{
    if (!o->flight->draining) {
        cw_capture_drain_signals(o->control);
        if (!cw_capture_running(o->control)) return 1;
    } else if (cw_capture_cancelled(o->control)) return 1;
    cw_flight_poll_age(o); /* Also scan when a hot ring never becomes idle. */
    bool was_triggered = o->flight->triggered;
    /* Queued transport is drained after detach, but belongs to the capture
     * cutoff. Finalization latency must not age out the quiet tail. */
    uint64_t received_ns = o->flight->draining ? o->flight->stopped_ns : monotonic_time_ns();
    int error = cw_flight_add(o->flight, received_ns, event_ns, latency, kind, handler, data, size);
    if (!was_triggered && o->flight->triggered)
        fprintf(stderr, "Flight recorder triggered: %s %.3f ms; post-window %.3f s.\n",
                o->flight->trigger_kind, (double)latency / 1e6, (double)o->flight->after_ns / 1e9);
    if (error) {
        o->export_failed = true;
        cw_capture_request_stop(o->control, CW_STOP_OUTPUT_ERROR);
    }
    if (!error && !o->flight->draining && o->flight->triggered &&
        monotonic_time_ns() >= o->flight->deadline_ns) {
        cw_capture_request_stop(o->control, CW_STOP_DURATION);
        return 1; /* Bound a busy ring-buffer drain as well as an idle poll. */
    }
    return error;
}
bool cw_flight_cancelled(void *context)
{
    struct output_options *o = context;
    return o->export_failed || cw_capture_cancelled(o->control);
}
int cw_flight_async(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return handle_event(context, data, size);
    if (!o->flight->draining) {
        cw_capture_drain_signals(o->control);
        if (!cw_capture_running(o->control)) return 1;
    }
    cw_flight_poll_age(o);
    if (!o->flight->draining && o->flight->triggered &&
        monotonic_time_ns() >= o->flight->deadline_ns) {
        cw_capture_request_stop(o->control, CW_STOP_DURATION);
        return 1;
    }
    const struct stack_trace_event *e = data;
    if (size < offsetof(struct stack_trace_event, stack) || e->event_type != EVENT_RETURN ||
        !e->async_hop_count || e->async_hop_count > MAX_ASYNC_HOPS) return 0;
    uint64_t total = 0;
    for (unsigned i = 0; i < e->async_hop_count; i++)
        total = add(total, add(e->async_hops[i].queue_ns, e->async_hops[i].target_ns));
    return record(o, data, size, e->timestamp_ns, total,
                  e->async_truncated ? NULL : "async total", handle_event);
}
int cw_flight_io(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return cw_io_uring_handle_event(context, data, size);
    const struct io_uring_event *e = data;
    if (size < sizeof(*e)) return 0;
    cw_io_uring_cache_fd_resource(o, e->fd);
    return record(o, data, size, e->timestamp_ns, e->duration_ns, "SQE to CQE", cw_io_uring_handle_event);
}
int cw_flight_io_callback(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return cw_io_uring_handle_callback_event(context, data, size);
    const struct io_uring_callback_event *e = data;
    if (size < sizeof(*e)) return 0;
    return record(o, data, size, e->timestamp_ns, e->callback_delay_ns,
                  "CQE to callback", cw_io_uring_handle_callback_event);
}
int cw_flight_epoll(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return cw_epoll_handle_event(context, data, size);
    const struct cw_epoll_event *e = data;
    if (size < sizeof(*e)) return 0;
    cw_epoll_observe_ready(o, e);
    /* epoll waiting alone can be healthy idle time; never trigger on it. */
    return record(o, data, size, e->timestamp_ns, 0, NULL, cw_epoll_handle_event);
}
int cw_flight_dispatch(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return cw_epoll_handle_dispatch_event(context, data, size);
    const struct cw_epoll_dispatch_event *e = data;
    if (size < sizeof(*e)) return 0;
    uint64_t delay = e->item.first_io_ns >= e->item.ready_ns ? e->item.first_io_ns - e->item.ready_ns : 0;
    return record(o, data, size, e->timestamp_ns, delay,
                  (e->item.flags & CW_EPOLL_DISPATCH_CONSUMED) && e->item.first_io_ns ?
                      "ready to I/O" : NULL, cw_epoll_handle_dispatch_event);
}
int cw_flight_callback(void *context, void *data, size_t size)
{
    struct output_options *o = context;
    if (!o->flight) return cw_epoll_handle_callback_event(context, data, size);
    const struct cw_epoll_callback_event *e = data;
    if (size < sizeof(*e)) return 0;
    return record(o, data, size, e->timestamp_ns, add(e->delay_ns, e->duration_ns),
                  "ready to callback return", cw_epoll_handle_callback_event);
}
