#include "netd.h"
#include <cerrno>
#include <cstring>
#include <time.h>

enum Helper {
    Lookup = 1, Update = 2, Delete = 3, UidGid = 15, LoadBytes = 26,
    SocketCookie = 46, SocketUid = 47, LoadRelative = 68, BootNs = 125,
    Reserve = 131, Submit = 132
};

bool valid_helper(unsigned id, ubpf_vm const *)
{
    switch (id) {
    case Lookup: case Update: case Delete: case UidGid: case LoadBytes:
    case SocketCookie: case SocketUid: case LoadRelative: case BootNs:
    case Reserve: case Submit:
        return true;
    default:
        return false;
    }
}

uint64_t helper(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                unsigned id, void *cookie)
{
    auto &ctx = *static_cast<Context *>(cookie);
    ctx.called[id] = true;
    auto map = reinterpret_cast<Map *>(a);
    auto key = reinterpret_cast<void *>(b);
    auto value = reinterpret_cast<void *>(c);
    switch (id) {
    case Lookup: return reinterpret_cast<uintptr_t>(map->lookup(key));
    case Update: return map->update(key, value, d);
    case Delete: return map->erase(key);
    case UidGid: return (uint64_t(ctx.gid) << 32) | ctx.uid;
    case SocketCookie: return ctx.cookie;
    case SocketUid: return ctx.socket_uid;
    case LoadBytes:
    case LoadRelative: {
        size_t base = id == LoadRelative && e == 1 ? ctx.network : 0;
        if (!ctx.packet || (id == LoadRelative && e > 1) || base > ctx.length ||
            b > ctx.length - base || d > ctx.length - base - b) {
            memset(value, 0, d);
            return -EFAULT;
        }
        memcpy(value, ctx.packet + base + b, d);
        return 0;
    }
    case BootNs: {
        // 現在のL4Re構成にはサスペンドがない。
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }
    case Reserve: {
        if (c || ctx.reservation)
            return 0;
        void *record = map->reserve(b);
        if (record)
            ctx.reservation = map;
        return reinterpret_cast<uintptr_t>(record);
    }
    case Submit:
        if (!ctx.reservation || !ctx.reservation->submit(reinterpret_cast<void *>(a)))
            return -EINVAL;
        ctx.reservation = nullptr;
        return 0;
    default:
        return -ENOSYS;
    }
}
