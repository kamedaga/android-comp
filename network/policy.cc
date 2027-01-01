#include "pins.h"
#include "transport.h"
#include "map_service.h"
#include "netd.h"
#include "policy.h"
#include "program.h"
#include <l4/re/util/object_registry>
#include <cstdio>
#include <memory>
#include <l4/re/util/br_manager>
#include <l4/sys/kip.h>
#include "../drivers/net/virtio_net.h"

namespace {
struct Network_service;
Network_service *network_service;
void pump();
void on_timeout();

// The receive timeout follows the next protocol timer, including while idle.
// Do not issue IPC in timeout(): the UTCB already contains the reply.
struct Hooks : L4Re::Util::Br_manager_hooks {
    static inline uint64_t deadline = UINT64_MAX;
    static l4_timeout_t timeout()
    {
        if (deadline == UINT64_MAX) return L4_IPC_SEND_TIMEOUT_0;
        auto now = l4_kip_clock(l4re_kip());
        return l4_timeout(L4_IPC_TIMEOUT_0, l4_timeout_from_us(deadline > now ? deadline - now : 0));
    }

    static void error(l4_msgtag_t tag, l4_utcb_t *utcb)
    {
        if (l4_ipc_error(tag, utcb) == L4_IPC_RETIMEOUT) on_timeout();
    }
};
L4Re::Util::Registry_server<Hooks> server;

struct Principal : L4::Epiface_t<Principal, Inet> {
    Transport sockets;

    l4_ret_t op_request(Inet::Rights rights, Inet_message const &in, Inet_message &out)
    {
        if (in.op == 41 && (in.arg == 2 || in.arg == 10)) {
            unsigned allowed;
            auto error = op_allow_create(rights, allowed);
            if (error < 0) return error;
            if (!allowed) return -EPERM;
        }
        int result = sockets.request(in, out);
        pump();
        return result;
    }

    l4_ret_t op_delegate(Inet::Rights, unsigned id, L4::Ipc::Snd_fpage &out)
    {
        return sockets.delegate(id, out);
    }

    l4_ret_t op_acquire(Inet::Rights, L4::Ipc::Snd_fpage token, Inet_message &out)
    {
        if (!token.cap_received()) return -EBADF;
        return sockets.acquire(server_iface()->rcv_cap<L4::Rcv_endpoint>(0), out);
    }

    l4_ret_t op_signal(Inet::Rights, unsigned id, L4::Ipc::Snd_fpage irq)
    {
        if (!irq.cap_received()) return -L4_EINVAL;
        auto cap = server_iface()->rcv_cap<L4::Irq>(0);
        int error = server_iface()->realloc_rcv_cap(0);
        if (error < 0) return error;
        return sockets.signal(id, L4Re::Util::Unique_cap<L4::Irq>(cap));
    }

    l4_ret_t op_buffer(Inet::Rights, unsigned id, L4::Ipc::Snd_fpage &out)
    {
        return sockets.buffer(id, out);
    }

    L4Re::Util::Unique_cap<L4::Rcv_endpoint> gate;

    l4_ret_t op_allow_create(Inet::Rights, unsigned &allowed)
    {
        return sockets.allow_create(allowed);
    }
};

struct Network_service : L4::Epiface_t<Network_service, Network> {
    struct Rx : L4::Irqep_t<Rx> {
        void handle_irq()
        {
            auto &service = *network_service;
            service.nic->acknowledge();
            service.nic->receive(ns_port(service.stack.get()), netstack_receive);
            pump();
        }
    } rx;
    std::unique_ptr<Virtio_net> nic;
    std::unique_ptr<Engine, decltype(&ns_stop)> stack{nullptr, ns_stop};
    std::map<unsigned, Principal> clients;
    unsigned owner;

    l4_ret_t op_identify(Network::Rights, unsigned &target)
    {
        target = owner;
        return 0;
    }

