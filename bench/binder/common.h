#pragma once
#include "binder_test.h"
#include <fcntl.h>
#include <linux/android/binderfs.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static uint64_t ticks(void)
{
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t now(void)
{
    struct timespec t;
    require(!clock_gettime(CLOCK_MONOTONIC, &t), "clock");
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int device(void)
{
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    struct binder_version version;
    uint32_t limit = 0;
    require(fd >= 0 && !ioctl(fd, BINDER_VERSION, &version)
            && version.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION
            && !ioctl(fd, BINDER_SET_MAX_THREADS, &limit), "open binder");
    require(mmap(NULL, 1024 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED, "map");
    return fd;
}

static void enter(int fd)
{
    uint32_t op = BC_ENTER_LOOPER;
    exchange(fd, &op, sizeof op, NULL, 0);
}

static uint32_t acquire(int fd, struct binder_transaction_data t)
{
    struct flat_binder_object obj;
    require(t.data_size == sizeof obj && t.offsets_size == sizeof(binder_size_t), "lookup size");
    memcpy(&obj, (void *)t.data.ptr.buffer, sizeof obj);
    require(obj.hdr.type == BINDER_TYPE_HANDLE && obj.handle, "service handle");
    const struct Ref_command refs[] = {{BC_INCREFS, obj.handle}, {BC_ACQUIRE, obj.handle}};
    exchange(fd, refs, sizeof refs, NULL, 0);
    free_buffer(fd, t);
    return obj.handle;
}

static void mount_binder(void)
{
    struct utsname info;
    require(!uname(&info), "uname");
    printf("Kernel %s\n", info.release);
    require(!mount("binder", "/dev", "binder", 0, NULL), "binderfs");
    if (access("/dev/binder", F_OK)) {
        int ctl = open("/dev/binder-control", O_RDWR);
        struct binderfs_device b = {.name = "binder"};
        require(ctl >= 0 && !ioctl(ctl, BINDER_CTL_ADD, &b), "binder-control");
        close(ctl);
    }
}
