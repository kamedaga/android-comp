#pragma once

#include "binder.h"
#include "binder_channel.h"
#include "readiness.h"
#include "lifecycle.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <map>

namespace Capcomp {
namespace Binder {
struct Credential {
    uint64_t label;
    uint32_t uid, pid;
    std::string context;
};

using Events = std::vector<unsigned char>;

template<typename T>
void append(Events &events, T const &value)
{
    auto bytes = reinterpret_cast<unsigned char const *>(&value);
    events.insert(events.end(), bytes, bytes + sizeof(value));
}

// 各方向で直近の1件だけを保持する。呼出し中の領域は別の呼出しには貸さない。
class Transfer_cache {
    std::shared_ptr<Local_dataspace> sending, receiving;
    bool sending_sync = false, receiving_sync = false;
public:
    static constexpr size_t Limit = 64 * 1024;
    std::shared_ptr<Local_dataspace> prepare(Binder_ref &ref, L4::Cap<L4Re::Mem_alloc> allocator,
                                             size_t size, bool sync);
    std::shared_ptr<Local_dataspace> map(L4Re::Util::Unique_cap<void> &slot, size_t size, bool sync);
};

struct Request {
    int caller_nice = 19, saved_nice = 20;
    Transaction data{};
    uintptr_t secctx = 0;
    Received_gate reply;
    std::vector<Received_gate> route;
    uint64_t node = 0;
    uint32_t destination = 0;
    bool direct = false;
    std::weak_ptr<Local_dataspace> transfer;
    uint64_t fast_seq = 0;
    uint32_t channel_id = UINT32_MAX;
    uint32_t channel_gen = 0;
};

struct Call {
    Owned_gate reply;
    std::shared_ptr<Local_dataspace> transfer;
    uint64_t label = 0;
    size_t depth = 0;
    bool accepts_fds = false;
    bool sending = true;
    uint32_t result = 0;
    Transaction response{};
    uint64_t seq = 0;
    bool fast = false;
    std::shared_ptr<Client_channel> channel;
};

struct Looper {
    bool entered = false, registered = false, waiting = false;
    uint32_t cpu = UINT32_MAX;
    uint64_t next_cpu_sample = 0;
    Owned_gate route;
    L4Re::Util::Unique_del_cap<L4::Irq> interrupt;
    L4Re::Util::Unique_cap<void> proof;
    L4Re::Util::Unique_cap<void> scratch0, scratch1;
    uint64_t label = 0;
    std::vector<Request> stack;
    std::vector<Call> calls;
    Events events;
    std::vector<std::shared_ptr<Client_channel>> channels;
    bool direct_reply() const { return stack.empty() && interrupt.is_valid(); }
    bool direct_wait() const { return entered && stack.empty() && !awaiting() && interrupt.is_valid(); }
    bool awaiting() const { return !calls.empty() && calls.back().depth == stack.size(); }
};

struct Death {
    Owned_gate sentinel;
    uint64_t cookie;
    bool busy = false, delivered = false, acknowledged = false, clearing = false;
};

struct Slot {
    size_t bytes = 0;
    bool clear = false;
    Binder_holds holds;
    std::vector<Fd_token> borrowed;
    uint64_t active_oneway = 0;
};

void deliver_request(Binder_device &device, uint32_t tid, Looper &state, Request &&request, bool general);
Gate context_client(bool hardware = false);
long start_receiver(std::shared_ptr<Binder_device> const &device);
long bind_manager(Binder_device &device, File_namespace &root, Flat_object const &object);
void refresh_worker_cpu(Binder_device &, Looper &);
void ensure_worker_direct(Binder_device &device, Looper &state, uint32_t tid);
void wait_reply(Thread_state &thread, Binder_device &device, Looper &state);
void wait_request(Thread_state &thread, Binder_device &device, unsigned fd, Looper &state);
bool poll_direct_request(Thread_state &thread, Binder_device &device, unsigned fd, Looper &state);
bool deliver_from_rings(Process_state &process, Binder_device &device, uint32_t tid, Looper &state);
bool rings_have_ready(Binder_device &device, bool arm_sleep);
void abort_thread_requests(Binder_device &device, Looper &state);
void close_server_channels(Binder_device &device);
long transact(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra, bool can_wait);
long reply_transaction(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra);
long death_command(Binder_device &device, uint32_t command, uint32_t handle, uint64_t cookie);
}

struct Binder_batch {
    l4_umword_t label;
    time_t expires;
    L4Re::Util::Unique_cap<void> payload;
    std::vector<l4_umword_t> items;
    std::vector<L4Re::Util::Unique_cap<void>> slots;
};

struct Binder_device : File_ops {
    std::mutex mutex;
    std::mutex *event_mutex() override { return &mutex; }
    ~Binder_device() override { Binder::close_server_channels(*this); }
    long ioctl(Thread_state &, File_description &, Registers const &) override;
    long map(Thread_state &, Map_request) override;
    Readiness_source *source() override { return &readiness; }
    unsigned events() override;

