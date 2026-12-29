#pragma once
#include "binder_device.h"
#include "../include/scheduling.h"

namespace Capcomp::Binder {
// Private IPC metadata. Guest transaction flags are checked before packing.
// Zero denotes a sender with no donation; 1..40 encode nice and 41..139 encode RT.
constexpr unsigned Priority_shift = 24;
constexpr uint32_t Priority_mask = 255u << Priority_shift;
static_assert(!(Priority_mask & Transaction_flags));

inline uint32_t caller_priority(Thread_state const &thread)
{
    if (thread.scheduling_policy.priority)
        return uint32_t(40 + thread.scheduling_policy.priority) << Priority_shift;
    return uint32_t(Scheduling::effective(thread) + 21) << Priority_shift;
}

inline int request_priority(uint32_t flags, unsigned node_flags)
{
    unsigned encoded = (flags & Priority_mask) >> Priority_shift;
    int caller = encoded && encoded <= 40 ? int(encoded) - 21 : 19;
    constexpr unsigned Inherit_rt = 0x800;
    if (encoded > 40 && encoded <= 139)
        caller = node_flags & Inherit_rt ? Scheduling::realtime_nice(encoded - 40) : 0;
    // FLAT_BINDER_FLAG_PRIORITY_MASK is a signed nice value for SCHED_NORMAL.
    int minimum = int8_t(node_flags & 255);
    unsigned policy = (node_flags >> 9) & 3;
    if ((policy == 1 || policy == 2) && minimum >= 1 && minimum <= 99)
        caller = std::min(caller, Scheduling::realtime_nice(minimum));
    if (policy == 0 && minimum >= -20 && minimum <= 19)
        caller = std::min(caller, minimum);
    return caller;
}

inline void inherit_priority(Thread_state &thread, Request &request)
{
    if (request.saved_nice != 20) return;
    request.saved_nice = thread.inherited_nice;
    thread.inherited_nice = std::min(thread.inherited_nice, request.caller_nice);
    Scheduling::apply(thread);
}

inline void finish_request(Thread_state &thread, Looper &state)
{
    int saved = state.stack.back().saved_nice;
    state.stack.pop_back();
    if (saved != 20) {
        thread.inherited_nice = saved;
        Scheduling::apply(thread);
    }
}
}
