#pragma once
#include "protocol.h"
#include <l4/sys/task>
#include <l4/re/env>
#include <algorithm>
#include <cerrno>
#include <list>
#include <mutex>
#include <map>
#include <set>

namespace Storage {
// POSIX ranges use half-open intervals. flock is a separate namespace whose
// owner is the open description rather than the process.
class Locks {
    struct Held {
        uint32_t inode;
        uint64_t owner;
        Range range;
        bool flock;
        L4::Cap<void> session;
    };
    std::list<Held> held;
    std::mutex mutex;
    // Only delegated descriptions need a set of live endpoints. A client
    // may disappear without close, while a different task still owns the FD.
    std::map<uintptr_t, std::set<l4_cap_idx_t>> owners;

    bool live(Held const &lock) const
    {
        auto task = L4Re::Env::env()->task();
        if (lock.flock) {
            auto found = owners.find(lock.owner);
            if (found != owners.end()) {
                for (auto cap : found->second)
                    if (l4_error(task->cap_valid(L4::Cap<void>(cap))) > 0) return true;
                return false;
            }
        }
        return l4_error(task->cap_valid(lock.session)) > 0;
    }

public:
    void share(uintptr_t owner, L4::Cap<void> source, L4::Cap<void> target)
    {
        std::lock_guard lock(mutex);
        auto &refs = owners[owner];
        refs.insert(source.cap());
        refs.insert(target.cap());
    }

    int apply(uint32_t inode, uint64_t owner, L4::Cap<void> session,
              bool flock, bool query, Range range, Range &conflict)
    {
        if (range.start >= range.end || range.type > Unlock) return -EINVAL;
        std::lock_guard lock(mutex);
        conflict.type = Unlock;
        auto overlaps = [&](Held const &item) {
            return item.inode == inode && item.flock == flock &&
                   item.range.start < range.end && range.start < item.range.end;
        };
        if (range.type != Unlock) {
            for (auto it = held.begin(); it != held.end();) {
                auto &item = *it;
                if (overlaps(item) && item.owner != owner &&
                    (range.type == Exclusive_lock || item.range.type == Exclusive_lock)) {
                    if (!live(item)) {
                        it = held.erase(it);
                        continue;
                    }
                    conflict = item.range;
                    return query ? 0 : -EAGAIN;
                }
                ++it;
            }
        }
        if (query) return 0;
        for (auto it = held.begin(); it != held.end();) {
            if (!overlaps(*it) || it->owner != owner) {
                ++it;
                continue;
            }
            auto old = *it;
            it = held.erase(it);
            if (old.range.start < range.start) {
                auto left = old;
                left.range.end = range.start;
                held.push_front(left);
            }
            if (old.range.end > range.end) {
                old.range.start = range.end;
                held.push_front(old);
            }
        }
        if (range.type != Unlock)
            held.push_back({inode, owner, range, flock, session});
        return 0;
    }

    void release(uint32_t inode, uint32_t pid, uintptr_t owner, L4::Cap<void> gate)
    {
        std::lock_guard lock(mutex);
        auto refs = owners.find(owner);
        bool last = true;
        if (refs != owners.end()) {
            refs->second.erase(gate.cap());
            last = refs->second.empty();
            if (last) owners.erase(refs);
        }
        held.remove_if([&](Held const &item) {
            if (item.inode != inode) return false;
            return item.flock ? last && item.owner == owner : pid && item.owner == pid;
        });
    }
};
}
