#include <l4/sys/thread>
#include "transport.h"
#include "netd.h"
#include "program.h"
#include <l4/re/env>
#include <cstdio>
#include <sys/socket.h>
#include <netinet/in.h>
#include <cerrno>
#include <cstring>

// UIDはソケットの作成要求ではなく、Launcherから受信したgateに結びついている。
namespace {
// SocketCookie is Netstack3's identity, stable across SCM_RIGHTS and fork.
// The map is only accessed by the stack thread, including protocol timers.
struct Origin {
    unsigned group, uid;
};
std::map<uint64_t, Origin> origins;

int apply_hook(unsigned target, unsigned type, Context &ctx, unsigned op = 0)
{
    auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
    unsigned id;
    if (issuer->hook(op, {}, type, target, id) < 0 || id > std::size(Capcomp::hooks))
        return -EIO;
    if (!id) return 0;
    auto const &hook = Capcomp::hooks[id - 1];
    if (hook.type != type) return -EINVAL;
    auto verdict = run(hook.section, ctx);
    // CGROUP_SKB は通過判定の上位ビットに輻輳を通知できる。
    return (type <= 1 ? verdict & 1 : verdict == 1) ? 0 : -EPERM;
}
}

int Transport::check(unsigned type, Context &ctx) const
{
    ctx.uid = uid;
    if (ctx.cookie) {
        auto source = origins.find(ctx.cookie);
        if (source == origins.end()) return -EBADF;
        return apply_hook(source->second.group, type, ctx, Capcomp::Lookup_group);
    }
    ctx.socket_uid = uid;
    return apply_hook(owner, type, ctx);
}

extern "C" bool netstack_filter(bool incoming, unsigned index, uint64_t cookie,
                                unsigned mark, uint8_t const *data,
                                size_t available, size_t size)
{
    // Handshake and teardown traffic may have no live userspace descriptor.
    auto source = origins.find(cookie);
    if (source == origins.end()) return true;
    if (!available || available > size || size > UINT32_MAX) return false;
    Context ctx;
    ctx.uid = ctx.socket_uid = source->second.uid;
    ctx.cookie = cookie;
    ctx.packet = data;
    ctx.length = available;
    ctx.fields[0] = size;
    ctx.fields[2] = mark;
    ctx.fields[4] = (data[0] >> 4) == 6 ? htons(0x86dd) : htons(0x0800);
    ctx.fields[9] = incoming ? index : 0;
    ctx.fields[10] = index;
    ctx.fields[22] = (data[0] >> 4) == 6 ? AF_INET6 : AF_INET;
    return !apply_hook(source->second.group, incoming ? 0 : 1, ctx, Capcomp::Lookup_group);
}

