#include <jni.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static inline void check(int ok, const char *what)
{
    if (!ok) {
        perror(what);
        abort();
    }
}

static int64_t ticks(void)
{
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((int64_t)hi << 32) | lo;
}

JNIEXPORT jlong JNICALL Java_Bench_ticks(JNIEnv *env, jclass cls)
{
    return ticks();
}

static int64_t now(void)
{
    struct timespec t;
    check(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "clock_gettime");
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void report(const char *name, int count, int64_t cycles)
{
    printf("BENCH %s 1 %d %lld 0\n", name, count, (long long)cycles);
    fflush(stdout);
}

JNIEXPORT jlong JNICALL Java_Bench_work(JNIEnv *env, jclass cls, jint test, jint count, jint seed)
{
    if (test == 1) {
        uint32_t x = seed;
        for (int i = 0; i < count; ++i) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
        }
        return (int32_t)x;
    }
    if (test == 3) {
        for (int i = 0; i < count; i++) {
            int fd = openat(AT_FDCWD, "/system/etc/preloaded-classes", O_RDONLY | O_CLOEXEC);
            check(fd >= 0, "openat");
            check(close(fd) == 0, "close");
        }
        return count;
    }
    int total = 0;
    for (int i = 0; i < count; ++i)
        total += syscall(SYS_gettid) > 0;
    check(total == count, "gettid");
    return total;
}

static void *map(size_t len)
{
    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED, "mmap");
    return p;
}

JNIEXPORT void JNICALL Java_Bench_memory(JNIEnv *env, jclass cls)
{
    int64_t t = ticks();
    for (int i = 0; i < 200000; i++)
        now();
    report("clock", 200000, ticks() - t);

    struct timespec ts;
    t = ticks();
    for (int i = 0; i < 200000; i++)
        check(syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts) == 0, "clock syscall");
    report("clock_raw", 200000, ticks() - t);

    const size_t page = 4096;
    check(sysconf(_SC_PAGESIZE) == page, "page size");
    t = ticks();
    for (int i = 0; i < 1000; i++) {
        void *p = map(page);
        check(munmap(p, page) == 0, "munmap");
    }
    report("map_unmap", 1000, ticks() - t);

    void *p = map(page);
    *(volatile char *)p = 1;
    t = ticks();
    for (int i = 0; i < 2000; i++) {
        check(mprotect(p, page, PROT_READ) == 0, "mprotect R");
        check(mprotect(p, page, PROT_READ | PROT_WRITE) == 0, "mprotect RW");
    }
    report("protect_pair", 2000, ticks() - t);
    check(munmap(p, page) == 0, "munmap");

    size_t length = 64 * 1024 * 1024;
    t = ticks();
    p = map(length);
    int64_t a = ticks();
    for (size_t i = 0; i < length; i += page)
        ((volatile char *)p)[i] = 1;
    int64_t b = ticks();
    for (size_t i = 0; i < length; i += page)
        ((volatile char *)p)[i] = 2;
    int64_t c = ticks();
    check(munmap(p, length) == 0, "munmap");
    int64_t d = ticks();
    report("reserve_64m", 1, a - t);
    report("first_touch", length / page, b - a);
    report("rewrite", length / page, c - b);
    report("map_touch_free", 1, d - t);
}

// 別領域だけを分割する。計測対象は常に同じ1ページで、最後に分割を解消する。
JNIEXPORT void JNICALL Java_Bench_layout(JNIEnv *env, jclass cls)
{
    const size_t page = 4096, len = 2049 * page;
    char *other = map(len);
    void *probe = map(page);
    *(volatile char *)probe = 1;
    int split = 0;
    const int levels[] = {0, 512, 2048, 0};
    for (int step = 0; step < 4; ++step) {
        if (step == 3)
            check(mprotect(other, len, PROT_READ | PROT_WRITE) == 0, "restore");
        while (split < levels[step]) {
            check(mprotect(other + (split + 1) * page, page, PROT_READ) == 0, "split");
            split += 2;
        }
        for (int i = 0; i < 3; ++i) {
            int64_t start = ticks();
            for (int j = 0; j < 300; ++j) {
                check(mprotect(probe, page, PROT_READ) == 0, "probe R");
                check(mprotect(probe, page, PROT_READ | PROT_WRITE) == 0, "probe RW");
            }
            int64_t elapsed = ticks() - start;
            printf("LAYOUT %d %d %d 300 %lld\n", step, levels[step], i, (long long)elapsed);
            fflush(stdout);
        }
    }
    check(munmap(probe, page) == 0 && munmap(other, len) == 0, "munmap");
}
