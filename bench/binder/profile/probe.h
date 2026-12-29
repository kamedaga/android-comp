#pragma once
#include <cstdint>
#include <cstdio>

// Benchmark-only copy of binder-comp.so, one buffer per task. Events from
// the receiver and the calling thread are merged by TSC after the run.
namespace Probe {
constexpr unsigned Capacity = 65536;
inline unsigned used;
inline uint64_t events[Capacity];

inline void mark(char id)
{
    unsigned lo, hi;
    asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    unsigned slot = __atomic_fetch_add(&used, 1u, __ATOMIC_RELAXED);
    if (slot < Capacity)
        events[slot] = ((uint64_t(hi) << 32 | lo) << 8) | static_cast<unsigned char>(id);
}

struct End { ~End() { mark('z'); } };

inline void dump(char role)
{
    unsigned n = __atomic_load_n(&used, __ATOMIC_RELAXED);
    if (n > Capacity) {
        std::printf("FAIL: overflow %u\n", n);
        return;
    }
    // Freeze the measured prefix. The 17-byte sentinel runs after all RPCs.
    std::printf("EVENTS %c %u\n", role, n);
    for (unsigned i = 0; i < n; i += 4)
        std::printf("EV %c %lx %lx %lx %lx\n", role, (unsigned long)events[i],
                    (unsigned long)events[i+1], (unsigned long)events[i+2],
                    (unsigned long)events[i+3]);
}
}
