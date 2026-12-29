#define _GNU_SOURCE
#include "common.h"

enum { Lookup = 1, Echo, Send, Last, Ack };
static unsigned char payload[65536];
static struct Notices notices;

static struct binder_transaction_data receive(int fd)
{
    struct binder_transaction_data data;
    unsigned char buffer[512];
    uint32_t event;
    do {
        size_t n = exchange(fd, NULL, 0, buffer, sizeof buffer);
        event = events(fd, buffer, n, &data, &notices);
    } while (!event);
    require(event == BR_TRANSACTION, "receive");
    return data;
}

static void send_oneway(int fd, uint32_t handle, uint32_t code, const void *p, size_t size)
{
    struct Transaction_command op = {BC_TRANSACTION, {.target.handle = handle, .code = code,
        .flags = TF_ONE_WAY, .data_size = size, .data.ptr.buffer = (uintptr_t)p}};
    exchange(fd, &op, sizeof op, NULL, 0);
}

static const binder_size_t offset;
static const struct flat_binder_object service = {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x1000, .cookie = 0x1008};
static const struct flat_binder_object callback = {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x2000, .cookie = 0x2008};

static void server(int fd, int ready)
{
    struct flat_binder_object context = {.hdr.type = BINDER_TYPE_BINDER};
    require(!ioctl(fd, BINDER_SET_CONTEXT_MGR_EXT, &context), "set manager");
    enter(fd);
    if (ready >= 0) require(write(ready, "R", 1) == 1, "ready");
    struct binder_transaction_data t = receive(fd);
    require(t.code == Lookup && !t.target.ptr, "lookup");
    uint32_t peer = acquire(fd, t);
    call(fd, BC_REPLY, 0, 0, 0, &service, sizeof service, &offset, 1, NULL, &notices);
    unsigned count = 0;
    for (;;) {
        t = receive(fd);
        require(t.target.ptr == service.binder && t.data_size <= sizeof payload, "service");
        const unsigned char *p = (const void *)t.data.ptr.buffer;
        if (t.code == Echo) {
            // 返信と受信バッファの解放を同じ ioctl にまとめる。
            struct __attribute__((packed)) {
                struct Transaction_command reply;
                struct Free_command release;
            } op = {{BC_REPLY, {.data_size = t.data_size, .data.ptr.buffer = (uintptr_t)p}},
                    {BC_FREE_BUFFER, t.data.ptr.buffer}};
            exchange(fd, &op, sizeof op, NULL, 0);
        } else {
            require((t.code == Send || t.code == Last) && (t.flags & TF_ONE_WAY), "oneway");
            if (t.data_size) require(p[0] == count && p[t.data_size - 1] == 0x5a, "oneway data");
            ++count;
            free_buffer(fd, t);
            if (t.code == Last) {
                send_oneway(fd, peer, Ack, &count, sizeof count);
                count = 0;
            }
        }
    }
}

static void roundtrip(int fd, uint32_t handle, size_t n, unsigned window, int check)
{
    struct binder_transaction_data t;
    if (!window) {
        require(call(fd, BC_TRANSACTION, handle, Echo, 0, payload, n, NULL, 0, &t, &notices) == BR_REPLY
                && t.data_size == n, "echo");
        if (check && n) require(!memcmp(payload, (void *)t.data.ptr.buffer, n), "echo data");
    } else {
        for (unsigned j = 0; j < window; ++j) {
            payload[0] = j;
            send_oneway(fd, handle, j + 1 == window ? Last : Send, payload, n);
        }
        t = receive(fd);
        unsigned count;
        require(t.target.ptr == callback.binder && t.code == Ack && t.data_size == sizeof count, "ack");
        memcpy(&count, (void *)t.data.ptr.buffer, sizeof count);
        require(count == window, "batch length");
    }
    free_buffer(fd, t);
}

static int compare(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void client(int fd)
{
    enter(fd);
    struct binder_transaction_data t;
    require(call(fd, BC_TRANSACTION, 0, Lookup, 0, &callback, sizeof callback, &offset, 1, &t, &notices) == BR_REPLY, "get service");
    uint32_t handle = acquire(fd, t);
    const unsigned sizes[] = {0, 64, 256, 432, 433, 464, 465, 480, 481, 512, 1024, 4096, 65536};
    static uint64_t elapsed[32768];
    for (unsigned async = 0; async <= 1; ++async) {
        for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
            unsigned n = sizes[i], window = async ? (n > 4096 ? 4 : 16) : 0;
            unsigned batch = window ? window : 1;
            // ウォームアップを計測し、速い組み合わせだけ反復数を増やす。
            unsigned warm = 32 / batch;
            memset(payload, 0x5a, sizeof payload);
            for (unsigned j = 0; j < warm; ++j)
                roundtrip(fd, handle, n, window, 1);
            uint64_t probe = ticks();
            for (unsigned j = 0; j < warm; ++j)
                roundtrip(fd, handle, n, window, 0);
            uint64_t per = (ticks() - probe) / 32;
            unsigned loops = (per < 200000 ? 32768 : per < 1500000 ? 2048 : 128) / batch;
            uint64_t ns = now(), start = ticks(), last = start;
            for (unsigned j = 0; j < loops; ++j) {
                roundtrip(fd, handle, n, window, 0);
                uint64_t end = ticks();
                elapsed[j] = end - last;
                last = end;
            }
            ns = now() - ns;
            qsort(elapsed, loops, sizeof *elapsed, compare);
            printf("RESULT %u %u %u %llu %llu %llu %llu\n", n, window, loops,
                   (unsigned long long)(last - start), (unsigned long long)ns,
                   (unsigned long long)elapsed[loops/2], (unsigned long long)elapsed[loops*99/100]);
        }
    }
    puts("BENCH_DONE");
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
    if (argc == 2 && !strcmp(argv[1], "server")) server(device(), -1);
    if (argc == 2 && !strcmp(argv[1], "client")) {
        client(device());
        return 0;
    }
    // Android SDK カーネルの小さな initramfs。各プロセスは fork 後に別々に open する。
    require(getpid() == 1, "expected guest init");
    mount_binder();
    int ready[2];
    require(!pipe(ready), "pipe");
    pid_t pid = fork();
    require(pid >= 0, "fork");
    if (!pid) {
        close(ready[0]);
        server(device(), ready[1]);
    }
    close(ready[1]);
    char state;
    require(read(ready[0], &state, 1) == 1, "wait");
    client(device());
    for (;;) pause();
}
