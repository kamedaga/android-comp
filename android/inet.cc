#include "launch.h"
#include "android.h"
#include "xtables.h"
#include "bpf.h"
#include "lifecycle.h"
#include "readiness.h"
#include "pipe.h"
#include "../network/client.h"
#include <sys/socket.h>
#include <fcntl.h>
#include <cstring>
#include <algorithm>
#include <ctime>
#include <mutex>

namespace Capcomp {
constexpr uint32_t Inet_protocol = 0x494e4554;
using Peer = L4Re::Util::Unique_cap<Inet>;
struct Inet_file final : File_ops {
    Local_dataspace window;
    L4Re::Util::Unique_cap<L4::Irq> irq;
    Readiness_source readiness;
    std::mutex sending, receiving;
    int64_t receive_timeout_us = 0, send_timeout_us = 0;

    L4Re::Util::Unique_cap<L4::Rcv_endpoint> token;

    long delegate(File_description &file, l4_cap_idx_t memory) override
    {
        if (control_family) return -EOPNOTSUPP;
        if (delegation.protocol) return 0;
        if (!file.shared_offset) {
            auto shared = std::make_shared<Shared_offset>();
            if (shared->page.allocate(Page_size, L4::Cap<L4Re::Mem_alloc>(memory)) < 0)
                return -ENOMEM;
            shared->value().flags = file.flags;
            file.shared_offset = std::move(shared);
        }
        auto cap = L4Re::Util::make_unique_cap<L4::Rcv_endpoint>();
        if (!cap.is_valid()) return -ENOMEM;
        L4::Ipc::Snd_fpage item;
        long error = (*peer)->delegate(id, L4::Ipc::Small_buf(cap.get().cap()), item);
        if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
        token = std::move(cap);
        delegation = {Inet_protocol, token.get().cap()};
        return 0;
    }

