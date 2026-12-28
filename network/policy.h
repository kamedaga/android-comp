#pragma once
#include "../include/credentials.h"

// 共有窓口は接続専用。判定はLauncherが発行した送信元別のgateでのみ受ける。
struct Network : L4::Kobject_t<Network, L4::Kobject, 0x5a70> {
    L4_INLINE_RPC(l4_ret_t, identify, (unsigned &target));
    L4_INLINE_RPC(l4_ret_t, introduce, (unsigned source));
    using Rpcs = L4::Typeid::Rpcs<identify_t, introduce_t>;
};

// UTCBに収まる量だけを転送する。アドレスはLinuxとL4Reのamd64で同じ配置。
struct Inet_message {
    unsigned op, id, arg, flags, length, address_length;
    alignas(8) unsigned char address[28];
    unsigned char data[320];
};

struct Inet : L4::Kobject_t<Inet, L4::Kobject, 0x5a71> {
    L4_INLINE_RPC(l4_ret_t, allow_create, (unsigned &allowed));
    L4_INLINE_RPC(l4_ret_t, request, (Inet_message const &in, Inet_message &out));
    using Rpcs = L4::Typeid::Rpcs<allow_create_t, request_t>;
};
