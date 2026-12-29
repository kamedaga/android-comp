#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/sys/ipc_gate>
#include <l4/sys/thread>
#include <algorithm>
#include <cstdio>
#include <cstring>

static unsigned long ticks()
{
    unsigned lo, hi;
    asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return (static_cast<unsigned long>(hi) << 32) | lo;
}

int main(int argc, char **argv)
{
    auto env = L4Re::Env::env();
    auto gate = L4Re::chkcap(env->get_cap<L4::Ipc_gate>("echo"));
    auto utcb = l4_utcb();
    if (argc != 2) return 1;
    if (!std::strcmp(argv[1], "server")) {
        L4Re::chksys(l4_error(gate->bind_thread(L4::Ipc::make_cap(env->main_thread(), L4_CAP_FPAGE_RS), 4)));
        l4_umword_t label;
        auto tag = l4_ipc_wait(utcb, &label, L4_IPC_NEVER);
        for (;;) {
            if (l4_msgtag_has_error(tag) || (label & ~3UL) != 4) return 2;
            tag = l4_ipc_reply_and_wait(utcb, l4_msgtag(0, l4_msgtag_words(tag), 0, 0),
                                        &label, L4_IPC_NEVER);
        }
    }
    constexpr unsigned N = 65536;
    static unsigned long times[N];
    for (unsigned bytes : {0U, 64U, 256U, 432U, 480U}) {
        unsigned words = bytes / sizeof(l4_umword_t);
        auto tag = l4_msgtag(0, words, 0, 0);
        auto mr = l4_utcb_mr_u(utcb)->mr;
        for (unsigned i = 0; i < words; ++i) mr[i] = 1000 + i;
        for (unsigned i = 0; i < 512; ++i) {
            auto result = l4_ipc_call(gate.cap(), utcb, tag, L4_IPC_NEVER);
            if (l4_msgtag_has_error(result) || l4_msgtag_words(result) != words) return 3;
            for (unsigned j = 0; j < words; ++j) if (mr[j] != 1000+j) return 4;
        }
        auto start = ticks(), last = start;
        for (unsigned i = 0; i < N; ++i) {
            auto result = l4_ipc_call(gate.cap(), utcb, tag, L4_IPC_NEVER);
            auto end = ticks();
            if (l4_msgtag_has_error(result) || l4_msgtag_words(result) != words) return 5;
            times[i] = end - last;
            last = end;
        }
        std::sort(times, times + N);
        std::printf("RAW %u %u %lu %lu %lu\n", bytes, N, last-start, times[N/2], times[N*99/100]);
    }
    std::puts("RAW_DONE");
}
