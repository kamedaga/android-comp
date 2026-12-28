#include "netd.h"
#include <cstdio>

// 短いプレフィックスと長いプレフィックスが両方一致する場合を確認する。
static bool prefixes()
{
    auto map = find_map("local_net_access_map");
    struct { uint32_t bits; uint8_t bytes[24]; } key{8, {10, 128}};
    uint8_t a = 1, b = 2;
    if (map->update(&key, &a, 1))
        return false;
    key.bits = 9;
    if (map->update(&key, &b, 1))
        return false;
    key.bits = 192;
    auto value = static_cast<uint8_t *>(map->lookup(&key));
    if (!value || *value != b)
        return false;
    key.bytes[1] = 0;
    value = static_cast<uint8_t *>(map->lookup(&key));
    return value && *value == a;
}

static bool sockets(Context &ctx)
{
    auto permissions = find_map("uid_permission_map");
    auto tags = find_map("cookie_tag_map");
    uint32_t denied = 10123;
    uint8_t none = 0, internet = 4;
    if (permissions->update(&denied, &none, 1))
        return false;

    // ローカルでHelperの動作を確認し、Task間試験ではLinux側が空のMapを初期化する。
    ctx.uid = denied;
    if (run("cgroupsock/inet_create", ctx) != 0 ||
        permissions->update(&denied, &internet, 2) || run("cgroupsock/inet_create", ctx) != 1 ||
        permissions->erase(&denied))
        return false;

    uint64_t tag = uint64_t(ctx.uid) << 32;
    return !tags->update(&ctx.cookie, &tag, 1) &&
           run("cgroupsockrelease/inet_release", ctx) == 1 && !tags->lookup(&ctx.cookie);
}

static bool accounting(Context &ctx)
{
    // 実NICを使わず、同じifindexで統計の新規作成と既存値への加算を通す。
    uint8_t packet[64] = {0x45, 0, 0, 64, 0, 0, 0, 0, 64, 17};
    ctx.packet = packet;
    ctx.fields[0] = ctx.length = sizeof(packet);
    ctx.fields[4] = 8; // protocol (IPv4)
    ctx.fields[10] = 7; // ifindex
    run("schedact/ingress/account", ctx);
    run("schedact/ingress/account", ctx);
    auto value = static_cast<uint64_t *>(find_map("iface_stats_map")->lookup(&ctx.fields[10]));
    if (!value || value[0] != 2 || value[1] != 128)
        return false;
    puts("netd: RX packets=2 bytes=128");

    // 4.9はskb_load_bytes、新しい版は相対位置指定のHelperを使う。
    run("cgroupskb/ingress/stats$4_9", ctx);
    uint32_t zero = 0;
    uint8_t enabled = 1;
    if (find_map("packet_trace_enabled_map")->update(&zero, &enabled, 2))
        return false;
    run("cgroupskb/ingress/stats$5_10_25q2", ctx);
    struct {
        uint64_t timestamp;
        uint32_t ifindex, length, uid, tag;
        uint16_t ports[2];
        uint8_t flags, protocol, tcp_flags, version;
    } trace{};
    return find_map("packet_trace_ringbuf")->read(&trace, sizeof(trace)) == sizeof(trace)
        && trace.ifindex == 7 && trace.length == 64 && trace.uid == ctx.socket_uid
        && trace.protocol == 17 && trace.version == 4;
}

bool network_selftest()
{
    Context ctx;
    ctx.socket_uid = 10123;
    ctx.cookie = 42;
    if (!sockets(ctx))
        return false;
    puts("netd: socket deny/allow and cookie removal verified");
    if (!accounting(ctx))
        return false;
    puts("netd: received 32-byte trace");
    for (unsigned i = 0; i < std::size(ctx.called); ++i)
        if (valid_helper(i, nullptr) && !ctx.called[i]) {
            printf("netd: missing helper %u\n", i);
            return false;
        }
    if (!prefixes())
        return false;
    puts("netd: 11 helpers exercised, longest prefix match verified");
    return true;
}
