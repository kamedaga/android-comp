#include "android.h"
#include "xtables.h"
#include "bpf.h"
#include "lifecycle.h"
#include "readiness.h"
#include "../network/client.h"
#include <sys/socket.h>
#include <fcntl.h>
#include <cstring>
#include <algorithm>
#include <ctime>

namespace Capcomp {
using Peer = L4Re::Util::Unique_cap<Inet>;
struct Inet_file final : File_ops {
    Readiness_source readiness;
    Readiness_source *source() override { return control_family ? nullptr : &readiness; }
    int64_t poll_interval_ns() const override { return control_family ? 0 : 1000000; }
    unsigned events() override
    {
        if (control_family) return 0;
        Inet_message in{}, out{};
        in.op = 7;
        in.id = id;
        if ((*peer)->request(in, out) < 0) return 8;
        return out.flags | (out.flags & 1 ? Ready_read : 0) | (out.flags & 4 ? Ready_write : 0);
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
        Inet_message in{}, out{};
        in.op = 3;
        in.id = id;
        (*peer)->request(in, out);
    }
};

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
    socket->datagram = (flags & 15) == SOCK_DGRAM;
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
    if (r.rdi != AF_INET && r.rdi != AF_INET6 && r.rdi != AF_KEY) return linux_syscall(thread, r);
    Inet_message in{}, out{};
    in.op = r.rax;
    if (r.rsi & ~(15u | SOCK_NONBLOCK | SOCK_CLOEXEC)) return -EINVAL;
    if (r.rdi == AF_KEY) {
        if ((r.rsi & 15) != SOCK_RAW || r.rdx != 2) return -EPROTONOSUPPORT;
        return install(thread, {}, 0, r.rsi, AF_KEY);
    }
    if ((r.rsi & 15) == SOCK_RAW && r.rdx == 255 &&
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
    switch (in.op) {
    case 42: case 49:
        if (r.rdx > sizeof(in.address)) return -EINVAL;
        if (!Guest_access(space).copy_in(in.address, r.rsi, r.rdx)) return -EFAULT;
        in.address_length = r.rdx;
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
        if (datagram && r.rdx > sizeof(in.data) && send) return -EMSGSIZE;
        if (!r.rdx && !datagram) return 0;
        in.length = std::min<size_t>(r.rdx, sizeof(in.data));
        if (send && in.length) {
            if (!Guest_access(space).copy_in(in.data, r.rsi, in.length)) return -EFAULT;
        }
        break;
    }
    case 48: case 50: break;
    case 54:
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
    long error;
    for (;;) {
        // 待機中に別スレッドがmunmapし得る。受信やacceptで状態を進める前に再検査する。
        if (dest) {
            if (!space.writable(size_ptr, sizeof(unsigned))) return -EFAULT;
            unsigned capacity;
            if (!Guest_access(space).load(size_ptr, capacity)) return -EFAULT;
            unsigned bytes = std::min<unsigned>(capacity, option ? sizeof(out.data) : sizeof(out.address));
            if (bytes && !space.writable(dest, bytes)) return -EFAULT;
        }
        if (in.op == 45 && in.length && !space.writable(r.rsi, in.length)) return -EFAULT;
        // fileがpeerとソケットIDを保持する。IPCにはnativeバッファだけを渡す。
        {
            State_release unlock;
            error = (*peer)->request(in, out);
        }
        if (!wait || (error != -EAGAIN && error != -EINPROGRESS && error != -EALREADY)) break;
        if (thread.process->group_exiting || signal_ready(thread)) return -EINTR;
        // ネットワークTaskの再試行待ちはforkの安全点。終了とsignalは期限前でも起こせる。
        timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 1000000;
        if (deadline.tv_nsec >= 1000000000) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000;
        }
        Wait_queue retry;
        retry.wait(thread, &deadline);
        if (thread.process->group_exiting || signal_ready(thread)) return -EINTR;
        if (in.op == 42) {
            // 再connectせず、非同期接続の完了をサーバー側で確認する。
            in.op = 0;
        }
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
    if (in.op == 43) return install(thread, peer, out.id, r.rax == 288 ? r.r10 : 0);
    if (in.op == 45 && out.length) {
        unsigned bytes = std::min(out.length, in.length);
        if (!Guest_access(space).copy_out(r.rsi, out.data, bytes)) return -EFAULT;
    }
    return !option && (in.op == 44 || in.op == 45) ? out.length : 0;
}
}
