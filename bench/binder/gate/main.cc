#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/re/util/unique_cap>
#include <l4/sys/factory>
#include <l4/sys/ipc_gate>
#include <l4/sys/thread>
#include <l4/sys/scheduler>
#include <l4/sys/task>
#include <algorithm>
#include <cstdio>

using Tick = unsigned long long;
static Tick ticks()
{
    unsigned lo, hi;
    __asm__ volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return (Tick(hi) << 32) | lo;
}

// 同じ gate の複製だけを外す操作と、最後の参照を削除する操作を分ける。
int main()
{
    using namespace L4Re;
    auto env = Env::env();
    auto task = env->task();
    auto cpus = l4_sched_cpu_set(0, 0);
    l4_umword_t limit = 0;
    chksys(l4_error(env->scheduler()->info(&limit, &cpus)));
    printf("CPU mask=%lx\n", static_cast<unsigned long>(cpus.map));
    auto gate = chkcap(Util::make_unique_cap<L4::Ipc_gate>());
    auto alias = chkcap(Util::make_unique_cap<void>());
    constexpr unsigned samples = 256;
    Tick cycles[4][samples]{};
    for (unsigned i = 0; i < samples + 16; ++i) {
        auto a = ticks();
        chksys(l4_error(env->factory()->create_gate(gate.get(), env->main_thread(), 4)));
        auto b = ticks();
        chksys(l4_error(task->map(task, gate.get().fpage(L4_CAP_FPAGE_R), alias.get().snd_base())));
        auto c = ticks();
        chksys(l4_error(task->unmap(alias.get().fpage(L4_CAP_FPAGE_RWS), L4_FP_ALL_SPACES)));
        auto d = ticks();
        chksys(l4_error(task->unmap(gate.get().fpage(L4_CAP_FPAGE_RWS), L4_FP_DELETE_OBJ)));
        auto e = ticks();
        if (i < 16) continue;
        cycles[0][i-16] = b-a;
        cycles[1][i-16] = c-b;
        cycles[2][i-16] = d-c;
        cycles[3][i-16] = e-d;
    }
    const char *names[] = {"create", "copy", "drop_alias", "delete"};
    for (unsigned op = 0; op < 4; ++op) {
        auto data = cycles[op];
        std::sort(data, data + samples);
        Tick sum = 0;
        for (unsigned i = 0; i < samples; ++i) sum += data[i];
        printf("GATE %s %u %llu %llu %llu\n", names[op], samples, sum, data[samples/2], data[99*samples/100]);
    }
    puts("GATE_DONE");
}
