#pragma once

#include "binder.h"
#include "binder_objects.h"
#include "readiness.h"
#include "lifecycle.h"
#include <algorithm>
#include <cstring>
#include <deque>
#include <map>

namespace Capcomp {
namespace Binder {
// Linux amd64のBinder ABI。ホストのioctl定義には依存しない。
struct Write_read {
    uint64_t write_size, write_consumed, write_buffer;
    uint64_t read_size, read_consumed, read_buffer;
};
struct Transaction {
    uint64_t target, cookie;
    uint32_t code, flags;
    int32_t sender_pid;
    uint32_t sender_uid;
    uint64_t data_size, offsets_size, data, offsets;
};
using Flat_object = Binder_flat_object;
static_assert(sizeof(Write_read) == 48 && sizeof(Transaction) == 64 && sizeof(Flat_object) == 24,
              "Linux amd64 Binder ABI");

constexpr uint32_t command(unsigned direction, char type, unsigned number, unsigned bytes = 0)
{
    return (direction << 30) | (bytes << 16) | (unsigned(type) << 8) | number;
}
constexpr auto Write_read_ioctl = command(3, 'b', 1, sizeof(Write_read));
constexpr auto Version_ioctl = command(3, 'b', 9, 4);
constexpr auto Max_threads_ioctl = command(1, 'b', 5, 4);
constexpr auto Context_ioctl = command(1, 'b', 7, 4);
constexpr auto Context_ext_ioctl = command(1, 'b', 13, sizeof(Flat_object));
constexpr auto Spam_ioctl = command(1, 'b', 16, 4);
constexpr auto Thread_exit_ioctl = command(1, 'b', 8, 4);
constexpr auto Bc_transaction = command(1, 'c', 0, sizeof(Transaction));
constexpr auto Bc_transaction_sg = command(1, 'c', 17, sizeof(Transaction) + 8);
constexpr auto Bc_reply_sg = command(1, 'c', 18, sizeof(Transaction) + 8);
constexpr auto Bc_reply = command(1, 'c', 1, sizeof(Transaction));
constexpr auto Bc_free = command(1, 'c', 3, 8);
constexpr auto Bc_increfs = command(1, 'c', 4, 4);
constexpr auto Bc_acquire = command(1, 'c', 5, 4);
constexpr auto Bc_release = command(1, 'c', 6, 4);
constexpr auto Bc_decrefs = command(1, 'c', 7, 4);
constexpr auto Bc_increfs_done = command(1, 'c', 8, 16);
constexpr auto Bc_acquire_done = command(1, 'c', 9, 16);
constexpr auto Bc_register = command(0, 'c', 11);
constexpr auto Bc_watch = command(1, 'c', 14, 12);
constexpr auto Bc_clear = command(1, 'c', 15, 12);
constexpr auto Bc_done = command(1, 'c', 16, 8);
constexpr auto Br_spawn = command(0, 'r', 13);
constexpr auto Br_death = command(2, 'r', 15, 8);
constexpr auto Br_cleared = command(2, 'r', 16, 8);
constexpr auto Bc_enter = command(0, 'c', 12);
constexpr auto Bc_exit = command(0, 'c', 13);
constexpr auto Br_transaction = command(2, 'r', 2, sizeof(Transaction));
constexpr auto Br_transaction_secctx = command(2, 'r', 2, sizeof(Transaction) + sizeof(uint64_t));
constexpr uint32_t Security_context = 0x1000;
constexpr auto Br_reply = command(2, 'r', 3, sizeof(Transaction));
constexpr auto Br_complete = command(0, 'r', 6);
constexpr auto Br_dead = command(0, 'r', 5);
constexpr auto Br_failed = command(0, 'r', 17);

constexpr uint32_t One_way = 0x01;
// Java BinderのFLAG_COLLECT_NOTED_APP_OPSは受信側のParcel処理へそのまま渡す。
constexpr uint32_t Collect_noted_app_ops = 0x02;
constexpr uint32_t Clear_buf = 0x20;
constexpr uint32_t Transaction_flags = One_way | Collect_noted_app_ops | 0x08 | 0x10 | Clear_buf;
constexpr size_t Buffer_limit = 1024 * 1024;

struct Credential {
    uint64_t label;
    uint32_t uid, pid;
    std::string context;
};

using Gate = L4::Cap<L4::Ipc_gate>;
using Received_gate = L4Re::Util::Unique_cap<L4::Ipc_gate>;
using Owned_gate = L4Re::Util::Unique_del_cap<L4::Ipc_gate>;
using Events = std::vector<unsigned char>;

template<typename T>
void append(Events &events, T const &value)
{
    auto bytes = reinterpret_cast<unsigned char const *>(&value);
    events.insert(events.end(), bytes, bytes + sizeof(value));
}

struct Request {
    Transaction data{};
    uintptr_t secctx = 0;
    Received_gate reply;
    std::vector<Received_gate> route;
    uint64_t node = 0;
    uint32_t destination = 0;
};

struct Call {
    Owned_gate reply;
    uint64_t label;
    size_t depth;
    bool accepts_fds;
    bool sending = true;
    uint32_t result = 0;
    Transaction response{};
};

struct Looper {
    bool entered = false, registered = false, waiting = false;
    Owned_gate route;
    uint64_t label = 0;
    std::vector<Request> stack;
    std::vector<Call> calls;
    Events events;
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

Gate context_client(bool hardware = false);
long start_receiver(std::shared_ptr<Binder_device> const &device);
long bind_manager(Binder_device &device, File_namespace &root, Flat_object const &object);
long transact(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra);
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
    long ioctl(Thread_state &, Registers const &) override;
    long map(Thread_state &, uintptr_t, size_t, unsigned, bool, uint64_t) override;
    Readiness_source *source() override { return &readiness; }
    unsigned events() override;

