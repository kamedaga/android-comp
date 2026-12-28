#include "pins.h"
#include "transport.h"
#include "map_service.h"
#include "netd.h"
#include "policy.h"
#include "program.h"
#include <l4/re/util/object_registry>
#include <cstdio>

namespace {
L4Re::Util::Registry_server<> server;

struct Principal : L4::Epiface_t<Principal, Inet> {
    Transport sockets;

    l4_ret_t op_request(Inet::Rights rights, Inet_message const &in, Inet_message &out)
    {
        if (in.op == 41) {
            unsigned allowed;
            auto error = op_allow_create(rights, allowed);
            if (error < 0) return error;
            if (!allowed) return -EPERM;
        }
        return sockets.request(in, out);
    }

    L4Re::Util::Unique_cap<L4::Rcv_endpoint> gate;

    l4_ret_t op_allow_create(Inet::Rights, unsigned &allowed)
    {
        return sockets.allow_create(allowed);
    }
};

struct Network_service : L4::Epiface_t<Network_service, Network> {
    std::map<unsigned, Principal> clients;
    unsigned owner;

    l4_ret_t op_identify(Network::Rights, unsigned &target)
    {
        target = owner;
        return 0;
    }

    l4_ret_t op_introduce(Network::Rights, unsigned source)
    {
        // Launcherが終了時に削除したgateを次の接続時に回収する。
        auto task = L4Re::Env::env()->task();
        for (auto it = clients.begin(); it != clients.end();) {
            if (l4_error(task->cap_valid(it->second.gate.get())) == 0) {
                server.registry()->unregister_obj(&it->second, false);
                it = clients.erase(it);
            } else {
                ++it;
            }
        }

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
        client.sockets.uid = info.uid;
        client.sockets.owner = source;
        client.gate = std::move(gate);
        if (!server.registry()->register_obj(&client, client.gate.get()).is_valid()) {
            clients.erase(source);
            return -L4_EIO;
        }
        return 0;
    }
};
}

int serve_network(int argc, char **argv)
{
    Network_service network;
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
