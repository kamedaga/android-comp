#include "binder_priority.h"
#include "execution.h"
#include "lifecycle.h"
#include <l4/re/env>
#include <cerrno>
#include <fcntl.h>
#include <optional>

namespace Capcomp {
using namespace Binder;

// 通常キュー、直接受信、onewayリングでBRイベントと処理中の要求を同じ順序で更新する。
void Binder::deliver_request(Binder_device &device, uint32_t tid, Looper &state, Request &&request, bool general)
{
    auto &out = state.events;
    if (general && !device.spawn_pending && device.max_threads) {
        unsigned registered = 0, idle = 0;
        for (auto &entry : device.threads) {
            registered += entry.second.registered;
            idle += entry.first != tid && entry.second.waiting;
        }
        if (!idle && registered < device.max_threads) {
            device.spawn_pending = true;
            append(out, Br_spawn);
        }
    }
    append(out, request.secctx ? Br_transaction_secctx : Br_transaction);
    append(out, request.data);
    if (request.secctx)
        append(out, request.secctx);
    // 同じnodeの次のonewayは、先行bufferのBC_FREE_BUFFERで配送可能になる。
    if (request.data.flags & One_way) {
        if (auto slot = device.find_slot(request.data.data))
            slot->active_oneway = request.node;
    } else
        state.stack.push_back(std::move(request));
}

namespace {
bool deliver_next(Process_state &process, Binder_device &device, uint32_t tid, Looper &state)
{
    auto &out = state.events;
    if (state.awaiting() && state.calls.back().result) {
        auto &call = state.calls.back();
        if (call.result == Br_reply) {
            append(out, Br_complete);
            append(out, Br_reply);
            append(out, call.response);
        } else
            append(out, call.result);
        if (call.channel)
            call.channel->sync_busy = false;
        state.calls.pop_back();
        return true;
    }
    bool general = !state.awaiting() && state.stack.empty();
    if (general && !device.notices.empty()) {
        if (out.empty())
            out.swap(device.notices);
        else {
            out.insert(out.end(), device.notices.begin(), device.notices.end());
            device.notices.clear();
        }
        return true;
    }
    auto found = std::find_if(device.queue.begin(), device.queue.end(), [&](auto const &request) {
        return (request.destination || (general && state.entered)) && device.available(request, tid);
    });
    if (found == device.queue.end()) {
        if (general && state.entered && deliver_from_rings(process, device, tid, state))
            return true;
        return false;
    }
    deliver_request(device, tid, state, std::move(*found), general);
    device.queue.erase(found);
    return true;
}

bool deliver(Process_state &process, Binder_device &device, uint32_t tid, Looper &state)
{
    if (!state.events.empty())
        return true;
    return deliver_next(process, device, tid, state);
}

// IPC前に退避したコマンドの引数。ゲストのバッファを待機後まで参照しない。
template<typename T>
void read_argument(unsigned char const *argument, T &value)
{
    std::memcpy(&value, argument, sizeof(value));
}

long handle_command(Thread_state &thread, Binder_device &device, Looper &state, uint32_t command,
                    unsigned char const *argument, bool wait_after)
{
    switch (command) {
    case Bc_transaction_sg:
    case Bc_reply_sg:
    case Bc_transaction:
    case Bc_reply: {
        uint64_t extra = 0;
        if (command == Bc_transaction_sg || command == Bc_reply_sg)
            read_argument(argument + sizeof(Transaction), extra);
        Transaction transaction;
        read_argument(argument, transaction);
        return command == Bc_transaction || command == Bc_transaction_sg
            ? transact(thread, device, transaction, extra, wait_after)
            : reply_transaction(thread, device, transaction, extra);
    }
    case Bc_free: {
        uint64_t address;
        read_argument(argument, address);
        auto slot = std::lower_bound(device.slots.begin(), device.slots.end(), address,
            [](auto const &entry, uintptr_t key) { return entry.first < key; });
        if (slot == device.slots.end() || slot->first != address)
            return -EINVAL;
        bool refresh = device.objects.release_buffer(slot->second.holds);
        // FDAのfdは受信バッファに属する。先にcloseされて番号が再利用された場合は残す。
        Files_guard descriptors(!slot->second.borrowed.empty());
        if (auto table = device.files.lock())
            for (auto token : slot->second.borrowed)
                table->close_if_current(token);
        // TF_CLEAR_BUFを指定したParcelは次の割当を待たず、解放時にSIDと余白まで消去する。
        if (slot->second.clear)
            std::memset(device.alias.data + (address - device.address), 0, slot->second.bytes);
        bool resume = slot->second.active_oneway;
        device.slots.erase(slot);
        if (refresh || (resume && device.release_pending))
            device.refresh(device.notices);
        if (device.rings_blocked) {
            for (auto &ch : device.server_channels)
                if (ch)
                    ch->needs_buffer = false;
            device.rings_blocked = false;
            resume = true;
        }
        if (!device.notices.empty())
            device.wake();
        else if (resume)
            device.wake_if_waiters(thread.tid);
        return 0;
    }
    case Bc_watch:
    case Bc_clear:
    case Bc_done: {
        uint32_t handle = 0;
        uint64_t cookie;
        if (command != Bc_done) {
            read_argument(argument, handle);
            argument += sizeof(handle);
        }
        read_argument(argument, cookie);
        return death_command(device, command, handle, cookie);
    }
    case Bc_increfs:
    case Bc_acquire:
    case Bc_release:
    case Bc_decrefs: {
        uint32_t handle;
        read_argument(argument, handle);
        if (handle)
            return device.objects.change_ref(handle, command == Bc_acquire || command == Bc_release,
                                             command == Bc_acquire || command == Bc_increfs);
        if (!context_client(device.hardware).is_valid())
            return -EACCES;
        auto &refs = (command == Bc_acquire || command == Bc_release) ? device.context_strong : device.context_weak;
        if (command == Bc_acquire || command == Bc_increfs) {
            if (refs == UINT32_MAX)
                return -EOVERFLOW;
            ++refs;
        } else {
            if (!refs)
                return -EINVAL;
            --refs;
        }
        return 0;
    }
    case Bc_increfs_done:
    case Bc_acquire_done: {
        uint64_t values[2];
        read_argument(argument, values);
        long result = device.objects.acknowledge(values[0], values[1], command == Bc_acquire_done);
        if (result >= 0) {
            device.refresh(device.notices);
            if (!device.notices.empty())
                device.wake();
        }
        return result;
    }
    case Bc_register:
    case Bc_enter:
        if (state.entered || (command == Bc_register && !device.spawn_pending))
            return -EINVAL;
        // 起動時に指定された場合だけ、最初の受信ループへの参加を別Taskへ通知する。
        if (!device.looper_announced) {
            auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("binder_ready");
            if (ready.is_valid() && l4_ipc_error(ready->up(), l4_utcb()))
                return -EIO;
            device.looper_announced = true;
        }
        state.entered = true;
        if (command == Bc_register) {
            state.registered = true;
            device.spawn_pending = false;
        }
        ensure_worker_direct(device, state, thread.tid);
        return 0;
    case Bc_exit:
        if (!state.stack.empty() || !state.calls.empty())
            return -EBUSY;
        if (state.entered && state.route.is_valid() && state.interrupt.is_valid())
            ++device.worker_pool_gen;
        state.entered = state.registered = false;
        if (device.primary_worker_tid == thread.tid)
            device.primary_worker_tid = 0;
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

long read_events(Thread_state &thread, Binder_device &device, unsigned fd,
                 Looper &state, Write_read &request, bool nonblock)
{
    auto &space = *thread.process->address_space;
    long result = 0;
    while (!deliver(*thread.process, device, thread.tid, state)) {
        if (nonblock || (!state.entered && !state.awaiting())) {
            result = -EAGAIN;
            break;
        }
        if (thread.process->group_exiting || signal_ready(thread)) {
            result = -EINTR;
            break;
        }
        // close と待機登録の間に通知を落とさない。待機中は両方を解放する。
        Files_guard descriptors;
        if (!thread.files->refers_to(fd, &device)) {
            result = -EBADF;
            break;
        }
        state.waiting = !state.awaiting() && state.stack.empty();
        if (state.awaiting() && state.direct_reply())
            wait_reply(thread, device, state);
        else if (state.direct_wait())
            wait_request(thread, device, fd, state);
        else
            device.work.wait(thread);
        state.waiting = false;
        // stopProcessは別スレッドからdriver fdを閉じる。番号が再利用されても旧接続で待ち続けない。
        if (!thread.files->refers_to(fd, &device)) {
            result = -EBADF;
            break;
        }
    }
    auto &out = state.events;
    // 読取り専用ioctlでBr_complete等だけ先に積まれており、到着済みの要求/応答があるなら同じioctlで返す。
    if (result >= 0 && !request.write_size && !out.empty()
        && out.size() + sizeof(Br_spawn) + sizeof(Br_transaction_secctx) + sizeof(Transaction) + sizeof(uint64_t)
           <= request.read_size - request.read_consumed) {
        bool has_txn = false;
        for (size_t off = 0; off < out.size(); ) {
            uint32_t op;
            std::memcpy(&op, out.data() + off, sizeof(op));
            if (op == Br_transaction || op == Br_transaction_secctx || op == Br_reply
                || op == Br_dead || op == Br_failed) {
                has_txn = true;
                break;
            }
            off += sizeof(op) + ((op >> 16) & 0x3fff);
        }
        if (!has_txn && !deliver_next(*thread.process, device, thread.tid, state) && state.direct_wait()) {
            if (!poll_direct_request(thread, device, fd, state))
                deliver_next(*thread.process, device, thread.tid, state);
        }
    }
    size_t length = 0;
    bool delivered = false;
    while (length < out.size()) {
        uint32_t op;
        std::memcpy(&op, out.data() + length, sizeof(op));
        size_t bytes = sizeof(op) + ((op >> 16) & 0x3fff);
        if (length + bytes > request.read_size - request.read_consumed)
            break;
        if (op == Br_transaction || op == Br_transaction_secctx) delivered = true;
        length += bytes;
    }
    uintptr_t dest = request.read_buffer + request.read_consumed;
    if (!length && result >= 0)
        result = -ENOSPC;
    else if (length && !Guest_access(space).copy_out(dest, out.data(), length))
        result = -EFAULT;
    else if (length) {
        // Do not boost a queued request until BR_TRANSACTION fits in the read buffer.
        if (delivered && !state.stack.empty()) inherit_priority(thread, state.stack.back());
        request.read_consumed += length;
        out.erase(out.begin(), out.begin() + length);
    }
    return result;
}

long write_read(Thread_state &thread, Binder_device &device, unsigned fd, uintptr_t address, bool nonblock)
{
    auto &space = *thread.process->address_space;
    Write_read request;
    {
        Guest_access access(space);
        if (!access.output(address, sizeof(request)) || !access.load(address, request))
            return -EFAULT;
        if (request.write_consumed > request.write_size || request.read_consumed > request.read_size
            || request.write_size > Buffer_limit || request.read_size > Buffer_limit)
            return -EINVAL;
        if ((request.write_size && !access.input(request.write_buffer, request.write_size))
            || (request.read_size && !access.output(request.read_buffer, request.read_size)))
            return -EFAULT;
    }
    long result = 0;
    std::optional<Device_scope> owner;
    bool will_read = request.read_consumed < request.read_size && !nonblock;
    while (request.write_consumed < request.write_size) {
        uintptr_t command_address = request.write_buffer + request.write_consumed;
        uint32_t operation;
        unsigned char argument[sizeof(Transaction) + sizeof(uint64_t)];
        size_t remaining = request.write_size - request.write_consumed;
        if (remaining < sizeof(operation)) {
            result = -EINVAL;
            break;
        }
        size_t consumed;
        {
            Guest_access access(space);
            if (!access.load(command_address, operation)) {
                result = -EFAULT;
                break;
            }
            size_t bytes = (operation >> 16) & 0x3fff;
            consumed = sizeof(operation) + bytes;
            if (consumed > remaining || bytes > sizeof(argument)) {
                result = consumed > remaining ? -EINVAL : -EOPNOTSUPP;
                break;
            }
            if (!access.copy_in(argument, command_address + sizeof(operation), bytes)) {
                result = -EFAULT;
                break;
            }
        }
        // 次のコマンドの引数を読む間は他の looper が進める。最後の送信から
        // 受信先の登録までは一続きにし、実際に眠る時点でロックを手放す。
        owner.emplace(device.mutex);
        auto &state = device.looper(thread.tid);
        result = handle_command(thread, device, state, operation, argument, will_read && consumed == remaining);
        if (result < 0)
            break;
        request.write_consumed += consumed;
        if (request.write_consumed < request.write_size)
            owner.reset();
    }
    if (!owner)
        owner.emplace(device.mutex);
    auto &state = device.looper(thread.tid);
    if (result >= 0 && request.read_consumed < request.read_size)
        result = read_events(thread, device, fd, state, request, nonblock);
    if (!state.events.empty())
        device.readiness.notify(Ready_read);
    owner.reset();
    if (!Guest_access(space).store(address, request))
        return -EFAULT;
    return result;
}
}

static long open_binder(Thread_state &thread, std::string const &name, unsigned flags,
                        std::shared_ptr<File_ops> &result)
{
    if ((flags & O_ACCMODE) != O_RDWR || flags & ~(O_ACCMODE | O_CLOEXEC | O_NONBLOCK | 0100000))
        return -EINVAL;
    auto device = std::make_shared<Binder_device>();
    device->hardware = name == "dev/hwbinder";
    long error = start_receiver(device);
    if (error < 0) return error;
    device->process = thread.process;
    device->files = thread.files;
    result = std::move(device);
    return 0;
}

long Binder_device::map(Thread_state &thread, Map_request request)
{
    if (request.flags != PF_R || request.fixed || request.offset) return -EINVAL;
    auto address = request.address;
    auto size = request.size;
    auto &device = *this;
    if (device.buffer || size > Buffer_limit)
        return -EINVAL;
    auto &space = *thread.process->address_space;
    if (!space.memory.is_valid())
        return -EACCES;
    if (space.arena(address, size).reserve() < 0) return -ENOMEM;
    auto backing = std::make_shared<Memory_backing>();
    backing->read_only = true;
    long result = backing->create(size, space.memory);
    if (result < 0)
        return -ENOMEM;
    if (!device.alias.cap.is_valid())
        return -ENOMEM;
    auto task = L4Re::Env::env()->task();
    result = l4_error(task->map(task, backing->dataspace().fpage(L4_CAP_FPAGE_RW), device.alias.cap.get().snd_base()));
    if (result >= 0)
        result = device.alias.attach(size, L4Re::Rm::F::RW);
    if (result < 0)
        return -ENOMEM;
    Guest_mapping mapping{address, size, 0, PF_R, backing};
    result = change_mappings(space, address, size, space.mappings.replace(address, size, &mapping));
    if (result < 0) {
        device.alias.detach();
        return -ENOMEM;
    }
    device.buffer = std::move(backing);
    device.address = address;
    return address;
}

long Binder_device::ioctl(Thread_state &thread, File_description &description, Registers const &r)
{
    auto fd = uint32_t(r.rdi);
    bool nonblock = __atomic_load_n(&description.status_flags(), __ATOMIC_RELAXED) & O_NONBLOCK;
    auto &device = *this;
    if (r.rsi == Write_read_ioctl) {
        if (device.hardware && !device.objects.receiver.is_valid())
            return -ENODEV;
        return write_read(thread, device, fd, r.rdx, nonblock);
    }
    auto &space = *thread.process->address_space;
    if (r.rsi == Version_ioctl)
        return Guest_access(space).store(r.rdx, int32_t(8)) ? 0 : -EFAULT;
    Device_scope owner(mutex);
    if (r.rsi == Max_threads_ioctl || r.rsi == Spam_ioctl) {
        uint32_t value;
        if (!Guest_access(space).load(r.rdx, value))
            return -EFAULT;
        if (r.rsi == Max_threads_ioctl) {
            device.max_threads = value;
            return 0;
        }
        return value ? -EOPNOTSUPP : 0;
    }
    if (device.hardware && !device.objects.receiver.is_valid() && r.rsi != Thread_exit_ioctl)
        return -ENODEV;
    if (r.rsi == Context_ioctl) {
        Files_guard files;
        int32_t ignored;
        return Guest_access(space).load(r.rdx, ignored) ? bind_manager(device, *thread.filesystem->root, {}) : -EFAULT;
    }
    if (r.rsi == Context_ext_ioctl) {
        Files_guard files;
        Flat_object object;
        if (!Guest_access(space).load(r.rdx, object))
            return -EFAULT;

        return bind_manager(device, *thread.filesystem->root, object);
    }
    if (r.rsi == Thread_exit_ioctl) {
        auto it = device.threads.find(thread.tid);
        if (it != device.threads.end()) {
            for (auto &request : it->second.stack)
                if (request.saved_nice != 20) {
                    thread.inherited_nice = request.saved_nice;
                    Scheduling::apply(thread);
                    break;
                }
            abort_thread_requests(device, it->second);
            device.erase_looper(thread.tid);
        }
        return 0;
    }
    return -ENOTTY;
}

unsigned Binder_device::events()
{
    auto &device = *this;
    uint32_t tid = current_guest_tid();
    // 受信threadからの通知時は候補をqueueに入れ、epoll_wait側で宛先を再確認する。
    bool general = true;
    for (auto const &entry : device.threads) {
        if (tid && tid != entry.first)
            continue;
        auto const &state = entry.second;
        if (!state.events.empty() || (state.awaiting() && state.calls.back().result))
            return Ready_read;
        if (tid)
            general = !state.awaiting() && state.stack.empty();
    }
    if (general && !device.notices.empty())
        return Ready_read;
    for (auto const &request : device.queue)
        if (request.destination ? (!tid || request.destination == tid)
                                : general && device.available(request, tid))
            return Ready_read;
    if (general && rings_have_ready(device, true))
        return Ready_read;
    return 0;
}


static Device_driver driver{
    [](std::string const &name) { return name == "dev/binder" || name == "dev/hwbinder"; },
    binder_available, open_binder, binder_thread_exit, finish_binder_receiver
};

__attribute__((constructor)) static void load_driver()
{
    register_driver(driver);
}
}

extern "C" {
void *__dso_handle = &__dso_handle;
}
