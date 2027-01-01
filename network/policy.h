#pragma once
#include "../include/credentials.h"
#include <l4/sys/irq>

// 共有窓口は接続専用。判定はLauncherが発行した送信元別のgateでのみ受ける。
struct Network : L4::Kobject_t<Network, L4::Kobject, 0x5a70> {
    L4_INLINE_RPC(l4_ret_t, identify, (unsigned &target));
    L4_INLINE_RPC(l4_ret_t, introduce, (unsigned source));
    using Rpcs = L4::Typeid::Rpcs<identify_t, introduce_t>;
};

// UTCB は制御情報専用。各ソケットの dataspace の前半を送信、後半を受信に使う。
// Linux の UDP データグラムを分割せずに渡せる大きさを確保する。
constexpr unsigned Inet_window = 64 * 1024;
// State stays separate from both data windows, even for MSG_TRUNC.
constexpr unsigned Inet_pending = 2 * Inet_window;
constexpr unsigned Inet_shared_size = Inet_pending + L4_PAGESIZE;
struct Inet_message {
    unsigned op, id, arg, flags, length, address_length;
    alignas(8) unsigned char address[28];
    unsigned char data[320];
};

struct Inet : L4::Kobject_t<Inet, L4::Kobject, 0x5a71, L4::Type_info::Demand_t<1>> {
    L4_INLINE_RPC(l4_ret_t, allow_create, (unsigned &allowed));
    L4_INLINE_RPC(l4_ret_t, request, (Inet_message const &in, Inet_message &out));
    L4_INLINE_RPC(l4_ret_t, buffer, (unsigned id, L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &memory));
    L4_INLINE_RPC(l4_ret_t, signal, (unsigned id, L4::Ipc::Cap<L4::Irq> irq));
    L4_INLINE_RPC(l4_ret_t, delegate, (unsigned id, L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &token));
    L4_INLINE_RPC(l4_ret_t, acquire, (L4::Ipc::Cap<L4::Rcv_endpoint> token, Inet_message &out));
    using Rpcs = L4::Typeid::Rpcs<allow_create_t, request_t, buffer_t, signal_t, delegate_t, acquire_t>;
};