Transport::Endpoint::~Endpoint()
{
    ns_close(stack, handle);
    if (cookie) {
        auto it = origins.find(cookie);
        if (it != origins.end()) {
            Context ctx;
            ctx.uid = ctx.socket_uid = it->second.uid;
            ctx.cookie = cookie;
            apply_hook(it->second.group, 34, ctx, Capcomp::Lookup_group);
            auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
            unsigned unused;
            issuer->hook(Capcomp::Release_group, {}, 0, it->second.group, unused);
            origins.erase(it);
        }
    }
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

Transport::Socket::~Socket()
{
    if (data)
        L4Re::Env::env()->rm()->detach(data, nullptr);
}

int Transport::buffer(unsigned id, L4::Ipc::Snd_fpage &out)
{
    auto it = sockets.find(id);
    if (it == sockets.end()) return -EBADF;
    auto &socket = it->second;
    if (!socket.data) {
        auto env = L4Re::Env::env();
        auto memory = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
        if (!memory.is_valid() || env->mem_alloc()->alloc(Inet_shared_size, memory.get()) < 0)
            return -ENOMEM;
        using F = L4Re::Rm::F;
        unsigned char *data = nullptr;
        if (env->rm()->attach(&data, Inet_shared_size, F::Search_addr | F::RW | F::No_eager_map,
                              L4::Ipc::make_cap_rw(memory.get())) < 0)
            return -ENOMEM;
        socket.memory = std::move(memory);
        socket.data = data;
    }
    out = L4::Ipc::Snd_fpage(socket.memory.get(), L4_CAP_FPAGE_RW);
    return 0;
}

int Transport::signal(unsigned id, L4Re::Util::Unique_cap<L4::Irq> irq)
{
    auto it = sockets.find(id);
    if (it == sockets.end()) return -EBADF;
    auto &socket = it->second;
    if (!socket.data) return -ENXIO;
    if (socket.irq.is_valid()) return -EBUSY;
    socket.irq = std::move(irq);
    socket.events = ns_events(stack, socket.endpoint->handle);
    return 0;
}

void Transport::notify()
{
    for (auto &[id, socket] : sockets) {
        unsigned events = ns_events(stack, socket.endpoint->handle);
        unsigned changed = events & ~socket.events;
        socket.events = events;
        if (!changed || !socket.irq.is_valid()) continue;
        if (changed & 1) changed |= 0x40;  // POLLRDNORM
        if (changed & 4) changed |= 0x100; // POLLWRNORM
        auto pending = reinterpret_cast<unsigned *>(socket.data + Inet_pending);
        __atomic_fetch_or(pending, changed, __ATOMIC_RELEASE);
        socket.irq->trigger();
    }
}

int Transport::install(Handle *handle, unsigned domain, unsigned type, Inet_message &out)
{
    if (!handle) return -ENOMEM;
    auto cookie = ns_cookie(handle);
    if (cookie) {
        auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
        unsigned group;
        long error = issuer->hook(Capcomp::Hold_group, {}, 0, owner, group);
        if (error < 0) {
            ns_close(stack, handle);
            return error;
        }
        origins.emplace(cookie, Origin{group, uid});
    }
    return attach(std::make_shared<Endpoint>(stack, handle, domain, type, uid, cookie), out);
}

int Transport::attach(std::shared_ptr<Endpoint> endpoint, Inet_message &out)
{
    out = {};
    out.arg = endpoint->domain;
    out.flags = endpoint->type;
    while (!next || sockets.count(next)) ++next;
    out.id = next++;
    sockets.try_emplace(out.id, std::move(endpoint));
    return 0;
}

std::list<Transport::Grant> Transport::grants;

void Transport::collect()
{
    auto task = L4Re::Env::env()->task();
    grants.remove_if([&](auto const &grant) {
        return l4_error(task->cap_valid(grant.weak.get())) == 0;
    });
}

int Transport::delegate(unsigned id, L4::Ipc::Snd_fpage &out)
{
    auto it = sockets.find(id);
    if (it == sockets.end()) return -EBADF;
    collect();
    auto env = L4Re::Env::env();
    auto task = env->task();
    // An unbound gate is an opaque kernel token. Only its holders keep the
    // endpoint alive. The server retains a non-counting read-only reference.
    static auto outgoing = L4Re::Util::make_unique_cap<L4::Rcv_endpoint>();
    auto weak = L4Re::Util::make_unique_cap<L4::Rcv_endpoint>();
    if (!outgoing.is_valid() || !weak.is_valid()) return -ENOMEM;
    if (l4_error(env->factory()->create_gate(outgoing.get(), L4::Cap<L4::Thread>(), 0)) ||
        l4_error(task->map(task, outgoing.get().fpage(L4_CAP_FPAGE_R),
                 l4_map_obj_control(weak.get().cap(), L4_MAP_ITEM_MAP) | L4_FPAGE_C_NO_REF_CNT)))
        return -EIO;
    grants.push_back({std::move(weak), it->second.endpoint});
    out = L4::Ipc::Snd_fpage(outgoing.get(), L4_CAP_FPAGE_R, L4::Ipc::Snd_fpage::Grant);
    return 0;
}

int Transport::acquire(L4::Cap<void> token, Inet_message &out)
{
    auto task = L4Re::Env::env()->task();
    collect();
    for (auto const &grant : grants)
        if (l4_error(task->cap_equal(token, grant.weak.get())) == 1)
            return attach(grant.endpoint, out);
    return -EBADF;
}

int Transport::request(Inet_message const &in, Inet_message &out)
{
    out = {};
    bool payload = in.op == 44 || in.op == 45 || (in.op == 54 && in.arg == 1 && in.flags == 26);
    if (in.length > (payload ? Inet_window : sizeof(in.data)) || in.address_length > sizeof(in.address))
        return -EINVAL;
    if (in.op == 17) return ns_sysctl(stack, uid, &in, &out);
    if (in.op == 16) {
        if (!in.id && in.arg != 0x8910 && in.arg != 0x8933) return -EBADF;
        if (in.id && !sockets.count(in.id)) return -EBADF;
        return ns_ifreq(stack, uid, &in, &out);
    }
    if (in.op == 41) {
        if (in.arg == 17 /* AF_PACKET */) {
            if (uid != 0 && uid != 1073) return -EPERM;
            if (in.flags != SOCK_RAW && in.flags != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
            if (in.id > UINT16_MAX) return -EINVAL;
            return install(ns_socket(stack, in.arg, in.flags, uid, pid, in.id), in.arg, in.flags, out);
        }
        if (in.arg == 16 /* AF_NETLINK */) {
            if (in.id || (in.flags != SOCK_RAW && in.flags != SOCK_DGRAM)) return -EPROTONOSUPPORT;
            return install(ns_socket(stack, in.arg, in.flags, uid, pid, in.id), in.arg, in.flags, out);
        }
        if (in.arg != AF_INET && in.arg != AF_INET6) return -EAFNOSUPPORT;
        if (in.flags != SOCK_STREAM && in.flags != SOCK_DGRAM) return -ESOCKTNOSUPPORT;
        if (in.id && in.id != unsigned(in.flags == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP))
            return -EPROTONOSUPPORT;
        return install(ns_socket(stack, in.arg, in.flags, uid, pid, in.id), in.arg, in.flags, out);
    }
    auto it = sockets.find(in.id);
    if (it == sockets.end()) return -EBADF;
    auto &socket = it->second;
    if (payload && !socket.data) return -ENXIO;
    sockaddr_storage address{};
    memcpy(&address, in.address, in.address_length);
    auto addr = reinterpret_cast<sockaddr *>(&address);
    bool ipv6 = socket.endpoint->domain == AF_INET6;
    bool inet = socket.endpoint->domain == AF_INET || ipv6;
    bool udp = inet && socket.endpoint->type == SOCK_DGRAM;
    auto &ep = *socket.endpoint;
    if (in.op == 5) {
        out.arg = ep.uid;
        out.flags = ep.gid;
        memcpy(out.data, &ep.cookie, sizeof(ep.cookie));
        return 0;
    }
    if (in.op == 93) {
        if (!inet) return -EOPNOTSUPP;
        if (uid && (uid != ep.uid || (in.arg != UINT32_MAX && in.arg != ep.uid) ||
                    (in.flags != UINT32_MAX && in.flags != ep.gid))) return -EPERM;
        if (in.arg != UINT32_MAX) {
            Handle *unused = nullptr;
            int rc = ns_request(stack, ep.handle, &in, &out, nullptr, &unused);
            if (rc < 0) return rc;
            ep.uid = in.arg;
            origins.at(ep.cookie).uid = in.arg;
        }
        if (in.flags != UINT32_MAX) ep.gid = in.flags;
        return 0;
    }
    Context ctx;
    ctx.cookie = socket.endpoint->cookie;
    ctx.socket_uid = socket.endpoint->uid;
    if (inet && (in.op == 49 || in.op == 42 || (in.op == 44 && udp))) {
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
        ctx.fields[7] = socket.endpoint->domain;
        ctx.fields[8] = socket.endpoint->type;
        ctx.fields[9] = udp ? IPPROTO_UDP : IPPROTO_TCP;
        int error = check((in.op == 49 ? 8 : in.op == 42 ? 10 : 14) + ipv6, ctx);
        if (error) return error;
    }
    if (in.op == 3) {
        if (!grants.empty()) collect();
        sockets.erase(it);
        return 0;
    }
    if (inet && (in.op == 54 || in.op == 55)) {
        int error = check(in.op == 54 ? 22 : 21, ctx);
        if (error) return error;
        if (in.arg == SOL_SOCKET && in.flags == 57 /* SO_COOKIE */ && in.op == 55) {
            out.length = sizeof(ctx.cookie);
            memcpy(out.data, &ctx.cookie, out.length);
            return 0;
        }
        if (in.arg == SOL_SOCKET && in.flags == 36 /* SO_MARK */ && in.op == 54 &&
            uid != 0 && uid != 1000 && uid != 1051 && uid != 1073)
            return -EPERM;
    }

    Handle *accepted = nullptr;
    int result = ns_request(stack, socket.endpoint->handle, &in, &out, socket.data, &accepted);
    // A loopback delivery can make a just-drained socket ready during poll().
    if (in.op == 43 || in.op == 44 || in.op == 45)
        socket.events &= ns_events(stack, socket.endpoint->handle);
    if (result < 0) return result;
    if (in.op == 43) return install(accepted, socket.endpoint->domain, socket.endpoint->type, out);
    if (in.op == 45 && udp) return check(19 + ipv6, ctx);
    return 0;
}
