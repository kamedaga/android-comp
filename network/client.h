#pragma once
#include "policy.h"
#include <l4/re/env>
#include <l4/re/util/unique_cap>
#include <cerrno>

namespace Capcomp {
// 判定のたびにMapを参照させる。許可結果をfdやTaskにキャッシュしない。
inline long connect_network(L4Re::Util::Unique_cap<Inet> &gate)
{
    auto env = L4Re::Env::env();
    auto network = env->get_cap<Network>("network");
    if (!network.is_valid())
        return -EAFNOSUPPORT;

    auto issuer = env->get_cap<Launcher>("launcher");
    gate = L4Re::Util::make_unique_cap<Inet>();
    unsigned source, target;
    L4::Ipc::Snd_fpage item;
    if (!issuer.is_valid() || !gate.is_valid() ||
        issuer->identify(source) < 0 || network->identify(target) < 0 ||
        issuer->outgoing(target, 0, L4::Ipc::Small_buf(gate.get().cap()), item) < 0 ||
        !item.cap_received() || network->introduce(source) < 0)
        return -EIO;
    return 0;
}

inline long check_inet_create()
{
    L4Re::Util::Unique_cap<Inet> gate;
    unsigned allowed;
    if (connect_network(gate) < 0 || gate->allow_create(allowed) < 0 || allowed > 1)
        return -EIO;
    return allowed ? 0 : -EPERM;
}
}
