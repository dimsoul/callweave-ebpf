// SPDX-License-Identifier: MIT
/* A single producer and worker: normal work, one slow request, recovery. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t available = PTHREAD_COND_INITIALIZER;
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
static bool ready, exiting, fast, burst;
static unsigned request;
__attribute__((noinline)) void flight_submit(void *key)
{ __asm__ volatile("" : : "r"(key) : "memory"); }
__attribute__((noinline)) void flight_work(void *key)
{
    unsigned n = *(unsigned *)key;
    __asm__ volatile("" : : "r"(key) : "memory");
    if (!fast && n == 12) usleep(80000);
    else if (!burst) usleep(2000);
}
static void *worker(void *unused)
{
    (void)unused;
    pthread_mutex_lock(&mutex);
    for (;;) {
        while (!ready && !exiting) pthread_cond_wait(&available, &mutex);
        if (exiting) break;
        pthread_mutex_unlock(&mutex);
        flight_work(&request);
        pthread_mutex_lock(&mutex);
        ready = false;
        pthread_cond_signal(&done);
    }
    pthread_mutex_unlock(&mutex);
    return NULL;
}
int main(int argc, char **argv)
{
    pthread_t thread;
    fast = argc == 2 && !strcmp(argv[1], "--fast");
    burst = argc == 2 && !strcmp(argv[1], "--burst");
    if (pthread_create(&thread, NULL, worker, NULL)) return 1;
    for (unsigned i = 0; i < (burst ? 200000U : 200U); i++) {
        pthread_mutex_lock(&mutex);
        request = i;
        flight_submit(&request);
        ready = true;
        pthread_cond_signal(&available);
        while (ready) pthread_cond_wait(&done, &mutex);
        pthread_mutex_unlock(&mutex);
        if (!burst) usleep(10000);
    }
    pthread_mutex_lock(&mutex);
    exiting = true;
    pthread_cond_signal(&available);
    pthread_mutex_unlock(&mutex);
    pthread_join(thread, NULL);
    return 0;
}
