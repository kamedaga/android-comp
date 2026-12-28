#include "client.h"

int main()
{
    long result = Capcomp::check_inet_create();
    // 共有窓口は接続後も判定用のRPCを提供しない。
    unsigned allowed;
    auto network = L4Re::Env::env()->get_cap<Inet>("network");
    if (!network.is_valid() || network->allow_create(allowed) != -L4_EBADPROTO)
        return 2;
    if (result == -EPERM)
        return 10;
    return result == 0 ? 11 : 1;
}
