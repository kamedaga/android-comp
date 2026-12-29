#include <sys/socket.h>
#include "android.h"
#include "syscalls.h"
#include <algorithm>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
namespace {
// ranchu の FakeRotatingCamera 用の仮想姿勢センサー。端末は静止状態とする。
// goldfish pipe の接続名に続いて、長さ付きの "get" ごとに 3 軸 x 3 を返す。
struct Camera_sensor final : File_ops {
    struct Sample {
        uint32_t size = 9 * sizeof(float);
        float acceleration[3] = {0, 9.81f, 0};
        float magnetic[3] = {};
        float rotation[3] = {1.57079633f, 0, 0}; // 仮想端末を立ててテストパターンに向ける
    } sample;
    bool attached = false, connected = false;
    long socket_call(Thread_state &thread, Registers const &r) override
    {
        if (r.rax != 42) return -EOPNOTSUPP;
        if (attached) return -EISCONN;
        struct Address { uint16_t family, reserved; uint32_t port, cid, padding; } addr;
        if (r.rdx != sizeof(addr)) return -EINVAL;
        if (!Guest_access(*thread.process->address_space).load(r.rsi, addr)) return -EFAULT;
        // エミュレータの qemu_pipe 用 VSOCK のみ。ホストには接続しない。
        if (addr.family != 40 || addr.cid != 2 || addr.port != 5000) return -ECONNREFUSED;
        attached = true;
        return 0;
    }

    size_t input = 0, output = sizeof(Sample);

    long write(Thread_state &thread, Registers const &r) override
    {
        static constexpr char name[] = "pipe:FakeRotatingCameraSensor";
        static constexpr char get[] = "\004\0\0\0get";
        if (!attached) return -ENOTCONN;
        if (output != sizeof(sample)) return -EBUSY;
        auto expected = connected ? get : name;
        auto length = connected ? sizeof(get) : sizeof(name);
        if (r.rdx > length - input) return -EINVAL;
        char data[sizeof(name)];
        if (!Guest_access(*thread.process->address_space).copy_in(data, r.rsi, r.rdx)) return -EFAULT;
        if (std::memcmp(data, expected + input, r.rdx)) return -ENODEV;
        input += r.rdx;
        if (input == length) {
            if (connected) output = 0;
            connected = true;
            input = 0;
        }
        return r.rdx;
    }

    long read(Thread_state &thread, Registers const &r) override
    {
        if (!attached) return -ENOTCONN;
        if (output == sizeof(sample)) return -EAGAIN;
        size_t bytes = std::min<size_t>(r.rdx, sizeof(sample) - output);
        auto data = reinterpret_cast<unsigned char const *>(&sample);
        if (!Guest_access(*thread.process->address_space).copy_out(r.rsi, data + output, bytes)) return -EFAULT;
        output += bytes;
        return bytes;
    }
};
}

long open_camera_sensor(Thread_state &thread, unsigned flags)
{
    if (thread.process->identity.uid.effective != 1047) return -EAFNOSUPPORT;
    if ((flags & ~(SOCK_NONBLOCK | SOCK_CLOEXEC)) != SOCK_STREAM) return -ESOCKTNOSUPPORT;
    auto file = std::make_shared<File_object>();
    file->kind = File_object::Kind::External;
    file->ops = std::make_shared<Camera_sensor>();
    auto description = std::make_shared<File_description>();
    description->object = std::move(file);
    description->flags = O_RDWR | (flags & SOCK_NONBLOCK);
    return thread.files->install(std::move(description), flags & O_CLOEXEC);
}
}