    long attach_window()
    {
        if (!window.cap.is_valid()) return -ENOMEM;
        L4::Ipc::Snd_fpage item;
        long error = (*peer)->buffer(id, L4::Ipc::Small_buf(window.cap.get().cap()), item);
        if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
        using F = L4Re::Rm::F;
        window.size = Inet_shared_size;
        error = L4Re::Env::env()->rm()->attach(&window.data, window.size,
            F::Search_addr | F::RW | F::No_eager_map, L4::Ipc::make_cap_rw(window.cap.get()));
        if (error < 0) return error;
        irq = L4Re::Util::make_unique_cap<L4::Irq>();
        if (!irq.is_valid()) return -ENOMEM;
        error = l4_error(L4Re::Env::env()->factory()->create(irq.get()));
        if (error < 0) return error;
        error = (*peer)->signal(id, L4::Ipc::make_cap(irq.get(), L4_CAP_FPAGE_R));
        if (error < 0) return error;
        readiness.attach(irq.get(), reinterpret_cast<uint32_t *>(window.data + Inet_pending));
        return 0;
    }
    Readiness_source *source() override { return control_family ? nullptr : &readiness; }
    unsigned events() override
    {
        if (control_family) return 0;
        Inet_message in{}, out{};
        in.op = 7;
        in.id = id;
        if ((*peer)->request(in, out) < 0) return 8;
        return out.flags | (out.flags & 1 ? Ready_read : 0) | (out.flags & 4 ? Ready_write : 0);
    }
    long ioctl(Thread_state &thread, File_description &, Registers const &r) override
    {
        if (control_family || r.rsi < 0x8910 || r.rsi > 0x8933) return -ENOTTY;
        auto &space = *thread.process->address_space;
        Inet_message in{}, out{};
        in.op = 16;
        in.id = id;
        in.arg = r.rsi;
        in.length = 40; // x86-64 ifreq
        if (!Guest_access(space).copy_in(in.data, r.rdx, in.length)) return -EFAULT;
        long error = (*peer)->request(in, out);
        if (error < 0 || in.arg == 0x8914 || in.arg == 0x8916 || in.arg == 0x891c || in.arg == 0x8922) return error;
        if (out.length != in.length) return -EIO;
        return Guest_access(space).copy_out(r.rdx, out.data, in.length) ? 0 : -EFAULT;
    }
    long chown(uint32_t uid, uint32_t gid) override
    {
        if (control_family) return -EOPNOTSUPP;
        Inet_message in{}, out{};
        in.id = id;
        in.op = 93;
        in.arg = uid;
        in.flags = gid;
        return (*peer)->request(in, out);
    }
    long stat(Linux_stat &stat) override
    {
        if (control_family) return -ENOSYS;
        Inet_message in{}, out{};
        in.id = id;
        in.op = 5;
        long result = (*peer)->request(in, out);
        if (result < 0) return result;
        stat.mode = mode();
        stat.uid = out.arg;
        stat.gid = out.flags;
        memcpy(&stat.inode, out.data, sizeof(stat.inode));
        return 0;
    }
    long mode() const override { return 0140600; }
    long read(Thread_state &thread, Registers const &r) override { return socket_call(thread, r); }
    long write(Thread_state &thread, Registers const &r) override { return socket_call(thread, r); }
    long socket_call(Thread_state &, Registers const &) override;
    std::shared_ptr<Peer> peer;
    unsigned id;
    bool datagram;
    unsigned control_family = 0;
    L4Re::Util::Unique_cap<Pins> registry;
    ~Inet_file()
    {
        // dupした最後のfdを閉じた時だけサーバーのsocketを解放する。
        // Androidは統計Mapを切り替えた後、PF_KEYの最後のcloseで読取り完了を待つ。
        if (registry.is_valid() && registry->synchronize() < 0)
            std::printf("[android-comp] Network statistics synchronization failed\n");
        if (control_family) return;
        token.reset();
        Inet_message in{}, out{};
        in.op = 3;
        in.id = id;
        (*peer)->request(in, out);
    }
};

static long receive_inet(File_description &file, l4_cap_idx_t slot, uint32_t)
{
    auto peer = std::make_shared<Peer>();
    long error = connect_network(*peer);
    if (error < 0) return error;
    Inet_message reply{};
    auto token = L4::Cap<L4::Rcv_endpoint>(slot);
    error = (*peer)->acquire(L4::Ipc::make_cap(token, L4_CAP_FPAGE_R), reply);
    if (error < 0) return error;
    auto socket = std::make_shared<Inet_file>();
    socket->peer = std::move(peer);
    socket->id = reply.id;
    socket->datagram = reply.flags != SOCK_STREAM;
    if ((error = socket->attach_window()) < 0) return error;
    file.object->ops = std::move(socket);
    return 0;
}

void register_inet()
{
    android_setup().file_receivers.push_back({Inet_protocol, receive_inet, true});
}

static long install(Thread_state &thread, std::shared_ptr<Peer> peer, unsigned id, unsigned flags, unsigned control = 0)
{
    auto socket = std::make_shared<Inet_file>();
    socket->id = id;
    socket->control_family = control;
    if (control == AF_KEY) {
        socket->registry = android_registry();
        if (!socket->registry.is_valid()) return -EAFNOSUPPORT;
    }
    socket->peer = peer;
    if (!control) {
        State_release unlock;
        long error = socket->attach_window();
        if (error < 0) return error;
    }
    socket->datagram = (flags & 15) != SOCK_STREAM && (flags & 15) != 0;
    auto file = std::make_shared<File_description>();
    file->object = std::make_shared<File_object>();
    file->object->kind = File_object::Kind::External;
    file->object->ops = socket;
    file->flags = O_RDWR | (flags & O_NONBLOCK);
    return thread.files->install(std::move(file), flags & SOCK_CLOEXEC);
}

long android_socket(Thread_state &thread, Registers &r)
{
    if (r.rdi == 40 /* AF_VSOCK */ && !r.rdx) return open_camera_sensor(thread, r.rsi);
    bool route = r.rdi == AF_NETLINK && r.rdx == 0 && L4Re::Env::env()->get_cap<void>("network").is_valid();
    if (!route && r.rdi != AF_PACKET && r.rdi != AF_INET && r.rdi != AF_INET6 && r.rdi != AF_KEY) return linux_syscall(thread, r);
    Inet_message in{}, out{};
    in.op = r.rax;
    if (r.rsi & ~(15u | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (r.rdi == AF_KEY) {
        if ((r.rsi & 15) != SOCK_RAW || r.rdx != 2) return -EPROTONOSUPPORT;
        return install(thread, {}, 0, r.rsi, AF_KEY);
    }
    if ((r.rdi == AF_INET || r.rdi == AF_INET6) && (r.rsi & 15) == SOCK_RAW && r.rdx == 255 &&
        L4Re::Env::env()->get_cap<void>("xtables").is_valid())
        return install(thread, {}, 0, r.rsi, r.rdi);
    auto peer = std::make_shared<Peer>();
    in.arg = r.rdi;
    in.flags = r.rsi & 15;
    in.id = r.rdx;
    long error;
    {
        State_release unlock;
        error = connect_network(*peer);
        if (!error)
            error = (*peer)->request(in, out);
    }
    return error ? error : install(thread, peer, out.id, r.rsi);
}

long Inet_file::socket_call(Thread_state &thread, Registers const &r)
{
    auto &space = *thread.process->address_space;
    auto file = thread.files->share(uint32_t(r.rdi));
    if (!file || file->object->ops.get() != this) return -EBADF;
    Inet_message in{}, out{};
    in.op = r.rax;
    // PF_KEY v2の鍵管理メッセージは扱わない。
    if (control_family == AF_KEY) return -EOPNOTSUPP;
    if (control_family) return xtables_option(thread, r, control_family == AF_INET6);
    in.id = id;
    in.arg = r.rsi;
    bool wait = !(file->status_flags() & O_NONBLOCK);
    uintptr_t dest = 0, size_ptr = 0;
    bool option = false;
    struct Message {
        uintptr_t name;
        uint32_t name_length, padding;
        uintptr_t vectors, count, control, capacity;
        uint32_t flags, pad;
    } message{};
    static_assert(sizeof(Message) == 56);
    std::vector<Io_vector> vectors;
    bool recvmsg = in.op == 47;
    switch (in.op) {
    case 42: case 49:
        // Linux accepts sockaddr_storage for bind/connect. Copy only the
        // family-specific bytes into the transport after validating the range.
        if (r.rdx > sizeof(sockaddr_storage)) return -EINVAL;
        in.address_length = std::min<uintptr_t>(r.rdx, sizeof(in.address));
        if (!space.readable(r.rsi, r.rdx) ||
            !Guest_access(space).copy_in(in.address, r.rsi, in.address_length)) return -EFAULT;
        break;
    case 288:
        if (r.r10 & ~(SOCK_CLOEXEC | SOCK_NONBLOCK)) return -EINVAL;
        in.op = 43;
        [[fallthrough]];
    case 43: case 51: case 52:
        dest = r.rsi;
        size_ptr = r.rdx;
        if (!dest && in.op != 43) return -EFAULT;
        break;
    case 19: case 20: case 46: case 47: {
        Guest_access access(space);
        bool vector_io = in.op == 19 || in.op == 20;
        if (vector_io) {
            message.vectors = r.rsi;
            message.count = r.rdx;
            if (!message.count) return 0;
        } else if (!access.load(r.rsi, message)) return -EFAULT;
        if (message.count > 1024) return -EMSGSIZE;
        if (!recvmsg && message.capacity) return -EOPNOTSUPP;
        vectors.resize(message.count);
        if (message.count && !access.copy_in(vectors.data(), message.vectors, message.count * sizeof(Io_vector)))
            return -EFAULT;
        if (recvmsg && message.name) {
            dest = message.name;
            size_ptr = r.rsi + offsetof(Message, name_length);
        } else if (!recvmsg && message.name) {
            if (message.name_length > sizeof(in.address)) return -EINVAL;
            if (!access.copy_in(in.address, message.name, message.name_length)) return -EFAULT;
            in.address_length = message.name_length;
        }
        in.op = recvmsg || in.op == 19 ? 45 : 44;
        in.flags = vector_io ? 0 : r.rdx;
        if (in.flags & MSG_DONTWAIT) wait = false;
        for (auto &v : vectors) {
            if (v.size > Inet_window - in.length) {
                if (datagram && in.op == 44) return -EMSGSIZE;
                v.size = Inet_window - in.length;
            }
            in.length += v.size;
        }
        break;
    }
    case 0: case 1: case 44: case 45: {
        const bool send = in.op == 1 || in.op == 44;
        in.flags = in.op > 1 ? r.r10 : 0;
        if (in.flags & MSG_DONTWAIT) wait = false;
        if (in.op == 45) {
            dest = r.r8;
            size_ptr = r.r9;
        } else if (in.op == 44 && r.r8) {
            if (r.r9 > sizeof(in.address)) return -EINVAL;
            if (!Guest_access(space).copy_in(in.address, r.r8, r.r9)) return -EFAULT;
            in.address_length = r.r9;
        }
        in.op = send ? 44 : 45;
        if (datagram && r.rdx > Inet_window && send) return -EMSGSIZE;
        if (!r.rdx && !datagram) return 0;
        in.length = std::min<size_t>(r.rdx, Inet_window);
        vectors.push_back({r.rsi, in.length});
        break;
    }
    case 48: case 50: break;
    case 54:
        if (in.arg == 1 && r.rdx == 26 /* SO_ATTACH_FILTER */) {
            struct Program { uint16_t count; uintptr_t address; } program;
            if (r.r8 != sizeof(program)) return -EINVAL;
            if (!Guest_access(space).load(r.r10, program)) return -EFAULT;
            if (!program.count || program.count > 4096) return -EINVAL;
            in.flags = 26;
            in.length = program.count * 8;
            State_release unlock;
            std::lock_guard lock(sending);
            if (!Guest_access(space).copy_in(window.data, program.address, in.length)) return -EFAULT;
            return (*peer)->request(in, out);
        }
        if (r.r8 > sizeof(in.data)) return -EINVAL;
        if (!Guest_access(space).copy_in(in.data, r.r10, r.r8)) return -EFAULT;
        in.flags = r.rdx;
        in.length = r.r8;
        break;
    case 55:
        option = true;
        dest = r.r10;
        size_ptr = r.r8;
        if (!dest) return -EFAULT;
        in.flags = r.rdx;
        break;
    default: return -EOPNOTSUPP;
    }
    // Linux applies SO_*TIMEO to blocking socket operations, not poll/epoll.
    // Keep it on the open description and use one absolute deadline per call.
    if ((in.op == 54 || in.op == 55) && in.arg == SOL_SOCKET &&
        (in.flags == 20 || in.flags == 21)) {
        auto &timeout = in.flags == 20 ? receive_timeout_us : send_timeout_us;
        struct Timeval { int64_t sec, usec; } value{};
        if (in.op == 54) {
            if (in.length < sizeof(value)) return -EINVAL;
            memcpy(&value, in.data, sizeof(value));
            if (value.usec < 0 || value.usec >= 1000000) return -EDOM;
            if (value.sec < 0) timeout = 1;
            else if (value.sec > (INT64_MAX - value.usec) / 1000000) timeout = 0;
            else timeout = value.sec * 1000000 + value.usec;
            return 0;
        }
        Guest_access access(space);
        unsigned size;
        if (!access.load(size_ptr, size)) return -EFAULT;
        size = std::min<unsigned>(size, sizeof(value));
        value = {timeout / 1000000, timeout % 1000000};
        if (!access.copy_out(dest, &value, size) || !access.store(size_ptr, size)) return -EFAULT;
        return 0;
    }
    auto timeout = in.op == 43 || in.op == 45 ? receive_timeout_us : send_timeout_us;
    timespec deadline{};
    if (wait && timeout) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += (timeout % 1000000) * 1000;
        deadline.tv_sec += timeout / 1000000 + deadline.tv_nsec / 1000000000;
        deadline.tv_nsec %= 1000000000;
    }
    long error;
    Wait_queue retry;
    Readiness_wait waiter(readiness, &retry);
    for (;;) {
        // 待機中に別スレッドがmunmapし得る。受信やacceptで状態を進める前に再検査する。
        if (dest) {
            if (!space.writable(size_ptr, sizeof(unsigned))) return -EFAULT;
            unsigned capacity;
            if (!Guest_access(space).load(size_ptr, capacity)) return -EFAULT;
            unsigned bytes = std::min<unsigned>(capacity, option ? sizeof(out.data) : sizeof(out.address));
            if (bytes && !space.writable(dest, bytes)) return -EFAULT;
        }
        if (in.op == 45) {
            if (recvmsg && !space.writable(r.rsi, sizeof(message))) return -EFAULT;
            for (auto v : vectors)
                if (v.size && !space.writable(v.base, v.size)) return -EFAULT;
        }
        // fileがpeerとソケットIDを保持する。IPCにはnativeバッファだけを渡す。
        {
            State_release unlock;
            // dup は同じ窓を使う。送受信は別々に保護し、待機や再試行の前に必ず解放する。
            if (in.op == 44) {
                std::lock_guard lock(sending);
                size_t pos = 0;
                for (auto v : vectors) {
                    if (v.size && !Guest_access(space).copy_in(window.data + pos, v.base, v.size)) return -EFAULT;
                    pos += v.size;
                }
                error = (*peer)->request(in, out);
            } else if (in.op == 45) {
                std::lock_guard lock(receiving);
                error = (*peer)->request(in, out);
                if (!error) {
                    size_t pos = 0;
                    for (auto v : vectors) {
                        size_t n = std::min<size_t>(v.size, out.length - pos);
                        if (n && !Guest_access(space).copy_out(v.base, window.data + Inet_window + pos, n))
                            return -EFAULT;
                        pos += n;
                    }
                }
            } else {
                error = (*peer)->request(in, out);
            }
        }
        if (!wait || (error != -EAGAIN && error != -EINPROGRESS && error != -EALREADY)) break;
        if (thread.process->group_exiting || signal_ready(thread)) return -EINTR;
        if (in.op == 42) in.op = 0; // Check async completion without reconnecting.
        if (!waiter.active) {
            long result = waiter.start();
            if (result < 0) return result;
            // Recheck after binding the IRQ to cover a concurrent delivery.
            continue;
        }
        if (retry.wait(thread, timeout ? &deadline : nullptr) == ETIMEDOUT)
            return in.op == 0 ? -EINPROGRESS : -EAGAIN;
        if (thread.process->group_exiting || signal_ready(thread)) return -EINTR;
    }
    if (error) return error;
    auto copy_address = [&]() -> long {
        Guest_access access(space);
        if (!access.output(size_ptr, sizeof(unsigned))) return -EFAULT;
        unsigned length = option ? out.length : out.address_length;
        if (length > (option ? sizeof(out.data) : sizeof(out.address))) return -EIO;
        unsigned capacity;
        if (!access.load(size_ptr, capacity)) return -EFAULT;
        auto bytes = std::min(capacity, length);
        if (!access.copy_out(dest, option ? out.data : out.address, bytes)) return -EFAULT;
        if (option) length = bytes;
        if (!access.store(size_ptr, length)) return -EFAULT;
        return 0;
    };
    if (dest) {
        long result = copy_address();
        if (result < 0) {
            // accept後に出力先が消えた場合、未公開の子ソケットだけを閉じる。
            if (in.op == 43) {
                Inet_message close{}, ignored{};
                close.op = 3;
                close.id = out.id;
                State_release unlock;
                (*peer)->request(close, ignored);
            }
            return result;
        }
    }
    if (recvmsg) {
        Guest_access access(space);
        if (out.arg > sizeof(out.data)) return -EIO;
        auto used = std::min<uintptr_t>(out.arg, message.capacity);
        if (used < out.arg) out.flags |= MSG_CTRUNC;
        if (used && !access.copy_out(message.control, out.data, used)) return -EFAULT;
        if (!access.store(r.rsi + offsetof(Message, flags), out.flags) ||
            !access.store(r.rsi + offsetof(Message, capacity), used))
            return -EFAULT;
    }
    if (in.op == 43) return install(thread, peer, out.id, r.rax == 288 ? r.r10 : 0);
    return !option && (in.op == 44 || in.op == 45) ? out.length : 0;
}
}
