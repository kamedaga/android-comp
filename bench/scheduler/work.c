// The same static binary runs as Linux init and under linux-comp.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

enum { Workers = 18 };
struct worker {
    pthread_t id;
    atomic_int ready, go;
    unsigned cpu, count, checksum;
    uint64_t moved;
};
static struct worker pool[Workers];
static uint64_t begin;

static uint64_t ticks(void)
{
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static unsigned cpu(void)
{
    unsigned a = 1, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return b >> 24;
}

static void check(int ok)
{
    if (!ok) {
        puts("FAIL: scheduler work");
        exit(1);
    }
}

static void *compute(void *arg)
{
    struct worker *w = arg;
    w->cpu = cpu();
    atomic_store(&w->ready, 1);
    while (!atomic_load(&w->go)) usleep(100);
    unsigned x = 1;
    for (unsigned k = 0; k < w->count; ++k) {
        for (int j = 0; j < 500000; ++j) x = x * 1664525U + 1013904223U;
        if (!w->moved && w->cpu != cpu()) w->moved = ticks() - begin;
    }
    w->checksum = x;
    return NULL;
}

static void parallel(unsigned n, int skew)
{
    unsigned counts[256] = {0}, hot = 0;
    for (unsigned i = 0; i < n; ++i) {
        pool[i] = (struct worker){0};
        check(!pthread_create(&pool[i].id, NULL, compute, &pool[i]));
    }
    for (unsigned i = 0; i < n; ++i) {
        while (!atomic_load(&pool[i].ready)) usleep(100);
        unsigned c = pool[i].cpu;
        if (++counts[c] > counts[hot]) hot = c;
    }
    // Make exactly two previously idle workers on one CPU compute. No
    // affinity changes: the scheduler remains free to move either worker.
    unsigned selected = 0;
    for (unsigned i = 0; i < n; ++i)
        if (!skew || (pool[i].cpu == hot && selected < 2)) {
            pool[i].count = skew ? 3600 : 720 / n;
            ++selected;
        }
    check(selected == (skew ? 2 : n));
    begin = ticks();
    for (unsigned i = 0; i < n; ++i) atomic_store(&pool[i].go, 1);
    uint64_t first = 0;
    unsigned checksum = 0;
    for (unsigned i = 0; i < n; ++i) {
        check(!pthread_join(pool[i].id, NULL));
        if (!pool[i].count) continue;
        if (checksum) check(checksum == pool[i].checksum);
        checksum = pool[i].checksum;
        uint64_t moved = pool[i].moved;
        if (moved && (!first || moved < first)) first = moved;
    }
    printf("WORK %s%u %llu %llu %u\n", skew ? "skew" : "parallel", selected,
           (unsigned long long)(ticks()-begin), (unsigned long long)first, checksum);
}

static void *empty(void *arg) { return arg; }

int main(void)
{
    setbuf(stdout, NULL);
    parallel(1, 0);
    parallel(6, 0);
    parallel(Workers, 1);
    uint64_t t = ticks();
    for (int i = 0; i < 100; ++i) {
        pthread_t id;
        check(!pthread_create(&id, NULL, empty, NULL));
        check(!pthread_join(id, NULL));
    }
    printf("WORK clone100 %llu 0 0\n", (unsigned long long)(ticks()-t));
    t = ticks();
    for (int i = 0; i < 20; ++i) {
        int status;
        int pid = fork();
        if (!pid) _exit(0);
        check(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
    }
    printf("WORK fork20 %llu 0 0\n", (unsigned long long)(ticks()-t));
    puts("BENCH_DONE");
    for (;;) pause();
}