    // 接続元が異常終了した場合も、残った通信相手や次の接続に回収を依存しない。
    uint64_t next_collection = 0;
    void collect()
    {
        Transport::collect();
        auto task = L4Re::Env::env()->task();
        for (auto it = clients.begin(); it != clients.end();) {
            if (l4_error(task->cap_valid(it->second.gate.get())) == 0) {
                server.registry()->unregister_obj(&it->second, false);
                it = clients.erase(it);
            } else {
                ++it;
            }
        }

        next_collection = l4_kip_clock(l4re_kip()) + 1000000;
    }

    l4_ret_t op_introduce(Network::Rights, unsigned source)
    {
        collect();
        Hooks::deadline = std::min(Hooks::deadline, next_collection);
        // sourceはgateの検索にだけ使う。送信権限はintroduceの応答では配らない。
        if (clients.count(source))
            return 0;
        auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
        auto gate = L4Re::Util::make_unique_cap<L4::Rcv_endpoint>();
        L4::Ipc::Snd_fpage item;
        Capcomp::Identity info{};
        if (!issuer.is_valid() || !gate.is_valid() ||
            issuer->incoming(source, 0, info, L4::Ipc::Small_buf(gate.get().cap()), item) < 0 ||
            !item.cap_received())
            return -L4_EPERM;

        auto &client = clients[source];
        client.sockets.stack = stack.get();
        client.sockets.uid = info.uid;
        client.sockets.pid = info.pid;
        client.sockets.owner = source;
        client.gate = std::move(gate);
        if (!server.registry()->register_obj(&client, client.gate.get()).is_valid()) {
            clients.erase(source);
            return -L4_EIO;
        }
        return 0;
    }
};

void on_timeout()
{
    // 呼出し中の Principal を破棄しないよう、受信待ちに戻った時だけ回収する。
    if (l4_kip_clock(l4re_kip()) >= network_service->next_collection)
        network_service->collect();
    pump();
}

void pump()
{
    auto &service = *network_service;
    auto stack = service.stack.get();
    uint64_t now = l4_kip_clock(l4re_kip());
    if (service.nic) ns_carrier(stack, service.nic->linked());
    auto delay = ns_poll(stack);
    Hooks::deadline = delay > UINT64_MAX - now ? UINT64_MAX : now + delay;
    if (service.next_collection)
        Hooks::deadline = std::min(Hooks::deadline, service.next_collection);
    if (service.nic)
        service.nic->transmit(ns_port(stack), netstack_transmit);
    for (auto &[source, client] : service.clients)
        client.sockets.notify();
}
}

int serve_network(int argc, char **argv)
{
    Network_service network;
    network_service = &network;
    if (L4Re::Env::env()->get_cap<void>("vbus").is_valid())
        network.nic = std::make_unique<Virtio_net>(server.registry(), &network.rx);
    auto &nic = network.nic;
    network.stack.reset(ns_start(nic ? nic->mac() : nullptr, nic ? nic->mtu() : 0));
    if (!network.stack) return 1;
    pump();
    Capcomp::Pin_service pins;
    if (L4Re::Env::env()->get_cap<Capcomp::Pins>("pins").is_valid() &&
        !server.registry()->register_obj(&pins, "pins").is_valid()) return 1;
    auto issuer = L4Re::Env::env()->get_cap<Capcomp::Launcher>("launcher");
    if (!issuer.is_valid() || issuer->identify(network.owner) < 0)
        return 1;
    if (!server.registry()->register_obj(&network, "network").is_valid())
        return 1;
    // Launcherが公開するMapだけを引数順のgateに束縛する。
    std::map<int, Capcomp::Map_service> maps;
    for (int i = 1; i < argc; ++i) {
        auto &entry = maps[i];
        entry.map = find_map(argv[i]);
        if (entry.map) entry.map->id = i;
        char name[16];
        snprintf(name, sizeof(name), "map%d", i);
        if (!entry.map ||
            !server.registry()->register_obj(&entry, name).is_valid())
            return 1;
    }
    server.loop();
    return 1;
}