    std::vector<Binder_batch> batches;
    bool hardware = false;
    Local_dataspace alias;
    Binder::Transfer_cache transfers;
    std::shared_ptr<Memory_backing> buffer;
    uintptr_t address = 0;
    bool manager = false, spawn_pending = false, looper_announced = false;
    uint32_t manager_flags = 0, max_threads = 0;
    uint32_t context_strong = 0, context_weak = 0;
    uint32_t primary_worker_tid = 0;
    uint32_t worker_pool_gen = 0;
    uint32_t cached_tid = 0;
    Binder::Looper *cached_looper = nullptr;
    std::vector<Binder::Credential> credentials;
    std::map<uint32_t, Binder::Received_gate> outgoing_credentials;
    Binder_objects objects;
    bool release_pending = false;
    bool rings_blocked = false;
    void refresh(Binder::Events &returned);
    bool pending_oneway(uint64_t label) const;
    uint64_t node = 0, cookie = 0;
    std::weak_ptr<Process_state> process;
    std::weak_ptr<Fd_table> files;
    std::vector<std::pair<uintptr_t, Binder::Slot>> slots;
    std::map<uint32_t, Binder::Looper> threads;
    std::deque<Binder::Request> queue;
    Binder::Events notices;
    std::map<uint32_t, Binder::Death> deaths;
    std::vector<Binder::Received_gate> sentinels;
    std::vector<std::shared_ptr<Binder::Server_channel>> server_channels;
    Readiness_source readiness;
    Wait_queue work;
    void descriptor_closed() override { work.notify(); }

    Binder::Looper &looper(uint32_t tid)
    {
        if (cached_looper && cached_tid == tid)
            return *cached_looper;
        auto &ref = threads[tid];
        cached_tid = tid;
        cached_looper = &ref;
        return ref;
    }

    void erase_looper(uint32_t tid)
    {
        if (cached_tid == tid) {
            cached_tid = 0;
            cached_looper = nullptr;
        }
        auto it = threads.find(tid);
        if (it != threads.end()) {
            if (it->second.entered && it->second.route.is_valid() && it->second.interrupt.is_valid())
                ++worker_pool_gen;
            threads.erase(it);
        }
        if (primary_worker_tid == tid)
            primary_worker_tid = 0;
    }

    void wake()
    {
        readiness.notify(Ready_read);
        work.notify();
    }

    void wake_if_waiters(uint32_t exclude_tid = 0)
    {
        readiness.notify(Ready_read);
        bool any_cond_waiter = false;
        for (auto const &entry : threads) {
            if (entry.first == exclude_tid || !entry.second.waiting)
                continue;
            if (entry.second.direct_wait() && entry.second.scratch0.is_valid() && entry.second.scratch1.is_valid()) {
                entry.second.interrupt->trigger();
                return;
            }
            any_cond_waiter = true;
        }
        if (any_cond_waiter)
            work.notify();
    }

    Binder::Slot *find_slot(uintptr_t addr)
    {
        auto it = std::lower_bound(slots.begin(), slots.end(), addr,
            [](auto const &entry, uintptr_t key) { return entry.first < key; });
        return it != slots.end() && it->first == addr ? &it->second : nullptr;
    }

    bool has_active_oneway(uint64_t node_label) const
    {
        for (auto const &entry : slots)
            if (entry.second.active_oneway == node_label)
                return true;
        return false;
    }

    bool available(Binder::Request const &request, uint32_t tid) const
    {
        if (request.destination)
            return request.destination == tid;
        if (request.data.flags & Binder::One_way)
            return !has_active_oneway(request.node);
        return true;
    }

    // 受信中の他のtransactionとSIDを上書きしないよう、8バイト境界の空き区間を探す。
    bool store(Address_space &space, Binder::Transaction &transaction, void const *data, size_t size,
               uint64_t const *offsets, size_t count, size_t context_size)
    {
        size_t aligned = (size + 7) & ~size_t(7);
        size_t total = std::max<size_t>(aligned + count * sizeof(uint64_t) + ((context_size + 7) & ~size_t(7)), 8);
        uintptr_t base = address;
        auto pos = slots.begin();
        for (; pos != slots.end(); ++pos) {
            if (pos->first - base >= total)
                break;
            base = pos->first + pos->second.bytes;
        }
        size_t offset = base - address;
        if (!buffer || offset + total > buffer->size)
            return false;
        Guest_access guard(space);
        auto mapping = std::lower_bound(space.mappings.spans.begin(), space.mappings.spans.end(), address,
            [](auto const &span, uintptr_t key) { return span.address < key; });
        if (mapping == space.mappings.spans.end() || mapping->address != address
            || mapping->backing != buffer || mapping->offset != 0
            || mapping->size < offset + total || !(mapping->flags & PF_R))
            return false;
        auto out = alias.data + offset;
        if (size)
            std::memcpy(out, data, size);
        if (aligned > size)
            std::memset(out + size, 0, aligned - size);
        if (count)
            std::memcpy(out + aligned, offsets, count * sizeof(uint64_t));
        transaction.data = base;
        transaction.data_size = size;
        transaction.offsets = base + aligned;
        transaction.offsets_size = count * sizeof(uint64_t);
        auto inserted = slots.emplace(pos, base, Binder::Slot{});
        auto &slot = inserted->second;
        slot.bytes = total;
        slot.clear = transaction.flags & Binder::Clear_buf;
        slot.holds = std::move(objects.incoming);
        objects.incoming = {};
        return true;
    }
};
}
