#pragma once

#include <pf2fs/filesystem.hpp>
#include <l4/re/env>
#include <l4/re/util/unique_cap>
#include <algorithm>
#include <cstring>
#include <list>
#include <shared_mutex>

namespace Storage {
// Only MAP_SHARED sessions share a dataspace. Private snapshots are never
// inserted into the bucket and have no server-side mapping after loading.
// A bucket lock also orders append, truncate and buffered I/O with writeback.
struct Region {
    L4Re::Util::Unique_cap<L4Re::Dataspace> memory =
        L4Re::Util::make_unique_cap<L4Re::Dataspace>();
    uint8_t *data = nullptr;
    uint32_t ino;
    uint64_t offset;
    size_t size;
    bool writable = false;

    ~Region()
    {
        if (data) L4Re::Env::env()->rm()->detach(data, nullptr);
    }

    int load(pf2fs::Filesystem &fs, pf2fs::File const &file, uint64_t start, size_t bytes)
    {
        auto env = L4Re::Env::env();
        if (!memory.is_valid() || env->mem_alloc()->alloc(bytes, memory.get()) < 0)
            return -ENOMEM;
        if (env->rm()->attach(&data, bytes, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW,
                              L4::Ipc::make_cap_rw(memory.get())) < 0)
            return -ENOMEM;
        offset = start;
        size = bytes;
        ino = file.stat().ino;
        auto n = fs.read(file, start, {data, bytes});
        if (!n) return -int(n.error());
        std::memset(data + *n, 0, bytes - *n);
        return 0;
    }

    int detach_private()
    {
        if (L4Re::Env::env()->rm()->detach(data, nullptr) < 0)
            return -EIO;
        data = nullptr;
        return 0;
    }

    int flush(pf2fs::Filesystem &fs, pf2fs::File const &file)
    {
        if (!writable) return 0;
        auto length = file.stat().size;
        if (length <= offset) return 0;
        size_t count = std::min<uint64_t>(size, length - offset);
        auto n = fs.write(file, offset, {data, count});
        if (!n) return -int(n.error());
        return *n == count ? 0 : -EIO;
    }
};

struct File_bucket {
    std::shared_mutex mutex;
    std::list<std::weak_ptr<Region>> regions;

    template<class Action> int each(uint32_t ino, Action action)
    {
        for (auto const &entry : regions) {
            auto region = entry.lock();
            if (region && region->ino == ino) {
                if (int error = action(*region)) return error;
            }
        }
        return 0;
    }

    void overlay(uint32_t ino, uint64_t offset, uint8_t *data, size_t size, bool write)
    {
        each(ino, [&](Region &r) {
            auto first = std::max(offset, r.offset);
            auto end = std::min(offset + size, r.offset + r.size);
            if (first < end) {
                auto mapped = r.data + (first - r.offset);
                auto buffer = data + (first - offset);
                if (write) std::memcpy(mapped, buffer, end - first);
                else std::memcpy(buffer, mapped, end - first);
            }
            return 0;
        });
    }

    void shrink(uint32_t ino, uint64_t size)
    {
        each(ino, [&](Region &r) {
            auto first = std::max(size, r.offset);
            if (first < r.offset + r.size)
                std::memset(r.data + (first - r.offset), 0, r.offset + r.size - first);
            return 0;
        });
    }
};
}
