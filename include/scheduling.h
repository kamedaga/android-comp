#pragma once
#include "guest.h"
#include <l4/re/env>
#include <l4/sys/scheduler>
#include <algorithm>
#include <cerrno>

namespace Capcomp::Scheduling {
// Controller membership is encoded only inside android-comp and binder-comp.
enum Controller : unsigned { Cpu, Cpuset, Blkio };
enum Group : unsigned { Root, Background, System, System_background, Foreground,
    Window, Top, Rt, Restricted, Camera, Neural, Dex, Application, App_low, App_high, System_low, System_high, Count };

inline Group group(uint32_t groups, Controller controller)
{
    return Group((groups >> (5 * controller)) & 31);
}

inline int realtime_nice(int priority)
{
    return -10 - (priority + 9) / 10;
}

inline int effective(Thread_state const &t)
{
    auto cpu = group(t.scheduling_group, Cpu);
    auto cpuset = group(t.scheduling_group, Cpuset);
    int bias = 0;
    switch (cpu == Root ? cpuset : cpu) {
    case Top: case Rt: bias = -6; break;
    case Foreground: case Window: case App_high: case System_high: bias = -2; break;
    case Background: case App_low: case System_low: case Restricted: case Dex: bias = 10; break;
    case System_background: bias = 5; break;
    default: break;
    }
    int value = std::min(t.inherited_nice, std::clamp(t.nice + bias, -20, 19));
    if (t.scheduling_policy.priority)
        value = std::min(value, realtime_nice(t.scheduling_policy.priority));
    return value;
}

// One tick is 1 ms. Keep Top, Foreground and normal threads distinct.
// apply() already skips IPC when a donation stays in the same band.
inline constexpr unsigned quantum(int nice)
{
    if (nice >= 4) return 1000;
    if (nice > 0) return 2000;
    if (nice == 0) return Thread_state::Default_quantum_us;
    if (nice >= -3) return 4000;
    if (nice >= -9) return 5000;
    return 6000;
}

static_assert(quantum(-6) > quantum(-2) && quantum(-2) > quantum(0));
static_assert(quantum(0) > quantum(2) && quantum(2) > quantum(5));

inline long apply(Thread_state &t)
{
    unsigned next = quantum(effective(t));
    if (next == t.scheduled_quantum_us) return 0;
    auto cap = __atomic_load_n(&t.native_thread, __ATOMIC_ACQUIRE);
    if (!cap) return 0; // the control thread retries after execution is bound
    auto param = l4_sched_param(2, next);
    long result = l4_error(L4Re::Env::env()->scheduler()->run_thread(L4::Cap<L4::Thread>(cap), param));
    if (result >= 0) t.scheduled_quantum_us = next;
    return result;
}
}
