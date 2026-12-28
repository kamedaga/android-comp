#include "launch.h"
#include "android.h"
#include <l4/re/env>
#include <l4/sys/semaphore>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
namespace {
bool zygote, netd;
char const *packet_socket;
}

int launcher_option(int argc, char **argv, bool &verbose)
{
    if (!std::strcmp(argv[0], "--zygote-sockets")) zygote = true;
    else if (!std::strcmp(argv[0], "--netd-sockets")) netd = true;
    else if (!std::strcmp(argv[0], "--compact-log")) {
        compact_android_log = true;
        verbose = false;
    } else if (!std::strcmp(argv[0], "--seqpacket-socket")) {
        if (argc < 2 || !argv[1][0]) fail("Expected a control socket name");
        packet_socket = argv[1];
        return 2;
    } else return 0;
    return 1;
}

void configure_launcher(Thread_state &thread, Environment *environment)
{
    configure_identity(thread, !environment);
    if (!environment) {
        compact_android_log = android_setup().settings & Compact_log;
        return;
    }
    auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("wait_for_service");
    if (ready.is_valid() && l4_error(ready->down(L4_IPC_NEVER)) < 0)
        fail("Cannot wait for service");
    auto &process = *thread.process;
    if (zygote) {
        process.files->limit = Max_fds;
        process.nice_limit[0] = process.nice_limit[1] = 40;
        for (int i = 0; i < 3; ++i) {
            auto fd = process.files->get(i);
            fd->object = std::make_shared<File_object>();
            fd->object->kind = File_object::Kind::Null;
            fd->flags = O_RDWR;
        }
        environment->push_back("CAPCOMP_SOCKET=stream:zygote");
        environment->push_back("CAPCOMP_SOCKET=stream:usap_pool_primary");
    }
    if (netd) {
        environment->push_back("CAPCOMP_SOCKET=stream:dnsproxyd");
        environment->push_back("CAPCOMP_SOCKET=stream:fwmarkd");
    }
    if (packet_socket) environment->push_back(std::string("CAPCOMP_SOCKET=seqpacket:") + packet_socket);
}
}
