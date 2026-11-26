// SPDX-License-Identifier: MIT
/* Same workload in three runtimes: all FDs ready in one batch, one callback
 * occupies the loop for 50 ms while two already-ready callbacks wait. */
#define _GNU_SOURCE
#include "test_check.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#if defined(CW_TEST_LIBEVENT)
#include <event2/event.h>
#elif defined(CW_TEST_LIBUV)
#include <uv.h>
#endif

static int fds[3], handled;
static bool fast, age_hold, age_blame;

__attribute__((noinline)) void blame_dispatch(int fd)
{
    uint64_t value;

    CHECK(read(fd, &value, sizeof(value)) == sizeof(value));
    if (fd == fds[0] && !fast)
        usleep(age_hold || age_blame ? 700000 : 50000);
    handled++;
}

#if defined(CW_TEST_LIBEVENT)
__attribute__((noinline)) void slow_callback(evutil_socket_t fd, short events, void *arg)
{
    (void)events; (void)arg;
    blame_dispatch(fd);
}
__attribute__((noinline)) void fast_callback(evutil_socket_t fd, short events, void *arg)
{
    (void)events; (void)arg;
    blame_dispatch(fd);
}
#elif defined(CW_TEST_LIBUV)
__attribute__((noinline)) void slow_callback(uv_poll_t *handle, int status, int events)
{
    (void)events;
    CHECK(status == 0);
    blame_dispatch(*(int *)handle->data);
}
__attribute__((noinline)) void fast_callback(uv_poll_t *handle, int status, int events)
{
    (void)events;
    CHECK(status == 0);
    blame_dispatch(*(int *)handle->data);
}
#endif

int main(int argc, char **argv)
{
    int i, round;
    uint64_t value = 1;
#if defined(CW_TEST_LIBEVENT)
    struct event_base *base = event_base_new();
    struct event *events[3];

    CHECK(base);
    CHECK(event_base_priority_init(base, 2) == 0);
#elif defined(CW_TEST_LIBUV)
    uv_loop_t loop;
    uv_poll_t handles[3];

    CHECK(uv_loop_init(&loop) == 0);
#else
    int epfd = epoll_create1(EPOLL_CLOEXEC);

    CHECK(epfd >= 0);
#endif
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--fast") && strcmp(argv[1], "--age-hold") && strcmp(argv[1], "--age-blame"))) {
        fprintf(stderr, "usage: %s [--fast|--age-hold|--age-blame]\n", argv[0]);
        return 2;
    }
    fast = argc == 2 && !strcmp(argv[1], "--fast");
    age_hold = argc == 2 && !strcmp(argv[1], "--age-hold");
    age_blame = argc == 2 && !strcmp(argv[1], "--age-blame");
    for (i = 0; i < 3; i++) {
        fds[i] = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        CHECK(fds[i] >= 0);
#if defined(CW_TEST_LIBEVENT)
        events[i] = event_new(base, fds[i], EV_READ | EV_PERSIST,
                             i ? fast_callback : slow_callback, NULL);
        CHECK(events[i]);
        /* Same dispatch priority: all three callbacks consume one ready batch.
         * Different priorities may trigger an intervening epoll poll. */
        CHECK(event_priority_set(events[i], 0) == 0);
        CHECK(event_add(events[i], NULL) == 0);
#elif defined(CW_TEST_LIBUV)
        CHECK(uv_poll_init(&loop, &handles[i], fds[i]) == 0);
        handles[i].data = &fds[i];
        CHECK(uv_poll_start(&handles[i], UV_READABLE,
                             i ? fast_callback : slow_callback) == 0);
#else
        struct epoll_event event = {.events = EPOLLIN, .data.fd = fds[i]};

        CHECK(epoll_ctl(epfd, EPOLL_CTL_ADD, fds[i], &event) == 0);
#endif
    }
    printf("PID %d: %s callback; slow fd=%d; victim fds=%d,%d\n",
           getpid(), fast ? "fast" : age_hold || age_blame ? "700ms" : "50ms", fds[0], fds[1], fds[2]);
    fflush(stdout);
    /* Let the native adapters consume registration events and attach uprobes. */
    usleep(750000);
    for (round = 0; round < 6; round++) {
        int expected = handled + (age_hold ? 1 : 3);

        for (i = 0; i < (age_hold ? 1 : 3); i++)
            CHECK(write(fds[i], &value, sizeof(value)) == sizeof(value));
        while (handled < expected) {
#if defined(CW_TEST_LIBEVENT)
            CHECK(event_base_loop(base, EVLOOP_ONCE) >= 0);
#elif defined(CW_TEST_LIBUV)
            uv_run(&loop, UV_RUN_ONCE);
#else
            struct epoll_event events[3];
            int n = epoll_wait(epfd, events, 3, 500);

            CHECK(n > 0);
            for (i = 0; i < n; i++)
                blame_dispatch(events[i].data.fd);
#endif
        }
        usleep(10000);
    }
    printf("handled=%d\n", handled);
    for (i = 0; i < 3; i++) {
#if defined(CW_TEST_LIBEVENT)
        event_free(events[i]);
#elif defined(CW_TEST_LIBUV)
        uv_close((uv_handle_t *)&handles[i], NULL);
#endif
        close(fds[i]);
    }
#if defined(CW_TEST_LIBEVENT)
    event_base_free(base);
#elif defined(CW_TEST_LIBUV)
    uv_run(&loop, UV_RUN_DEFAULT);
    CHECK(uv_loop_close(&loop) == 0);
#else
    close(epfd);
#endif
    return 0;
}
