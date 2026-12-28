#include "transport.h"
#include "netd.h"
#include "program.h"
#include <l4/re/env>
#include <cstdio>
#include <lwip/sockets.h>
#include <cerrno>
#include <cstring>

// UIDはソケットの作成要求ではなく、Launcherから受信したgateに結びついている。
int Transport::check(unsigned type, Context &ctx) const
{
    auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
    unsigned id;
    if (issuer->hook(0, {}, type, owner, id) < 0 || id > std::size(Capcomp::hooks))
        return -EIO;
    if (!id) return 0;
    auto const &hook = Capcomp::hooks[id - 1];
    if (hook.type != type) return -EINVAL;
    ctx.uid = ctx.socket_uid = uid;
    return run(hook.section, ctx) == 1 ? 0 : -EPERM;
}

int Transport::allow_create(unsigned &allowed) const
{
    Context ctx;
    int result = check(2, ctx);
    if (result && result != -EPERM) return result;
    allowed = !result;
    printf("netd: inet_socket_create uid=%u result=%u\n", uid, allowed);
    return 0;
}

Transport::~Transport()
{
    for (auto const &entry : sockets)
        lwip_close(entry.second.fd);
}

int Transport::install(Socket socket, Inet_message &out)
{
    int fd = socket.fd;
    if (fd < 0) return -errno;
    // 他Taskの通信を待つ間にサーバーのIPCループを止めない。
    if (lwip_fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        int error = errno;
        lwip_close(fd);
        return -error;
    }
    while (!next || sockets.count(next)) ++next;
    out.id = next++;
    sockets[out.id] = socket;
    return 0;
}

int Transport::request(Inet_message const &in, Inet_message &out)
{
    out = {};
    if (in.length > sizeof(in.data) || in.address_length > sizeof(in.address))
        return -EINVAL;
    if (in.op == 41) {
        if (in.arg != AF_INET && in.arg != AF_INET6) return -EAFNOSUPPORT;
        if (in.flags != SOCK_STREAM && in.flags != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
        if (in.id && in.id != unsigned(in.flags == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP))
            return -EPROTONOSUPPORT;
        return install({lwip_socket(in.arg, in.flags, in.id), in.arg, in.flags}, out);
    }
    auto it = sockets.find(in.id);
    if (it == sockets.end()) return -EBADF;
    auto socket = it->second;
    int fd = socket.fd, result;
    sockaddr_storage address{};
    memcpy(&address, in.address, in.address_length);
    auto addr = reinterpret_cast<sockaddr *>(&address);
    socklen_t size = sizeof(address);
    bool ipv6 = socket.domain == AF_INET6;
    bool udp = socket.type == SOCK_DGRAM;
    Context ctx;
    ctx.cookie = (uint64_t(owner) << 32) | in.id;
    if (in.op == 49 || in.op == 42 || (in.op == 44 && udp)) {
        // bpf_sock_addrのポートはネットワークバイト順のまま32ビットへ拡張する。
        ctx.fields[0] = addr->sa_family;
        if (addr->sa_family == AF_INET6) {
            auto a = reinterpret_cast<sockaddr_in6 *>(addr);
            memcpy(ctx.fields + 2, &a->sin6_addr, 16);
            ctx.fields[6] = a->sin6_port;
        } else {
            auto a = reinterpret_cast<sockaddr_in *>(addr);
            ctx.fields[1] = a->sin_addr.s_addr;
            ctx.fields[6] = a->sin_port;
        }
        ctx.fields[7] = socket.domain;
        ctx.fields[8] = socket.type;
        ctx.fields[9] = udp ? IPPROTO_UDP : IPPROTO_TCP;
        int error = check((in.op == 49 ? 8 : in.op == 42 ? 10 : 14) + ipv6, ctx);
        if (error) return error;
    }
    switch (in.op) {
    case 0: {
        pollfd event{fd, POLLOUT, 0};
        result = lwip_poll(&event, 1, 0);
        if (result <= 0) return result ? -errno : -EINPROGRESS;
        int error = 0;
        size = sizeof(error);
        return lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) ? -errno : -error;
    }
    case 7: {
        pollfd event{fd, POLLIN | POLLOUT, 0};
        if (lwip_poll(&event, 1, 0) < 0) return -errno;
        if (event.revents & POLLIN) out.flags |= 1;
        if (event.revents & POLLOUT) out.flags |= 4;
        if (event.revents & POLLERR) out.flags |= 8;
        if (event.revents & POLLHUP) out.flags |= 16;
        return 0;
    }
    case 3:
        check(34, ctx);
        sockets.erase(it);
        result = lwip_close(fd);
        break;
    case 42: result = lwip_connect(fd, addr, in.address_length); break;
    case 43: result = lwip_accept(fd, addr, &size); break;
    case 44:
        result = lwip_sendto(fd, in.data, in.length, in.flags,
                             in.address_length ? addr : nullptr, in.address_length);
        break;
    case 45:
        result = lwip_recvfrom(fd, out.data, in.length, in.flags, addr, &size);
        break;
    case 48: result = lwip_shutdown(fd, in.arg); break;
    case 49: result = lwip_bind(fd, addr, in.address_length); break;
    case 50: result = lwip_listen(fd, in.arg); break;
    case 51: result = lwip_getsockname(fd, addr, &size); break;
    case 52: result = lwip_getpeername(fd, addr, &size); break;
    case 54:
        if (check(22, ctx)) return -EPERM;
        result = lwip_setsockopt(fd, in.arg, in.flags, in.data, in.length);
        break;
    case 55:
        if (check(21, ctx)) return -EPERM;
        size = sizeof(out.data);
        result = lwip_getsockopt(fd, in.arg, in.flags, out.data, &size);
        if (!result) out.length = size;
        break;
    default: return -EOPNOTSUPP;
    }
    if (result < 0) return -errno;
    if (in.op == 45 && udp && check(19 + ipv6, ctx)) return -EPERM;
    if (size <= sizeof(out.address)) {
        out.address_length = size;
        memcpy(out.address, addr, size);
    }
    if (in.op == 43) return install({result, socket.domain, socket.type}, out);
    if (in.op == 44 || in.op == 45) out.length = result;
    return 0;
}
