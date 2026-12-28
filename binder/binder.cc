#include "binder_device.h"
#include "control.h"
#include "lifecycle.h"
#include <l4/re/env>
#include <cerrno>
#include <fcntl.h>

namespace Capcomp {
using namespace Binder;
namespace {
template<typename T>
bool read_guest(Address_space const &space, uintptr_t address, T &value)
{
    if (!space.readable(address, sizeof(value)))
        return false;
    std::memcpy(&value, reinterpret_cast<void const *>(address), sizeof(value));
    return true;
}

template<typename T>
bool write_guest(Address_space const &space, uintptr_t address, T const &value)
{
    if (!space.writable(address, sizeof(value)))
        return false;
    std::memcpy(reinterpret_cast<void *>(address), &value, sizeof(value));
    return true;
}

bool deliver(Binder_device &device, uint32_t tid)
{
    auto &state = device.threads[tid];
    auto &out = state.events;
    if (!out.empty())
        return true;
    if (state.awaiting() && state.calls.back().result) {
        auto &call = state.calls.back();
        if (call.result == Br_reply) {
            append(out, Br_complete);
            append(out, Br_reply);
            append(out, call.response);
        } else
            append(out, call.result);
        state.calls.pop_back();
        return true;
    }
    bool general = !state.awaiting() && state.stack.empty();
    if (general && !device.notices.empty()) {
        out.swap(device.notices);
        return true;
    }
    auto found = std::find_if(device.queue.begin(), device.queue.end(), [&](auto const &request) {
        return (request.destination || (general && state.entered)) && device.available(request, tid);
    });
    if (found == device.queue.end())
        return false;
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
    append(out, found->secctx ? Br_transaction_secctx : Br_transaction);
    append(out, found->data);
    if (found->secctx)
        append(out, found->secctx);
    // 同じnodeの次のonewayは、先行bufferのBC_FREE_BUFFERで配送可能になる。
    if (found->data.flags & One_way)
        device.slots.at(found->data.data).active_oneway = found->node;
    else
        state.stack.push_back(std::move(*found));
    device.queue.erase(found);
    return true;
}

long handle_command(Thread_state &thread, Binder_device &device, uint32_t command,
                    uintptr_t argument, size_t remaining, size_t &consumed)
{
    auto &space = *thread.process->address_space;
    auto &state = device.threads[thread.tid];
    consumed = sizeof(command) + ((command >> 16) & 0x3fff);
    if (consumed > remaining)
        return -EINVAL;
    switch (command) {
    case Bc_transaction_sg:
    case Bc_reply_sg:
    case Bc_transaction:
    case Bc_reply: {
        uint64_t extra = 0;
        if ((command == Bc_transaction_sg || command == Bc_reply_sg)
            && !read_guest(space, argument + sizeof(Transaction), extra))
            return -EFAULT;
        Transaction transaction;
        if (!read_guest(space, argument, transaction))
            return -EFAULT;
        return command == Bc_transaction || command == Bc_transaction_sg
            ? transact(thread, device, transaction, extra)
            : reply_transaction(thread, device, transaction, extra);
    }
    case Bc_free: {
        uint64_t address;
        if (!read_guest(space, argument, address))
            return -EFAULT;
        auto slot = device.slots.find(address);
        if (slot == device.slots.end())
            return -EINVAL;
        if (device.objects.release_buffer(slot->second.holds))
            device.objects.refresh(device.notices);
        // FDAのfdは受信バッファに属する。先にcloseされて番号が再利用された場合は残す。
        if (auto table = device.files.lock())
            for (auto token : slot->second.borrowed)
                table->close_if_current(token);
        // TF_CLEAR_BUFを指定したParcelは次の割当を待たず、解放時にSIDと余白まで消去する。
        if (slot->second.clear)
            std::memset(device.alias.data + (address - device.address), 0, slot->second.bytes);
        bool resume = slot->second.active_oneway;
        device.slots.erase(slot);
        if (resume || !device.notices.empty())
            device.wake();
        return 0;
    }
    case Bc_watch:
    case Bc_clear:
    case Bc_done: {
        uint32_t handle = 0;
        uint64_t cookie;
        if (command != Bc_done) {
            if (!read_guest(space, argument, handle))
                return -EFAULT;
            argument += sizeof(handle);
        }
        if (!read_guest(space, argument, cookie))
            return -EFAULT;
        return death_command(device, command, handle, cookie);
    }
    case Bc_increfs:
    case Bc_acquire:
    case Bc_release:
    case Bc_decrefs: {
        uint32_t handle;
        if (!read_guest(space, argument, handle))
            return -EFAULT;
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
        if (!read_guest(space, argument, values))
            return -EFAULT;
        long result = device.objects.acknowledge(values[0], values[1], command == Bc_acquire_done);
        if (result >= 0) {
            device.objects.refresh(device.notices);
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
        return 0;
    case Bc_exit:
        if (!state.stack.empty() || !state.calls.empty())
            return -EBUSY;
        state.entered = state.registered = false;
        return 0;
    default:
        return -EOPNOTSUPP;
    }
}

long write_read(Thread_state &thread, Binder_device &device, unsigned fd, uintptr_t address, bool nonblock)
{
    auto &space = *thread.process->address_space;
    Write_read request;
    if (!read_guest(space, address, request) || !space.writable(address, sizeof(request)))
        return -EFAULT;
    if (request.write_consumed > request.write_size || request.read_consumed > request.read_size
        || request.write_size > Buffer_limit || request.read_size > Buffer_limit)
        return -EINVAL;
    if ((request.write_size && !space.readable(request.write_buffer, request.write_size))
        || (request.read_size && !space.writable(request.read_buffer, request.read_size)))
        return -EFAULT;
    long result = 0;
    while (request.write_consumed < request.write_size) {
        uintptr_t command_address = request.write_buffer + request.write_consumed;
        uint32_t operation;
        if (request.write_size - request.write_consumed < sizeof(operation)
            || !read_guest(space, command_address, operation)) {
            result = -EINVAL;
            break;
        }
        size_t consumed;
        result = handle_command(thread, device, operation, command_address + sizeof(operation),
                                request.write_size - request.write_consumed, consumed);
        if (result < 0)
            break;
        request.write_consumed += consumed;
    }
    auto &state = device.threads[thread.tid];
    if (result >= 0 && request.read_consumed < request.read_size) {
        while (!deliver(device, thread.tid)) {
            if (nonblock || (!state.entered && !state.awaiting())) {
                result = -EAGAIN;
                break;
            }
            if (thread.process->group_exiting || signal_ready(thread)) {
                result = -EINTR;
                break;
            }
            state.waiting = !state.awaiting() && state.stack.empty();
            runtime_wait();
            state.waiting = false;
            // stopProcessは別スレッドからdriver fdを閉じる。番号が再利用されても旧接続で待ち続けない。
            auto current = thread.files->get(fd);
            if (!current || current->object->ops.get() != &device) {
                result = -EBADF;
                break;
            }
        }
        auto &out = state.events;
        size_t length = 0;
        while (length < out.size()) {
            uint32_t op;
            std::memcpy(&op, out.data() + length, sizeof(op));
            size_t bytes = sizeof(op) + ((op >> 16) & 0x3fff);
            if (length + bytes > request.read_size - request.read_consumed)
                break;
            length += bytes;
        }
        uintptr_t dest = request.read_buffer + request.read_consumed;
        if (!length && result >= 0)
            result = -ENOSPC;
        else if (length && !space.writable(dest, length))
            result = -EFAULT;
        else if (length) {
            std::memcpy(reinterpret_cast<void *>(dest), out.data(), length);
            request.read_consumed += length;
            out.erase(out.begin(), out.begin() + length);
        }
    }
    if (!state.events.empty())
        device.wake();
    return write_guest(space, address, request) ? result : -EFAULT;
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

long Binder_device::map(Thread_state &thread, uintptr_t address, size_t size,
                        unsigned flags, bool fixed, uint64_t offset)
{
    if (flags != PF_R || fixed || offset) return -EINVAL;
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

long Binder_device::ioctl(Thread_state &thread, Registers const &r)
{
    auto fd = uint32_t(r.rdi);
    auto description = thread.files->share(fd);
    if (!description || description->object->ops.get() != this)
        return -EBADF;
    auto &device = *this;
    auto &space = *thread.process->address_space;
    if (r.rsi == Version_ioctl)
        return write_guest(space, r.rdx, int32_t(8)) ? 0 : -EFAULT;
    if (r.rsi == Max_threads_ioctl || r.rsi == Spam_ioctl) {
        uint32_t value;
        if (!read_guest(space, r.rdx, value))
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
        int32_t ignored;
        return read_guest(space, r.rdx, ignored) ? bind_manager(device, *thread.filesystem->root, {}) : -EFAULT;
    }
    if (r.rsi == Context_ext_ioctl) {
        Flat_object object;
        if (!read_guest(space, r.rdx, object))
            return -EFAULT;

        return bind_manager(device, *thread.filesystem->root, object);
    }
    if (r.rsi == Thread_exit_ioctl) {
        device.threads.erase(thread.tid);
        return 0;
    }
    if (r.rsi == Write_read_ioctl)
        return write_read(thread, device, fd, r.rdx,
                          __atomic_load_n(&description->status_flags(), __ATOMIC_RELAXED) & O_NONBLOCK);
    return -ENOTTY;
}

unsigned Binder_device::events()
{
    auto &device = *this;
    uint32_t tid = active_syscall ? active_syscall->tid : 0;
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
