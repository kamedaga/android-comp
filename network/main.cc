#include "netd.h"
#include <l4/re/env>
#include <cstring>

int main(int argc, char **argv)
{
    bool deferred = L4Re::Env::env()->get_cap<void>("pins").is_valid();
    if (!load_netd(deferred)) return 1;
    // 配布版のローダーが Map を作成する場合は、事前にテストデータを書き込まない。
    if (argc > 1 && !std::strcmp(argv[1], "--self-test")) {
        if (deferred || !network_selftest()) return 1;
        --argc;
        ++argv;
    }
    return serve_network(argc, argv);
}
