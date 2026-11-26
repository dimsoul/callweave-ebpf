// SPDX-License-Identifier: MIT

#ifndef CALLWEAVE_RUNTIME_REPORT_H
#define CALLWEAVE_RUNTIME_REPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct cw_epoll_callback_event;
struct cw_epoll_dispatch_event;
struct cw_epoll_event;
struct cw_runtime_report;
struct cw_callback_blame;
struct io_uring_callback_event;
struct io_uring_event;
struct io_uring_request_state;
struct io_uring_completion_key;
struct io_uring_completion_context;
struct cw_epoll_dispatch_item;

struct cw_runtime_report *cw_runtime_report_create(const char *mode);
void cw_runtime_report_destroy(struct cw_runtime_report *report);

int cw_runtime_report_capture_io_uring(
    struct cw_runtime_report *report,
    const struct io_uring_event *event,
    const char *operation);
int cw_runtime_report_capture_io_uring_callback(
    struct cw_runtime_report *report,
    const struct io_uring_callback_event *event,
    const char *operation,
    const char *callback_name,
    bool allow_pending);
int cw_runtime_report_capture_open_io_uring(
    struct cw_runtime_report *report, uint64_t request,
    const struct io_uring_request_state *state, uint64_t now_ns,
    const char *operation);
int cw_runtime_report_capture_open_io_callback(struct cw_runtime_report *,
    const struct io_uring_completion_key *, const struct io_uring_completion_context *,
    uint64_t now_ns, const char *operation, const char *callback_name);
int cw_runtime_report_capture_epoll_wait(
    struct cw_runtime_report *report,
    const struct cw_epoll_event *event);
int cw_runtime_report_capture_epoll_dispatch(
    struct cw_runtime_report *report,
    const struct cw_epoll_dispatch_event *event);
int cw_runtime_report_capture_epoll_callback(
    struct cw_runtime_report *report,
    const struct cw_epoll_callback_event *event,
    const char *callback_name);
int cw_runtime_report_capture_open_epoll(
    struct cw_runtime_report *report,
    const struct cw_epoll_dispatch_item *item,
    uint32_t pid, uint32_t tid, uint64_t now_ns,
    const char *callback_name, bool callback_expected);
int cw_runtime_report_capture_open_epoll_callback(
    struct cw_runtime_report *report,
    const struct cw_epoll_callback_event *event, uint64_t now_ns,
    const char *callback_name);
int cw_runtime_report_write_open_json(
    struct cw_runtime_report *report, FILE *stream);

int cw_runtime_report_write(
    struct cw_runtime_report *report, FILE *stream);
int cw_runtime_report_write_blame(
    struct cw_runtime_report *report, FILE *stream,
    const struct cw_callback_blame *blame);
int cw_runtime_report_write_incident(
    struct cw_runtime_report *report, FILE *stream,
    const struct cw_callback_blame *blame, const char *flight_metadata);

#endif
