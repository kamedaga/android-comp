#pragma once
#include <cstring>
#include <cstddef>

namespace Capcomp {
// API 36のpin名と実行時のセクション名を対応付ける。複数版のあるstatsは6.1向けを選ぶ。
struct Hook {
    unsigned type;
    char const *section;
};
inline constexpr Hook hooks[] = {
    {0, "cgroupskb/ingress/stats$5_10_25q2"}, {1, "cgroupskb/egress/stats$5_10_25q2"},
    {2, "cgroupsock/inet_create"}, {34, "cgroupsockrelease/inet_release"},
    {8, "bind4/inet4_bind"}, {9, "bind6/inet6_bind"},
    {10, "connect4/inet4_connect"}, {11, "connect6/inet6_connect"},
    {14, "sendmsg4/udp4_sendmsg"}, {15, "sendmsg6/udp6_sendmsg"},
    {19, "recvmsg4/udp4_recvmsg"}, {20, "recvmsg6/udp6_recvmsg"},
    {21, "getsockopt/prog"}, {22, "setsockopt/prog"},
    {~0u, "skfilter/allowlist/xtbpf"}, {~0u, "skfilter/denylist/xtbpf"},
    {~0u, "schedact/ingress/account"},
    {~0u, "schedcls/ingress6/clat_ether$4_14"}, {~0u, "schedcls/ingress6/clat_rawip$4_14"},
    {~0u, "schedcls/egress4/clat_rawip"},
    {~0u, "skfilter/ingress/xtbpf"}, {~0u, "skfilter/egress/xtbpf"},
};
}
