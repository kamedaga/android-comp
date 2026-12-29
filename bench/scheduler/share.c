// CPU share for two continuously runnable threads in a single-vCPU guest.
// A common TSC deadline lets even a starved worker finish without a watchdog.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

struct worker {
    int nice;
    uint64_t count;
    pthread_t thread;
};

static atomic_int ready;
static atomic_uint_fast64_t start;

static uint64_t ticks(void)
{
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static void check(int ok)
{
    if (!ok) {
        perror("FAIL: share");
        exit(1);
    }
}

static void *run(void *arg)
{
    struct worker *w = arg;
    check(!syscall(SYS_setpriority, 0, 0, w->nice));
    check(syscall(SYS_getpriority, 0, 0) == 20 - w->nice);
    atomic_fetch_add(&ready, 1);
    uint64_t from;
    while (!(from = atomic_load(&start))) usleep(200);
    while (ticks() < from) usleep(100);
    unsigned x = 1;
    uint64_t count = 0;
    while (ticks() < from + 2000000000ULL) {
        for (unsigned j = 0; j < 1024; ++j) x = x * 1664525U + 1013904223U;
        __asm__ volatile("" : "+r"(x));
        ++count;
    }
    w->count = count;
    return NULL;
}

int main(void)
{
    setbuf(stdout, NULL);
    int values[] = {0, 2, 5, 10, 19};
    for (unsigned i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        struct worker w[2] = {{.nice = 0}, {.nice = values[i]}};
        atomic_store(&start, 0);
        atomic_store(&ready, 0);
        for (int j = 0; j < 2; ++j)
            check(!pthread_create(&w[j].thread, NULL, run, &w[j]));
        while (atomic_load(&ready) != 2) usleep(250);
        atomic_store(&start, ticks() + 40000000);
        for (int j = 0; j < 2; ++j) check(!pthread_join(w[j].thread, NULL));
        printf("SHARE %d %lu %lu\n", values[i], (unsigned long)w[0].count, (unsigned long)w[1].count);
    }
    puts("BENCH_DONE");
    return 0;
}
