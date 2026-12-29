// Reuse the benchmark protocol, server and callback registration unchanged.
#define main baseline_main
#include "../main.c"
#undef main

enum { Warm = 32, Count = 128, FlushSize = 17 };
static const unsigned sizes[] = {0, 64, 432, 433, 480, 481, 1024, 4096, 65536};
enum { Cases = sizeof sizes / sizeof sizes[0] };
struct sample { uint64_t begin, reply, end; };
static struct sample results[Cases][Count];

int main(int argc, char **argv)
{
    setbuf(stdout, NULL);
    require(argc == 2, "role");
    int fd = device();
    if (!strcmp(argv[1], "server")) server(fd, -1);
    enter(fd);
    struct binder_transaction_data t;
    require(call(fd, BC_TRANSACTION, 0, Lookup, 0, &callback, sizeof callback,
                 &offset, 1, &t, &notices) == BR_REPLY, "lookup");
    uint32_t handle = acquire(fd, t);
    memset(payload, 0x5a, sizeof payload);
    for (unsigned i = 0; i < Cases; ++i) {
        unsigned n = sizes[i];
        for (unsigned j = 0; j < Warm; ++j)
            roundtrip(fd, handle, n, 0, 1);
        for (unsigned j = 0; j < Count; ++j) {
            struct sample *p = &results[i][j];
            p->begin = ticks();
            require(call(fd, BC_TRANSACTION, handle, Echo, 0, payload, n, NULL, 0,
                         &t, &notices) == BR_REPLY && t.data_size == n, "echo");
            p->reply = ticks();
            free_buffer(fd, t);
            p->end = ticks();
        }
    }
    // The instrumented modules dump their buffers on the final, untimed echo.
    roundtrip(fd, handle, FlushSize, 0, 1);
    for (unsigned i = 0; i < Cases; ++i)
        for (unsigned j = 0; j < Count; ++j) {
            struct sample s = results[i][j];
            printf("RPC %u %u %lx %lx %lx\n", sizes[i], j, (unsigned long)s.begin,
                   (unsigned long)s.reply, (unsigned long)s.end);
        }
    puts("PROFILE_DONE");
    return 0;
}
