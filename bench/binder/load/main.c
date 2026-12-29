#define _GNU_SOURCE
#include "../common.h"
#include <pthread.h>
#include <stdatomic.h>
#include <sys/syscall.h>

enum { Clients = 8, MaxSamples = 262144, Lookup = 1, Shared, Rpc, Object = 1, File = 2 };
struct Packet {
    struct flat_binder_object object;
    struct binder_fd_object file;
    uint64_t seq, worker;
};
_Static_assert(sizeof(struct Packet) == 64, "fixed wire size");
struct Samples {
    _Alignas(64) atomic_uint ready, done;
    unsigned count, workers;
    uint64_t start, end;
    // Oversubscribed guests can take more than 2^32 TSC ticks for one RPC.
    uint64_t cycles[MaxSamples];
};
struct Control {
    atomic_uint phase, go, stop;
    unsigned mode, clients;
    struct Samples sample[Clients];
};
static struct Control *control;
static int binder, shared_fd;
static atomic_uint entered;
static const binder_size_t zero;
static const struct flat_binder_object service = {
    .hdr.type = BINDER_TYPE_BINDER, .binder = 0x1000, .cookie = 0x1008,
    .flags = FLAT_BINDER_FLAG_ACCEPTS_FDS
};
static const struct flat_binder_object callback = {
    .hdr.type = BINDER_TYPE_BINDER, .binder = 0x2000, .cookie = 0x2008
};

