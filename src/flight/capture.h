// SPDX-License-Identifier: MIT
#ifndef CW_FLIGHT_CAPTURE_H
#define CW_FLIGHT_CAPTURE_H
#include <stdbool.h>
#include <stddef.h>
int cw_flight_async(void *, void *, size_t);
int cw_flight_io(void *, void *, size_t);
int cw_flight_io_callback(void *, void *, size_t);
int cw_flight_epoll(void *, void *, size_t);
int cw_flight_dispatch(void *, void *, size_t);
int cw_flight_callback(void *, void *, size_t);
bool cw_flight_cancelled(void *);
struct output_options;
void cw_flight_poll_age(struct output_options *);
#endif
