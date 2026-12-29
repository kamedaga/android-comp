// Only linked into the measurement build. No scheduling or migration operations.
#include <l4/re/env>
#include <l4/re/util/unique_cap>
#include <l4/sys/ipc_gate>
#include <l4/sys/kip.h>
#include <l4/sys/scheduler>
#include <l4/sys/thread>
#include <pthread-l4.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <cstdarg>
#include <cstdlib>

extern "C" void cpu_event(unsigned, unsigned, unsigned, char const *);
int monitor();

namespace {
using Thread = L4::Cap<L4::Thread>;
using Counter = l4_kernel_clock_t;
constexpr unsigned Period = 250000;
constexpr long Protocol = 0x4c61;
constexpr unsigned Words = 9;
constexpr unsigned Max_cpu = 64;

unsigned long stamp()
{
    unsigned lo, hi;
    asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi)::"memory");
    return (static_cast<unsigned long>(hi) << 32) | lo;
}

// The kernel tick can drift while a virtual CPU is descheduled. Use the
// invariant TSC for the timeline and align periodic pulses to the host log.
unsigned long task_id = stamp();
unsigned long now() { return (stamp() - task_id) * 1000 / l4re_kip()->frequency_cpu; }

constexpr size_t Capacity = 2U << 20;
char *buffer;
size_t used;
bool overflow, frozen;

void log_event(char const *format, ...)
{
    if (frozen || overflow)
        return;
    va_list ap;
    va_start(ap, format);
    int n = std::vsnprintf(buffer + used, Capacity - used, format, ap);
    va_end(ap);
    if (n < 0 || size_t(n) >= Capacity - used)
        overflow = true;
    else
        used += n;
}

struct Record {
    L4Re::Util::Unique_cap<L4::Thread> cap;
    Counter total;
};
std::map<unsigned, Record> records;
unsigned sequence;
thread_local unsigned key;

void emit(unsigned id, Counter total)
{
    log_event("CT d %lu %u %llu\n", now(), id, (unsigned long long)total);
}

void sample()
{
    auto env = L4Re::Env::env();
    auto sched = env->scheduler();
    auto cpus = l4_sched_cpu_set(0, 0);
    l4_umword_t limit = 0;
    unsigned long start = now();
    if (!l4_error(sched->info(&limit, &cpus))) {
        for (unsigned n = 0; n < limit && n < Max_cpu; ++n) {
            if (!(cpus.map & (1UL << n)))
                continue;
            Counter idle = 0;
            long error = l4_error(sched->idle_time(l4_sched_cpu_set(0, 0, 1UL << n), &idle));
            log_event("CT i %lu %u %ld %llu\n", now(), n, error, (unsigned long long)idle);
            if (error)
                break;
        }
    }
    for (auto i = records.begin(); i != records.end();) {
        auto &r = i->second;
        Counter total = 0;
        if (l4_error(r.cap->stats_time(&total))) {
            log_event("CT lost %lu %u\n", now(), i->first);
            i = records.erase(i);
            continue;
        }
        if (total != r.total)
            emit(i->first, total);
        r.total = total;
        ++i;
    }
    Counter overhead = 0;
    env->main_thread()->stats_time(&overhead);
    log_event(
        "CT s %lu %lu %zu %llu\n", start, now(), records.size(), (unsigned long long)overhead);
}
}

// begin, PR_SET_NAME and end. Send a read-only thread capability only once.
extern "C" void cpu_event(unsigned op, unsigned pid, unsigned tid, char const *name)
{
    auto gate = L4Re::Env::env()->get_cap<L4::Ipc_gate>("cpu_trace");
    if (!gate.is_valid() || (op && !key))
        return;
    unsigned a = 1, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    Thread thread(pthread_l4_cap(pthread_self()));
    Counter total = 0;
    if (op == 2)
        thread->stats_time(&total);
    auto mr = l4_utcb_mr()->mr;
    mr[0] = op;
    mr[1] = key;
    mr[2] = pid;
    mr[3] = tid;
    mr[4] = b >> 24;
    mr[5] = total;
    std::memset(mr + 6, 0, 16);
    if (name)
        std::memcpy(mr + 6, name, strnlen(name, 15));
    mr[8] = task_id;
    if (!op) {
        mr[Words] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[Words + 1] = thread.fpage(L4_CAP_FPAGE_R).raw;
    }
    auto tag = l4_ipc_call(gate.cap(), l4_utcb(), l4_msgtag(Protocol, Words, !op, 0),
        l4_timeout(l4_timeout_from_us(500000), l4_timeout_from_us(500000)));
    if (l4_msgtag_has_error(tag) || l4_msgtag_words(tag) != 1 || !mr[0])
        std::printf("CT error %u %u %u\n", op, pid, tid);
    else
        key = op == 2 ? 0 : mr[0];
}

