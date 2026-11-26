// SPDX-License-Identifier: MIT
/* Deterministic stop-time snapshots, not examples of real deadlocks. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

static const char *scenario;
static int task;

__attribute__((noinline)) void submit_task(void *key)
{
    __asm__ volatile("" : : "r"(key) : "memory");
}

__attribute__((noinline)) void worker_task(void *key)
{
    __asm__ volatile("" : : "r"(key) : "memory");
    if (!strcmp(scenario, "worker-return"))
        sleep(30);
    if (!strcmp(scenario, "worker-recover"))
        usleep(700000);
    usleep(10000);
}

__attribute__((noinline)) void final_task(void *key)
{
    __asm__ volatile("" : : "r"(key) : "memory");
    if (!strcmp(scenario, "final-return"))
        sleep(30);
}

__attribute__((noinline)) void unfinished_callback(int fd)
{
    uint64_t value;
    if (!strcmp(scenario, "callback-return"))
        sleep(30);
    if (!strcmp(scenario, "callback-recover"))
        usleep(700000);
    if (read(fd, &value, sizeof(value)) != sizeof(value))
        perror("eventfd read");
}

static void *worker(void *key)
{
    worker_task(key);
    return NULL;
}

static int epoll_case(void)
{
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    int fd = eventfd(0, EFD_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
    uint64_t value = 1;

    if (epfd < 0 || fd < 0 ||
        epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &event) ||
        write(fd, &value, sizeof(value)) != sizeof(value) ||
        epoll_wait(epfd, &event, 1, 1000) != 1) {
        perror("epoll fixture");
        return 1;
    }
    if (!strcmp(scenario, "callback-entry") || !strcmp(scenario, "io-dispatch"))
        sleep(30);
    unfinished_callback(fd);
    /* Remove completed dispatch candidates at the next wait boundary. */
    epoll_wait(epfd, &event, 1, 0);
    close(fd);
    close(epfd);
    sleep(30);
    return 0;
}

int main(int argc, char **argv)
{
    pthread_t thread;
    if (argc != 2) {
        fprintf(stderr, "usage: %s target-entry|worker-return|final-entry|"
                "final-return|complete|callback-entry|callback-return|"
                "callback-complete|worker-recover|callback-recover|io-dispatch\n", argv[0]);
        return 2;
    }
    scenario = argv[1];
    printf("unfinished fixture PID=%d scenario=%s (holds for 30 seconds)\n",
           getpid(), scenario);
    fflush(stdout);
    if (!strncmp(scenario, "callback-", 9) || !strcmp(scenario, "io-dispatch"))
        return epoll_case();
    if (strcmp(scenario, "target-entry") && strcmp(scenario, "worker-return") &&
        strcmp(scenario, "final-entry") && strcmp(scenario, "final-return") &&
        strcmp(scenario, "complete") && strcmp(scenario, "worker-recover")) {
        fprintf(stderr, "unknown scenario: %s\n", scenario);
        return 2;
    }
    submit_task(&task);
    if (!strcmp(scenario, "target-entry"))
        sleep(30);
    if (pthread_create(&thread, NULL, worker, &task) ||
        pthread_join(thread, NULL))
        return 1;
    if (!strcmp(scenario, "final-entry"))
        sleep(30);
    final_task(&task);
    sleep(30);
    return 0;
}