    std::vector<Binder_batch> batches;
    bool hardware = false;
    Local_dataspace alias;
    std::shared_ptr<Memory_backing> buffer;
    uintptr_t address = 0;
    bool manager = false, spawn_pending = false, looper_announced = false;
    uint32_t manager_flags = 0, max_threads = 0;
    uint32_t context_strong = 0, context_weak = 0;
    std::vector<Binder::Credential> credentials;
    std::map<uint32_t, Binder::Received_gate> outgoing_credentials;
    Binder_objects objects;
    uint64_t node = 0, cookie = 0;
    std::weak_ptr<Process_state> process;
    std::weak_ptr<Fd_table> files;
    std::map<uintptr_t, Binder::Slot> slots;
    std::map<uint32_t, Binder::Looper> threads;
    std::deque<Binder::Request> queue;
    Binder::Events notices;
    std::map<uint32_t, Binder::Death> deaths;
    std::vector<Binder::Received_gate> sentinels;
    Readiness_source readiness;

    void wake()
    {
        readiness.notify(Ready_read);
        runtime_notify();
    }

    bool available(Binder::Request const &request, uint32_t tid) const
    {
        if (request.destination)
            return request.destination == tid;
        if (request.data.flags & Binder::One_way)
            for (auto const &entry : slots)
                if (entry.second.active_oneway == request.node)
                    return false;
        return true;
    }

    // 受信中の他のtransactionとSIDを上書きしないよう、8バイト境界の空き区間を探す。
    bool store(Address_space &space, Binder::Transaction &transaction, void const *data, size_t size,
               uint64_t const *offsets, size_t count, size_t context_size)
    {
        size_t aligned = (size + 7) & ~size_t(7);
        size_t total = std::max<size_t>(aligned + count * sizeof(uint64_t) + ((context_size + 7) & ~size_t(7)), 8);
        uintptr_t base = address;
        for (auto const &entry : slots) {
            if (entry.first - base >= total)
                break;
            base = entry.first + entry.second.bytes;
        }
        size_t offset = base - address;
        if (!buffer || offset + total > buffer->size || !space.readable(base, total))
            return false;
        auto mapping = std::find_if(space.mappings.spans.begin(), space.mappings.spans.end(),
            [&](auto const &span) { return span.address == address && span.backing == buffer
                                          && span.offset == 0 && span.size >= offset + total; });
        if (mapping == space.mappings.spans.end())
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
        auto &slot = slots[base];
        slot.bytes = total;
        slot.clear = transaction.flags & Binder::Clear_buf;
        slot.holds = std::move(objects.incoming);
        objects.incoming = {};
        return true;
    }
};
}