static int memory(size_t size)
{
    int fd = syscall(SYS_memfd_create, "bench", MFD_CLOEXEC);
    require(fd >= 0 && !ftruncate(fd, size), "memfd");
    return fd;
}
static void map_control(int fd)
{
    control = mmap(NULL, sizeof *control, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(control != MAP_FAILED, "control mmap");
}
static void *worker(void *arg)
{
    struct Notices notices = {0};
    enter(binder);
    ++entered;
    for (;;) {
        struct binder_transaction_data t;
        unsigned char buf[512];
        size_t n = exchange(binder, NULL, 0, buf, sizeof buf);
        unsigned event = events(binder, buf, n, &t, &notices);
        if (!event) continue;
        require(event == BR_TRANSACTION, "request");
        if (t.code == Lookup) {
            require(!t.target.ptr, "context");
            // Hold one strong reference per client, as for a registered callback.
            acquire(binder, t);
            call(binder, BC_REPLY, 0, 0, 0, &service, sizeof service, &zero, 1, NULL, &notices);
            continue;
        }
        require(t.target.ptr == service.binder, "destination");
        if (t.code == Shared) {
            struct binder_fd_object file = {.hdr.type = BINDER_TYPE_FD, .fd = shared_fd};
            free_buffer(binder, t);
            call(binder, BC_REPLY, 0, 0, 0, &file, sizeof file, &zero, 1, NULL, &notices);
            continue;
        }
        unsigned mode = t.code - Rpc;
        const struct Packet *p = (void *)t.data.ptr.buffer;
        require(mode <= 3 && t.data_size == sizeof *p
                && t.offsets_size == __builtin_popcount(mode) * sizeof(binder_size_t), "request layout");
        if (mode & Object)
            require(p->object.hdr.type == BINDER_TYPE_HANDLE && p->object.handle, "object");
        if (mode & File)
            require(p->file.hdr.type == BINDER_TYPE_FD && !close(p->file.fd), "received fd");
        struct Packet reply = {.seq = p->seq, .worker = (uintptr_t)arg};
        struct __attribute__((packed)) {
            struct Transaction_command reply;
            struct Free_command release;
        } op = {{BC_REPLY, {.data_size = sizeof reply, .data.ptr.buffer = (uintptr_t)&reply}},
                {BC_FREE_BUFFER, t.data.ptr.buffer}};
        exchange(binder, &op, sizeof op, NULL, 0);
    }
    return NULL;
}

static unsigned rpc(uint32_t handle, unsigned mode, struct Packet *p, struct Notices *notices)
{
    const binder_size_t offsets[] = {0, sizeof p->object};
    unsigned count = __builtin_popcount(mode);
    struct binder_transaction_data t;
    ++p->seq;
    require(call(binder, BC_TRANSACTION, handle, Rpc + mode, 0, p, sizeof *p,
                 offsets + (mode == File), count, &t, notices) == BR_REPLY
            && t.data_size == sizeof *p, "RPC");
    const struct Packet *r = (void *)t.data.ptr.buffer;
    require(r->seq == p->seq && r->worker < Clients, "reply sequence");
    unsigned worker_id = r->worker;
    free_buffer(binder, t);
    return worker_id;
}

static void client(unsigned id)
{
    struct Notices notices = {0};
    struct binder_transaction_data t;
    binder = device();
    enter(binder);
    require(call(binder, BC_TRANSACTION, 0, Lookup, 0, &callback, sizeof callback, &zero, 1,
                 &t, &notices) == BR_REPLY, "lookup");
    uint32_t handle = acquire(binder, t);
    require(call(binder, BC_TRANSACTION, handle, Shared, TF_ACCEPT_FDS, NULL, 0, NULL, 0,
                 &t, &notices) == BR_REPLY && t.data_size == sizeof(struct binder_fd_object), "control");
    struct binder_fd_object file;
    memcpy(&file, (void *)t.data.ptr.buffer, sizeof file);
    require(file.hdr.type == BINDER_TYPE_FD, "control fd");
    map_control(file.fd);
    free_buffer(binder, t);
    struct Packet p = {.object = callback, .file = {.hdr.type = BINDER_TYPE_FD, .fd = memory(4096)},
                       .seq = (uint64_t)id << 48};
    struct Samples *s = &control->sample[id];
    memset(s->cycles, 0, sizeof s->cycles);
    unsigned last = 0;
    for (;;) {
        unsigned phase;
        while ((phase = atomic_load(&control->phase)) == last) usleep(2000);
        last = phase;
        if (id >= control->clients) continue;
        unsigned mode = control->mode;
        for (int i = 0; i < 64; ++i) rpc(handle, mode, &p, &notices);
        s->ready = phase;
        while (control->go != phase) usleep(100);
        unsigned count = 0, mask = 0;
        s->start = ticks();
        do {
            uint64_t start = ticks();
            unsigned w = rpc(handle, mode, &p, &notices);
            uint64_t elapsed = ticks() - start;
            require(count < MaxSamples, "sample overflow");
            s->cycles[count++] = elapsed;
            mask |= 1u << w;
        } while (control->stop != phase);
        s->end = ticks();
        s->count = count;
        s->workers = mask;
        s->done = phase;
    }
}

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static uint64_t pooled[Clients * MaxSamples];

static void run(unsigned clients, unsigned threads, unsigned mode)
{
    unsigned phase = control->phase + 1;
    printf("START %u %u %u\n", clients, threads, mode);
    control->clients = clients;
    control->mode = mode;
    control->phase = phase;
    for (unsigned i = 0; i < clients; ++i)
        while (control->sample[i].ready != phase) usleep(200);
    uint64_t ns = now(), start = ticks();
    control->go = phase;
    usleep(mode ? 1500000 : 500000);
    control->stop = phase;
    uint64_t interval = ticks() - start;
    ns = now() - ns;
    unsigned count = 0, mask = 0, min = MaxSamples, max = 0;
    uint64_t end = start, skew = 0, sum = 0;
    for (unsigned i = 0; i < clients; ++i) {
        struct Samples *s = &control->sample[i];
        while (s->done != phase) usleep(200);
        if (s->start - start > skew) skew = s->start - start;
        if (s->end > end) end = s->end;
        if (s->count < min) min = s->count;
        if (s->count > max) max = s->count;
        mask |= s->workers;
        memcpy(pooled + count, s->cycles, sizeof(*pooled) * s->count);
        count += s->count;
    }
    for (unsigned i = 0; i < count; ++i) sum += pooled[i];
    qsort(pooled, count, sizeof(*pooled), compare);
    printf("LOAD %u %u %u %u %lu %lu %lu %lu %lu %u %u %u %lu %lu %lu\n",
           clients, threads, mode, count, end - start, sum, pooled[(count-1)/2],
           pooled[count - 1 - count/100], pooled[count-1], __builtin_popcount(mask),
           min, max, skew, interval, ns);
}

static void server(int ready, unsigned threads)
{
    binder = device();
    shared_fd = memory(sizeof *control);
    map_control(shared_fd);
    struct flat_binder_object mgr = {.hdr.type = BINDER_TYPE_BINDER};
    require(!ioctl(binder, BINDER_SET_CONTEXT_MGR_EXT, &mgr), "manager");
    require(threads && threads <= Clients && !(threads & (threads - 1)), "pool size");
    unsigned pool = 0;
    while (pool < threads) {
        pthread_t tid;
        require(!pthread_create(&tid, NULL, worker, (void *)(uintptr_t)pool), "worker");
        ++pool;
    }
    while (entered < pool) usleep(500);
    if (ready >= 0) require(write(ready, "R", 1) == 1, "ready");
    // All clients register before the first timed call.
    control->clients = Clients;
    control->phase = 1;
    for (unsigned i = 0; i < Clients; ++i)
        while (control->sample[i].ready != 1) usleep(500);
    control->go = 1;
    usleep(50000);
    control->stop = 1;
    for (unsigned i = 0; i < Clients; ++i)
        while (control->sample[i].done != 1) usleep(500);
    for (unsigned clients = 1; clients <= Clients; clients *= 2)
        run(clients, threads, 0);
    if (threads == 1 || threads == Clients)
        for (unsigned mode = 1; mode <= 3; ++mode) run(threads, threads, mode);
    puts("BENCH_DONE");
    for (;;) pause();
}

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    if (argc == 2 && !strcmp(argv[1], "clock")) {
        uint64_t ns = now(), start = ticks();
        usleep(250000);
        uint64_t stop = ticks();
        printf("%.6f\n", (double)(stop - start) / (now() - ns));
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "server")) server(-1, atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "client")) client(atoi(argv[2]));
    require(getpid() == 1, "guest init");
    mount_binder();
    int pipefd[2];
    require(!pipe(pipefd), "pipe");
    pid_t pid = fork();
    require(pid >= 0, "fork server");
    if (!pid) server(pipefd[1], atoi(getenv("BINDER_POOL") ?: "0"));
    char state;
    require(read(pipefd[0], &state, 1) == 1, "ready");
    for (unsigned i = 0; i < Clients; ++i) {
        pid = fork();
        require(pid >= 0, "fork client");
        if (!pid) client(i);
    }
    for (;;) pause();
}