int monitor()
{
    auto env = L4Re::Env::env();
    auto gate = env->get_cap<L4::Ipc_gate>("cpu_trace");
    if (!gate.is_valid()
        || l4_error(gate->bind_thread(L4::Ipc::make_cap(env->main_thread(), L4_CAP_FPAGE_RS), 4)))
        return 1;
    auto slot = L4Re::Util::make_unique_cap<L4::Thread>();
    buffer = static_cast<char *>(std::malloc(Capacity));
    if (!buffer || !l4re_kip()->frequency_cpu)
        return 3;
    std::printf("CT freq %llu\n", (unsigned long long)l4re_kip()->frequency_cpu);
    unsigned long next = now(), pulse = next;
    size_t cursor = 0;
    for (;;) {
        if (!slot.is_valid())
            return 2;
        if (!frozen && now() >= pulse) {
            std::printf("CT sync %lu\n", now());
            pulse += 1000000;
        }
        if (!frozen && now() >= next) {
            sample();
            if (now() >= 40000000) {
                frozen = true;
                std::printf("CT freeze %lu %zu %d\n", now(), used, overflow);
            }
            next += Period;
            if (next <= now())
                next = now() + Period;
        }
        // Serve arrivals between log records. The potentially slow serial
        // transfer happens after the measured interval.
        if (frozen && cursor < used) {
            char *end = std::strchr(buffer + cursor, '\n');
            if (!end)
                return 4;
            *end = 0;
            std::puts(buffer + cursor);
            cursor = end - buffer + 1;
            if (cursor == used)
                std::puts("CT done");
        }
        auto br = l4_utcb_br();
        br->bdr = 0;
        br->br[0] = slot.get().cap() | L4_RCV_ITEM_SINGLE_CAP;
        br->br[1] = 0;
        l4_umword_t label = 0;
        auto current = now();
        if (!frozen && current >= next)
            continue;
        auto tag = l4_ipc_wait(l4_utcb(), &label,
            l4_timeout(L4_IPC_TIMEOUT_NEVER,
                l4_timeout_from_us(frozen ? (cursor < used ? 0 : Period) : next - current)));
        if (l4_msgtag_has_error(tag))
            continue;
        auto mr = l4_utcb_mr()->mr;
        unsigned op = mr[0], id = mr[1], pid = mr[2], tid = mr[3], cpu = mr[4];
        auto total = mr[5], task = mr[8];
        char comm[16];
        std::memcpy(comm, mr + 6, 16);
        for (char &ch : comm)
            if (ch && (ch < 32 || ch > 126))
                ch = '?';
        comm[15] = 0;
        unsigned long stamp = now();
        bool valid = l4_msgtag_label(tag) == Protocol && l4_msgtag_words(tag) == Words
            && l4_msgtag_items(tag) == unsigned(!op) && op <= 2;
        if (!valid)
            id = 0;
        else if (!op)
            id = ++sequence;
        else if (!records.count(id))
            id = 0;
        mr[0] = id;
        l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(0, 1, 0, 0), L4_IPC_BOTH_TIMEOUT_0);
        if (!id)
            continue;
        if (!op) {
            records.emplace(id, Record { std::move(slot), 0 });
            slot = L4Re::Util::make_unique_cap<L4::Thread>();
        }
        if (op == 2) {
            log_event("CT e %lu %u %u %lu\n", stamp, id, cpu, total);
            records.erase(id);
        } else
            log_event("CT %c %lu %u %u %u %u %lx %s\n", op ? 'n' : 'b', stamp, id, pid, tid, cpu,
                task, comm);
    }
}
